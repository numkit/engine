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
#include "vm/vm_internal.hpp"


namespace numkit {

namespace {

struct RegDestContinuation : VmContinuation
{
    keel::Arc<VmContinuation> inner;
    keel::Arc<Value> outBox;
    keel::usize targetRegOffset = 0;

    RegDestContinuation(keel::Arc<VmContinuation> in,
                        keel::Arc<Value> box,
                        keel::usize offset)
        : inner(keel::move(in))
        , outBox(keel::move(box))
        , targetRegOffset(offset)
    {}

    bool step(VM &vm, Value *prevResult,
              const keel::Arc<VmContinuation> &self) override
    {
        if (inner->step(vm, prevResult, self))
            return true;
        vm.writeRegAtOffset(targetRegOffset, keel::move(*outBox));
        return false;
    }
};

} // namespace


void VM::execIndirectIndex(const Instruction &I, Value *R)
{
    execIndirectIndexTarget(R[I.b], I.a, I.c, I.e, R);
}

void VM::execIndirectIndexTarget(const Value &mv, keel::u16 dstReg, keel::u16 argBase, keel::u16 na, Value *R)
{
    execIndirectIndexSpan(mv, dstReg, na ? &R[argBase] : nullptr, na, R);
}

void VM::execIndirectIndexSpan(const Value &mv, keel::u16 dstReg, const Value *AB, keel::usize na, Value *R)
{
    if (mv.isObject()) {
        Value selfCopy = mv;
        Value out;
        if (host_.tryObjectSubsref(selfCopy, keel::ArrayRef<Value>(AB, na), 1,
                                     out, currentCallEnv())) {
            R[dstReg] = keel::move(out);
            return;
        }
    }
    if (na == 1) {
        const Value &ix = AB[0];
        if (mv.isCell()) {
            if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
                Value col = cells::create(mv.numel(), 1u, host_.allocator());
                for (keel::usize i = 0u; i < mv.numel(); ++i)
                    cells::atMut(col, i) = cells::at(mv, i);
                R[dstReg] = keel::move(col);
            } else {
                auto indices = resolveIndices(ix, mv.numel());
                R[dstReg] = indexGet(mv, indices.data(), indices.size(), host_.allocator());
            }
        } else if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
            // BUG #14: scalar(:) on a tag-stored value (e.g. `true(:)`,
            // `false(:)`) used to segfault here — the previous fast path
            // memcpy'd `n*es` bytes from `mv.rawData()`, but tag scalars
            // have no heap buffer, so rawData() returned nullptr/garbage.
            // Identity short-circuit covers every scalar type (DOUBLE /
            // LOGICAL tag / INT* / STRUCT / etc.) without touching the
            // raw byte representation.
            if (mv.isScalar()) {
                R[dstReg] = mv;
            } else if (mv.numel() == 0) {
                R[dstReg] = Value::matrix(0, 1, mv.type(), host_.allocator());
            } else {
                R[dstReg] = numkit::coerce::narrowComplex(reshape2D(mv, mv.numel(), 1, host_.allocator()), host_.allocator());
            }
        } else if (mv.isScalar() && vm::isDoubleScalar(ix)) {
            checkedIndex(vm::scalarVal(ix), 1);
            R[dstReg] = mv;
        } else if (vm::isDoubleScalar(ix)) {
            keel::usize i = checkedIndex(vm::scalarVal(ix), mv.numel());
            R[dstReg] = elemAt(mv, i, host_.allocator());
        } else if (ix.isLogical()) {
            R[dstReg] = logicalIndex(mv, ix.logicalSpan().data(), ix.numel(), host_.allocator());
        } else {
            // General index vector — resolveIndices handles all numeric/char
            // index types (int*, single, char codes) and validates
            // positivity/integrality/bounds, matching the INDEX_GET opcode.
            // (Raw doubleData() threw "Not a double array" on e.g. A(int32(2))
            // and silently truncated fractional indices.)
            auto indices = resolveIndices(ix, mv.numel());
            Value res = indexGet(mv, indices.data(), indices.size(), host_.allocator());
            const bool mvIsNonScalarVec = !mv.dims().is3D() && mv.dims().ndim() == 2
                && ((mv.dims().rows() == 1 && mv.dims().cols() > 1)
                    || (mv.dims().cols() == 1 && mv.dims().rows() > 1));
            const bool ixIsVec = !ix.dims().is3D() && ix.dims().ndim() == 2
                && (ix.dims().rows() == 1 || ix.dims().cols() == 1);
            if (indices.size() > 1 && (!mvIsNonScalarVec || !ixIsVec)) {
                if (res.dims().rows() != ix.dims().rows() || res.dims().cols() != ix.dims().cols())
                    res = reshape2D(res, ix.dims().rows(), ix.dims().cols(), host_.allocator());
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
                               host_.allocator());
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
                                   host_.allocator());
        }
    } else {
        // ND indexing fallback for na >= 4. CELL handled by indexGetND.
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
        R[dstReg] = indexGetND(mv, idxPtrs.data(), idxCounts.data(), nd, host_.allocator());
    }
}

