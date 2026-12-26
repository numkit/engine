// src/engine/nk_vm_ops.cpp
// .nk arithmetic, two's-complement ints, real-domain closed math, N-D broadcasting,
// equality, casts, bitcast, isa<T>, and matrix literal construction.
#include "engine/nk_vm.hpp"
#include "engine/nk_vm_ffi.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <numkit/value/error.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/text_format.hpp>

namespace numkit {

namespace {

bool isDenseMat(const Value &v) noexcept
{
    if (v.isNone() || v.isObject() || v.isFuncHandle() || v.type() == ValueType::EMPTY) return false;
    if (v.isText() && !v.isNkMatrix()) return false;
    return v.isNkMatrix() || v.numel() > 1u || (v.dims().ndim() >= 2u && v.numel() == 0u);
}

bool is1x1Mat(const Value &v) noexcept
{
    return isDenseMat(v) && v.numel() == 1u;
}

keel::u8 rankOfValue(const Value &v) noexcept
{
    if (v.isNkMatrix() && v.nkRank() >= 2u) return v.nkRank();
    return keel::max<keel::u8>(2u, keel::as<keel::u8>(v.dims().ndim()));
}

bool isIntVt(ValueType t) noexcept
{
    return isSignedIntegerType(t) || isUnsignedIntegerType(t);
}

ValueType commonElemVt(ValueType a, ValueType b, NkOp op) noexcept
{
    if (op == NkOp::BinDiv || op == NkOp::ElemDiv) {
        if (a == ValueType::COMPLEX || b == ValueType::COMPLEX) return ValueType::COMPLEX;
        if (a == ValueType::COMPLEX_SINGLE || b == ValueType::COMPLEX_SINGLE) return ValueType::COMPLEX_SINGLE;
        if (a == ValueType::SINGLE && b == ValueType::SINGLE) return ValueType::SINGLE;
        return ValueType::DOUBLE;
    }
    if (op == NkOp::BinPow || op == NkOp::ElemPow) {
        if (a == ValueType::COMPLEX || b == ValueType::COMPLEX) return ValueType::COMPLEX;
        if (a == ValueType::COMPLEX_SINGLE || b == ValueType::COMPLEX_SINGLE) return ValueType::COMPLEX_SINGLE;
        if (a == ValueType::SINGLE && b == ValueType::SINGLE) return ValueType::SINGLE;
        return ValueType::DOUBLE;
    }
    if (a == b && isIntVt(a)) return a;
    if (a == ValueType::COMPLEX || b == ValueType::COMPLEX) return ValueType::COMPLEX;
    if (a == ValueType::COMPLEX_SINGLE || b == ValueType::COMPLEX_SINGLE) return ValueType::COMPLEX_SINGLE;
    if (a == ValueType::DOUBLE || b == ValueType::DOUBLE) return ValueType::DOUBLE;
    if (a == ValueType::SINGLE || b == ValueType::SINGLE) return ValueType::SINGLE;
    return ValueType::DOUBLE;
}

template <typename U>
Value wrapIntBin(NkOp op, U ua, U ub, ValueType vt)
{
    U r = 0;
    if (op == NkOp::BinAdd) r = ua + ub;
    else if (op == NkOp::BinSub) r = ua - ub;
    else if (op == NkOp::BinMul || op == NkOp::ElemMul) r = ua * ub;
    else r = ua + ub;
    switch (vt) {
    case ValueType::INT8: return Value::intScalar(keel::as<keel::i8>(keel::as<keel::u8>(r)));
    case ValueType::UINT8: return Value::intScalar(keel::as<keel::u8>(r));
    case ValueType::INT16: return Value::intScalar(keel::as<keel::i16>(keel::as<keel::u16>(r)));
    case ValueType::UINT16: return Value::intScalar(keel::as<keel::u16>(r));
    case ValueType::INT32: return Value::intScalar(keel::as<keel::i32>(keel::as<keel::u32>(r)));
    case ValueType::UINT32: return Value::intScalar(keel::as<keel::u32>(r));
    case ValueType::INT64: return Value::intScalar(keel::as<keel::i64>(r));
    case ValueType::UINT64: return Value::intScalar(r);
    default: return Value::intScalar(keel::as<keel::i64>(r));
    }
}

keel::u64 readIntBits(const Value &v, ValueType /*vt*/) noexcept
{
    return nkReadU64(v);
}

keel::c64 complexPow(keel::c64 base, keel::c64 exp) noexcept
{
    if (base.re == 0.0 && base.im == 0.0) {
        if (exp.re == 0.0 && exp.im == 0.0) return keel::c64{1.0, 0.0};
        return keel::c64{0.0, 0.0};
    }
    const keel::f64 r = keel::hypot(base.re, base.im);
    const keel::f64 theta = keel::atan2(base.im, base.re);
    const keel::f64 lr = keel::log(r);
    const keel::f64 wr = exp.re * lr - exp.im * theta;
    const keel::f64 wi = exp.re * theta + exp.im * lr;
    const keel::f64 m = keel::exp(wr);
    return keel::c64{m * keel::cos(wi), m * keel::sin(wi)};
}

keel::f64 realPowClosed(keel::f64 a, keel::f64 b) noexcept
{
    if (a < 0.0 && keel::floor(b) != b) return keel::kNaN;
    return keel::pow(a, b);
}

Value scalarArith(NkOp op, const Value &a, const Value &b, ValueType resVt)
{
    if (isIntVt(resVt) && a.type() == b.type() && isIntVt(a.type())) {
        return wrapIntBin<keel::u64>(op, readIntBits(a, resVt), readIntBits(b, resVt), resVt);
    }
    if (resVt == ValueType::COMPLEX || resVt == ValueType::COMPLEX_SINGLE) {
        const keel::c64 ca = nkReadC64(a);
        const keel::c64 cb = nkReadC64(b);
        keel::c64 r{0.0, 0.0};
        switch (op) {
        case NkOp::BinAdd: r = keel::c64{ca.re + cb.re, ca.im + cb.im}; break;
        case NkOp::BinSub: r = keel::c64{ca.re - cb.re, ca.im - cb.im}; break;
        case NkOp::BinMul: case NkOp::ElemMul:
            r = keel::c64{ca.re * cb.re - ca.im * cb.im, ca.re * cb.im + ca.im * cb.re}; break;
        case NkOp::BinDiv: case NkOp::ElemDiv: {
            const keel::f64 den = cb.re * cb.re + cb.im * cb.im;
            r = keel::c64{(ca.re * cb.re + ca.im * cb.im) / den, (ca.im * cb.re - ca.re * cb.im) / den};
            break;
        }
        case NkOp::BinPow: case NkOp::ElemPow: r = complexPow(ca, cb); break;
        default: break;
        }
        return (resVt == ValueType::COMPLEX_SINGLE)
            ? Value::complexSingleScalar(keel::as<keel::f32>(r.re), keel::as<keel::f32>(r.im))
            : Value::complexScalar(r.re, r.im);
    }
    const keel::f64 fa = nkReadF64(a);
    const keel::f64 fb = nkReadF64(b);
    keel::f64 r = 0.0;
    switch (op) {
    case NkOp::BinAdd: r = fa + fb; break;
    case NkOp::BinSub: r = fa - fb; break;
    case NkOp::BinMul: case NkOp::ElemMul: r = fa * fb; break;
    case NkOp::BinDiv: case NkOp::ElemDiv: r = fa / fb; break;
    case NkOp::BinPow: case NkOp::ElemPow: r = realPowClosed(fa, fb); break;
    default: break;
    }
    return (resVt == ValueType::SINGLE) ? Value::singleScalar(keel::as<keel::f32>(r)) : Value::scalar(r);
}

bool scalarCmp(NkOp op, const Value &a, const Value &b)
{
    if (op == NkOp::CmpEq) return nkValuesEqualScalar(a, b);
    if (op == NkOp::CmpNe) return !nkValuesEqualScalar(a, b);
    if (a.isText() && b.isText()) {
        const keel::String sa = a.toString();
        const keel::String sb = b.toString();
        if (op == NkOp::CmpLt) return sa < sb;
        if (op == NkOp::CmpLe) return sa <= sb;
        if (op == NkOp::CmpGt) return sa > sb;
        return sa >= sb;
    }
    const keel::f64 fa = nkReadF64(a);
    const keel::f64 fb = nkReadF64(b);
    if (op == NkOp::CmpLt) return fa < fb;
    if (op == NkOp::CmpLe) return fa <= fb;
    if (op == NkOp::CmpGt) return fa > fb;
    return fa >= fb;
}

bool broadcastShapeND(const Dims &da, keel::u8 ra, const Dims &db, keel::u8 rb,
                      keel::SmallArray<keel::usize, 4> &outDims, keel::u8 &outRank)
{
    outRank = keel::max<keel::u8>(2u, keel::max(ra, rb));
    outDims.clear();
    for (keel::usize k = 0u; k < outRank; ++k) {
        const keel::usize a = (k < keel::as<keel::usize>(da.ndim())) ? nkDim(da, k) : 1u;
        const keel::usize b = (k < keel::as<keel::usize>(db.ndim())) ? nkDim(db, k) : 1u;
        if (a == b) outDims.push_back(a);
        else if (a == 1u) outDims.push_back(b);
        else if (b == 1u) outDims.push_back(a);
        else return false;
    }
    return true;
}

keel::usize broadcastLinearIdx(const keel::SmallArray<keel::usize, 4> &outShape,
                               keel::usize outLin, const Dims &srcDims) noexcept
{
    keel::usize rem = outLin;
    keel::usize srcLin = 0u;
    keel::usize srcStride = 1u;
    for (keel::usize k = 0u; k < outShape.size(); ++k) {
        const keel::usize od = outShape[k];
        const keel::usize coord = (od > 0u) ? (rem % od) : 0u;
        if (od > 0u) rem /= od;
        const keel::usize sd = (k < keel::as<keel::usize>(srcDims.ndim())) ? nkDim(srcDims, k) : 1u;
        if (sd > 1u) srcLin += coord * srcStride;
        srcStride *= sd;
    }
    return srcLin;
}

ValueType typeIdToVt(NkTypeId id) noexcept
{
    switch (id) {
    case kNkTypeBool: return ValueType::LOGICAL;
    case kNkTypeStr:  return ValueType::STRING;
    case kNkTypeI8:   return ValueType::INT8;
    case kNkTypeI16:  return ValueType::INT16;
    case kNkTypeI32:  return ValueType::INT32;
    case kNkTypeI64:  return ValueType::INT64;
    case kNkTypeU8:   return ValueType::UINT8;
    case kNkTypeU16:  return ValueType::UINT16;
    case kNkTypeU32:  return ValueType::UINT32;
    case kNkTypeU64:  return ValueType::UINT64;
    case kNkTypeF32:  return ValueType::SINGLE;
    case kNkTypeF64:  return ValueType::DOUBLE;
    case kNkTypeC32:  return ValueType::COMPLEX_SINGLE;
    case kNkTypeC64:  return ValueType::COMPLEX;
    default:          return ValueType::DOUBLE;
    }
}

bool vtIsDenseKind(ValueType vt) noexcept
{
    return vt != ValueType::OBJECT && vt != ValueType::CELL && vt != ValueType::STRUCT
        && vt != ValueType::FUNC_HANDLE && vt != ValueType::NONE && vt != ValueType::EMPTY;
}

} // namespace

Value NkVm::evalBinaryOp(NkOp op, const Value &a, const Value &b, bool scalarEqOnly) const
{
    // Rule §2.6.2: `x == none` / `x != none` is ALWAYS scalar bool
    if ((op == NkOp::CmpEq || op == NkOp::CmpNe) && (a.isNone() || b.isNone())) {
        const bool eq = (a.isNone() == b.isNone());
        return Value::logicalScalar(op == NkOp::CmpEq ? eq : !eq);
    }
    if (const auto *bp = nkTryPayload(a); bp && bp->nkTag() == NkPayloadTag::FfiPtr) {
        if (op == NkOp::CmpEq) return Value::logicalScalar(nkFfiPtrEqual(a, b));
        if (op == NkOp::CmpNe) return Value::logicalScalar(!nkFfiPtrEqual(a, b));
    }
    if (const auto *bp = nkTryPayload(b); bp && bp->nkTag() == NkPayloadTag::FfiPtr) {
        if (op == NkOp::CmpEq) return Value::logicalScalar(nkFfiPtrEqual(a, b));
        if (op == NkOp::CmpNe) return Value::logicalScalar(!nkFfiPtrEqual(a, b));
    }
    if (scalarEqOnly && (op == NkOp::CmpEq || op == NkOp::CmpNe)) {
        const bool eq = nkValuesEqualScalar(a, b);
        return Value::logicalScalar(op == NkOp::CmpEq ? eq : !eq);
    }
    // String concatenation
    if (op == NkOp::BinAdd && a.isText() && b.isText() && !a.isNkMatrix() && !b.isNkMatrix()) {
        keel::String s = a.toString();
        s.append(b.toString());
        return nkMakeStr(s);
    }
    // Range materialization on arithmetic
    if (const auto *ra = nkTryPayload(a); ra && ra->nkTag() == NkPayloadTag::Range)
        return evalBinaryOp(op, static_cast<const NkRangePayload *>(ra)->toMat(), b, scalarEqOnly);
    if (const auto *rb = nkTryPayload(b); rb && rb->nkTag() == NkPayloadTag::Range)
        return evalBinaryOp(op, a, static_cast<const NkRangePayload *>(rb)->toMat(), scalarEqOnly);

    const bool matA = isDenseMat(a);
    const bool matB = isDenseMat(b);
    if (!matA && !matB) {
        if (op == NkOp::CmpEq || op == NkOp::CmpNe || op == NkOp::CmpLt
            || op == NkOp::CmpLe || op == NkOp::CmpGt || op == NkOp::CmpGe) {
            return Value::logicalScalar(scalarCmp(op, a, b));
        }
        if (op == NkOp::ElemAnd) return Value::logicalScalar(a.toBool() && b.toBool());
        if (op == NkOp::ElemOr) return Value::logicalScalar(a.toBool() || b.toBool());
        return scalarArith(op, a, b, commonElemVt(a.type(), b.type(), op));
    }

    // Matrix multiplication (`mtimes`) with 1x1 scalar factor rule (§8.8.3)
    if (op == NkOp::BinMul && matA && matB && !is1x1Mat(a) && !is1x1Mat(b)) {
        const keel::usize m = a.dims().rows(), kA = a.dims().cols();
        const keel::usize kB = b.dims().rows(), n = b.dims().cols();
        if (kA != kB)
            throw Error(keel::format("Matrix multiply dimension mismatch: ({}x{}) * ({}x{})", m, kA, kB, n),
                        0, 0, "", "", "nk:shape_mismatch");
        const ValueType vt = commonElemVt(a.type(), b.type(), NkOp::BinMul);
        Value out = Value::nkMatrixUninit(m, n, vt);
        for (keel::usize c = 0u; c < n; ++c) {
            for (keel::usize r = 0u; r < m; ++r) {
                if (vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE) {
                    keel::c64 acc{0.0, 0.0};
                    for (keel::usize k = 0u; k < kA; ++k) {
                        const keel::c64 xa = nkReadC64(nkGetElem(a, r + k * m));
                        const keel::c64 xb = nkReadC64(nkGetElem(b, k + c * kB));
                        acc.re += xa.re * xb.re - xa.im * xb.im;
                        acc.im += xa.re * xb.im + xa.im * xb.re;
                    }
                    nkSetElem(out, r + c * m, (vt == ValueType::COMPLEX_SINGLE)
                        ? Value::complexSingleScalar(keel::as<keel::f32>(acc.re), keel::as<keel::f32>(acc.im))
                        : Value::complexScalar(acc.re, acc.im));
                } else {
                    keel::f64 acc = 0.0;
                    for (keel::usize k = 0u; k < kA; ++k)
                        acc += nkReadF64(nkGetElem(a, r + k * m)) * nkReadF64(nkGetElem(b, k + c * kB));
                    nkSetElem(out, r + c * m, (vt == ValueType::SINGLE)
                        ? Value::singleScalar(keel::as<keel::f32>(acc)) : Value::scalar(acc));
                }
            }
        }
        return out;
    }

    // Matrix left division `A \ b` delegated to Engine external mldivide if registered
    if (op == NkOp::BinLeftDiv) {
        Value lhs = matA ? a : Value::nkMatrix(1u, 1u, a.type());
        if (!matA) nkSetElem(lhs, 0u, a);
        Value rhs = matB ? b : Value::nkMatrix(1u, 1u, b.type());
        if (!matB) nkSetElem(rhs, 0u, b);
        Value args[2] = {lhs, rhs};
        auto outs = const_cast<NkVm *>(this)->invokeEngineExternal("mldivide", keel::ArrayRef<Value>(args, 2), 1u, true);
        if (!outs.empty()) { outs[0].stampNkMatrix(2u); return outs[0]; }
    }

    // Elementwise N-D broadcast
    const Dims da = matA ? a.dims() : Dims(1u, 1u);
    const Dims db = matB ? b.dims() : Dims(1u, 1u);
    const keel::u8 ra = matA ? rankOfValue(a) : 2u;
    const keel::u8 rb = matB ? rankOfValue(b) : 2u;
    keel::SmallArray<keel::usize, 4> outShape;
    keel::u8 outRank = 2u;
    if (!broadcastShapeND(da, ra, db, rb, outShape, outRank))
        throw Error("Incompatible matrix dimensions for broadcast", 0, 0, "", "", "nk:broadcast_mismatch");
    const bool isCmp = (op == NkOp::CmpEq || op == NkOp::CmpNe || op == NkOp::CmpLt
                        || op == NkOp::CmpLe || op == NkOp::CmpGt || op == NkOp::CmpGe
                        || op == NkOp::ElemAnd || op == NkOp::ElemOr);
    const ValueType resVt = isCmp ? ValueType::LOGICAL : commonElemVt(a.type(), b.type(), op);
    Dims outDims = nkMakeDims(outShape.as_ref());
    Value out = Value::nkMatrixUninit(outDims, resVt, outRank);
    const keel::usize n = out.numel();
    for (keel::usize i = 0u; i < n; ++i) {
        const Value va = matA ? nkGetElem(a, broadcastLinearIdx(outShape, i, da)) : a;
        const Value vb = matB ? nkGetElem(b, broadcastLinearIdx(outShape, i, db)) : b;
        if (isCmp) {
            bool r = false;
            if (op == NkOp::ElemAnd) r = va.toBool() && vb.toBool();
            else if (op == NkOp::ElemOr) r = va.toBool() || vb.toBool();
            else r = scalarCmp(op, va, vb);
            nkSetElem(out, i, Value::logicalScalar(r));
        } else {
            nkSetElem(out, i, scalarArith(op, va, vb, resVt));
        }
    }
    return out;
}

Value NkVm::evalUnaryOp(NkOp op, const Value &a) const
{
    if (op == NkOp::UnaryPos) return a;
    if (op == NkOp::UnaryNot) {
        if (isDenseMat(a)) {
            Value out = Value::likeUninit(a, ValueType::LOGICAL);
            for (keel::usize i = 0u; i < a.numel(); ++i) nkSetElem(out, i, Value::logicalScalar(!nkGetElem(a, i).toBool()));
            return out;
        }
        return Value::logicalScalar(!a.toBool());
    }
    if (op == NkOp::UnaryNeg) {
        if (isDenseMat(a)) {
            Value out = Value::likeUninit(a, a.type());
            for (keel::usize i = 0u; i < a.numel(); ++i) nkSetElem(out, i, evalUnaryOp(NkOp::UnaryNeg, nkGetElem(a, i)));
            return out;
        }
        if (isIntVt(a.type())) return wrapIntBin<keel::u64>(NkOp::BinSub, 0ULL, readIntBits(a, a.type()), a.type());
        if (a.type() == ValueType::COMPLEX_SINGLE) {
            const keel::c32 c = nkReadC32(a);
            return Value::complexSingleScalar(-c.re, -c.im);
        }
        if (a.type() == ValueType::COMPLEX) {
            const keel::c64 c = nkReadC64(a);
            return Value::complexScalar(-c.re, -c.im);
        }
        if (a.type() == ValueType::SINGLE) return Value::singleScalar(-nkReadF32(a));
        return Value::scalar(-nkReadF64(a));
    }
    if (op == NkOp::TransposeConj || op == NkOp::TransposeNonConj) {
        if (!isDenseMat(a)) {
            if (op == NkOp::TransposeConj && a.isComplex()) {
                const keel::c64 c = nkReadC64(a);
                return a.type() == ValueType::COMPLEX_SINGLE
                    ? Value::complexSingleScalar(keel::as<keel::f32>(c.re), keel::as<keel::f32>(-c.im))
                    : Value::complexScalar(c.re, -c.im);
            }
            return a;
        }
        const keel::usize rows = a.dims().rows(), cols = a.dims().cols();
        Value out = Value::nkMatrixUninit(cols, rows, a.type());
        for (keel::usize r = 0u; r < rows; ++r) {
            for (keel::usize c = 0u; c < cols; ++c) {
                Value el = nkGetElem(a, r + c * rows);
                if (op == NkOp::TransposeConj && el.isComplex()) {
                    const keel::c64 z = nkReadC64(el);
                    el = (el.type() == ValueType::COMPLEX_SINGLE)
                        ? Value::complexSingleScalar(keel::as<keel::f32>(z.re), keel::as<keel::f32>(-z.im))
                        : Value::complexScalar(z.re, -z.im);
                }
                nkSetElem(out, c + r * cols, el);
            }
        }
        return out;
    }
    return a;
}

Value NkVm::evalMakeMatLit(const NkMatLitDesc &desc, const Value *regs) const
{
    if (desc.rows.empty()) {
        const ValueType vt = typeIdToVt(desc.targetElemType);
        return vtIsDenseKind(vt) && desc.targetElemType != kNkTypeAny
            ? Value::nkMatrix(0u, 0u, vt)
            : makeNkBoxedMat(desc.targetElemType, "any", {0u, 0u}, 2u, {});
    }
    // Check if any element is a struct/boxed/non-dense value or if target is boxed
    const ValueType vt = typeIdToVt(desc.targetElemType);
    bool useBoxed = !vtIsDenseKind(vt) || desc.targetElemType == kNkTypeAny;
    if (prog_) {
        const NkSemTypeKind ek = prog_->types.get(desc.targetElemType).kind;
        if (ek == NkSemTypeKind::Struct || ek == NkSemTypeKind::Enum || ek == NkSemTypeKind::Mat
            || ek == NkSemTypeKind::List || ek == NkSemTypeKind::Dict || ek == NkSemTypeKind::Opt
            || ek == NkSemTypeKind::Fn || ek == NkSemTypeKind::Box || ek == NkSemTypeKind::Any) {
            useBoxed = true;
        }
    }
    if (!useBoxed && desc.rows.size() > 0u) {
        for (const auto &row : desc.rows) {
            for (keel::u16 er : row.elemRegs) {
                if (nkTryPayload(regs[er]) != nullptr) { useBoxed = true; break; }
            }
            if (useBoxed) break;
        }
    }
    if (useBoxed) {
        const keel::usize nRows = desc.rows.size();
        const keel::usize nCols = desc.rows[0].elemRegs.size();
        keel::Array<Value> elems;
        elems.resize(nRows * nCols);
        for (keel::usize r = 0u; r < nRows; ++r) {
            for (keel::usize c = 0u; c < nCols; ++c)
                elems[r + c * nRows] = regs[desc.rows[r].elemRegs[c]];
        }
        const keel::usize d[2] = {nRows, nCols};
        return makeNkBoxedMat(desc.targetElemType, prog_ ? prog_->types.format(desc.targetElemType).as_ref() : "any",
                              keel::ArrayRef<keel::usize>(d, 2), 2u, keel::move(elems));
    }
    // Dense 2D concatenation `[a, b; c, d]` supporting nested matrices and ranges
    if (!desc.isTable) {
        keel::usize totalRows = 0u;
        keel::usize totalCols = 0u;
        keel::Array<keel::usize> rowHeights;
        for (keel::usize r = 0u; r < desc.rows.size(); ++r) {
            keel::usize rh = 1u, cw = 0u;
            for (keel::u16 er : desc.rows[r].elemRegs) {
                const Value &ev = regs[er];
                if (const auto *rp = nkTryPayload(ev); rp && rp->nkTag() == NkPayloadTag::Range) {
                    cw += keel::as<keel::usize>(static_cast<const NkRangePayload *>(rp)->len);
                } else if (isDenseMat(ev)) {
                    rh = keel::max(rh, ev.dims().rows());
                    cw += ev.dims().cols();
                } else {
                    cw += 1u;
                }
            }
            rowHeights.push_back(rh);
            totalRows += rh;
            if (r == 0u) totalCols = cw;
            else if (cw != totalCols)
                throw Error("Matrix row width mismatch", 0, 0, "", "", "nk:shape_mismatch");
        }
        Value out = Value::nkMatrixUninit(totalRows, totalCols, vt);
        keel::usize rOff = 0u;
        for (keel::usize r = 0u; r < desc.rows.size(); ++r) {
            keel::usize cOff = 0u;
            for (keel::u16 er : desc.rows[r].elemRegs) {
                Value ev = regs[er];
                if (const auto *rp = nkTryPayload(ev); rp && rp->nkTag() == NkPayloadTag::Range)
                    ev = static_cast<const NkRangePayload *>(rp)->toMat();
                if (isDenseMat(ev)) {
                    const keel::usize eh = ev.dims().rows(), ew = ev.dims().cols();
                    for (keel::usize cc = 0u; cc < ew; ++cc)
                        for (keel::usize rr = 0u; rr < eh; ++rr)
                            nkSetElem(out, (rOff + rr) + (cOff + cc) * totalRows, nkGetElem(ev, rr + cc * eh));
                    cOff += ew;
                } else {
                    nkSetElem(out, rOff + cOff * totalRows, evalCastScalar(ev, desc.targetElemType));
                    ++cOff;
                }
            }
            rOff += rowHeights[r];
        }
        return out;
    }
    const keel::usize nRows = desc.rows.size();
    const keel::usize nCols = desc.rows[0].elemRegs.size();
    Value out = Value::nkMatrixUninit(nRows, nCols, vt);
    for (keel::usize r = 0u; r < nRows; ++r) {
        for (keel::usize c = 0u; c < nCols; ++c)
            nkSetElem(out, r + c * nRows, evalCastScalar(regs[desc.rows[r].elemRegs[c]], desc.targetElemType));
    }
    return out;
}

keel::u8 NkVm::effectiveRank(const Value &v) const noexcept
{
    if (const auto *bp = nkTryPayload(v); bp && bp->nkTag() == NkPayloadTag::BoxedMat)
        return static_cast<const NkBoxedMatPayload *>(bp)->nkRank;
    return rankOfValue(v);
}

} // namespace numkit
