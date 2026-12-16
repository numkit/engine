// src/vm/index_get_ops.cpp
// Tier 3 VM array/object read-indexing executors.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/small_array.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/exec_ops.hpp"
#include "vm/internal.hpp"
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/tensor_ops.hpp>
#include <numkit/value/vm_fast.hpp>

namespace numkit::vm_exec {

bool execRowGet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    if (vm::isHeapDouble(mv) && vm::heapDims(mv).ndim() <= 2 && vm::isDoubleScalar(R[I.c])) {
        const auto &hd = vm::heapDims(mv);
        const keel::usize rows = hd.rows();
        const keel::usize cols = hd.cols();
        const keel::usize r = checkedScalarIndex(vm::scalarVal(R[I.c]));
        if (r >= rows)
            throw numkit::Error("Index exceeds array dimensions");
        if (cols == 1) {
            vm::setScalarFast(R[I.a], vm::doubleDataFast(mv)[r]);
            return false;
        }
        if (cols == 0) {
            R[I.a] = Value::matrixUninit(1, 0, ValueType::DOUBLE, vm.host.allocator());
            return false;
        }
        auto copyRow = [&](keel::f64 *out) {
            const keel::f64 *sr = vm::doubleDataFast(mv) + r;
            for (keel::usize c = 0; c < cols; ++c)
                out[c] = sr[c * rows];
        };
        Value &dstVal = R[I.a];
        if (vm::isHeapDouble(dstVal) && vm::heapRefCount(dstVal) == 1
            && vm::heapDims(dstVal).ndim() == 2
            && vm::heapDims(dstVal).rows() == 1
            && vm::heapDims(dstVal).cols() == cols
            && vm::doubleDataFast(dstVal) != vm::doubleDataFast(mv)) {
            copyRow(vm::doubleDataMutFast(dstVal));
            return false;
        }
        Value res = Value::matrixUninit(1, cols, ValueType::DOUBLE, vm.host.allocator());
        copyRow(vm::doubleDataMutFast(res));
        R[I.a] = keel::move(res);
        return false;
    }
    return execRowGetSlow(vm, I, R, frame, ip);
}

bool execColGet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    if (vm::isHeapDouble(mv) && vm::heapDims(mv).ndim() <= 2 && vm::isDoubleScalar(R[I.c])) {
        const auto &hd = vm::heapDims(mv);
        const keel::usize rows = hd.rows();
        const keel::usize cols = hd.cols();
        const keel::usize col = checkedScalarIndex(vm::scalarVal(R[I.c]));
        if (col >= cols)
            throw numkit::Error("Index exceeds array dimensions");
        if (rows == 1) {
            vm::setScalarFast(R[I.a], vm::doubleDataFast(mv)[col]);
            return false;
        }
        if (rows == 0) {
            R[I.a] = Value::matrixUninit(0, 1, ValueType::DOUBLE, vm.host.allocator());
            return false;
        }
        Value &dstVal = R[I.a];
        if (rows < 512u && vm::isHeapDouble(dstVal) && vm::heapRefCount(dstVal) == 1
            && vm::heapDims(dstVal).ndim() == 2
            && vm::heapDims(dstVal).rows() == rows
            && vm::heapDims(dstVal).cols() == 1
            && vm::doubleDataFast(dstVal) != vm::doubleDataFast(mv)) {
            keel::mem_copy(vm::doubleDataMutFast(dstVal),
                           vm::doubleDataFast(mv) + col * rows,
                           rows * sizeof(keel::f64));
            return false;
        }
        R[I.a] = makeSliceView(mv, Dims(rows, 1u), col * rows, vm.host.allocator());
        return false;
    }
    return execColGetSlow(vm, I, R, frame, ip);
}