void VM::execDisplay(const Instruction &I, Value *R, const BytecodeChunk &chunk)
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
                host_.displayObject(name, elem);
            else
                host_.outputText(formatDisplay(elem, name, host_.displayFormat()));
        }
        return;
    }
    if (R[I.a].isObject()) {
        host_.displayObject(name, R[I.a]); // honours class disp/display override
        return;
    }
    host_.outputText(formatDisplay(R[I.a], name, host_.displayFormat()));
}

void VM::execWho(const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    keel::HashSet<keel::String> seen;
    keel::Array<keel::String> names;
    auto addName = [&](keel::StringRef nm) {
        if (seen.insert(keel::String::from(nm)))
            names.push_back(keel::String::from(nm));
    };
    const CallFrame *curFrame = fibers_.hasActiveFrames() ? &activeFiber().frames.back() : nullptr;
    if (I.b == 0) {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (reg < chunk.numRegisters && whoVisible(host_, vn, chunk)) {
                Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                if (!rv.isUnset() && !rv.isDeleted())
                    addName(vn);
            }
        }
        if (curFrame && curFrame->dynVars) {
            for (auto [dn, dv] : *curFrame->dynVars)
                if (!dv.isUnset() && !dv.isDeleted() && dn != "nargin" && dn != "nargout")
                    addName(dn);
        }
        if (curFrame && curFrame->env) {
            for (const auto &dn : curFrame->env->localNames())
                if (dn != "nargin" && dn != "nargout")
                    addName(dn);
        }
    } else {
        for (keel::u16 i = 0; i < I.b; ++i) {
            const keel::StringRef reqName = R[I.a + i].asStringRef();
            bool found = false;
            for (const auto &[vn, reg] : chunk.varMap) {
                if (vn == reqName && reg < chunk.numRegisters) {
                    Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                    if (!rv.isUnset() && !rv.isDeleted()) {
                        addName(vn);
                        found = true;
                    }
                    break;
                }
            }
            if (!found && curFrame) {
                if (curFrame->dynVars) {
                    if (const Value *dv = curFrame->dynVars->get(reqName);
                        dv && !dv->isUnset() && !dv->isDeleted()) {
                        addName(reqName);
                        found = true;
                    }
                }
                if (!found && curFrame->env && curFrame->env->getLocal(reqName))
                    addName(reqName);
            }
        }
    }
    keel::sort(names.begin(), names.end());
    if (!names.empty()) {
        keel::String os;
        os.append("\nYour variables are:\n\n");
        for (const auto &n : names) {
            os.append(n);
            os.append("  ");
        }
        os.append("\n\n");
        host_.outputText(os);
    }
}

