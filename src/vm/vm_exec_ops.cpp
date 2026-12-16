// src/vm/vm_exec_ops.cpp
// Extracted VM opcode execution helpers for dispatchLoop():
// colon/for-range init, slow/ND indexing, index deletion, struct/upvalue ops,
// superclass calls, indirect flatten calls, dynamic var lookup/clear/exist, throw.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/optional.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/tensor_ops.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include "vm/vm_internal.hpp"

namespace numkit {

namespace {

keel::f64 colonScalar(const Value &v, keel::Allocator *alloc)
{
    if (v.numel() > 1 && v.isNumeric()) {
        if (v.type() == ValueType::DOUBLE)
            return v.data<keel::f64>()[0];
        keel::ArenaTemp scratch = keel::get_scratch(alloc);
        return coerce::viewDouble(v, scratch)[0];
    }
    return v.toScalar();
}

Value evalColonRangeValue(Engine &engine, Environment *env,
                          const Value *ops, keel::usize nops,
                          keel::Allocator *mr)
{
    for (keel::usize k = 0; k < nops; ++k) {
        if (ops[k].isObject()) {
            const BuiltinClass *cls = engine.findClass(objects::classNameRef(ops[k]));
            if (cls) {
                if (const auto *colonOp = cls->ops.get("colon")) {
                    Value self = ops[k];
                    Value out[1];
                    CallContext ctx{&engine, env};
                    (*colonOp)(self, keel::ArrayRef<Value>(ops, nops), 1,
                               keel::MutArrayRef<Value>(out, 1), ctx);
                    return keel::move(out[0]);
                }
            }
            break;
        }
    }
    ValueType t = ValueType::DOUBLE;
    for (keel::usize k = 0; k < nops; ++k) {
        const ValueType tk = ops[k].type();
        if (tk == ValueType::DOUBLE || tk == ValueType::LOGICAL)
            continue;
        if (t == ValueType::DOUBLE)
            t = tk;
        else if (t != tk)
            throw numkit::Error(
                "Colon operands must be all the same type, "
                "or mixed with real scalar doubles");
    }
    for (keel::usize k = 0; k < nops; ++k) {
        if (ops[k].isEmpty())
            return Value::matrix(1, 0, t, mr);
        if (ops[k].numel() != 1 || ops[k].isComplex() || !(ops[k].isNumeric() || ops[k].isChar() || ops[k].isLogical()))
            throw numkit::Error("Colon operands must be real scalars");
    }
    if (nops == 2)
        return colonRangeTyped(colonScalar(ops[0], mr), colonScalar(ops[1], mr), t, mr);
    return colonRangeTyped(colonScalar(ops[0], mr), colonScalar(ops[1], mr),
                                  colonScalar(ops[2], mr), t, mr);
}

} // namespace

void VM::execLoadEnd(const Instruction &I, Value *R)
{
    // a=dst, b=arrReg, c=dim (0-based), d=ndims
    const Value &arr = R[I.b];
    keel::i32 ndims = I.d;
    if (arr.isObject()) {
        const BuiltinClass *cls = host_.findClass(objects::classNameRef(arr));
        if (cls) {
            if (const auto *endFn = cls->methods.get("__end")) {
                Value self = arr;
                Value eargs[2] = {
                    Value::scalar(keel::as<keel::f64>(I.c), host_.allocator()),
                    Value::scalar(keel::as<keel::f64>(ndims), host_.allocator())};
                Value out[1];
                CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                (*endFn)(self, keel::ArrayRef<Value>(eargs, 2), 1,
                         keel::MutArrayRef<Value>(out, 1), ctx);
                R[I.a] = keel::move(out[0]);
                return;
            }
            if (const auto *userEndFn = cls->methods.get("end")) {
                Value self = arr;
                Value eargs[2] = {
                    Value::scalar(keel::as<keel::f64>(I.c + 1), host_.allocator()),
                    Value::scalar(keel::as<keel::f64>(ndims), host_.allocator())};
                Value out[1];
                CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                (*userEndFn)(self, keel::ArrayRef<Value>(eargs, 2), 1,
                             keel::MutArrayRef<Value>(out, 1), ctx);
                R[I.a] = keel::move(out[0]);
                return;
            }
        }
    }
    keel::usize sz;
    if (ndims <= 1) {
        // Linear indexing: end = numel
        sz = arr.numel();
    } else if (I.c == ndims - 1 && arr.dims().ndim() > keel::as<keel::i32>(ndims)) {
        keel::usize prod = 1;
        for (keel::i32 d = keel::as<keel::i32>(I.c); d < arr.dims().ndim(); ++d)
            prod *= arr.dims().dimSize(d);
        sz = prod;
    } else {
        // Dimensional indexing: end = size along dimension c
        sz = arr.dims().dimSize(I.c);
    }
    R[I.a] = Value::scalar(keel::as<keel::f64>(sz), host_.allocator());
}

void VM::execMulAddSubSlow(const Instruction &I, Value *R)
{
    const bool isAdd = (I.op == OpCode::MULADD);
    const keel::u8 trA = keel::as<keel::u8>(keel::as<keel::u32>(I.d) & 3u);
    const keel::u8 trB = keel::as<keel::u8>((keel::as<keel::u32>(I.d) >> 2u) & 3u);
    const bool plainAcc = R[I.b].isNumeric() || R[I.b].isLogical() || R[I.b].isChar();
    const bool plainA   = R[I.c].isNumeric() || R[I.c].isLogical() || R[I.c].isChar();
    const bool plainB   = R[I.e].isNumeric() || R[I.e].isLogical() || R[I.e].isChar();
    if (plainAcc && plainA && plainB) {
        if (I.a == I.b) {
            R[I.a] = host_.callMtimesAccumulate(R[I.a], isAdd, R[I.c], trA, R[I.e], trB, host_.allocator());
        } else {
            Value prod = host_.callMtimesTransposed(R[I.c], trA, R[I.e], trB, host_.allocator());
            const char *opSym = isAdd ? "+" : "-";
            const auto opFn = host_.findBinaryOpFn(opSym);
            if (!opFn)
                throw Error(keel::format("No binary operator '{}' registered", opSym).as_ref());
            R[I.a] = opFn(R[I.b], prod, host_.allocator());
        }
    } else {
        Value lhs = (trA == 1u) ? unarySlowPath(OpCode::TRANSPOSE, R[I.c])
                  : (trA == 2u) ? unarySlowPath(OpCode::CTRANSPOSE, R[I.c])
                                : R[I.c];
        Value rhs = (trB == 1u) ? unarySlowPath(OpCode::TRANSPOSE, R[I.e])
                  : (trB == 2u) ? unarySlowPath(OpCode::CTRANSPOSE, R[I.e])
                                : R[I.e];
        Value prod = binarySlowPath(OpCode::MUL, lhs, rhs);
        R[I.a] = binarySlowPath(isAdd ? OpCode::ADD : OpCode::SUB, R[I.b], prod);
    }
}

bool VM::execForInitRange(const Instruction &I, Value *R, const BytecodeChunk &chunk,
                          const Instruction *ip, DebugController *dbgCtl)
{
    // Fused `for v = start:stop` / `for v = start:step:stop`.
    // No COLON allocation when all operands are DOUBLE: start/step/count
    // live in the ForState, the loop var is recomputed as start + index*step
    // each iteration. Non-double or object operands materialize the typed
    // colon range so char/integer/custom-class loops match COLON semantics.
    const bool allDouble = (R[I.b].type() == ValueType::DOUBLE)
                           && (R[I.c].type() == ValueType::DOUBLE)
                           && (I.e == kInvalidReg || R[I.e].type() == ValueType::DOUBLE);
    if (!allDouble) {
        Value opsBuf[3] = {R[I.b], (I.e == kInvalidReg) ? R[I.c] : R[I.e], R[I.c]};
        const keel::usize nops = (I.e == kInvalidReg) ? 2u : 3u;
        Value rangeVal = evalColonRangeValue(host_.engineForCallback(), currentCallEnv(), opsBuf, nops, host_.allocator());
        ForState fs;
        fs.index = 0;
        if (!rangeVal.isEmpty()) {
            fs.range = keel::move(rangeVal);
            fs.rangeType = fs.range.type();
            const auto &dims = fs.range.dims();
            fs.rows = dims.rows();
            fs.count = (fs.rows > 0) ? (dims.numel() / fs.rows) : 0;
            if (fs.rangeType == ValueType::DOUBLE)
                fs.data = fs.range.data<keel::f64>();
        }
        if (fs.count == 0) {
            R[I.a] = Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator());
            return true;
        }
        VmFiber &fib = activeFiber();
        fib.forStack.push_back(keel::move(fs));
        forSetVar(R[I.a], fib.forStack.back());
        return false;
    }
    if (R[I.b].isEmpty() || R[I.c].isEmpty()
        || (I.e != kInvalidReg && R[I.e].isEmpty())) {
        R[I.a] = Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator());
        return true;
    }
    const keel::f64 start = colonScalar(R[I.b], host_.allocator());
    const keel::f64 stop  = colonScalar(R[I.c], host_.allocator());
    const keel::f64 step  = (I.e == kInvalidReg) ? 1.0
                                              : colonScalar(R[I.e], host_.allocator());
    const keel::usize count = colonCount(start, step, stop);
    if (count == 0) {
        R[I.a] = Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator());
        return true;
    }
    if (!dbgCtl && count >= 8 && host_.fusionEnabled()
        && tryExecTiledSliceLoop(chunk, ip, I, start, step, count, R)) {
        host_.noteFusionHit();
        return true;
    }
    ForState fs;
    fs.index = 0;
    fs.count = count;
    fs.rows  = 1;
    fs.rangeType = ValueType::DOUBLE;
    fs.lazy = true;
    fs.lazyStart = start;
    fs.lazyStep  = step;
    VmFiber &fib = activeFiber();
    fib.forStack.push_back(keel::move(fs));
    forSetVar(R[I.a], fib.forStack.back());
    return false;
}