bool execIndexGetSlow(VmImpl &vm, const Instruction &I, Value *R,
                      CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    const Value &ix = R[I.c];
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        return execCallIndirectSpan(vm, mv, I.a, &R[I.c], 1, R, frame, ip);
    }
    if (mv.isObject()) {
        Value idxArgs[1] = {ix};
        if (tryObjectSubsrefFrame(vm, I.a, I.b, keel::ArrayRef<Value>(idxArgs, 1), frame, ip))
            return true;
        Value out;
        if (vm.host.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 1), 1,
                                     out, vm_env::currentCallEnv(vm))) {
            R[I.a] = keel::move(out);
            return false;
        }
        auto idxs = resolveIndices(ix, objects::count(mv));
        R[I.a] = objects::subArray(mv, idxs, vm.host.allocator());
        return false;
    }
    if (mv.isCell()) {
        if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
            Value col = cells::create(mv.numel(), 1u, vm.host.allocator());
            for (keel::usize i = 0u; i < mv.numel(); ++i)
                cells::atMut(col, i) = cells::at(mv, i);
            R[I.a] = keel::move(col);
        } else {
            auto indices = resolveIndices(ix, mv.numel(), vm.host.allocator());
            R[I.a] = indexGet(mv, indices.data(), indices.size(), vm.host.allocator());
        }
    } else if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
        if (mv.isScalar()) {
            R[I.a] = mv;
        } else if (mv.numel() == 0) {
            R[I.a] = Value::matrix(0, 1, mv.type(), vm.host.allocator());
        } else {
            R[I.a] = numkit::coerce::narrowComplex(
                reshape2D(mv, mv.numel(), 1, vm.host.allocator()), vm.host.allocator());
        }
    } else if (mv.isScalar() && vm::isDoubleScalar(ix)) {
        checkedIndex(vm::scalarVal(ix), 1);
        R[I.a] = mv;
    } else if (vm::isDoubleScalar(ix)) {
        keel::usize i = checkedIndex(vm::scalarVal(ix), mv.numel());
        R[I.a] = elemAt(mv, i, vm.host.allocator());
    } else if (ix.isLogical()) {
        R[I.a] = logicalIndex(mv, ix.logicalSpan().data(), ix.numel(), vm.host.allocator());
    } else if (ix.type() == ValueType::DOUBLE && ix.numel() > 1
               && (mv.type() == ValueType::DOUBLE || mv.type() == ValueType::COMPLEX
                   || mv.type() == ValueType::COMPLEX_SINGLE
                   || mv.type() == ValueType::SINGLE || mv.type() == ValueType::LOGICAL)) {
        R[I.a] = indexGetByDouble(mv, ix, vm.host.allocator());
    } else {
        auto indices = resolveIndices(ix, mv.numel(), vm.host.allocator());
        Value res = indexGet(mv, indices.data(), indices.size(), vm.host.allocator());
        const bool mvIsNonScalarVec = !mv.dims().is3D() && mv.dims().ndim() == 2
            && ((mv.dims().rows() == 1 && mv.dims().cols() > 1)
                || (mv.dims().cols() == 1 && mv.dims().rows() > 1));
        const bool ixIsVec = !ix.dims().is3D() && ix.dims().ndim() == 2
            && (ix.dims().rows() == 1 || ix.dims().cols() == 1);
        if (indices.size() > 1 && (!mvIsNonScalarVec || !ixIsVec)) {
            if (res.dims().rows() != ix.dims().rows() || res.dims().cols() != ix.dims().cols())
                res = reshape2D(res, ix.dims().rows(), ix.dims().cols(), vm.host.allocator());
        }
        R[I.a] = keel::move(res);
    }
    return false;
}

