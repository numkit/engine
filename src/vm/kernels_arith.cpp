// src/vm/kernels_arith.cpp
// Tier 1 stateless VM kernels: arithmetic slow paths, fast builtins, colon/end, and loop iteration.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/string.h>
#include "vm/internal.hpp"
#include "vm/kernels.hpp"
#include <numkit/engine/types.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/tensor_ops.hpp>
#include <numkit/value/vm_fast.hpp>

namespace numkit::vm_kernels {

keel::StringRef binaryOpString(OpCode op) noexcept
{
    switch (op) {
    case OpCode::ADD:   return "+";
    case OpCode::SUB:   return "-";
    case OpCode::MUL:   return "*";
    case OpCode::RDIV:  return "/";
    case OpCode::LDIV:  return "\\";
    case OpCode::POW:   return "^";
    case OpCode::EMUL:  return ".*";
    case OpCode::ERDIV: return "./";
    case OpCode::ELDIV: return ".\\";
    case OpCode::EPOW:  return ".^";
    case OpCode::EQ:    return "==";
    case OpCode::NE:    return "~=";
    case OpCode::LT:    return "<";
    case OpCode::GT:    return ">";
    case OpCode::LE:    return "<=";
    case OpCode::GE:    return ">=";
    case OpCode::AND:   return "&";
    case OpCode::OR:    return "|";
    default:            return {};
    }
}

keel::StringRef unaryOpString(OpCode op) noexcept
{
    switch (op) {
    case OpCode::NEG:        return "-";
    case OpCode::NOT:        return "~";
    case OpCode::CTRANSPOSE: return "'";
    case OpCode::TRANSPOSE:  return ".'";
    default:                 return {};
    }
}

Value binarySlowPath(VmHost &host, CallEnvRef callEnv, OpCode op,
                     const Value &lhs, const Value &rhs)
{
    const keel::StringRef opStr = binaryOpString(op);
    if (!opStr.empty() && (lhs.isObject() || rhs.isObject())) {
        Value out;
        if (host.tryObjectBinaryOp(opStr, lhs, rhs, callEnv.get(), out))
            return out;
    }
    if (!opStr.empty()) {
        if (const auto fn = host.findBinaryOpFn(opStr))
            return fn(lhs, rhs, host.allocator());
    }
    throw numkit::Error("VM: unsupported binary op");
}

Value unarySlowPath(VmHost &host, CallEnvRef callEnv, OpCode op,
                    const Value &operand)
{
    const keel::StringRef opStr = unaryOpString(op);
    if (!opStr.empty() && operand.isObject()) {
        Value out;
        if (host.tryObjectUnaryOp(opStr, operand, callEnv.get(), out))
            return out;
    }
    if (!opStr.empty()) {
        if (const auto fn = host.findUnaryOpFn(opStr))
            return fn(operand, host.allocator());
    }
    throw numkit::Error("VM: unsupported unary op");
}

void mulTransposed(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R)
{
    const keel::u8 trA = keel::as<keel::u8>(I.e & 3u);
    const keel::u8 trB = keel::as<keel::u8>((I.e >> 2u) & 3u);
    const Value &va = R[I.b];
    const Value &vb = R[I.c];
    const bool plainA = va.isNumeric() || va.isLogical() || va.isChar();
    const bool plainB = vb.isNumeric() || vb.isLogical() || vb.isChar();
    if (plainA && plainB) {
        R[I.a] = host.callMtimesTransposed(va, trA, vb, trB, host.allocator());
    } else {
        Value lhs = (trA == 1u) ? unarySlowPath(host, callEnv, OpCode::TRANSPOSE, va)
                  : (trA == 2u) ? unarySlowPath(host, callEnv, OpCode::CTRANSPOSE, va)
                                : va;
        Value rhs = (trB == 1u) ? unarySlowPath(host, callEnv, OpCode::TRANSPOSE, vb)
                  : (trB == 2u) ? unarySlowPath(host, callEnv, OpCode::CTRANSPOSE, vb)
                                : vb;
        R[I.a] = binarySlowPath(host, callEnv, OpCode::MUL, lhs, rhs);
    }
}

void powScalar(VmHost &host, CallEnvRef callEnv, keel::u16 dst,
               keel::f64 base, keel::f64 exp, OpCode fallbackOp,
               keel::u16 lhsReg, keel::u16 rhsReg, Value *R)
{
    if (base < 0.0 && exp != keel::floor(exp)) {
        R[dst] = binarySlowPath(host, callEnv, fallbackOp, R[lhsReg], R[rhsReg]);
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

void eqIdentical(VmHost &host, const Instruction &I, Value *R)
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
                keel::ArenaTemp scratch = keel::get_scratch(host.allocator());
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

bool fuseEwise(VmHost &host, bool hasDebugger, const Instruction &I, Value *R)
{
    if (!host.fusionEnabled() || hasDebugger)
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
        ? host.execTreeFusion(keel::as<keel::usize>(-(I.d + 1)), &R[I.b], I.c, fout, host.allocator())
        : host.fusionRules()[keel::as<keel::usize>(I.d)].execute(&R[I.b], I.c, fout, host.allocator());
    if (ok) {
        host.noteFusionHit();
        R[I.a] = keel::move(fout);
        return true;
    }
    if (canHint && vm::hasHeap(fout))
        R[I.a] = keel::move(fout);
    return false;
}

void mulAddSubSlow(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R)
{
    const bool isAdd = (I.op == OpCode::MULADD);
    const keel::u8 trA = keel::as<keel::u8>(keel::as<keel::u32>(I.d) & 3u);
    const keel::u8 trB = keel::as<keel::u8>((keel::as<keel::u32>(I.d) >> 2u) & 3u);
    const bool plainAcc = R[I.b].isNumeric() || R[I.b].isLogical() || R[I.b].isChar();
    const bool plainA   = R[I.c].isNumeric() || R[I.c].isLogical() || R[I.c].isChar();
    const bool plainB   = R[I.e].isNumeric() || R[I.e].isLogical() || R[I.e].isChar();
    if (plainAcc && plainA && plainB) {
        if (I.a == I.b) {
            R[I.a] = host.callMtimesAccumulate(R[I.a], isAdd, R[I.c], trA, R[I.e], trB, host.allocator());
        } else {
            Value prod = host.callMtimesTransposed(R[I.c], trA, R[I.e], trB, host.allocator());
            const keel::StringRef opSym = isAdd ? "+" : "-";
            const auto opFn = host.findBinaryOpFn(opSym);
            if (!opFn)
                throw Error(keel::format("No binary operator '{}' registered", opSym).as_ref());
            R[I.a] = opFn(R[I.b], prod, host.allocator());
        }
    } else {
        Value lhs = (trA == 1u) ? unarySlowPath(host, callEnv, OpCode::TRANSPOSE, R[I.c])
                  : (trA == 2u) ? unarySlowPath(host, callEnv, OpCode::CTRANSPOSE, R[I.c])
                                : R[I.c];
        Value rhs = (trB == 1u) ? unarySlowPath(host, callEnv, OpCode::TRANSPOSE, R[I.e])
                  : (trB == 2u) ? unarySlowPath(host, callEnv, OpCode::CTRANSPOSE, R[I.e])
                                : R[I.e];
        Value prod = binarySlowPath(host, callEnv, OpCode::MUL, lhs, rhs);
        R[I.a] = binarySlowPath(host, callEnv, isAdd ? OpCode::ADD : OpCode::SUB, R[I.b], prod);
    }
}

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

Value evalColonRangeValue(VmHost &host, Environment *env,
                          const Value *ops, keel::usize nops)
{
    keel::Allocator *mr = host.allocator();
    for (keel::usize k = 0; k < nops; ++k) {
        if (ops[k].isObject()) {
            const BuiltinClass *cls = host.findClass(objects::classNameRef(ops[k]));
            if (cls) {
                if (const auto *colonFn = cls->ops.get("colon")) {
                    Value self = ops[k];
                    Value out[1];
                    CallContext ctx = host.makeCallContext(env);
                    (*colonFn)(self, keel::ArrayRef<Value>(ops, nops), 1,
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
        if (ops[k].numel() != 1 || ops[k].isComplex()
            || !(ops[k].isNumeric() || ops[k].isChar() || ops[k].isLogical()))
            throw numkit::Error("Colon operands must be real scalars");
    }
    if (nops == 2)
        return colonRangeTyped(colonScalar(ops[0], mr), colonScalar(ops[1], mr), t, mr);
    return colonRangeTyped(colonScalar(ops[0], mr), colonScalar(ops[1], mr),
                           colonScalar(ops[2], mr), t, mr);
}

void colonOp(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R)
{
    Value ops[3] = {R[I.b], R[I.c], (I.op == OpCode::COLON) ? Value() : R[I.e]};
    const keel::usize nops = (I.op == OpCode::COLON) ? 2u : 3u;
    R[I.a] = evalColonRangeValue(host, callEnv.get(), ops, nops);
}

void loadEnd(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R)
{
    const Value &arr = R[I.b];
    keel::i32 ndims = I.d;
    if (arr.isObject()) {
        const BuiltinClass *cls = host.findClass(objects::classNameRef(arr));
        if (cls) {
            if (const auto *endFn = cls->methods.get("__end")) {
                Value self = arr;
                Value eargs[2] = {
                    Value::scalar(keel::as<keel::f64>(I.c), host.allocator()),
                    Value::scalar(keel::as<keel::f64>(ndims), host.allocator())};
                Value out[1];
                CallContext ctx = host.makeCallContext(callEnv.get());
                (*endFn)(self, keel::ArrayRef<Value>(eargs, 2), 1,
                         keel::MutArrayRef<Value>(out, 1), ctx);
                R[I.a] = keel::move(out[0]);
                return;
            }
            if (const auto *userEndFn = cls->methods.get("end")) {
                Value self = arr;
                Value eargs[2] = {
                    Value::scalar(keel::as<keel::f64>(I.c + 1), host.allocator()),
                    Value::scalar(keel::as<keel::f64>(ndims), host.allocator())};
                Value out[1];
                CallContext ctx = host.makeCallContext(callEnv.get());
                (*userEndFn)(self, keel::ArrayRef<Value>(eargs, 2), 1,
                             keel::MutArrayRef<Value>(out, 1), ctx);
                R[I.a] = keel::move(out[0]);
                return;
            }
        }
    }
    keel::usize sz;
    if (ndims <= 1) {
        sz = arr.numel();
    } else if (I.c == ndims - 1 && arr.dims().ndim() > keel::as<keel::i32>(ndims)) {
        keel::usize prod = 1;
        for (keel::i32 d = keel::as<keel::i32>(I.c); d < arr.dims().ndim(); ++d)
            prod *= arr.dims().dimSize(d);
        sz = prod;
    } else {
        sz = arr.dims().dimSize(I.c);
    }
    R[I.a] = Value::scalar(keel::as<keel::f64>(sz), host.allocator());
}

void indexDeleteOp(VmHost &host, const Instruction &I, Value *R)
{
    switch (I.op) {
    case OpCode::INDEX_DELETE: {
        auto indices = resolveIndicesUnchecked(R[I.b]);
        indexDelete(R[I.a], indices.data(), indices.size(), host.allocator());
        break;
    }
    case OpCode::INDEX_DELETE_2D: {
        keel::usize Rows = R[I.a].dims().rows(), Cols = R[I.a].dims().cols();
        auto rowIdx = resolveIndices(R[I.b], Rows);
        auto colIdx = resolveIndices(R[I.c], Cols);
        indexDelete2D(R[I.a], rowIdx.data(), rowIdx.size(),
                      colIdx.data(), colIdx.size(), host.allocator());
        break;
    }
    case OpCode::INDEX_DELETE_ND: {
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
                      ndims, host.allocator());
        break;
    }
    default:
        break;
    }
}

void callBuiltin(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R)
{
    keel::u16 argBase = I.b, na = I.c;
    const FastBuiltinId bid = static_cast<FastBuiltinId>(I.d);

    if (na == 1 && vm::isDoubleScalar(R[argBase])) {
        keel::f64 v = vm::scalarVal(R[argBase]);
        keel::f64 result;
        bool handled = true;
        switch (bid) {
        case FastBuiltinId::Abs:   result = keel::abs(v); break;
        case FastBuiltinId::Floor: result = keel::floor(v); break;
        case FastBuiltinId::Ceil:  result = keel::ceil(v); break;
        case FastBuiltinId::Round: result = keel::round(v); break;
        case FastBuiltinId::Fix:   result = keel::trunc(v); break;
        case FastBuiltinId::Sqrt:  if (v < 0.0) { handled = false; break; } result = keel::sqrt(v);  break;
        case FastBuiltinId::Exp:   result = keel::exp(v); break;
        case FastBuiltinId::Log:   if (v < 0.0) { handled = false; break; } result = keel::log(v);   break;
        case FastBuiltinId::Log2:  if (v < 0.0) { handled = false; break; } result = keel::log2(v);  break;
        case FastBuiltinId::Log10: if (v < 0.0) { handled = false; break; } result = keel::log10(v); break;
        case FastBuiltinId::Sin:   result = keel::sin(v); break;
        case FastBuiltinId::Cos:   result = keel::cos(v); break;
        case FastBuiltinId::Tan:   result = keel::tan(v); break;
        case FastBuiltinId::Sign:
            result = keel::is_nan(v) ? keel::Limits<keel::f64>::quiet_nan()
                     : (v > 0)     ? 1.0
                     : (v < 0)     ? -1.0
                                   : 0.0;
            break;
        case FastBuiltinId::IsNan: vm::setLogicalFast(R[I.a], keel::is_nan(v)); return;
        case FastBuiltinId::IsInf: vm::setLogicalFast(R[I.a], keel::is_inf(v)); return;
        default: handled = false; break;
        }
        if (handled) {
            vm::setScalarFast(R[I.a], result);
            return;
        }
    }

    if (na == 2 && vm::isDoubleScalar(R[argBase]) && vm::isDoubleScalar(R[argBase + 1])) {
        keel::f64 a = vm::scalarVal(R[argBase]), b = vm::scalarVal(R[argBase + 1]);
        keel::f64 result;
        bool handled = true;
        switch (bid) {
        case FastBuiltinId::Mod:
            if (b == 0.0) { result = a; break; }
            result = keel::fmod(a, b);
            if (result != 0.0 && ((result > 0) != (b > 0)))
                result += b;
            break;
        case FastBuiltinId::Rem:   result = keel::fmod(a, b); break;
        case FastBuiltinId::Max:   result = keel::fmax(a, b); break;
        case FastBuiltinId::Min:   result = keel::fmin(a, b); break;
        case FastBuiltinId::Pow:   result = keel::pow(a, b); break;
        case FastBuiltinId::Atan2: result = keel::atan2(a, b); break;
        default: handled = false; break;
        }
        if (handled) {
            vm::setScalarFast(R[I.a], result);
            return;
        }
    }

    const keel::StringRef fname = fastBuiltinName(bid);
    if (!fname.empty()) {
        Environment *env = callEnv.get();
        if (na >= 1 && R[argBase].isObject()) {
            const BuiltinClass *cls = host.findClass(objects::classNameRef(R[argBase]));
            if (cls) {
                if (const auto *mfn = cls->methods.get(fname)) {
                    Value self = R[argBase];
                    keel::ArrayRef<Value> rest((na > 1) ? &R[argBase + 1] : nullptr, na - 1);
                    Value out[1];
                    CallContext ctx = host.makeCallContext(env);
                    (*mfn)(self, rest, 1, keel::MutArrayRef<Value>(out, 1), ctx);
                    R[I.a] = keel::move(out[0]);
                    return;
                }
            }
        }
        const ExternalFunc *fnPtr = host.findExternal(fname, env);
        if (fnPtr) {
            keel::ArrayRef<Value> as(&R[argBase], na);
            Value ob[1];
            bool canHint = vm::hasHeap(R[I.a]);
            for (keel::u16 i = 0; i < na && canHint; ++i)
                if (&R[argBase + i] == &R[I.a])
                    canHint = false;
            if (canHint)
                ob[0] = keel::move(R[I.a]);
            keel::MutArrayRef<Value> os(ob, 1);
            CallContext ctx = host.makeCallContext(env);
            (*fnPtr)(as, 1, os, ctx);
            R[I.a] = keel::move(ob[0]);
            return;
        }
    }
    throw numkit::Error("VM: unsupported builtin");
}

void forSetVar(VmHost &host, Value &varReg, const ForState &fs)
{
    if (fs.lazy) {
        const keel::f64 v = fs.lazyStart + keel::as<keel::f64>(fs.index) * fs.lazyStep;
        if (vm::isDoubleScalar(varReg))
            vm::setScalarFast(varReg, v);
        else
            vm::setScalarVal(varReg, v);
        return;
    }
    if (fs.rows == 0) {
        if (vm::isDoubleScalar(varReg))
            vm::setScalarFast(varReg, vm::scalarVal(fs.range));
        else
            vm::setScalarVal(varReg, vm::scalarVal(fs.range));
        return;
    }
    if (fs.rangeType == ValueType::DOUBLE && fs.data != nullptr) {
        if (fs.rows == 1) {
            if (vm::isDoubleScalar(varReg))
                vm::setScalarFast(varReg, fs.data[fs.index]);
            else
                vm::setScalarVal(varReg, fs.data[fs.index]);
            return;
        }
        keel::usize rows = fs.rows;
        auto col = Value::matrix(rows, 1, ValueType::DOUBLE, host.allocator());
        keel::f64 *dst = col.dataMut<keel::f64>();
        const keel::f64 *src = fs.data + fs.index * rows;
        for (keel::usize r = 0; r < rows; ++r)
            dst[r] = src[r];
        varReg = keel::move(col);
        return;
    }
    if (fs.rows == 1) {
        varReg = elemAt(fs.range, fs.index, host.allocator());
        return;
    }
    keel::usize colIdx = fs.index;
    varReg = indexGet2D(fs.range, nullptr, fs.rows, &colIdx, 1, host.allocator());
}

} // namespace numkit::vm_kernels