void VM::execColonOp(const Instruction &I, Value *R)
{
    // Type rule (matches the reference engine's colonOutputType):
    //   * all double -> DOUBLE
    //   * one non-double type T (others double) -> T
    //   * two different non-double types -> throw
    Value ops[3] = {R[I.b], R[I.c], (I.op == OpCode::COLON) ? Value() : R[I.e]};
    const keel::usize nops = (I.op == OpCode::COLON) ? 2u : 3u;
    R[I.a] = evalColonRangeValue(host_.engineForCallback(), currentCallEnv(), ops, nops, host_.allocator());
}

bool VM::execIndexGetSlow(const Instruction &I, Value *R,
                          CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    const Value &ix = R[I.c];
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        return execCallIndirectSpan(mv, I.a, &R[I.c], 1, R, frame, ip);
    }
    // OBJECT: obj(i) dispatches to the class subsref overload.
    if (mv.isObject()) {
        Value idxArgs[1] = {ix};
        // classdef subsref -> same-stack VM frame (pausable, P4)
        if (tryObjectSubsrefFrame(I.a, I.b, keel::ArrayRef<Value>(idxArgs, 1), frame, ip))
            return true;
        Value out;
        if (host_.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 1), 1,
                                     out, currentCallEnv())) {
            R[I.a] = keel::move(out);
            return false;
        }
        // No custom subsref -> builtin object-array indexing.
        auto idxs = resolveIndices(ix, objects::count(mv));
        R[I.a] = objects::subArray(mv, idxs, host_.allocator());
        return false;
    }
    if (mv.isCell()) {
        if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
            Value col = cells::create(mv.numel(), 1u, host_.allocator());
            for (keel::usize i = 0u; i < mv.numel(); ++i)
                cells::atMut(col, i) = cells::at(mv, i);
            R[I.a] = keel::move(col);
        } else {
            // Cell () indexing always returns sub-cell
            auto indices = resolveIndices(ix, mv.numel(), host_.allocator());
            R[I.a] = indexGet(mv, indices.data(), indices.size(),
                                 host_.allocator());
        }
    } else if (ix.isChar() && ix.numel() == 1 && ix.data<char>()[0] == ':') {
        if (mv.isScalar()) {
            R[I.a] = mv;
        } else if (mv.numel() == 0) {
            R[I.a] = Value::matrix(0, 1, mv.type(), host_.allocator());
        } else {
            R[I.a] = numkit::coerce::narrowComplex(reshape2D(mv, mv.numel(), 1, host_.allocator()), host_.allocator());
        }
    } else if (mv.isScalar() && vm::isDoubleScalar(ix)) {
        checkedIndex(vm::scalarVal(ix), 1); // validate bounds
        R[I.a] = mv;
    } else if (vm::isDoubleScalar(ix)) {
        keel::usize i = checkedIndex(vm::scalarVal(ix), mv.numel());
        R[I.a] = elemAt(mv, i, host_.allocator());
    } else if (ix.isLogical()) {
        R[I.a] = logicalIndex(mv, ix.logicalSpan().data(), ix.numel(),
                                 host_.allocator());
    } else if (ix.type() == ValueType::DOUBLE && ix.numel() > 1
               && (mv.type() == ValueType::DOUBLE || mv.type() == ValueType::COMPLEX
                   || mv.type() == ValueType::COMPLEX_SINGLE
                   || mv.type() == ValueType::SINGLE || mv.type() == ValueType::LOGICAL)) {
        R[I.a] = indexGetByDouble(mv, ix, host_.allocator());
    } else {
        auto indices = resolveIndices(ix, mv.numel(), host_.allocator());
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
        R[I.a] = keel::move(res);
    }
    return false;
}