bool execIndexGet2DSlow(VmImpl &vm, const Instruction &I, Value *R,
                        CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        Value args[2] = {R[I.c], R[I.e]};
        return execCallIndirectSpan(vm, mv, I.a, args, 2, R, frame, ip);
    }
    if (mv.isObject()) {
        Value idxArgs[2] = {R[I.c], R[I.e]};
        if (tryObjectSubsrefFrame(vm, I.a, I.b, keel::ArrayRef<Value>(idxArgs, 2), frame, ip))
            return true;
        Value out;
        if (vm.host.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 2), 1,
                                     out, vm_env::currentCallEnv(vm))) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    auto rowIds = ResolvedSubscript::resolve(R[I.c], mv.dims().rows(), vm.host.allocator());
    keel::usize colDim = mv.dims().ndim() > 2
        ? (mv.dims().rows() > 0 ? mv.dims().numel() / mv.dims().rows() : mv.dims().cols())
        : mv.dims().cols();
    auto colIds = ResolvedSubscript::resolve(R[I.e], colDim, vm.host.allocator());
    R[I.a] = indexGet2D(mv, rowIds.data(), rowIds.count,
                        colIds.data(), colIds.count, vm.host.allocator());
    return false;
}

bool execRowGetSlow(VmImpl &vm, const Instruction &I, Value *R,
                    CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        Value args[2] = {R[I.c], Value::fromString(":", vm.host.allocator())};
        return execCallIndirectSpan(vm, mv, I.a, args, 2, R, frame, ip);
    }
    if (mv.isObject()) {
        Value idxArgs[2] = {R[I.c], Value::fromString(":", vm.host.allocator())};
        if (tryObjectSubsrefFrame(vm, I.a, I.b, keel::ArrayRef<Value>(idxArgs, 2), frame, ip))
            return true;
        Value out;
        if (vm.host.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 2), 1,
                                     out, vm_env::currentCallEnv(vm))) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    auto rowIds = ResolvedSubscript::resolve(R[I.c], mv.dims().rows(), vm.host.allocator());
    keel::usize colDim = mv.dims().ndim() > 2
        ? (mv.dims().rows() > 0 ? mv.dims().numel() / mv.dims().rows() : mv.dims().cols())
        : mv.dims().cols();
    R[I.a] = indexGet2D(mv, rowIds.data(), rowIds.count, nullptr, colDim, vm.host.allocator());
    return false;
}

bool execColGetSlow(VmImpl &vm, const Instruction &I, Value *R,
                    CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    if ((vm::isHeapType(mv, ValueType::COMPLEX) || vm::isHeapType(mv, ValueType::COMPLEX_SINGLE)
         || vm::isHeapType(mv, ValueType::SINGLE))
        && vm::heapDims(mv).ndim() <= 2 && vm::isDoubleScalar(R[I.c])) {
        const auto &hd = vm::heapDims(mv);
        const keel::usize rows = hd.rows();
        const keel::usize cols = hd.cols();
        const keel::usize col  = checkedScalarIndex(vm::scalarVal(R[I.c]));
        if (col >= cols)
            throw numkit::Error("Index exceeds array dimensions");
        R[I.a] = makeSliceView(mv, Dims(rows, 1u), col * rows, vm.host.allocator());
        return false;
    }
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        Value args[2] = {Value::fromString(":", vm.host.allocator()), R[I.c]};
        return execCallIndirectSpan(vm, mv, I.a, args, 2, R, frame, ip);
    }
    if (mv.isObject()) {
        Value idxArgs[2] = {Value::fromString(":", vm.host.allocator()), R[I.c]};
        if (tryObjectSubsrefFrame(vm, I.a, I.b, keel::ArrayRef<Value>(idxArgs, 2), frame, ip))
            return true;
        Value out;
        if (vm.host.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 2), 1,
                                     out, vm_env::currentCallEnv(vm))) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    keel::usize colDim = mv.dims().ndim() > 2
        ? (mv.dims().rows() > 0 ? mv.dims().numel() / mv.dims().rows() : mv.dims().cols())
        : mv.dims().cols();
    auto colIds = ResolvedSubscript::resolve(R[I.c], colDim, vm.host.allocator());
    R[I.a] = indexGet2D(mv, nullptr, mv.dims().rows(), colIds.data(), colIds.count, vm.host.allocator());
    return false;
}

