// src/vm/vm_dispatch.cpp
// Extracted dispatch-loop cold/vector helpers for VM::dispatchLoop().
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/string.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include "vm/vm_internal.hpp"

namespace numkit {

namespace {

inline void validateDynFieldNameOrThrow(const Value &v)
{
    if (!v.isText())
        throw numkit::Error("Argument to dynamic structure reference must evaluate to a valid field name");
    const keel::StringRef s = v.asStringRef();
    if (s.empty() || !((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')))
        throw numkit::Error(keel::format("Invalid field name: '{}'", s).c_str());
    for (keel::usize i = 1u; i < s.size(); ++i) {
        const char ch = s[i];
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                        || (ch >= '0' && ch <= '9') || ch == '_';
        if (!ok)
            throw numkit::Error(keel::format("Invalid field name: '{}'", s).c_str());
    }
}

} // namespace

void VM::execMulTransposed(const Instruction &I, Value *R)
{
    const keel::u8 trA = keel::as<keel::u8>(I.e & 3u);
    const keel::u8 trB = keel::as<keel::u8>((I.e >> 2u) & 3u);
    const Value &va = R[I.b];
    const Value &vb = R[I.c];
    const bool plainA = va.isNumeric() || va.isLogical() || va.isChar();
    const bool plainB = vb.isNumeric() || vb.isLogical() || vb.isChar();
    if (plainA && plainB) {
        R[I.a] = host_.callMtimesTransposed(va, trA, vb, trB, host_.allocator());
    } else {
        Value lhs = (trA == 1u) ? unarySlowPath(OpCode::TRANSPOSE, va)
                  : (trA == 2u) ? unarySlowPath(OpCode::CTRANSPOSE, va)
                                : va;
        Value rhs = (trB == 1u) ? unarySlowPath(OpCode::TRANSPOSE, vb)
                  : (trB == 2u) ? unarySlowPath(OpCode::CTRANSPOSE, vb)
                                : vb;
        R[I.a] = binarySlowPath(OpCode::MUL, lhs, rhs);
    }
}

void VM::execPowScalar(keel::u16 dst, keel::f64 base, keel::f64 exp, OpCode fallbackOp,
                       keel::u16 lhsReg, keel::u16 rhsReg, Value *R)
{
    if (base < 0.0 && exp != keel::floor(exp)) {
        // negative base ^ non-integer exp -> complex; defer to power().
        R[dst] = binarySlowPath(fallbackOp, R[lhsReg], R[rhsReg]);
        return;
    }
    keel::f64 result;
    if (exp == 2.0)
        result = base * base;
    else if (exp == 3.0)
        result = base * base * base;
    else if (exp == 0.5)
        result = keel::sqrt(base);
    else if (exp == -1.0)
        result = 1.0 / base;
    else
        result = keel::pow(base, exp);
    vm::setScalarFast(R[dst], result);
}

void VM::execEqIdentical(const Instruction &I, Value *R)
{
    const Value &va = R[I.b];
    const Value &vb = R[I.c];
    bool matched = false;
    if (va.isText() && vb.isText()) {
        matched = (va.asStringRef() == vb.asStringRef());
    } else {
        const bool an = va.isNumeric() || va.isLogical() || va.isChar();
        const bool bn = vb.isNumeric() || vb.isLogical() || vb.isChar();
        if (an && bn && va.numel() == vb.numel()) {
            if (va.isScalar() && vb.isScalar()) {
                const keel::f64 da = va.isComplex() ? va.toComplexScalar().real() : va.toScalar();
                const keel::f64 db = vb.isComplex() ? vb.toComplexScalar().real() : vb.toScalar();
                matched = (da == db);
            } else if (va.dims() == vb.dims()) {
                keel::ArenaTemp scratch = keel::get_scratch(host_.allocator());
                const auto da = coerce::viewDouble(va, scratch);
                const auto db = coerce::viewDouble(vb, scratch);
                matched = true;
                for (keel::usize k = 0u; k < va.numel(); ++k) {
                    if (da[k] != db[k]) {
                        matched = false;
                        break;
                    }
                }
            }
        }
    }
    vm::setLogicalFast(R[I.a], matched);
}

bool VM::execFuseEwise(const Instruction &I, Value *R)
{
    if (!host_.fusionEnabled() || debugCtl() != nullptr)
        return false;
    Value fout;
    bool canHint = vm::hasHeap(R[I.a]) && vm::heapRefCount(R[I.a]) == 1;
    for (keel::usize k = 0; k < keel::as<keel::usize>(I.c) && canHint; ++k) {
        if (&R[I.b + k] == &R[I.a]
            || (vm::hasHeap(R[I.b + k]) && R[I.b + k].rawData() == R[I.a].rawData()))
            canHint = false;
    }
    if (canHint)
        fout = keel::move(R[I.a]);
    const bool ok = (I.d < 0)
        ? host_.execTreeFusion(keel::as<keel::usize>(-(I.d + 1)), &R[I.b], I.c, fout, host_.allocator())
        : host_.fusionRules()[keel::as<keel::usize>(I.d)].execute(&R[I.b], I.c, fout, host_.allocator());
    if (ok) {
        host_.noteFusionHit();
        R[I.a] = keel::move(fout);
        return true;
    }
    if (canHint && vm::hasHeap(fout))
        R[I.a] = keel::move(fout);
    return false;
}

bool VM::execForInit(const Instruction &I, Value *R)
{
    ForState fs;
    fs.index = 0;
    if (vm::isDoubleScalar(R[I.b])) {
        fs.range = R[I.b];
        fs.count = 1;
        fs.rows = 0;
        fs.data = nullptr;
        fs.rangeType = ValueType::DOUBLE;
    } else if (R[I.b].isEmpty()) {
        fs.count = 0;
    } else {
        fs.range = R[I.b];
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

bool VM::execRowGet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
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
            R[I.a] = Value::matrixUninit(1, 0, ValueType::DOUBLE, host_.allocator());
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
        Value res = Value::matrixUninit(1, cols, ValueType::DOUBLE, host_.allocator());
        copyRow(vm::doubleDataMutFast(res));
        R[I.a] = keel::move(res);
        return false;
    }
    return execRowGetSlow(I, R, frame, ip);
}

bool VM::execColGet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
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
            R[I.a] = Value::matrixUninit(0, 1, ValueType::DOUBLE, host_.allocator());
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
        R[I.a] = makeSliceView(mv, Dims(rows, 1u), col * rows, host_.allocator());
        return false;
    }
    return execColGetSlow(I, R, frame, ip);
}

bool VM::execIndexSet2D(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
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
        resize2D(R[I.a], newR, newC, host_.allocator());
        vm::doubleDataMutFast(R[I.a])[vm::heapDims(R[I.a]).sub2ind(r, c)] = vm::scalarVal(val);
        return false;
    }
    return execIndexSet2DSlow(I, R, frame, ip);
}

bool VM::execRowSet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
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
    Value colonVal = Value::fromString(":", host_.allocator());
    return execIndexSet2DValues(I.a, R[I.b], colonVal, R[I.c], R, frame, ip);
}