bool VM::execIndexGet2DSlow(const Instruction &I, Value *R,
                            CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        Value args[2] = {R[I.c], R[I.e]};
        return execCallIndirectSpan(mv, I.a, args, 2, R, frame, ip);
    }
    // OBJECT: a custom subsref controls indexing; otherwise the
    // builtin 2-D path below (indexGet2D) handles object arrays.
    if (mv.isObject()) {
        Value idxArgs[2] = {R[I.c], R[I.e]};
        // classdef subsref -> same-stack VM frame (pausable, P4)
        if (tryObjectSubsrefFrame(I.a, I.b, keel::ArrayRef<Value>(idxArgs, 2), frame, ip))
            return true;
        Value out;
        if (host_.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 2), 1,
                                     out, currentCallEnv())) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    auto rowIds = ResolvedSubscript::resolve(R[I.c], mv.dims().rows(), host_.allocator());
    keel::usize colDim = mv.dims().ndim() > 2
        ? (mv.dims().rows() > 0 ? mv.dims().numel() / mv.dims().rows() : mv.dims().cols())
        : mv.dims().cols();
    auto colIds = ResolvedSubscript::resolve(R[I.e], colDim, host_.allocator());
    R[I.a] = indexGet2D(mv, rowIds.data(), rowIds.count,
                            colIds.data(), colIds.count,
                            host_.allocator());
    return false;
}

