// src/vm/vm_helpers_idx_set.cpp
// Slow/ND indexed assignment helpers for VM dispatch.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/exec_ops.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/shape_ops.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/vm_fast.hpp>
#include "vm/internal.hpp"

namespace numkit::vm_exec {

namespace {

// Resolve one assignment subscript to 0-based indices for an object-array
// slice store: ':' expands to the whole current dimension; everything else
// (scalar / range / vector / logical) is grow-friendly (unchecked).
keel::Array<keel::usize> resolveStoreSubscript(const Value &s, keel::usize curDim)
{
    if (isColonChar(s)) {
        keel::Array<keel::usize> out;
        out.resize_uninit(curDim);
        keel::iota(out.begin(), out.end(), keel::usize{0});
        return out;
    }
    return resolveIndicesUnchecked(s);
}

} // namespace

bool execIndexSet1DSlow(VmImpl &vm, const Instruction &I, Value *R,
                        CallFrame &frame, const Instruction *ip)
{
    const Value &ix = R[I.b];
    if (ix.isObject()) {
        Value out;
        if (vm.host.tryObjectSubscriptAssign(keel::ArrayRef<Value>(&ix, 1),
                                             R[I.c], vm_env::currentCallEnv(vm), out)) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    if (R[I.a].isObject()) {
        Value sargs[2] = {ix, R[I.c]};
        if (tryObjectSubsasgnFrame(vm, I.a, keel::ArrayRef<Value>(sargs, 2), frame, ip))
            return true;
        if (vm.host.tryObjectSubsasgn(R[I.a], keel::ArrayRef<Value>(sargs, 2), vm_env::currentCallEnv(vm)))
            return false;
    }
    if (vm.host.prepareObjectArrayStore(R[I.a], R[I.c])) {
        Value &dst = R[I.a];
        keel::Array<keel::usize> pos = resolveStoreSubscript(ix, objects::count(dst));
        vm.host.objectStoreSlice(
            dst, keel::ArrayRef<keel::Array<keel::usize>>(&pos, 1),
            R[I.c], vm_env::currentCallEnv(vm));
        return false;
    }
    if (R[I.a].isObject())
        throw numkit::Error(
            keel::format("'()' assignment is not defined for class '{}'",
                         objects::classNameRef(R[I.a]))
                .c_str());

    if (vm::isDoubleScalar(ix)) {
        keel::usize i = checkedScalarIndex(vm::scalarVal(ix));
        Value &dst = R[I.a];
        const Value &rhs = R[I.c];
        if (rhs.isStruct() && (dst.isUnset() || dst.isEmpty() || dst.isStruct())) {
            if (dst.isUnset() || dst.isEmpty())
                dst = structs::createArray(0, 0, vm.host.allocator());
            structs::growArrayTo(dst, i, vm.host.allocator());
            for (const auto &name : structs::fieldNamesInOrder(rhs))
                structs::setField(dst, i, name, structs::field(rhs, name));
            return false;
        }
        if ((vm::isDoubleScalar(rhs) || (rhs.isScalar() && rhs.isNumeric() && !rhs.isComplex()))
            && i == dst.numel()
            && vm::heapRefCount(dst) == 1
            && (dst.isEmpty() || (vm::isHeapDouble(dst) && dst.dims().rows() == 1))) {
            appendScalar(dst, rhs.toScalar(), vm.host.allocator());
            return false;
        }
        if ((dst.isUnset() || dst.isDeleted()) && rhs.isCell())
            dst = cells::create(0, 0, vm.host.allocator());
        if (rhs.isScalar() && (dst.isEmpty() || dst.isScalar() || i >= dst.numel()))
            ensureSize(dst, i, vm.host.allocator());
        elemSet(dst, i, rhs);
        return false;
    }

    if (isColonChar(ix)) {
        Value &dst = R[I.a];
        Value &rhs = R[I.c];
        const keel::usize n = dst.numel();
        const bool sameCount = (rhs.numel() == n);

        if (sameCount
            && vm::hasHeap(dst) && vm::hasHeap(rhs)
            && vm::heapRefCount(dst) == 1 && vm::heapRefCount(rhs) == 1
            && dst.type() == rhs.type()
            && (dst.type() == ValueType::DOUBLE || dst.type() == ValueType::COMPLEX
                || dst.type() == ValueType::COMPLEX_SINGLE
                || dst.type() == ValueType::SINGLE || dst.type() == ValueType::LOGICAL
                || dst.type() == ValueType::CHAR
                || dst.type() == ValueType::INT8 || dst.type() == ValueType::INT16
                || dst.type() == ValueType::INT32 || dst.type() == ValueType::INT64
                || dst.type() == ValueType::UINT8 || dst.type() == ValueType::UINT16
                || dst.type() == ValueType::UINT32 || dst.type() == ValueType::UINT64)) {
            vm::swapHeapBufferUnchecked(dst, rhs);
            return false;
        }
        indexSet(dst, nullptr, n, rhs);
        return false;
    }

    indexSet1D(R[I.a], ix, R[I.c], vm.host.allocator());
    return false;
}

bool execIndexSet2D(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
{
    const Value &ri = R[I.b];
    const Value &ci = R[I.c];
    const Value &val = R[I.e];
    if (vm::isDoubleScalar(ri) && vm::isDoubleScalar(ci)
        && vm::isDoubleScalar(val) && vm::isHeapDouble(R[I.a])
        && vm::heapDims(R[I.a]).ndim() <= 2) {
        keel::usize r = checkedScalarIndex(vm::scalarVal(ri));
        keel::usize c = checkedScalarIndex(vm::scalarVal(ci));
        const auto &d = vm::heapDims(R[I.a]);
        if (r < d.rows() && c < d.cols()) {
            vm::doubleDataMutFast(R[I.a])[d.sub2ind(r, c)] = vm::scalarVal(val);
            return false;
        }
        keel::usize newR = keel::max(d.rows(), r + 1);
        keel::usize newC = keel::max(d.cols(), c + 1);
        resize2D(R[I.a], newR, newC, vm.host.allocator());
        vm::doubleDataMutFast(R[I.a])[vm::heapDims(R[I.a]).sub2ind(r, c)] = vm::scalarVal(val);
        return false;
    }
    return execIndexSet2DSlow(vm, I, R, frame, ip);
}

bool execRowSet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
{
    if (vm::isHeapDouble(R[I.a]) && vm::heapDims(R[I.a]).ndim() <= 2
        && vm::isDoubleScalar(R[I.b])) {
        const keel::usize r = checkedScalarIndex(vm::scalarVal(R[I.b]));
        const auto &d = vm::heapDims(R[I.a]);
        const keel::usize rows = d.rows();
        const keel::usize cols = d.cols();
        if (r < rows && cols > 0) {
            if (vm::isDoubleScalar(R[I.c])) {
                const keel::f64 sv = vm::scalarVal(R[I.c]);
                keel::f64 *dst = vm::doubleDataMutFast(R[I.a]) + r;
                for (keel::usize c = 0; c < cols; ++c)
                    dst[c * rows] = sv;
                return false;
            }
            if (I.a != I.c && vm::isHeapDouble(R[I.c]) && vm::heapDims(R[I.c]).numel() == cols) {
                keel::f64 *dst = vm::doubleDataMutFast(R[I.a]) + r;
                const keel::f64 *src = vm::doubleDataFast(R[I.c]);
                for (keel::usize c = 0; c < cols; ++c)
                    dst[c * rows] = src[c];
                return false;
            }
        }
    }
    Value colonVal = Value::fromString(":", vm.host.allocator());
    return execIndexSet2DValues(vm, I.a, R[I.b], colonVal, R[I.c], R, frame, ip);
}

bool execColSet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
{
    if (vm::isHeapDouble(R[I.a]) && vm::heapDims(R[I.a]).ndim() <= 2
        && vm::isDoubleScalar(R[I.b])) {
        const keel::usize col = checkedScalarIndex(vm::scalarVal(R[I.b]));
        const auto &d = vm::heapDims(R[I.a]);
        const keel::usize rows = d.rows();
        const keel::usize cols = d.cols();
        if (col < cols && rows > 0) {
            if (vm::isDoubleScalar(R[I.c])) {
                keel::fill_n(vm::doubleDataMutFast(R[I.a]) + col * rows,
                             rows, vm::scalarVal(R[I.c]));
                return false;
            }
            if (I.a != I.c && vm::isHeapDouble(R[I.c]) && vm::heapDims(R[I.c]).numel() == rows) {
                keel::mem_copy(vm::doubleDataMutFast(R[I.a]) + col * rows,
                               vm::doubleDataFast(R[I.c]),
                               rows * sizeof(keel::f64));
                return false;
            }
        }
    }
    Value colonVal = Value::fromString(":", vm.host.allocator());
    return execIndexSet2DValues(vm, I.a, colonVal, R[I.b], R[I.c], R, frame, ip);
}

bool execIndexSet2DSlow(VmImpl &vm, const Instruction &I, Value *R,
                        CallFrame &frame, const Instruction *ip)
{
    return execIndexSet2DValues(vm, I.a, R[I.b], R[I.c], R[I.e], R, frame, ip);
}

bool execIndexSet2DValues(VmImpl &vm, keel::u16 dstReg, const Value &ri, const Value &ci,
                          const Value &val, Value *R,
                          CallFrame &frame, const Instruction *ip)
{
    if (ri.isObject() || ci.isObject()) {
        Value idxArgs[2] = {ri, ci};
        Value out;
        if (vm.host.tryObjectSubscriptAssign(keel::ArrayRef<Value>(idxArgs, 2),
                                             val, vm_env::currentCallEnv(vm), out)) {
            R[dstReg] = keel::move(out);
            return false;
        }
    }
    if (R[dstReg].isObject()) {
        Value sargs[3] = {ri, ci, val};
        if (tryObjectSubsasgnFrame(vm, dstReg, keel::ArrayRef<Value>(sargs, 3), frame, ip))
            return true;
        if (vm.host.tryObjectSubsasgn(R[dstReg], keel::ArrayRef<Value>(sargs, 3), vm_env::currentCallEnv(vm)))
            return false;
    }
    if (vm.host.prepareObjectArrayStore(R[dstReg], val)) {
        Value &dst = R[dstReg];
        const keel::usize rDim = (dst.isObject() && objects::count(dst) > 0)
                                ? dst.dims().rows() : val.dims().rows();
        const keel::usize cDim = (dst.isObject() && objects::count(dst) > 0)
                                ? dst.dims().cols() : val.numel();
        keel::Array<keel::usize> perDim[2] = {
            resolveStoreSubscript(ri, rDim),
            resolveStoreSubscript(ci, cDim)};
        vm.host.objectStoreSlice(
            dst, keel::ArrayRef<keel::Array<keel::usize>>(perDim, 2),
            val, vm_env::currentCallEnv(vm));
        return false;
    }
    if (R[dstReg].isObject())
        throw numkit::Error(
            keel::format("'()' assignment is not defined for class '{}'",
                         objects::classNameRef(R[dstReg]))
                .c_str());

    auto rowIds = ResolvedSubscript::resolveUnchecked(ri, vm.host.allocator());
    auto colIds = ResolvedSubscript::resolveUnchecked(ci, vm.host.allocator());
    bool riIsColon = rowIds.isColon;
    bool ciIsColon = colIds.isColon;

    const keel::usize curRows = R[dstReg].dims().rows();
    const keel::usize curColDim = R[dstReg].dims().ndim() > 2
        ? (curRows > 0 ? R[dstReg].dims().numel() / curRows : R[dstReg].dims().cols())
        : R[dstReg].dims().cols();

    keel::usize maxR = rowIds.maxPlusOne(curRows);
    keel::usize maxC = colIds.maxPlusOne(curColDim);
    if (R[dstReg].isEmpty()) {
        if (riIsColon && ciIsColon) {
            maxR = val.dims().rows();
            maxC = val.dims().cols();
        } else if (riIsColon) {
            maxR = (colIds.count == 1) ? val.numel() : val.dims().rows();
        } else if (ciIsColon) {
            maxC = (rowIds.count == 1) ? val.numel() : val.dims().cols();
        }
    }
    if (maxR > curRows || maxC > curColDim) {
        const keel::usize propR = keel::max(curRows, maxR);
        const keel::usize propC = keel::max(curColDim, maxC);
        const keel::usize targetCnt =
            (riIsColon ? propR : rowIds.count) * (ciIsColon ? propC : colIds.count);
        if (val.isScalar() || val.numel() == targetCnt) {
            if ((R[dstReg].isUnset() || R[dstReg].isDeleted()) && val.isCell())
                R[dstReg] = cells::create(0, 0, vm.host.allocator());
            resize2D(R[dstReg], maxR, maxC, vm.host.allocator());
        }
    }

    const keel::usize finalRows = R[dstReg].dims().rows();
    const keel::usize finalColDim = R[dstReg].dims().ndim() > 2
        ? (finalRows > 0 ? R[dstReg].dims().numel() / finalRows : R[dstReg].dims().cols())
        : R[dstReg].dims().cols();

    indexSet2D(R[dstReg], rowIds.data(),
                         riIsColon ? finalRows : rowIds.count,
                         colIds.data(),
                         ciIsColon ? finalColDim : colIds.count, val);
    return false;
}

bool execIndexSetND(VmImpl &vm, const Instruction &I, Value *R,
                    CallFrame &frame, const Instruction *ip)
{
    keel::u16 base = I.b, ndims = I.c;
    {
        bool anyObj = false;
        for (keel::u16 i = 0; i < ndims; ++i) {
            if (R[base + i].isObject()) {
                anyObj = true;
                break;
            }
        }
        if (anyObj) {
            Value out;
            if (vm.host.tryObjectSubscriptAssign(keel::ArrayRef<Value>(&R[base], ndims),
                                                 R[I.e], vm_env::currentCallEnv(vm), out)) {
                R[I.a] = keel::move(out);
                return false;
            }
        }
    }
    if (R[I.a].isObject()) {
        keel::Array<Value> sargs;
        sargs.reserve(ndims + 1);
        for (keel::u16 i = 0; i < ndims; ++i)
            sargs.push_back(R[base + i]);
        sargs.push_back(R[I.e]);
        if (tryObjectSubsasgnFrame(vm, I.a, sargs.as_ref(), frame, ip))
            return true;
        if (vm.host.tryObjectSubsasgn(R[I.a], sargs.as_ref(), vm_env::currentCallEnv(vm)))
            return false;
    }
    if (vm.host.prepareObjectArrayStore(R[I.a], R[I.e])) {
        Value &dst = R[I.a];
        const Value &val = R[I.e];
        keel::Array<keel::Array<keel::usize>> perDim;
        perDim.resize(ndims);
        for (keel::u16 i = 0; i < ndims; ++i) {
            keel::usize curDim =
                dst.isObject()
                    ? (i < dst.dims().ndim() ? dst.dims().dim(i) : 1)
                    : 0;
            perDim[i] = resolveStoreSubscript(R[base + i], curDim);
        }
        vm.host.objectStoreSlice(dst, perDim, val, vm_env::currentCallEnv(vm));
        return false;
    }
    if (R[I.a].isObject())
        throw numkit::Error(
            keel::format("'()' assignment is not defined for class '{}'",
                         objects::classNameRef(R[I.a]))
                .c_str());

    if (ndims == 3) {
        auto rowIds = ResolvedSubscript::resolveUnchecked(R[base], vm.host.allocator());
        auto colIds = ResolvedSubscript::resolveUnchecked(R[base + 1], vm.host.allocator());
        auto pageIds = ResolvedSubscript::resolveUnchecked(R[base + 2], vm.host.allocator());
        bool riColon = rowIds.isColon;
        bool ciColon = colIds.isColon;
        bool piColon = pageIds.isColon;

        const Value &val = R[I.e];
        keel::usize need3[3] = {
            rowIds.maxPlusOne(R[I.a].dims().rows()),
            colIds.maxPlusOne(R[I.a].dims().cols()),
            pageIds.maxPlusOne(R[I.a].dims().pages())
        };
        const bool colons3[3] = {riColon, ciColon, piColon};
        const keel::usize counts3[3] = {rowIds.count, colIds.count, pageIds.count};
        inferEmptyColonDims(R[I.a].dims(), R[I.a].isEmpty(),
                            val.dims(), val.isScalar(), val.isEmpty(),
                            colons3, counts3, 3, need3);
        if (need3[0] > R[I.a].dims().rows() || need3[1] > R[I.a].dims().cols()
            || need3[2] > R[I.a].dims().pages()) {
            if ((R[I.a].isUnset() || R[I.a].isDeleted()) && val.isCell())
                R[I.a] = cells::create(0, 0, vm.host.allocator());
            resize3D(R[I.a], need3[0], need3[1], need3[2], vm.host.allocator());
        }

        indexSet3D(R[I.a], rowIds.data(),
                          riColon ? R[I.a].dims().rows() : rowIds.count,
                          colIds.data(),
                          ciColon ? R[I.a].dims().cols() : colIds.count,
                          pageIds.data(),
                          piColon ? R[I.a].dims().pages() : pageIds.count,
                          val);
        return false;
    }

    const keel::i32 nd = keel::as<keel::i32>(ndims);
    const keel::usize ndu = keel::as<keel::usize>(nd);
    const Value &val = R[I.e];
    keel::SmallArray<ResolvedSubscript, 8> subs(ndu, vm.host.allocator());
    keel::SmallArray<bool, 8> isColonAxis(ndu, false, vm.host.allocator());
    keel::SmallArray<keel::usize, 8> nonColonCounts(ndu, keel::usize{0}, vm.host.allocator());
    for (keel::i32 i = 0; i < nd; ++i) {
        const keel::usize ui = keel::as<keel::usize>(i);
        subs[ui] = ResolvedSubscript::resolveUnchecked(R[base + i], vm.host.allocator());
        isColonAxis[ui] = subs[ui].isColon;
        nonColonCounts[ui] = subs[ui].count;
    }

    const keel::i32 curNd = R[I.a].dims().ndim();
    const keel::i32 newNd = keel::max(nd, curNd);
    keel::SmallArray<keel::usize, 8> need(keel::as<keel::usize>(newNd), keel::usize{1}, vm.host.allocator());
    for (keel::i32 i = 0; i < newNd; ++i)
        need[keel::as<keel::usize>(i)] = (i < curNd) ? R[I.a].dims().dim(i) : 1;
    for (keel::i32 i = 0; i < nd; ++i) {
        const keel::usize ui = keel::as<keel::usize>(i);
        need[ui] = subs[ui].maxPlusOne(need[ui]);
    }
    inferEmptyColonDims(R[I.a].dims(), R[I.a].isEmpty(),
                        val.dims(), val.isScalar(), val.isEmpty(),
                        isColonAxis.data(), nonColonCounts.data(), nd, need.data());

    keel::usize targetCnt = 1;
    for (keel::i32 i = 0; i < nd; ++i) {
        const auto &s = subs[keel::as<keel::usize>(i)];
        targetCnt *= s.isColon ? need[keel::as<keel::usize>(i)] : s.count;
    }
    if (!val.isScalar() && val.numel() != targetCnt)
        throw numkit::Error(
            "Unable to perform assignment because the left and right sides have a different number of elements");

    bool grow = (newNd > curNd);
    for (keel::i32 i = 0; i < curNd && !grow; ++i)
        if (need[keel::as<keel::usize>(i)] > R[I.a].dims().dim(i)) grow = true;
    if (grow) {
        if ((R[I.a].isUnset() || R[I.a].isDeleted()) && val.isCell())
            R[I.a] = cells::create(0, 0, vm.host.allocator());
        resizeND(R[I.a], need.data(), newNd, vm.host.allocator());
    }

    keel::SmallArray<const keel::usize *, 8> idxPtrs(ndu, vm.host.allocator());
    keel::SmallArray<keel::usize, 8> idxCounts(ndu, vm.host.allocator());
    const keel::i32 finalNd = R[I.a].dims().ndim();
    for (keel::i32 i = 0; i < nd; ++i) {
        const auto &s = subs[keel::as<keel::usize>(i)];
        const keel::usize lim = (i < finalNd) ? R[I.a].dims().dim(i) : 1;
        idxPtrs[keel::as<keel::usize>(i)] = s.data();
        idxCounts[keel::as<keel::usize>(i)] = s.isColon ? lim : s.count;
    }
    indexSetND(R[I.a], idxPtrs.data(), idxCounts.data(), nd, val, vm.host.allocator());
    return false;
}

} // namespace numkit::vm_exec