bool execIndexGetND(VmImpl &vm, const Instruction &I, Value *R,
                    CallFrame &frame, const Instruction *ip)
{
    keel::u16 base = I.c, ndims = I.e;
    const Value &mv = R[I.b];
    if (mv.isObject()) {
        keel::Array<Value> idx(ndims);
        for (keel::u16 i = 0; i < ndims; ++i)
            idx[i] = R[base + i];
        if (tryObjectSubsrefFrame(vm, I.a, I.b, keel::ArrayRef<Value>(idx.data(), ndims), frame, ip))
            return true;
        Value out;
        if (vm.host.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idx.data(), ndims),
                                     1, out, vm_env::currentCallEnv(vm))) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    if (ndims == 3) {
        auto isColonSub = [](const Value &v) noexcept -> bool {
            return v.isChar() && v.numel() == 1u && v.data<char>()[0] == ':';
        };
        if (vm::hasHeap(mv) && vm::heapDims(mv).ndim() <= 3
            && !mv.isCell() && !mv.isStruct() && !mv.isString()
            && isColonSub(R[base]) && vm::isDoubleScalar(R[base + 2])) {
            const auto &hd         = vm::heapDims(mv);
            const keel::usize rows  = hd.rows();
            const keel::usize cols  = hd.cols();
            const keel::usize pages = hd.pages();
            const keel::usize page  = checkedScalarIndex(vm::scalarVal(R[base + 2]));
            if (page >= pages)
                throw numkit::Error("Index exceeds array dimensions");
            if (vm::isDoubleScalar(R[base + 1])) {
                const keel::usize col = checkedScalarIndex(vm::scalarVal(R[base + 1]));
                if (col >= cols)
                    throw numkit::Error("Index exceeds array dimensions");
                R[I.a] = makeSliceView(mv, Dims(rows, 1u), hd.sub2ind(0u, col, page), vm.host.allocator());
                return false;
            }
            if (isColonSub(R[base + 1])) {
                R[I.a] = makeSliceView(mv, Dims(rows, cols), hd.sub2ind(0u, 0u, page), vm.host.allocator());
                return false;
            }
        }
        auto rowIds = ResolvedSubscript::resolve(R[base], mv.dims().rows(), vm.host.allocator());
        auto colIds = ResolvedSubscript::resolve(R[base + 1], mv.dims().cols(), vm.host.allocator());
        auto pageIds = ResolvedSubscript::resolve(R[base + 2], mv.dims().pages(), vm.host.allocator());
        R[I.a] = indexGet3D(mv, rowIds.data(), rowIds.count,
                            colIds.data(), colIds.count,
                            pageIds.data(), pageIds.count,
                            vm.host.allocator());
    } else {
        const keel::i32 nd = keel::as<keel::i32>(ndims);
        const keel::usize ndu = keel::as<keel::usize>(nd);
        keel::SmallArray<ResolvedSubscript, 8> subs(ndu, vm.host.allocator());
        keel::SmallArray<const keel::usize *, 8> idxPtrs(ndu, vm.host.allocator());
        keel::SmallArray<keel::usize, 8> idxCounts(ndu, vm.host.allocator());
        for (keel::i32 i = 0; i < nd; ++i) {
            const keel::usize lim = (i < mv.dims().ndim()) ? mv.dims().dim(i) : 1;
            subs[keel::as<keel::usize>(i)] = ResolvedSubscript::resolve(R[base + i], lim, vm.host.allocator());
            idxPtrs[keel::as<keel::usize>(i)] = subs[keel::as<keel::usize>(i)].data();
            idxCounts[keel::as<keel::usize>(i)] = subs[keel::as<keel::usize>(i)].count;
        }
        R[I.a] = indexGetND(mv, idxPtrs.data(), idxCounts.data(), nd, vm.host.allocator());
    }
    return false;
}

} // namespace numkit::vm_exec