void VM::execWhos(const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    keel::HashMap<keel::String, Value> liveVals;
    const CallFrame *curFrame = fibers_.hasActiveFrames() ? &activeFiber().frames.back() : nullptr;
    if (I.b == 0) {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (reg < chunk.numRegisters && whoVisible(host_, vn, chunk)) {
                Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                if (!rv.isUnset() && !rv.isDeleted())
                    liveVals.put(vn.clone(), keel::move(rv));
            }
        }
        if (curFrame && curFrame->dynVars) {
            for (auto [dn, dv] : *curFrame->dynVars)
                if (!dv.isUnset() && !dv.isDeleted() && dn != "nargin" && dn != "nargout")
                    liveVals.put(dn.clone(), dv);
        }
        if (curFrame && curFrame->env) {
            for (const auto &dn : curFrame->env->localNames()) {
                if (dn != "nargin" && dn != "nargout") {
                    if (const Value *lv = curFrame->env->getLocal(dn);
                        lv && !lv->isUnset() && !lv->isDeleted())
                        liveVals.put(dn.clone(), *lv);
                }
            }
        }
    } else {
        for (keel::u16 i = 0; i < I.b; ++i) {
            const keel::StringRef reqName = R[I.a + i].asStringRef();
            bool found = false;
            for (const auto &[vn, reg] : chunk.varMap) {
                if (vn == reqName && reg < chunk.numRegisters) {
                    Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                    if (!rv.isUnset() && !rv.isDeleted()) {
                        liveVals.put(vn.clone(), keel::move(rv));
                        found = true;
                    }
                    break;
                }
            }
            if (!found && curFrame) {
                if (curFrame->dynVars) {
                    if (const Value *dv = curFrame->dynVars->get(reqName);
                        dv && !dv->isUnset() && !dv->isDeleted()) {
                        liveVals.put(keel::String::from(reqName), *dv);
                        found = true;
                    }
                }
                if (!found && curFrame->env) {
                    if (const Value *lv = curFrame->env->getLocal(reqName);
                        lv && !lv->isUnset() && !lv->isDeleted())
                        liveVals.put(keel::String::from(reqName), *lv);
                }
            }
        }
    }
    keel::Array<keel::String> names;
    names.reserve(liveVals.size());
    for (auto [k, _] : liveVals)
        names.push_back(k.clone());
    keel::sort(names.begin(), names.end());
    keel::HashSet<keel::StringRef> globalSet;
    for (const auto &gn : chunk.globalNames)
        globalSet.insert(gn.as_ref());
    keel::HashSet<keel::StringRef> persistentSet;
    for (const auto &pn : chunk.persistentNames)
        persistentSet.insert(pn.as_ref());
    if (!names.empty()) {
        keel::String os;
        os.append("  Name      Size             Bytes  Class     Attributes\n\n");
        for (const auto &n : names) {
            const Value *valPtr = liveVals.get(n);
            if (!valPtr)
                continue;
            const Value &val = *valPtr;
            auto &d = val.dims();
            keel::String sizeStr = d.is3D()
                                       ? keel::format("{}x{}x{}", d.rows(), d.cols(), d.pages())
                                       : keel::format("{}x{}", d.rows(), d.cols());
            keel::String bytesStr = keel::format("{}", val.deepBytes());
            keel::StringRef classStr = mtypeName(val.type());
            keel::StringRef attrStr;
            if (globalSet.contains(n.as_ref()))
                attrStr = "global";
            else if (persistentSet.contains(n.as_ref()))
                attrStr = "persistent";
            os.append("  ");
            os.append(n);
            for (keel::usize i = n.size(); i < 10; ++i)
                os.push_back(' ');
            os.append(sizeStr);
            for (keel::usize i = sizeStr.size(); i < 17; ++i)
                os.push_back(' ');
            for (keel::usize i = bytesStr.size(); i < 5; ++i)
                os.push_back(' ');
            os.append(bytesStr);
            os.append("  ");
            os.append(classStr);
            for (keel::usize i = classStr.size(); i < 10; ++i)
                os.push_back(' ');
            os.append(attrStr);
            os.push_back('\n');
        }
        os.push_back('\n');
        host_.outputText(os);
    }
}

} // namespace numkit