bool VM::execRowGetSlow(const Instruction &I, Value *R,
                        CallFrame &frame, const Instruction *ip)
{
    const Value &mv = R[I.b];
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        Value args[2] = {R[I.c], Value::fromString(":", host_.allocator())};
        return execCallIndirectSpan(mv, I.a, args, 2, R, frame, ip);
    }
    if (mv.isObject()) {
        Value idxArgs[2] = {R[I.c], Value::fromString(":", host_.allocator())};
        if (tryObjectSubsrefFrame(I.a, I.b, keel::ArrayRef<Value>(idxArgs, 2), frame, ip))
            return true;
        Value out;
        if (host_.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 2), 1,
                                     out, currentCallEnv())) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    auto rowIds = ResolvedSubscript::resolve(R[I.c], mv.dims().rows(), host_.allocator());
    keel::usize colDim = mv.dims().ndim() > 2
        ? (mv.dims().rows() > 0 ? mv.dims().numel() / mv.dims().rows() : mv.dims().cols())
        : mv.dims().cols();
    R[I.a] = indexGet2D(mv, rowIds.data(), rowIds.count, nullptr, colDim, host_.allocator());
    return false;
}

bool VM::execColGetSlow(const Instruction &I, Value *R,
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
        R[I.a] = makeSliceView(mv, Dims(rows, 1u), col * rows, host_.allocator());
        return false;
    }
    if (mv.isFuncHandle()) {
        frame.ip = ip;
        Value args[2] = {Value::fromString(":", host_.allocator()), R[I.c]};
        return execCallIndirectSpan(mv, I.a, args, 2, R, frame, ip);
    }
    if (mv.isObject()) {
        Value idxArgs[2] = {Value::fromString(":", host_.allocator()), R[I.c]};
        if (tryObjectSubsrefFrame(I.a, I.b, keel::ArrayRef<Value>(idxArgs, 2), frame, ip))
            return true;
        Value out;
        if (host_.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idxArgs, 2), 1,
                                     out, currentCallEnv())) {
            R[I.a] = keel::move(out);
            return false;
        }
    }
    keel::usize colDim = mv.dims().ndim() > 2
        ? (mv.dims().rows() > 0 ? mv.dims().numel() / mv.dims().rows() : mv.dims().cols())
        : mv.dims().cols();
    auto colIds = ResolvedSubscript::resolve(R[I.c], colDim, host_.allocator());
    R[I.a] = indexGet2D(mv, nullptr, mv.dims().rows(), colIds.data(), colIds.count, host_.allocator());
    return false;
}

