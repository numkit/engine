// src/engine/nk_vm_prelude.cpp
// .nk Stage 1 Mathematical Prelude (§9.3): real-domain closed math, integer/bitwise ops,
// matrix factories/geometry/reductions, formatting, print, assert, error, and isa/unwrapOr.
#include "engine/nk_vm.hpp"
#include "engine/nk_vm_task.hpp"
#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"
#include "engine/session_context.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <keel/number.h>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

bool isMatArg(const Value &v) noexcept
{
    if (v.isNone() || v.isObject() || v.isFuncHandle() || v.type() == ValueType::EMPTY) return false;
    if (v.isText() && !v.isNkMatrix()) return false;
    return v.isNkMatrix() || v.numel() > 1u || (v.dims().ndim() >= 2u && v.numel() == 0u);
}

ValueType scalarVtForTypeId(NkTypeId id) noexcept
{
    switch (id) {
    case kNkTypeBool: return ValueType::LOGICAL;
    case kNkTypeI8:   return ValueType::INT8;
    case kNkTypeI16:  return ValueType::INT16;
    case kNkTypeI32:  return ValueType::INT32;
    case kNkTypeI64:  return ValueType::INT64;
    case kNkTypeU8:   return ValueType::UINT8;
    case kNkTypeU16:  return ValueType::UINT16;
    case kNkTypeU32:  return ValueType::UINT32;
    case kNkTypeU64:  return ValueType::UINT64;
    case kNkTypeF32:  return ValueType::SINGLE;
    case kNkTypeC32:  return ValueType::COMPLEX_SINGLE;
    case kNkTypeC64:  return ValueType::COMPLEX;
    default:          return ValueType::DOUBLE;
    }
}

keel::f64 realUnaryFn(keel::StringRef name, keel::f64 x) noexcept
{
    if (name == "sin") return keel::sin(x);
    if (name == "cos") return keel::cos(x);
    if (name == "tan") return keel::tan(x);
    if (name == "asin") return (x < -1.0 || x > 1.0) ? keel::kNaN : keel::asin(x);
    if (name == "acos") return (x < -1.0 || x > 1.0) ? keel::kNaN : keel::acos(x);
    if (name == "atan") return keel::atan(x);
    if (name == "sinh") return keel::sinh(x);
    if (name == "cosh") return keel::cosh(x);
    if (name == "tanh") return keel::tanh(x);
    if (name == "exp") return keel::exp(x);
    if (name == "log") return (x < 0.0) ? keel::kNaN : keel::log(x);
    if (name == "log2") return (x < 0.0) ? keel::kNaN : keel::log2(x);
    if (name == "log10") return (x < 0.0) ? keel::kNaN : keel::log10(x);
    if (name == "sqrt") return (x < 0.0) ? keel::kNaN : keel::sqrt(x);
    if (name == "cbrt") return keel::cbrt(x);
    if (name == "abs") return keel::abs(x);
    if (name == "sign") return (x > 0.0) ? 1.0 : ((x < 0.0) ? -1.0 : 0.0);
    if (name == "floor") return keel::floor(x);
    if (name == "ceil") return keel::ceil(x);
    if (name == "round") return keel::round(x);
    if (name == "trunc") return keel::trunc(x);
    if (name == "real") return x;
    if (name == "imag") return 0.0;
    if (name == "conj") return x;
    if (name == "angle") return (x < 0.0) ? keel::kPi : 0.0;
    return keel::kNaN;
}

Value complexUnaryFn(keel::StringRef name, keel::c64 z, bool isC32)
{
    auto pack = [&](keel::c64 r) {
        return isC32 ? Value::complexSingleScalar(keel::as<keel::f32>(r.re), keel::as<keel::f32>(r.im))
                     : Value::complexScalar(r.re, r.im);
    };
    auto packR = [&](keel::f64 r) {
        return isC32 ? Value::singleScalar(keel::as<keel::f32>(r)) : Value::scalar(r);
    };
    if (name == "abs") return packR(keel::hypot(z.re, z.im));
    if (name == "real") return packR(z.re);
    if (name == "imag") return packR(z.im);
    if (name == "angle") return packR(keel::atan2(z.im, z.re));
    if (name == "conj") return pack(keel::c64{z.re, -z.im});
    if (name == "sqrt") {
        const keel::f64 r = keel::hypot(z.re, z.im);
        const keel::f64 re = keel::sqrt(0.5 * (r + z.re));
        const keel::f64 imMag = keel::sqrt(keel::max(0.0, 0.5 * (r - z.re)));
        return pack(keel::c64{re, (z.im < 0.0) ? -imMag : imMag});
    }
    if (name == "exp") {
        const keel::f64 m = keel::exp(z.re);
        return pack(keel::c64{m * keel::cos(z.im), m * keel::sin(z.im)});
    }
    if (name == "log") {
        return pack(keel::c64{keel::log(keel::hypot(z.re, z.im)), keel::atan2(z.im, z.re)});
    }
    return pack(z);
}