bool VM::execColSet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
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
    Value colonVal = Value::fromString(":", host_.allocator());
    return execIndexSet2DValues(I.a, colonVal, R[I.b], R[I.c], R, frame, ip);
}

void VM::execRetMulti(const Instruction &I, Value *R)
{
    VmFiber &fib = activeFiber();
    keel::u16 base = I.a, count = I.b;
    fib.returnBuf.clear();
    fib.returnBuf.reserve(count);
    for (keel::u16 i = 0; i < count; ++i)
        fib.returnBuf.push_back(R[base + i]);
    popCallFrame(count > 0 ? Value(fib.returnBuf[0]) : Value());
}

void VM::execRetVarargout(const Instruction &I, Value *R)
{
    VmFiber &fib = activeFiber();
    keel::u16 fixedBase = I.a, numFixed = I.b, vaReg = I.c;
    fib.returnBuf.clear();
    const Value &va = R[vaReg];
    const keel::usize n = va.isCell() ? va.numel() : 0;
    fib.returnBuf.reserve(numFixed + n);
    for (keel::u16 i = 0; i < numFixed; ++i)
        fib.returnBuf.push_back(R[fixedBase + i]);
    if (va.isCell()) {
        for (keel::usize i = 0; i < n; ++i)
            fib.returnBuf.push_back(cells::at(va, i));
    }
    popCallFrame(!fib.returnBuf.empty() ? Value(fib.returnBuf[0]) : Value());
}