bool VM::execIndexGetND(const Instruction &I, Value *R,
                        CallFrame &frame, const Instruction *ip)
{
    // a=dst, b=arr/cell, c=base, e=ndims
    keel::u16 base = I.c, ndims = I.e;
    const Value &mv = R[I.b];
    // OBJECT: a custom subsref controls indexing; otherwise the
    // builtin N-D path below (indexGet3D/indexGetND) handles it.
    if (mv.isObject()) {
        keel::Array<Value> idx(ndims);
        for (keel::u16 i = 0; i < ndims; ++i)
            idx[i] = R[base + i];
        // classdef subsref -> same-stack VM frame (pausable, P4)
        if (tryObjectSubsrefFrame(I.a, I.b, keel::ArrayRef<Value>(idx.data(), ndims),
                                  frame, ip))
            return true;
        Value out;
        if (host_.tryObjectSubsref(R[I.b], keel::ArrayRef<Value>(idx.data(), ndims),
                                     1, out, currentCallEnv())) {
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
                R[I.a] = makeSliceView(mv, Dims(rows, 1u), hd.sub2ind(0u, col, page), host_.allocator());
                return false;
            }
            if (isColonSub(R[base + 1])) {
                R[I.a] = makeSliceView(mv, Dims(rows, cols), hd.sub2ind(0u, 0u, page), host_.allocator());
                return false;
            }
        }
        auto rowIds = ResolvedSubscript::resolve(R[base], mv.dims().rows(), host_.allocator());
        auto colIds = ResolvedSubscript::resolve(R[base + 1], mv.dims().cols(), host_.allocator());
        auto pageIds = ResolvedSubscript::resolve(R[base + 2], mv.dims().pages(), host_.allocator());
        R[I.a] = indexGet3D(mv, rowIds.data(), rowIds.count,
                               colIds.data(), colIds.count,
                               pageIds.data(), pageIds.count,
                               host_.allocator());
    } else {
        // ND read (>=4): pass nullptr for ':' axes via ResolvedSubscript.
        const keel::i32 nd = keel::as<keel::i32>(ndims);
        const keel::usize ndu = keel::as<keel::usize>(nd);
        keel::SmallArray<ResolvedSubscript, 8> subs(ndu, host_.allocator());
        keel::SmallArray<const keel::usize *, 8> idxPtrs(ndu, host_.allocator());
        keel::SmallArray<keel::usize, 8> idxCounts(ndu, host_.allocator());
        for (keel::i32 i = 0; i < nd; ++i) {
            const keel::usize lim = (i < mv.dims().ndim()) ? mv.dims().dim(i) : 1;
            subs[keel::as<keel::usize>(i)] = ResolvedSubscript::resolve(R[base + i], lim, host_.allocator());
            idxPtrs[keel::as<keel::usize>(i)] = subs[keel::as<keel::usize>(i)].data();
            idxCounts[keel::as<keel::usize>(i)] = subs[keel::as<keel::usize>(i)].count;
        }
        R[I.a] = indexGetND(mv, idxPtrs.data(), idxCounts.data(), nd,
                               host_.allocator());
    }
    return false;
}

void VM::execIndexDeleteOp(const Instruction &I, Value *R)
{
    switch (I.op) {
    case OpCode::INDEX_DELETE: {
        // a=arr, b=idx
        auto indices = resolveIndicesUnchecked(R[I.b]);
        indexDelete(R[I.a], indices.data(), indices.size(), host_.allocator());
        break;
    }
    case OpCode::INDEX_DELETE_2D: {
        // a=arr, b=row, c=col
        keel::usize Rows = R[I.a].dims().rows(), Cols = R[I.a].dims().cols();
        auto rowIdx = resolveIndices(R[I.b], Rows);
        auto colIdx = resolveIndices(R[I.c], Cols);
        indexDelete2D(R[I.a], rowIdx.data(), rowIdx.size(),
                             colIdx.data(), colIdx.size(),
                             host_.allocator());
        break;
    }
    case OpCode::INDEX_DELETE_ND: {
        // a=arr, b=base, c=ndims
        keel::u16 base = I.b, ndims = I.c;
        keel::Array<keel::Array<keel::usize>> perDim(ndims);
        keel::Array<const keel::usize *> perDimPtrs(ndims);
        keel::Array<keel::usize> perDimCount(ndims);
        const auto &srcDims = R[I.a].dims();
        const keel::i32 srcNd = srcDims.ndim();
        for (keel::u16 i = 0; i < ndims; ++i) {
            const keel::usize lim = (i < srcNd) ? srcDims.dim(i) : 1;
            perDim[i] = resolveIndices(R[base + i], lim);
            perDimPtrs[i]  = perDim[i].data();
            perDimCount[i] = perDim[i].size();
        }
        indexDeleteND(R[I.a], perDimPtrs.data(), perDimCount.data(),
                             ndims, host_.allocator());
        break;
    }
    default:
        break;
    }
}

} // namespace numkit