Value applyElemUnary(keel::StringRef name, const Value &x)
{
    if (const auto *rp = nkTryPayload(x); rp && rp->nkTag() == NkPayloadTag::Range)
        return applyElemUnary(name, static_cast<const NkRangePayload *>(rp)->toMat());
    if (isMatArg(x)) {
        const ValueType vt = (name == "abs" || name == "real" || name == "imag" || name == "angle")
            ? (x.type() == ValueType::COMPLEX_SINGLE || x.type() == ValueType::SINGLE ? ValueType::SINGLE : ValueType::DOUBLE)
            : ((x.type() == ValueType::SINGLE || x.type() == ValueType::COMPLEX_SINGLE || x.type() == ValueType::COMPLEX)
                ? x.type() : ValueType::DOUBLE);
        Value out = Value::likeUninit(x, vt);
        for (keel::usize i = 0u; i < x.numel(); ++i)
            nkSetElem(out, i, applyElemUnary(name, nkGetElem(x, i)));
        return out;
    }
    if (x.type() == ValueType::COMPLEX || x.type() == ValueType::COMPLEX_SINGLE)
        return complexUnaryFn(name, nkReadC64(x), x.type() == ValueType::COMPLEX_SINGLE);
    const keel::f64 r = realUnaryFn(name, nkReadF64(x));
    return (x.type() == ValueType::SINGLE) ? Value::singleScalar(keel::as<keel::f32>(r)) : Value::scalar(r);
}

keel::i64 readSigned64(const Value &v) noexcept
{
    return nkReadI64(v);
}

Value packIntLike(ValueType vt, keel::u64 bits) noexcept
{
    switch (vt) {
    case ValueType::INT8:   return Value::intScalar(keel::as<keel::i8>(keel::as<keel::u8>(bits)));
    case ValueType::INT16:  return Value::intScalar(keel::as<keel::i16>(keel::as<keel::u16>(bits)));
    case ValueType::INT32:  return Value::intScalar(keel::as<keel::i32>(keel::as<keel::u32>(bits)));
    case ValueType::INT64:  return Value::intScalar(keel::as<keel::i64>(bits));
    case ValueType::UINT8:  return Value::intScalar(keel::as<keel::u8>(bits));
    case ValueType::UINT16: return Value::intScalar(keel::as<keel::u16>(bits));
    case ValueType::UINT32: return Value::intScalar(keel::as<keel::u32>(bits));
    case ValueType::UINT64: return Value::intScalar(bits);
    default:                return Value::intScalar(keel::as<keel::i64>(bits));
    }
}

Value evalSatOp(keel::StringRef name, const Value &a, const Value &b)
{
    const ValueType vt = isSignedIntegerType(a.type()) || isUnsignedIntegerType(a.type()) ? a.type() : ValueType::INT64;
    const keel::usize bw = intBitWidth(vt);
    if (isUnsignedIntegerType(vt)) {
        const keel::u64 maxU = (bw == 64u) ? 0xFFFFFFFFFFFFFFFFULL : ((1ULL << bw) - 1ULL);
        const keel::u64 ua = keel::as<keel::u64>(readSigned64(a)) & maxU;
        const keel::u64 ub = keel::as<keel::u64>(readSigned64(b)) & maxU;
        keel::u64 r = 0ULL;
        if (name == "satadd") r = (ua > maxU - ub) ? maxU : (ua + ub);
        else if (name == "satsub") r = (ua < ub) ? 0ULL : (ua - ub);
        else { r = (ub != 0ULL && ua > maxU / ub) ? maxU : (ua * ub); }
        return packIntLike(vt, r);
    }
    const keel::i64 minS = (bw == 64u) ? (-9223372036854775807LL - 1LL) : -(1LL << (bw - 1u));
    const keel::i64 maxS = (bw == 64u) ? 9223372036854775807LL : ((1LL << (bw - 1u)) - 1LL);
    const keel::i64 sa = readSigned64(a);
    const keel::i64 sb = readSigned64(b);
    keel::i64 r = 0;
    if (name == "satadd") {
        if (sb > 0 && sa > maxS - sb) r = maxS;
        else if (sb < 0 && sa < minS - sb) r = minS;
        else r = sa + sb;
    } else if (name == "satsub") {
        if (sb < 0 && sa > maxS + sb) r = maxS;
        else if (sb > 0 && sa < minS + sb) r = minS;
        else r = sa - sb;
    } else {
        const keel::f64 p = keel::as<keel::f64>(sa) * keel::as<keel::f64>(sb);
        if (p >= keel::as<keel::f64>(maxS)) r = maxS;
        else if (p <= keel::as<keel::f64>(minS)) r = minS;
        else r = sa * sb;
    }
    return packIntLike(vt, keel::as<keel::u64>(r));
}