VM::DispatchStep VM::execColdOpcode(const Instruction &I, const Instruction *&ip,
                                    Value *&R, CallFrame &frame, const BytecodeChunk &chunk,
                                    keel::Array<CallCacheEntry> &resolvedFuncs)
{
    switch (I.op) {
    // ── Colon ────────────────────────────────────────────
    case OpCode::COLON:
    case OpCode::COLON3:
        execColonOp(I, R);
        return DispatchStep::Next;

    // ── Array construction ───────────────────────────────
    case OpCode::HORZCAT:
    case OpCode::HORZCAT_APPEND:
    case OpCode::VERTCAT:
    case OpCode::VERTCAT_APPEND:
    case OpCode::HORZCAT_APPEND_CSL:
    case OpCode::HORZCAT_APPEND_FLATTEN:
        execCatOp(I, R, chunk);
        return DispatchStep::Next;

    case OpCode::SLICE2D_BINOP_SET:
        if (execSlice2DBinOpSet(I, R)) {
            ip += keel::as<keel::i32>(I.e) + 1;
            return DispatchStep::Continue;
        }
        return DispatchStep::Next;

    // ── ND array/cell indexing (3D+) ─────────────────────
    case OpCode::INDEX_GET_ND:
        return execIndexGetND(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;
    case OpCode::INDEX_SET_ND:
        return execIndexSetND(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;

    // ── Index delete (v(idx) = []) ──────────────────────
    case OpCode::INDEX_DELETE:
    case OpCode::INDEX_DELETE_2D:
    case OpCode::INDEX_DELETE_ND:
        execIndexDeleteOp(I, R);
        return DispatchStep::Next;

    // ── Struct field access ──────────────────────────────
    case OpCode::FIELD_GET:
        return execFieldGet(I.a, I.b, chunk.strings[I.d], R, frame, ip)
                   ? DispatchStep::EnterFrame
                   : DispatchStep::Next;
    case OpCode::FIELD_GET_OR_CREATE:
        execFieldGetOrCreate(I.a, I.b, chunk.strings[I.d], R);
        return DispatchStep::Next;
    case OpCode::FIELD_SET:
        return execFieldSet(I.a, I.b, chunk.strings[I.d], R, frame, ip)
                   ? DispatchStep::EnterFrame
                   : DispatchStep::Next;
    case OpCode::FIELD_GET_DYN:
        validateDynFieldNameOrThrow(R[I.c]);
        return execFieldGet(I.a, I.b, R[I.c].asStringRef(), R, frame, ip)
                   ? DispatchStep::EnterFrame
                   : DispatchStep::Next;
    case OpCode::FIELD_GET_OR_CREATE_DYN:
        validateDynFieldNameOrThrow(R[I.c]);
        execFieldGetOrCreate(I.a, I.b, R[I.c].asStringRef(), R);
        return DispatchStep::Next;
    case OpCode::FIELD_SET_DYN:
        validateDynFieldNameOrThrow(R[I.b]);
        return execFieldSet(I.a, I.c, R[I.b].asStringRef(), R, frame, ip)
                   ? DispatchStep::EnterFrame
                   : DispatchStep::Next;

    // ── Struct-element, lval-unshare & closure/upvalue ops ─
    case OpCode::STRUCT_ELEM_FIELD_SET:
    case OpCode::STRUCT_ELEM_GET_OR_CREATE:
    case OpCode::STRUCT_ELEM_SET:
    case OpCode::LVAL_UNSHARE_FIELD:
    case OpCode::LVAL_UNSHARE_CELL:
    case OpCode::CLOSURE_MAKE:
    case OpCode::UPVAL_NEW:
    case OpCode::UPVAL_LOAD:
    case OpCode::UPVAL_STORE:
        execStructAndUpvalOp(I, R, frame, chunk);
        return DispatchStep::Next;
    case OpCode::CELL_LITERAL:
    case OpCode::CELL_APPEND_FLATTEN:
    case OpCode::CELL_GET:
    case OpCode::CELL_GET_OR_CREATE:
    case OpCode::CELL_GET_2D:
    case OpCode::CELL_GET_MULTI:
    case OpCode::CELL_GET_MULTI_2D:
    case OpCode::CELL_SET:
    case OpCode::CELL_SET_2D:
    case OpCode::CELL_GET_ND:
    case OpCode::CELL_SET_ND:
        frame.ip = ip;
        return execCellOp(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;
    case OpCode::JMP_IF_NOT_CUSTOM_SUBS: {
        bool match = false;
        if (R[I.a].isObject()) {
            const keel::StringRef cn = objects::classNameRef(R[I.a]);
            if (!host_.shouldBypassCustomSubs(cn)) {
                const BuiltinClass *cls = host_.findClass(cn);
                if (cls && ((I.b != 0u) ? (cls->subsasgn ? true : false) : (cls->subsref ? true : false)))
                    match = true;
            }
        }
        if (!match) {
            ip += I.d;
            return DispatchStep::Continue;
        }
        return DispatchStep::Next;
    }
    case OpCode::OBJ_CHAIN_SUBS:
        frame.ip = ip;
        return execObjChainSubs(I, R, frame, ip);

    // ── General / indirect / OOP calls ───────────────────
    case OpCode::CALL_TRANSPOSED_TRY:
        if (execCallTransposedTry(I, R, frame, resolvedFuncs)) {
            ip += keel::as<keel::i32>(I.f) + 1;
            return DispatchStep::Continue;
        }
        return DispatchStep::Next;
    case OpCode::CALL_FLATTEN: {
        frame.ip = ip;
        SplatArgs splat = splatCallArgs(R, I.b, I.c);
        return execCallNamedSingleSpan(I.a, I.d, I.e, splat.data(), splat.size(),
                                       R, frame, ip, resolvedFuncs)
                   ? DispatchStep::EnterFrame
                   : DispatchStep::Next;
    }
    case OpCode::CALL_MULTI:
    case OpCode::CALL_FLATTEN_MULTI: {
        frame.ip = ip;
        SplatArgs splat = splatCallArgs(R, I.b, I.c);
        return execCallNamedMultiSpan(I.a, I.d, I.e, splat.data(), splat.size(),
                                      R, frame, ip, resolvedFuncs)
                   ? DispatchStep::EnterFrame
                   : DispatchStep::Next;
    }
    case OpCode::CALL_MULTI_CSL: {
        frame.ip = ip;
        const keel::u16 rtNout = keel::as<keel::u16>(keel::max<keel::i64>(0, keel::round_i64(R[I.e].toScalar())));
        SplatArgs splat = splatCallArgs(R, I.b, I.c);
        return execCallNamedMultiSpan(I.a, I.d, rtNout, splat.data(), splat.size(),
                                      R, frame, ip, resolvedFuncs, /*packCsl=*/true)
                   ? DispatchStep::EnterFrame
                   : DispatchStep::Next;
    }
    case OpCode::CSL_CELL_COUNT: {
        const Value &cell = R[I.b];
        const Value &sub = R[I.c];
        keel::usize cnt = 0u;
        if (sub.isChar() && sub.asStringRef() == ":") {
            cnt = cell.isCell() ? cell.numel() : 0u;
        } else if (sub.isLogical()) {
            const keel::u8 *ld = sub.logicalSpan().data();
            for (keel::usize k = 0u; k < sub.numel(); ++k)
                if (ld[k] != 0u) ++cnt;
        } else {
            cnt = sub.numel();
        }
        R[I.a] = Value::scalar(keel::as<keel::f64>(cnt), host_.allocator());
        return DispatchStep::Next;
    }
    case OpCode::CSL_FIELD_COUNT: {
        const Value &obj = R[I.b];
        const keel::usize cnt = obj.isStruct() ? obj.numel()
                                               : (obj.isObject() ? objects::count(obj) : 1u);
        R[I.a] = Value::scalar(keel::as<keel::f64>(cnt), host_.allocator());
        return DispatchStep::Next;
    }
    case OpCode::CALL_METHOD:
        frame.ip = ip;
        return execCallMethod(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;
    case OpCode::CALL_METHOD_MULTI:
        frame.ip = ip;
        return execCallMethodMulti(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;
    case OpCode::CALL_SUPER_CTOR:
        frame.ip = ip;
        execCallSuperCtor(I, R, chunk);
        return DispatchStep::Next;
    case OpCode::CALL_SUPER_METHOD:
        frame.ip = ip;
        execCallSuperMethod(I, R, chunk);
        return DispatchStep::Next;
    case OpCode::CALL_INDIRECT:
        frame.ip = ip;
        return execCallIndirect(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;
    case OpCode::CALL_INDIRECT_MULTI:
        frame.ip = ip;
        return execCallIndirectMulti(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;
    case OpCode::CALL_INDIRECT_FLATTEN:
        frame.ip = ip;
        return execCallIndirectFlatten(I, R, frame, ip) ? DispatchStep::EnterFrame : DispatchStep::Next;

    // ── Display & workspace ops ──────────────────────────
    case OpCode::DISPLAY:
        execDisplay(I, R, chunk);
        return DispatchStep::Next;
    case OpCode::ASSERT_DEF:
        if (I.c == 0 && !R[I.a].isUnset() && !R[I.a].isDeleted())
            return DispatchStep::Next;
        return execAssertDef(I, R, frame, ip, chunk) ? DispatchStep::EnterFrame : DispatchStep::Next;
    case OpCode::CLEAR_VAR: {
        const bool wasHandle = R[I.a].isObject() && objects::isHandle(R[I.a]);
        R[I.a] = Value::deleted();
        if (wasHandle && host_.hasPendingFinalizers()) {
            frame.ip = ip + 1;
            host_.drainUnreferencedFinalizers();
            return DispatchStep::EnterFrame;
        }
        return DispatchStep::Next;
    }
    case OpCode::CLEAR_DYN:
        execClearDyn(I, R, frame, chunk);
        return DispatchStep::Next;
    case OpCode::EXIST_VAR:
        execExistVar(I, R, frame, chunk);
        return DispatchStep::Next;
    case OpCode::WHO:
        execWho(I, R, chunk);
        return DispatchStep::Next;
    case OpCode::WHOS:
        execWhos(I, R, chunk);
        return DispatchStep::Next;

    // ── Try/catch & throw ────────────────────────────────
    case OpCode::TRY_BEGIN: {
        VmFiber &fib = activeFiber();
        TryHandler th;
        th.catchIp = ip + I.d;
        th.exReg = I.a;
        th.forStackSize = fib.forStack.size();
        th.frameIndex = fib.frames.size() - 1;
        fib.tryStack.push_back(th);
        return DispatchStep::Next;
    }
    case OpCode::TRY_END: {
        VmFiber &fib = activeFiber();
        if (!fib.tryStack.empty())
            fib.tryStack.pop_back();
        return DispatchStep::Next;
    }
    case OpCode::THROW:
        execThrowOp(I, R);

    default:
        throw numkit::Error(
            keel::format("VM: unimplemented opcode {}", (keel::i32) I.op).c_str());
    }
}

} // namespace numkit
