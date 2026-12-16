// src/core/vm_helpers.cpp
// Extracted cold-path VM dispatch helpers: slow-path operators, object
// subsref/subsasgn frame pushers, named & indirect call dispatch, indirect
// indexing, and display/who/whos formatting.
#include <keel/array.h>
#include <keel/algo.h>
#include <keel/memory.h>
#include <keel/math.h>
#include <keel/complex.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/optional.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/shape_ops.hpp>
#include <numkit/value/text_format.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/tensor_ops.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include "vm/internal.hpp"
#include "vm/kernels.hpp"

namespace numkit::vm_kernels {

void indirectIndex(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R)
{
    indirectIndexTarget(host, callEnv, R[I.b], I.a, I.c, I.e, R);
}

void indirectIndexTarget(VmHost &host, CallEnvRef callEnv, const Value &mv,
                         keel::u16 dstReg, keel::u16 argBase, keel::u16 na, Value *R)
{
    indirectIndexSpan(host, callEnv, mv, dstReg, na ? &R[argBase] : nullptr, na, R);
}

void indirectIndexSpan(VmHost &host, CallEnvRef callEnv, const Value &mv,
                       keel::u16 dstReg, const Value *AB, keel::usize na, Value *R)
{
    if (mv.isObject()) {
        Value selfCopy = mv;
        Value out;
        if (host.tryObjectSubsref(selfCopy, keel::ArrayRef<Value>(AB, na), 1,
                                  out, callEnv.get())) {
            R[dstReg] = keel::move(out);
            return;
        }
    }
    if (na == 1) {
        const Value &ix = AB[0];
        if (mv.isCell()) {
            if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
                Value col = cells::create(mv.numel(), 1u, host.allocator());
                for (keel::usize i = 0u; i < mv.numel(); ++i)
                    cells::atMut(col, i) = cells::at(mv, i);
                R[dstReg] = keel::move(col);
            } else {
                auto indices = resolveIndices(ix, mv.numel());
                R[dstReg] = indexGet(mv, indices.data(), indices.size(), host.allocator());
            }
        } else if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
            if (mv.isScalar()) {
                R[dstReg] = mv;
            } else if (mv.numel() == 0) {
                R[dstReg] = Value::matrix(0, 1, mv.type(), host.allocator());
            } else {
                R[dstReg] = numkit::coerce::narrowComplex(reshape2D(mv, mv.numel(), 1, host.allocator()), host.allocator());
            }
        } else if (mv.isScalar() && vm::isDoubleScalar(ix)) {
            checkedIndex(vm::scalarVal(ix), 1);
            R[dstReg] = mv;
        } else if (vm::isDoubleScalar(ix)) {
            keel::usize i = checkedIndex(vm::scalarVal(ix), mv.numel());
            R[dstReg] = elemAt(mv, i, host.allocator());
        } else if (ix.isLogical()) {
            R[dstReg] = logicalIndex(mv, ix.logicalSpan().data(), ix.numel(), host.allocator());
        } else {
            auto indices = resolveIndices(ix, mv.numel());
            Value res = indexGet(mv, indices.data(), indices.size(), host.allocator());
            const bool mvIsNonScalarVec = !mv.dims().is3D() && mv.dims().ndim() == 2
                && ((mv.dims().rows() == 1 && mv.dims().cols() > 1)
                    || (mv.dims().cols() == 1 && mv.dims().rows() > 1));
            const bool ixIsVec = !ix.dims().is3D() && ix.dims().ndim() == 2
                && (ix.dims().rows() == 1 || ix.dims().cols() == 1);
            if (indices.size() > 1 && (!mvIsNonScalarVec || !ixIsVec)) {
                if (res.dims().rows() != ix.dims().rows() || res.dims().cols() != ix.dims().cols())
                    res = reshape2D(res, ix.dims().rows(), ix.dims().cols(), host.allocator());
            }
            R[dstReg] = keel::move(res);
        }
    } else if (na == 2) {
        const Value &ri = AB[0];
        const Value &ci = AB[1];
        auto rowIds = ResolvedSubscript::resolve(ri, mv.dims().rows());
        keel::usize colDim = mv.dims().ndim() > 2
            ? (mv.dims().rows() > 0 ? mv.dims().numel() / mv.dims().rows() : mv.dims().cols())
            : mv.dims().cols();
        auto colIds = ResolvedSubscript::resolve(ci, colDim);
        R[dstReg] = indexGet2D(mv, rowIds.data(), rowIds.count,
                               colIds.data(), colIds.count,
                               host.allocator());
    } else if (na == 3) {
        if (mv.isCell()) {
            keel::usize r = (keel::usize) AB[0].toScalar() - 1;
            keel::usize c = (keel::usize) AB[1].toScalar() - 1;
            keel::usize p = (keel::usize) AB[2].toScalar() - 1;
            R[dstReg] = cells::at(mv, mv.dims().sub2indChecked(r, c, p));
        } else {
            auto rowIds = ResolvedSubscript::resolve(AB[0], mv.dims().rows());
            auto colIds = ResolvedSubscript::resolve(AB[1], mv.dims().cols());
            auto pageIds = ResolvedSubscript::resolve(AB[2], mv.dims().pages());
            R[dstReg] = indexGet3D(mv, rowIds.data(), rowIds.count,
                                   colIds.data(), colIds.count,
                                   pageIds.data(), pageIds.count,
                                   host.allocator());
        }
    } else {
        const keel::i32 nd = keel::as<keel::i32>(na);
        keel::Array<keel::Array<keel::usize>> idxLists;
        idxLists.resize(nd);
        keel::Array<const keel::usize *> idxPtrs;
        idxPtrs.resize(nd);
        keel::Array<keel::usize> idxCounts;
        idxCounts.resize(nd);
        for (keel::i32 i = 0; i < nd; ++i) {
            const keel::usize lim = (i < mv.dims().ndim()) ? mv.dims().dim(i) : 1;
            idxLists[i] = resolveIndices(AB[i], lim);
            idxPtrs[i] = idxLists[i].data();
            idxCounts[i] = idxLists[i].size();
        }
        R[dstReg] = indexGetND(mv, idxPtrs.data(), idxCounts.data(), nd, host.allocator());
    }
}

void displayValue(VmHost &host, const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    if (R[I.a].isUnset())
        return;
    const keel::String &name = chunk.strings[I.d];
    if (R[I.a].isCsl()) {
        for (keel::usize k = 0; k < cells::cslCount(R[I.a]); ++k) {
            const Value &elem = cells::cslAt(R[I.a], k);
            if (elem.isUnset())
                continue;
            if (elem.isObject())
                host.displayObject(name, elem);
            else
                host.outputText(formatDisplay(elem, name, host.displayFormat()));
        }
        return;
    }
    if (R[I.a].isObject()) {
        host.displayObject(name, R[I.a]);
        return;
    }
    host.outputText(formatDisplay(R[I.a], name, host.displayFormat()));
}

} // namespace numkit::vm_kernels