Value evalBitOp(keel::StringRef name, const Value &a, const Value *b)
{
    const ValueType vt = (isSignedIntegerType(a.type()) || isUnsignedIntegerType(a.type())) ? a.type() : ValueType::INT64;
    const keel::usize bw = intBitWidth(vt);
    const keel::u64 mask = (bw == 64u) ? 0xFFFFFFFFFFFFFFFFULL : ((1ULL << bw) - 1ULL);
    const keel::u64 ua = keel::as<keel::u64>(readSigned64(a)) & mask;
    if (name == "bitnot") return packIntLike(vt, (~ua) & mask);
    const keel::i64 sb = readSigned64(*b);
    const keel::u64 ub = keel::as<keel::u64>(sb) & mask;
    if (name == "bitand") return packIntLike(vt, ua & ub);
    if (name == "bitor") return packIntLike(vt, ua | ub);
    if (name == "bitxor") return packIntLike(vt, ua ^ ub);
    if (sb < 0 || keel::as<keel::usize>(sb) >= bw)
        throw Error(keel::format("Bit shift {} out of range for {}-bit integer", sb, bw), 0, 0, "", "", "nk:invalid_shift");
    if (name == "bitshl") return packIntLike(vt, (ua << sb) & mask);
    if (isSignedIntegerType(vt)) return packIntLike(vt, keel::as<keel::u64>(readSigned64(a) >> sb));
    return packIntLike(vt, ua >> sb);
}

keel::String formatTemplate(keel::StringRef tmpl, keel::ArrayRef<Value> args)
{
    keel::String out;
    keel::usize ai = 0u;
    for (keel::usize i = 0u; i < tmpl.size(); ++i) {
        if (tmpl[i] == '{') {
            if (i + 1u < tmpl.size() && tmpl[i + 1u] == '{') { out.push_back('{'); ++i; continue; }
            const keel::usize close = tmpl.find('}', i + 1u);
            if (close == keel::npos) break;
            const keel::StringRef spec = tmpl.substr(i + 1u, close - (i + 1u));
            const Value &v = args[ai++];
            if (spec == ":?") out.append(nkFormatValue(v, true));
            else if (spec.starts_with(":.") && spec.ends_with("f")) {
                const keel::StringRef digits = spec.substr(2u, spec.size() - 3u);
                keel::i64 prec = 6;
                if (auto pr = keel::parse_i64(digits); pr.is_ok()) prec = pr.value();
                if (prec < 0) prec = 0;
                if (prec > 12) prec = 12;
                const keel::f64 fv = nkReadF64(v);
                const bool neg = (fv < 0.0);
                const keel::f64 av = neg ? -fv : fv;
                keel::f64 mul = 1.0;
                for (keel::i64 k = 0; k < prec; ++k) mul *= 10.0;
                const keel::u64 scaled = keel::as<keel::u64>(keel::round(av * mul));
                const keel::u64 ip = scaled / keel::as<keel::u64>(mul);
                const keel::u64 fp = scaled % keel::as<keel::u64>(mul);
                if (neg) out.push_back('-');
                out.append(keel::format("{}", ip));
                if (prec > 0) {
                    out.push_back('.');
                    keel::String fstr = keel::format("{}", fp);
                    for (keel::i64 z = keel::as<keel::i64>(fstr.size()); z < prec; ++z) out.push_back('0');
                    out.append(fstr);
                }
            } else if (spec == ":d") out.append(keel::format("{}", readSigned64(v)));
            else if (spec == ":x") out.append(keel::format("{:x}", keel::as<keel::u64>(readSigned64(v))));
            else if (spec == ":X") out.append(keel::format("{:X}", keel::as<keel::u64>(readSigned64(v))));
            else out.append(nkFormatValue(v, false));
            i = close;
        } else if (tmpl[i] == '}') {
            if (i + 1u < tmpl.size() && tmpl[i + 1u] == '}') { out.push_back('}'); ++i; continue; }
        } else {
            out.push_back(tmpl[i]);
        }
    }
    return out;
}

} // namespace

keel::Array<Value> NkVm::callBuiltin(keel::StringRef name, NkTypeId typeArg,
                                     keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                     keel::u32 nRequested)
{
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };
    auto ret2 = [&](Value v1, Value v2) { out.push_back(keel::move(v1)); if (nRequested >= 2u) out.push_back(keel::move(v2)); return keel::move(out); };

    // Static type methods & matrix geometry helpers (nk_vm_static_fns.cpp)
    if (tryCallStaticBuiltin(name, typeArg, args, argNames, nRequested, out))
        return out;

    // Control / diagnostics / formatting
    if (name == "isnone") return ret1(Value::logicalScalar(!args.empty() && args[0].isNone()));
    if (name == "unwrapOr") return ret1((args.size() >= 2u && args[0].isNone()) ? args[1] : args[0]);
    if (name == "isa") return ret1(Value::logicalScalar(!args.empty() && evalIsaCheck(args[0], typeArg)));
    if (name == "bitcast") return ret1(!args.empty() ? evalBitcast(args[0], typeArg) : Value::none());
    if (name == "fmt") {
        if (args.empty()) return ret1(nkMakeStr(""));
        const keel::String tmpl = args[0].toString();
        return ret1(nkMakeStr(formatTemplate(tmpl.as_ref(), keel::ArrayRef<Value>(args.data() + 1, args.size() - 1))));
    }
    if (name == "print") {
        keel::String line;
        for (keel::usize i = 0u; i < args.size(); ++i) {
            if (i > 0u) line.push_back(' ');
            line.append(nkFormatValue(args[i], false));
        }
        line.push_back('\n');
        if (isWorkerVm_) {
            keel::LockGuard<keel::Mutex> lk(nkGlobalOutputMutex());
            eng_.session->outputText(line.as_ref());
        } else {
            eng_.session->outputText(line.as_ref());
        }
        return out;
    }
    if (name == "error") {
        if (args.size() >= 2u)
            throw Error(args[1].toString(), 0, 0, "", "", args[0].toString());
        throw Error(args.empty() ? keel::String::from("Error") : args[0].toString(), 0, 0, "", "", "nk:user_error");
    }
    if (name == "assert") {
        if (args.empty() || !args[0].toBool())
            throw Error(args.size() >= 2u ? args[1].toString() : keel::String::from("Assertion failed"),
                        0, 0, "", "", "nk:assertion_failed");
        return out;
    }
    if (name == "swapelems" && args.size() >= 3u) {
        Value arr = readBorrow(args[0]);
        auto resolveSwapLinear = [&](const Value &target, keel::u8 rank, const Value &idxArg) -> keel::usize {
            const auto *bp = nkTryPayload(target);
            const auto *bm = (bp && bp->nkTag() == NkPayloadTag::BoxedMat)
                ? static_cast<const NkBoxedMatPayload *>(bp) : nullptr;
            const auto *lp = (bp && bp->nkTag() == NkPayloadTag::List)
                ? static_cast<const NkListPayload *>(bp) : nullptr;
            auto dimOf = [&](keel::usize k) -> keel::usize {
                if (lp) return (k == 0u) ? 1u : (lp->storage ? lp->storage->items.size() : 0u);
                return bm ? bm->dim(k) : nkDim(target.dims(), k);
            };
            const keel::usize total = lp ? (lp->storage ? lp->storage->items.size() : 0u)
                : (bm ? bm->numel() : target.numel());
            if (isMatArg(idxArg)) {
                if (idxArg.numel() != rank)
                    throw Error("swapelems coordinate vector length must match ndims(A)", 0, 0, "", "", "nk:shape_mismatch");
                keel::usize lin = 0u, stride = 1u;
                for (keel::usize k = 0u; k < rank; ++k) {
                    const keel::i64 iv = nkRequireI64Index(nkGetElem(idxArg, k), "swapelems");
                    const keel::usize dk = dimOf(k);
                    if (iv < 1 || keel::as<keel::usize>(iv) > dk)
                        throw Error(keel::format("swapelems index {} out of bounds (size {})", iv, dk), 0, 0, "", "", "nk:index_out_of_bounds");
                    lin += keel::as<keel::usize>(iv - 1) * stride;
                    stride *= dk;
                }
                return lin;
            }
            if (!lp && (rank != 2u || (dimOf(0) != 1u && dimOf(1) != 1u)))
                throw Error("swapelems single index requires a 1D vector or coordinate vector", 0, 0, "", "", "nk:nd_linear_index");
            const keel::i64 iv = nkRequireI64Index(idxArg, "swapelems");
            if (iv < 1 || keel::as<keel::usize>(iv) > total)
                throw Error(keel::format("swapelems index {} out of bounds (size {})", iv, total), 0, 0, "", "", "nk:index_out_of_bounds");
            return keel::as<keel::usize>(iv - 1);
        };
        if (auto *bp = nkTryPayloadMut(arr); bp && bp->nkTag() == NkPayloadTag::List) {
            const keel::usize a = resolveSwapLinear(arr, 2u, args[1]);
            const keel::usize b = resolveSwapLinear(arr, 2u, args[2]);
            static_cast<NkListPayload *>(bp)->swap(keel::as<keel::i64>(a + 1u), keel::as<keel::i64>(b + 1u));
        } else {
            const keel::u8 rank = effectiveRank(arr);
            const keel::usize a = resolveSwapLinear(arr, rank, args[1]);
            const keel::usize b = resolveSwapLinear(arr, rank, args[2]);
            const Value tmp = nkGetElem(arr, a);
            nkSetElem(arr, a, nkGetElem(arr, b));
            nkSetElem(arr, b, tmp);
        }
        Value refSlot = args[0];
        writeBorrow(refSlot, arr);
        return out;
    }

    // Elementary math (real-domain closed)
    if (name == "sin" || name == "cos" || name == "tan" || name == "asin" || name == "acos"
        || name == "atan" || name == "sinh" || name == "cosh" || name == "tanh" || name == "exp"
        || name == "log" || name == "log2" || name == "log10" || name == "sqrt" || name == "cbrt"
        || name == "abs" || name == "sign" || name == "floor" || name == "ceil" || name == "round"
        || name == "trunc" || name == "real" || name == "imag" || name == "conj" || name == "angle") {
        return ret1(applyElemUnary(name, args[0]));
    }
    if ((name == "atan2" || name == "hypot") && args.size() >= 2u) {
        const bool m0 = isMatArg(args[0]), m1 = isMatArg(args[1]);
        if (!m0 && !m1) {
            const keel::f64 r = (name == "atan2")
                ? keel::atan2(nkReadF64(args[0]), nkReadF64(args[1]))
                : keel::hypot(nkReadF64(args[0]), nkReadF64(args[1]));
            return ret1(Value::scalar(r));
        }
        const Value &ref = m0 ? args[0] : args[1];
        Value res = Value::likeUninit(ref, ValueType::DOUBLE);
        for (keel::usize i = 0u; i < ref.numel(); ++i) {
            const keel::f64 a = m0 ? nkReadF64(nkGetElem(args[0], i)) : nkReadF64(args[0]);
            const keel::f64 b = m1 ? nkReadF64(nkGetElem(args[1], i)) : nkReadF64(args[1]);
            nkSetElem(res, i, Value::scalar(name == "atan2" ? keel::atan2(a, b) : keel::hypot(a, b)));
        }
        return ret1(res);
    }

    // Integer & bitwise ops
    if (name == "idiv" && args.size() >= 2u) {
        const keel::i64 a = readSigned64(args[0]), b = readSigned64(args[1]);
        if (b == 0) throw Error("Integer division by zero", 0, 0, "", "", "nk:div_by_zero");
        return ret1(packIntLike(args[0].type(), keel::as<keel::u64>(a / b)));
    }
    if (name == "mod" && args.size() >= 2u) {
        const bool m0 = isMatArg(args[0]), m1 = isMatArg(args[1]);
        if (!m0 && !m1) {
            const keel::i64 a = readSigned64(args[0]), b = readSigned64(args[1]);
            if (b == 0) throw Error("Modulo by zero", 0, 0, "", "", "nk:div_by_zero");
            return ret1(packIntLike(args[0].type(), keel::as<keel::u64>(a % b)));
        }
        const Value &ref = m0 ? args[0] : args[1];
        Value res = Value::likeUninit(ref, ref.type());
        for (keel::usize i = 0u; i < ref.numel(); ++i) {
            const keel::i64 a = m0 ? readSigned64(nkGetElem(args[0], i)) : readSigned64(args[0]);
            const keel::i64 b = m1 ? readSigned64(nkGetElem(args[1], i)) : readSigned64(args[1]);
            if (b == 0) throw Error("Modulo by zero", 0, 0, "", "", "nk:div_by_zero");
            nkSetElem(res, i, packIntLike(ref.type(), keel::as<keel::u64>(a % b)));
        }
        return ret1(res);
    }
    if ((name == "satadd" || name == "satsub" || name == "satmul") && args.size() >= 2u)
        return ret1(evalSatOp(name, args[0], args[1]));
    if (name == "bitnot" && !args.empty()) return ret1(evalBitOp(name, args[0], nullptr));
    if ((name == "bitand" || name == "bitor" || name == "bitxor" || name == "bitshl" || name == "bitshr") && args.size() >= 2u) {
        const bool m0 = isMatArg(args[0]), m1 = isMatArg(args[1]);
        if (!m0 && !m1) return ret1(evalBitOp(name, args[0], &args[1]));
        const Value &ref = m0 ? args[0] : args[1];
        Value res = Value::likeUninit(ref, ref.type());
        for (keel::usize i = 0u; i < ref.numel(); ++i) {
            const Value a = m0 ? nkGetElem(args[0], i) : args[0];
            const Value b = m1 ? nkGetElem(args[1], i) : args[1];
            nkSetElem(res, i, evalBitOp(name, a, &b));
        }
        return ret1(res);
    }

    // Matrix factories (preserving exact nkRank = K!)
    if (name == "zeros" || name == "ones") {
        const ValueType vt = (typeArg != kNkTypeInvalid) ? scalarVtForTypeId(typeArg) : ValueType::DOUBLE;
        keel::SmallArray<keel::usize, 4> dims;
        for (const auto &a : args) dims.push_back(keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(a, name))));
        if (dims.empty()) { dims.push_back(1u); dims.push_back(1u); }
        else if (dims.size() == 1u) dims.push_back(dims[0]);
        const keel::u8 rank = keel::as<keel::u8>(dims.size());
        Dims d = nkMakeDims(dims.as_ref());
        Value m = Value::nkMatrix(d, vt, rank);
        if (name == "ones") {
            const Value one = evalCastScalar(Value::intScalar<keel::i64>(1), typeArg != kNkTypeInvalid ? typeArg : kNkTypeF64);
            for (keel::usize i = 0u; i < m.numel(); ++i) nkSetElem(m, i, one);
        }
        return ret1(m);
    }
    if (name == "eye") {
        const ValueType vt = (typeArg != kNkTypeInvalid) ? scalarVtForTypeId(typeArg) : ValueType::DOUBLE;
        const keel::usize r = args.empty() ? 1u : keel::as<keel::usize>(nkRequireI64Index(args[0], "eye"));
        const keel::usize c = args.size() >= 2u ? keel::as<keel::usize>(nkRequireI64Index(args[1], "eye")) : r;
        Value m = Value::nkMatrix(r, c, vt);
        const Value one = evalCastScalar(Value::intScalar<keel::i64>(1), typeArg != kNkTypeInvalid ? typeArg : kNkTypeF64);
        for (keel::usize i = 0u; i < keel::min(r, c); ++i) nkSetElem(m, i + i * r, one);
        return ret1(m);
    }
    if (name == "linspace" && args.size() >= 2u) {
        const keel::f64 x1 = nkReadF64(args[0]), x2 = nkReadF64(args[1]);
        const keel::usize n = args.size() >= 3u ? keel::as<keel::usize>(nkRequireI64Index(args[2], "linspace")) : 100u;
        Value m = Value::nkMatrixUninit(1u, n, ValueType::DOUBLE);
        for (keel::usize i = 0u; i < n; ++i)
            nkSetElem(m, i, Value::scalar(n <= 1u ? x2 : x1 + (x2 - x1) * keel::as<keel::f64>(i) / keel::as<keel::f64>(n - 1u)));
        return ret1(m);
    }
    if (name == "reshape" && args.size() >= 2u) {
        keel::SmallArray<keel::usize, 4> dims;
        for (keel::usize i = 1u; i < args.size(); ++i) dims.push_back(keel::as<keel::usize>(nkRequireI64Index(args[i], "reshape")));
        if (dims.size() == 1u) dims.push_back(1u);
        Dims d = nkMakeDims(dims.as_ref());
        Value m = Value::nkMatrixUninit(d, args[0].type(), keel::as<keel::u8>(dims.size()));
        for (keel::usize i = 0u; i < m.numel(); ++i) nkSetElem(m, i, nkGetElem(args[0], i));
        return ret1(m);
    }
    if (name == "transpose" && !args.empty()) return ret1(evalUnaryOp(NkOp::TransposeNonConj, args[0]));
    if (name == "outer" && args.size() >= 2u) {
        const keel::usize m = args[0].numel(), n = args[1].numel();
        Value out = Value::nkMatrixUninit(m, n, ValueType::DOUBLE);
        for (keel::usize c = 0u; c < n; ++c)
            for (keel::usize r = 0u; r < m; ++r)
                nkSetElem(out, r + c * m, Value::scalar(nkReadF64(nkGetElem(args[0], r)) * nkReadF64(nkGetElem(args[1], c))));
        return ret1(out);
    }
    if (name == "dot" && args.size() >= 2u) {
        keel::f64 acc = 0.0;
        const keel::usize n = keel::min(args[0].numel(), args[1].numel());
        for (keel::usize i = 0u; i < n; ++i) acc += nkReadF64(nkGetElem(args[0], i)) * nkReadF64(nkGetElem(args[1], i));
        return ret1(Value::scalar(acc));
    }
    if (name == "scalar" && !args.empty()) {
        if (args[0].numel() != 1u) throw Error("scalar() requires a 1-element matrix", 0, 0, "", "", "nk:shape_mismatch");
        return ret1(nkGetElem(args[0], 0u));
    }

    // Predicates & queries
    if (name == "ndims" && !args.empty()) return ret1(Value::intScalar<keel::i64>(effectiveRank(args[0])));
    if (name == "numel" || name == "length") {
        if (args.empty()) return ret1(Value::intScalar<keel::i64>(0));
        if (const auto *bp = nkTryPayload(args[0])) {
            if (bp->nkTag() == NkPayloadTag::List)
                return ret1(Value::intScalar(keel::as<keel::i64>(static_cast<const NkListPayload *>(bp)->storage->items.size())));
            if (bp->nkTag() == NkPayloadTag::Dict)
                return ret1(Value::intScalar(keel::as<keel::i64>(static_cast<const NkDictPayload *>(bp)->storage->liveCount)));
            if (bp->nkTag() == NkPayloadTag::Range)
                return ret1(Value::intScalar(static_cast<const NkRangePayload *>(bp)->len));
            if (bp->nkTag() == NkPayloadTag::BoxedMat)
                return ret1(Value::intScalar(keel::as<keel::i64>(static_cast<const NkBoxedMatPayload *>(bp)->numel())));
        }
        return ret1(Value::intScalar(keel::as<keel::i64>(name == "numel" ? args[0].numel() : keel::max(args[0].dims().rows(), args[0].dims().cols()))));
    }
    if (name == "size" && !args.empty()) {
        const keel::u8 r = effectiveRank(args[0]);
        if (args.size() >= 2u) {
            const keel::usize ax = keel::as<keel::usize>(nkRequireI64Index(args[1], "size") - 1);
            const auto *bm = (nkTryPayload(args[0]) && nkTryPayload(args[0])->nkTag() == NkPayloadTag::BoxedMat)
                ? static_cast<const NkBoxedMatPayload *>(nkTryPayload(args[0])) : nullptr;
            return ret1(Value::intScalar(keel::as<keel::i64>(bm ? bm->dim(ax) : nkDim(args[0].dims(), ax))));
        }
        Value m = Value::nkMatrixUninit(1u, r, ValueType::INT64);
        const auto *bm = (nkTryPayload(args[0]) && nkTryPayload(args[0])->nkTag() == NkPayloadTag::BoxedMat)
            ? static_cast<const NkBoxedMatPayload *>(nkTryPayload(args[0])) : nullptr;
        for (keel::usize k = 0u; k < r; ++k)
            nkSetElem(m, k, Value::intScalar(keel::as<keel::i64>(bm ? bm->dim(k) : nkDim(args[0].dims(), k))));
        return ret1(m);
    }
    if (name == "isempty" && !args.empty()) {
        if (const auto *bp = nkTryPayload(args[0])) {
            if (bp->nkTag() == NkPayloadTag::List) return ret1(Value::logicalScalar(static_cast<const NkListPayload *>(bp)->storage->items.empty()));
            if (bp->nkTag() == NkPayloadTag::Dict) return ret1(Value::logicalScalar(static_cast<const NkDictPayload *>(bp)->storage->liveCount == 0u));
            if (bp->nkTag() == NkPayloadTag::Range) return ret1(Value::logicalScalar(static_cast<const NkRangePayload *>(bp)->len == 0));
            if (bp->nkTag() == NkPayloadTag::BoxedMat) return ret1(Value::logicalScalar(static_cast<const NkBoxedMatPayload *>(bp)->numel() == 0u));
        }
        return ret1(Value::logicalScalar(args[0].numel() == 0u));
    }
    if ((name == "isnan" || name == "isinf" || name == "isfinite") && !args.empty()) {
        auto pred = [&](const Value &x) {
            const keel::f64 d = nkReadF64(x);
            if (name == "isnan") return keel::is_nan(d);
            if (name == "isinf") return keel::is_inf(d);
            return keel::is_finite(d);
        };
        if (!isMatArg(args[0])) return ret1(Value::logicalScalar(pred(args[0])));
        Value res = Value::likeUninit(args[0], ValueType::LOGICAL);
        for (keel::usize i = 0u; i < args[0].numel(); ++i) nkSetElem(res, i, Value::logicalScalar(pred(nkGetElem(args[0], i))));
        return ret1(res);
    }
    if ((name == "anyof" || name == "allof") && !args.empty()) {
        bool res = (name == "allof");
        for (keel::usize i = 0u; i < args[0].numel(); ++i) {
            const bool b = nkGetElem(args[0], i).toBool();
            if (name == "anyof" && b) { res = true; break; }
            if (name == "allof" && !b) { res = false; break; }
        }
        return ret1(Value::logicalScalar(res));
    }
    if ((name == "sum" || name == "mean" || name == "min" || name == "max") && !args.empty()) {
        Value src = args[0];
        if (const auto *rp = nkTryPayload(src); rp && rp->nkTag() == NkPayloadTag::Range)
            src = static_cast<const NkRangePayload *>(rp)->toMat();
        // Check optional .dim argument
        keel::i64 dimArg = 0;
        for (keel::usize i = 1u; i < args.size(); ++i) {
            if (i < argNames.size() && argNames[i] == "dim") dimArg = nkRequireI64Index(args[i], name);
            else if (i == 1u && (name == "sum" || name == "mean")) dimArg = nkRequireI64Index(args[i], name);
        }
        if (dimArg >= 1) {
            const keel::usize ax = keel::as<keel::usize>(dimArg - 1);
            const keel::u8 r = effectiveRank(src);
            keel::SmallArray<keel::usize, 4> shape, outShape, srcStrides;
            keel::usize st = 1u, outN = 1u;
            for (keel::usize k = 0u; k < r; ++k) {
                const keel::usize dk = nkDim(src.dims(), k);
                shape.push_back(dk);
                const keel::usize ok = (k == ax) ? 1u : dk;
                outShape.push_back(ok);
                outN *= ok;
                srcStrides.push_back(st);
                st *= dk;
            }
            const keel::usize axLen = (ax < shape.size()) ? shape[ax] : 1u;
            Dims od = nkMakeDims(outShape.as_ref());
            Value res = Value::nkMatrixUninit(od, ValueType::DOUBLE, r);
            for (keel::usize oi = 0u; oi < outN; ++oi) {
                keel::usize rem = oi, baseLin = 0u;
                for (keel::usize k = 0u; k < r; ++k) {
                    const keel::usize coord = (outShape[k] > 0u) ? (rem % outShape[k]) : 0u;
                    if (outShape[k] > 0u) rem /= outShape[k];
                    if (k != ax) baseLin += coord * srcStrides[k];
                }
                keel::f64 acc = (name == "sum" || name == "mean") ? 0.0 : nkReadF64(nkGetElem(src, baseLin));
                for (keel::usize j = 0u; j < axLen; ++j) {
                    const keel::f64 v = nkReadF64(nkGetElem(src, baseLin + j * srcStrides[ax]));
                    if (name == "sum" || name == "mean") acc += v;
                    else if (name == "min" && v < acc) acc = v;
                    else if (name == "max" && v > acc) acc = v;
                }
                nkSetElem(res, oi, Value::scalar(name == "mean" && axLen > 0u ? acc / keel::as<keel::f64>(axLen) : acc));
            }
            return ret1(res);
        }
        const keel::usize n = src.numel();
        if (name == "sum" || name == "mean") {
            keel::f64 acc = 0.0;
            for (keel::usize i = 0u; i < n; ++i) acc += nkReadF64(nkGetElem(src, i));
            return ret1(Value::scalar(name == "mean" && n > 0u ? acc / keel::as<keel::f64>(n) : acc));
        }
        if (n == 0u) throw Error("Empty matrix in min/max", 0, 0, "", "", "nk:empty_mat");
        keel::usize bestIdx = 0u;
        keel::f64 bestVal = nkReadF64(nkGetElem(src, 0u));
        for (keel::usize i = 1u; i < n; ++i) {
            const keel::f64 v = nkReadF64(nkGetElem(src, i));
            if ((name == "min" && v < bestVal) || (name == "max" && v > bestVal)) { bestVal = v; bestIdx = i; }
        }
        return ret2(Value::scalar(bestVal), Value::intScalar(keel::as<keel::i64>(bestIdx + 1u)));
    }
    if (name == "where" && args.size() >= 3u) {
        const Value &mask = args[0];
        const bool ma = isMatArg(args[1]), mb = isMatArg(args[2]);
        Value res = Value::likeUninit(mask, ma ? args[1].type() : args[2].type());
        for (keel::usize i = 0u; i < mask.numel(); ++i) {
            nkSetElem(res, i, nkGetElem(mask, i).toBool()
                ? (ma ? nkGetElem(args[1], i) : args[1])
                : (mb ? nkGetElem(args[2], i) : args[2]));
        }
        return ret1(res);
    }
    if ((name == "isequal" || name == "isequaln") && args.size() >= 2u) {
        const bool nanEq = (name == "isequaln");
        bool eq = true;
        for (keel::usize i = 1u; i < args.size() && eq; ++i)
            eq = nanEq ? nkValuesEqualNaN(args[0], args[i]) : nkValuesEqualScalar(args[0], args[i]);
        return ret1(Value::logicalScalar(eq));
    }
    if (name == "nnz" && !args.empty()) {
        keel::i64 cnt = 0;
        for (keel::usize i = 0u; i < args[0].numel(); ++i) if (nkReadF64(nkGetElem(args[0], i)) != 0.0) ++cnt;
        return ret1(Value::intScalar(cnt));
    }
    if (name == "find" && !args.empty()) {
        keel::Array<keel::i64> hits;
        for (keel::usize i = 0u; i < args[0].numel(); ++i) if (nkGetElem(args[0], i).toBool()) hits.push_back(keel::as<keel::i64>(i + 1u));
        Value res = Value::nkMatrixUninit(hits.size(), 1u, ValueType::INT64);
        for (keel::usize i = 0u; i < hits.size(); ++i) nkSetElem(res, i, Value::intScalar(hits[i]));
        return ret1(res);
    }
    if ((name == "eachcol" || name == "eachrow" || name == "eachslice") && !args.empty()) {
        auto cur = keel::make_arc<NkIterCursor>();
        cur->source = args[0];
        if (name == "eachcol") { cur->kind = NkIterKind::MatCol; cur->total = keel::as<keel::i64>(args[0].dims().cols()); }
        else if (name == "eachrow") { cur->kind = NkIterKind::MatRow; cur->total = keel::as<keel::i64>(args[0].dims().rows()); }
        else {
            cur->kind = NkIterKind::MatSlice;
            cur->sliceDim = args.size() >= 2u ? keel::as<keel::usize>(nkRequireI64Index(args[1], "eachslice")) : 1u;
            cur->total = keel::as<keel::i64>(nkDim(args[0].dims(), cur->sliceDim - 1u));
        }
        return ret1(makeNkIter(kNkTypeAny, keel::move(cur)));
    }
    // Pure-keel fallbacks for rand/randn/randi when bare Engine has no external math installed
    if ((name == "rand" || name == "randn" || name == "randi")
        && !eng_.funcs->state().externalFuncs.get(name)) {
        static keel::u64 gRngState = 12345678901234567ULL;
        auto nextU64 = []() noexcept -> keel::u64 {
            keel::u64 x = gRngState;
            x ^= x << 13u;
            x ^= x >> 7u;
            x ^= x << 17u;
            gRngState = x;
            return x;
        };
        auto nextUniform = [&]() noexcept -> keel::f64 {
            return keel::as<keel::f64>(nextU64() >> 11) * (1.0 / 9007199254740992.0);
        };
        keel::usize argStart = 0u;
        keel::i64 imax = 10;
        if (name == "randi" && !args.empty()) {
            imax = keel::max<keel::i64>(1, nkRequireI64Index(args[0], "randi"));
            argStart = 1u;
        }
        keel::SmallArray<keel::usize, 4> dims;
        for (keel::usize i = argStart; i < args.size(); ++i)
            dims.push_back(keel::as<keel::usize>(keel::max<keel::i64>(0, nkRequireI64Index(args[i], name))));
        if (dims.empty()) { dims.push_back(1u); dims.push_back(1u); }
        else if (dims.size() == 1u) dims.push_back(dims[0]);
        Dims d = nkMakeDims(dims.as_ref());
        Value m = Value::nkMatrixUninit(d, name == "randi" ? ValueType::INT64 : ValueType::DOUBLE,
                                        keel::as<keel::u8>(dims.size()));
        const keel::usize n = m.numel();
        for (keel::usize i = 0u; i < n; ++i) {
            if (name == "rand") {
                nkSetElem(m, i, Value::scalar(nextUniform()));
            } else if (name == "randi") {
                const keel::i64 v = 1 + keel::as<keel::i64>(nextU64() % keel::as<keel::u64>(imax));
                nkSetElem(m, i, Value::intScalar(v));
            } else {
                const keel::f64 u1 = keel::max(1e-12, nextUniform());
                const keel::f64 u2 = nextUniform();
                const keel::f64 z = keel::sqrt(-2.0 * keel::log(u1)) * keel::cos(2.0 * keel::kPi * u2);
                nkSetElem(m, i, Value::scalar(z));
            }
        }
        return ret1(m);
    }
    // Delegate anything else (logspace, etc.) to Engine external functions
    return invokeEngineExternal(name, args, nRequested, true);
}

} // namespace numkit
