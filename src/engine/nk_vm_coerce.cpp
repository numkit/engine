// src/engine/nk_vm_coerce.cpp
// .nk scalar/matrix casts, implicit typed-boundary coercions, bitcast, and isa<T>.
#include "engine/nk_vm.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <numkit/value/error.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit {

namespace {

bool isDenseMatCoerce(const Value &v) noexcept
{
    if (v.isNone() || v.isObject() || v.isFuncHandle() || v.type() == ValueType::EMPTY) return false;
    if (v.isText() && !v.isNkMatrix()) return false;
    return v.isNkMatrix() || v.numel() > 1u || (v.dims().ndim() >= 2u && v.numel() == 0u);
}

keel::u8 rankOfCoerce(const Value &v) noexcept
{
    if (v.isNkMatrix() && v.nkRank() >= 2u) return v.nkRank();
    return keel::max<keel::u8>(2u, keel::as<keel::u8>(v.dims().ndim()));
}

ValueType typeIdToVtCoerce(NkTypeId id) noexcept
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

bool isLosslessScalarWidening(ValueType src, NkTypeId dst) noexcept
{
    switch (dst) {
    case kNkTypeF64:
        return src == ValueType::INT8 || src == ValueType::INT16 || src == ValueType::INT32 || src == ValueType::INT64
            || src == ValueType::UINT8 || src == ValueType::UINT16 || src == ValueType::UINT32 || src == ValueType::UINT64
            || src == ValueType::SINGLE || src == ValueType::DOUBLE;
    case kNkTypeF32:
        return src == ValueType::INT8 || src == ValueType::INT16
            || src == ValueType::UINT8 || src == ValueType::UINT16
            || src == ValueType::SINGLE;
    case kNkTypeI16:
        return src == ValueType::INT8 || src == ValueType::UINT8 || src == ValueType::INT16;
    case kNkTypeI32:
        return src == ValueType::INT8 || src == ValueType::INT16 || src == ValueType::INT32
            || src == ValueType::UINT8 || src == ValueType::UINT16;
    case kNkTypeI64:
        return src == ValueType::INT8 || src == ValueType::INT16 || src == ValueType::INT32 || src == ValueType::INT64
            || src == ValueType::UINT8 || src == ValueType::UINT16 || src == ValueType::UINT32;
    case kNkTypeU16:
        return src == ValueType::UINT8 || src == ValueType::UINT16;
    case kNkTypeU32:
        return src == ValueType::UINT8 || src == ValueType::UINT16 || src == ValueType::UINT32;
    case kNkTypeU64:
        return src == ValueType::UINT8 || src == ValueType::UINT16 || src == ValueType::UINT32 || src == ValueType::UINT64;
    case kNkTypeC64:
        return src == ValueType::INT8 || src == ValueType::INT16 || src == ValueType::INT32 || src == ValueType::INT64
            || src == ValueType::UINT8 || src == ValueType::UINT16 || src == ValueType::UINT32 || src == ValueType::UINT64
            || src == ValueType::SINGLE || src == ValueType::DOUBLE
            || src == ValueType::COMPLEX_SINGLE || src == ValueType::COMPLEX;
    case kNkTypeC32:
        return src == ValueType::INT8 || src == ValueType::INT16
            || src == ValueType::UINT8 || src == ValueType::UINT16
            || src == ValueType::SINGLE || src == ValueType::COMPLEX_SINGLE;
    default:
        return false;
    }
}

bool isScalarTargetKind(NkSemTypeKind k) noexcept
{
    return k == NkSemTypeKind::Bool || k == NkSemTypeKind::Str
        || k == NkSemTypeKind::I8 || k == NkSemTypeKind::I16 || k == NkSemTypeKind::I32 || k == NkSemTypeKind::I64
        || k == NkSemTypeKind::U8 || k == NkSemTypeKind::U16 || k == NkSemTypeKind::U32 || k == NkSemTypeKind::U64
        || k == NkSemTypeKind::F32 || k == NkSemTypeKind::F64
        || k == NkSemTypeKind::C32 || k == NkSemTypeKind::C64;
}

} // namespace

Value NkVm::evalCastScalar(const Value &v, NkTypeId targetTy) const
{
    if (targetTy == kNkTypeStr) return nkMakeStr(nkFormatValue(v, false));
    if (targetTy == kNkTypeBool) return Value::logicalScalar(v.toBool());
    if (isDenseMatCoerce(v)) {
        const ValueType vt = typeIdToVtCoerce(targetTy);
        Value out = Value::nkMatrixUninit(v.dims(), vt, rankOfCoerce(v));
        for (keel::usize i = 0u; i < v.numel(); ++i)
            nkSetElem(out, i, evalCastScalar(nkGetElem(v, i), targetTy));
        return out;
    }
    if (const auto *ep = nkTryPayload(v); ep && ep->nkTag() == NkPayloadTag::Enum)
        return evalCastScalar(static_cast<const NkEnumPayload *>(ep)->underlyingValue(), targetTy);
    const keel::f64 d = nkReadF64(v);
    auto checkInt = [&](keel::f64 lo, keel::f64 hi, keel::StringRef name) -> keel::f64 {
        if (!keel::is_finite(d))
            throw Error(keel::format("Cannot cast non-finite value to '{}'", name), 0, 0, "", "", "nk:cast_overflow");
        const keel::f64 t = keel::trunc(d);
        if (t < lo || t > hi)
            throw Error(keel::format("Value {} out of range for '{}'", t, name), 0, 0, "", "", "nk:cast_overflow");
        return t;
    };
    switch (targetTy) {
    case kNkTypeI8:  return Value::intScalar(keel::as<keel::i8>(checkInt(-128.0, 127.0, "i8")));
    case kNkTypeI16: return Value::intScalar(keel::as<keel::i16>(checkInt(-32768.0, 32767.0, "i16")));
    case kNkTypeI32: return Value::intScalar(keel::as<keel::i32>(checkInt(-2147483648.0, 2147483647.0, "i32")));
    case kNkTypeI64: return Value::intScalar(keel::as<keel::i64>(checkInt(-9223372036854775808.0, 9223372036854775807.0, "i64")));
    case kNkTypeU8:  return Value::intScalar(keel::as<keel::u8>(checkInt(0.0, 255.0, "u8")));
    case kNkTypeU16: return Value::intScalar(keel::as<keel::u16>(checkInt(0.0, 65535.0, "u16")));
    case kNkTypeU32: return Value::intScalar(keel::as<keel::u32>(checkInt(0.0, 4294967295.0, "u32")));
    case kNkTypeU64: return Value::intScalar(keel::as<keel::u64>(checkInt(0.0, 18446744073709551615.0, "u64")));
    case kNkTypeF32: return Value::singleScalar(keel::as<keel::f32>(d));
    case kNkTypeF64: return Value::scalar(d);
    case kNkTypeC32: { const keel::c64 z = nkReadC64(v); return Value::complexSingleScalar(keel::as<keel::f32>(z.re), keel::as<keel::f32>(z.im)); }
    case kNkTypeC64: { const keel::c64 z = nkReadC64(v); return Value::complexScalar(z.re, z.im); }
    default: return v;
    }
}

Value NkVm::evalCoerceImplicit(const Value &v, NkTypeId targetTy) const
{
    if (!prog_ || targetTy == kNkTypeInvalid || targetTy == kNkTypeAny) return v;
    const NkSemType &t = prog_->types.get(targetTy);
    if (t.kind == NkSemTypeKind::Any || t.kind == NkSemTypeKind::TypeParam || t.kind == NkSemTypeKind::Ref)
        return v;
    if (t.kind == NkSemTypeKind::NoneType) {
        if (!v.isNone()) throw Error("Expected 'none'", 0, 0, "", "", "nk:type_mismatch");
        return v;
    }
    if (t.kind == NkSemTypeKind::Opt) {
        if (v.isNone()) return v;
        return evalCoerceImplicit(v, t.elemType);
    }
    if (isScalarTargetKind(t.kind)) {
        const auto *bp = nkTryPayload(v);
        if (bp && bp->nkTag() == NkPayloadTag::BoxedMat) {
            const auto *bm = static_cast<const NkBoxedMatPayload *>(bp);
            if (bm->numel() != 1u)
                throw Error("Cannot unpack non-1x1 matrix to scalar", 0, 0, "", "", "nk:shape_mismatch");
            return evalCoerceImplicit(bm->buf->elems[0], targetTy);
        }
        if (isDenseMatCoerce(v)) {
            if (v.numel() != 1u)
                throw Error("Cannot unpack non-1x1 matrix to scalar", 0, 0, "", "", "nk:shape_mismatch");
            return evalCoerceImplicit(nkGetElem(v, 0u), targetTy);
        }
        if (evalIsaCheck(v, targetTy)) return v;
        if (t.kind == NkSemTypeKind::Str) {
            if (v.isText() && !v.isNkMatrix()) return nkMakeStr(v.toString());
            throw Error("Expected 'str' value at typed boundary", 0, 0, "", "", "nk:type_mismatch");
        }
        if (t.kind == NkSemTypeKind::Bool)
            throw Error("Expected 'bool' value at typed boundary", 0, 0, "", "", "nk:type_mismatch");
        if (isLosslessScalarWidening(v.type(), targetTy))
            return evalCastScalar(v, targetTy);
        throw Error(keel::format("Runtime type mismatch at scalar boundary (expected '{}')",
                                 prog_->types.format(targetTy)), 0, 0, "", "", "nk:type_mismatch");
    }
    if (t.kind == NkSemTypeKind::Struct) {
        if (evalIsaCheck(v, targetTy)) return v;
        if (v.isStruct() && v.numel() == 1u) {
            const auto &si = prog_->types.structInfo(t.defIdx);
            auto fnames = keel::make_arc<keel::Array<keel::String>>();
            keel::Array<Value> fvals;
            for (const auto &f : si.fields) {
                fnames->push_back(f.name.clone());
                const Value *fv = structs::tryField(v, f.name.as_ref());
                fvals.push_back(fv ? evalCoerceImplicit(*fv, f.type) : Value::none());
            }
            return makeNkStruct(targetTy, si.name.as_ref(), keel::move(fnames), keel::move(fvals));
        }
        throw Error(keel::format("Expected struct '{}' at typed boundary", prog_->types.format(targetTy)),
                    0, 0, "", "", "nk:type_mismatch");
    }
    if (t.kind == NkSemTypeKind::Mat) {
        const NkSemType &elemT = prog_->types.get(t.elemType);
        const keel::u8 targetRank = t.dims.empty()
            ? keel::max<keel::u8>(2u, keel::as<keel::u8>(v.dims().ndim()))
            : keel::as<keel::u8>(t.dims.size());
        if (elemT.kind == NkSemTypeKind::Struct && v.isStruct()) {
            const auto &si = prog_->types.structInfo(elemT.defIdx);
            const keel::usize n = v.numel();
            keel::SmallArray<keel::usize, 4> dims;
            for (keel::usize k = 0u; k < targetRank; ++k) dims.push_back(nkDim(v.dims(), k));
            keel::Array<Value> elems;
            elems.reserve(n);
            for (keel::usize i = 0u; i < n; ++i) {
                auto fnames = keel::make_arc<keel::Array<keel::String>>();
                keel::Array<Value> fvals;
                const auto &elemMap = structs::arrayElem(v, i);
                for (const auto &f : si.fields) {
                    fnames->push_back(f.name.clone());
                    const Value *fv = elemMap.get(f.name.as_ref());
                    fvals.push_back(fv ? evalCoerceImplicit(*fv, f.type) : Value::none());
                }
                elems.push_back(makeNkStruct(t.elemType, si.name.as_ref(), keel::move(fnames), keel::move(fvals)));
            }
            Value bm = makeNkBoxedMat(t.elemType, si.name.as_ref(), dims.as_ref(), targetRank, keel::move(elems));
            if (!evalIsaCheck(bm, targetTy))
                throw Error(keel::format("Matrix shape mismatch at boundary (expected '{}')",
                                         prog_->types.format(targetTy)), 0, 0, "", "", "nk:shape_mismatch");
            return bm;
        }
        if (const auto *bp = nkTryPayload(v); bp && bp->nkTag() == NkPayloadTag::Range)
            return evalCoerceImplicit(static_cast<const NkRangePayload *>(bp)->toMat(), targetTy);
        if (!v.isNone() && !v.isObject() && !v.isFuncHandle()
            && !(v.isText() && !v.isNkMatrix() && t.elemType != kNkTypeStr)) {
            if (!v.isNkMatrix()) {
                if (!t.dims.empty() && keel::as<keel::usize>(v.dims().ndim()) > t.dims.size())
                    throw Error("Matrix rank exceeds target shape", 0, 0, "", "", "nk:shape_mismatch");
                Value cp = v;
                cp.stampNkMatrix(targetRank);
                if (!evalIsaCheck(cp, targetTy))
                    throw Error(keel::format("Matrix shape/type mismatch at boundary (expected '{}')",
                                             prog_->types.format(targetTy)), 0, 0, "", "", "nk:shape_mismatch");
                return cp;
            }
        }
        if (!evalIsaCheck(v, targetTy))
            throw Error(keel::format("Matrix shape/type mismatch at boundary (expected '{}')",
                                     prog_->types.format(targetTy)), 0, 0, "", "", "nk:shape_mismatch");
        return v;
    }
    if (!evalIsaCheck(v, targetTy))
        throw Error(keel::format("Runtime type mismatch at boundary (expected '{}')",
                                 prog_->types.format(targetTy)), 0, 0, "", "", "nk:type_mismatch");
    return v;
}

Value NkVm::evalBitcast(const Value &v, NkTypeId targetTy) const
{
    const ValueType dstVt = typeIdToVtCoerce(targetTy);
    const keel::usize dstW = elementSize(dstVt);
    if (!isDenseMatCoerce(v)) {
        const keel::usize srcW = elementSize(v.type());
        if (srcW != dstW || srcW == 0u || srcW > 8u)
            throw Error("bitcast<T> width mismatch", 0, 0, "", "", "nk:bitcast_width");
        keel::u64 bits = 0ULL;
        if (v.type() == ValueType::SINGLE) { const keel::f32 f = nkReadF32(v); keel::mem_copy(&bits, &f, 4u); }
        else if (v.type() == ValueType::DOUBLE) { const keel::f64 f = nkReadF64(v); keel::mem_copy(&bits, &f, 8u); }
        else bits = nkReadU64(v);
        switch (targetTy) {
        case kNkTypeI8:  return Value::intScalar(keel::as<keel::i8>(keel::as<keel::u8>(bits)));
        case kNkTypeU8:  return Value::intScalar(keel::as<keel::u8>(bits));
        case kNkTypeI16: return Value::intScalar(keel::as<keel::i16>(keel::as<keel::u16>(bits)));
        case kNkTypeU16: return Value::intScalar(keel::as<keel::u16>(bits));
        case kNkTypeI32: return Value::intScalar(keel::as<keel::i32>(keel::as<keel::u32>(bits)));
        case kNkTypeU32: return Value::intScalar(keel::as<keel::u32>(bits));
        case kNkTypeI64: return Value::intScalar(keel::as<keel::i64>(bits));
        case kNkTypeU64: return Value::intScalar(bits);
        case kNkTypeF32: { keel::f32 f = 0.0f; keel::u32 u = keel::as<keel::u32>(bits); keel::mem_copy(&f, &u, 4u); return Value::singleScalar(f); }
        case kNkTypeF64: { keel::f64 f = 0.0; keel::mem_copy(&f, &bits, 8u); return Value::scalar(f); }
        default: break;
        }
    }
    return v;
}

bool NkVm::evalIsaCheck(const Value &v, NkTypeId targetTy) const
{
    if (!prog_) return false;
    const NkSemType &t = prog_->types.get(targetTy);
    switch (t.kind) {
    case NkSemTypeKind::Any: return true;
    case NkSemTypeKind::NoneType: return v.isNone();
    case NkSemTypeKind::Opt: return v.isNone() || evalIsaCheck(v, t.elemType);
    case NkSemTypeKind::Bool: return !v.isNkMatrix() && v.type() == ValueType::LOGICAL;
    case NkSemTypeKind::Str:  return !v.isNkMatrix() && v.type() == ValueType::STRING;
    case NkSemTypeKind::I8:   return !v.isNkMatrix() && v.type() == ValueType::INT8;
    case NkSemTypeKind::I16:  return !v.isNkMatrix() && v.type() == ValueType::INT16;
    case NkSemTypeKind::I32:  return !v.isNkMatrix() && v.type() == ValueType::INT32;
    case NkSemTypeKind::I64:  return !v.isNkMatrix() && v.type() == ValueType::INT64;
    case NkSemTypeKind::U8:   return !v.isNkMatrix() && v.type() == ValueType::UINT8;
    case NkSemTypeKind::U16:  return !v.isNkMatrix() && v.type() == ValueType::UINT16;
    case NkSemTypeKind::U32:  return !v.isNkMatrix() && v.type() == ValueType::UINT32;
    case NkSemTypeKind::U64:  return !v.isNkMatrix() && v.type() == ValueType::UINT64;
    case NkSemTypeKind::F32:  return !v.isNkMatrix() && v.type() == ValueType::SINGLE;
    case NkSemTypeKind::F64:  return !v.isNkMatrix() && v.type() == ValueType::DOUBLE;
    case NkSemTypeKind::C32:  return !v.isNkMatrix() && v.type() == ValueType::COMPLEX_SINGLE;
    case NkSemTypeKind::C64:  return !v.isNkMatrix() && v.type() == ValueType::COMPLEX;
    case NkSemTypeKind::ErrorStruct: { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::ErrorVal; }
    case NkSemTypeKind::List:  { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::List; }
    case NkSemTypeKind::Dict:  { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::Dict; }
    case NkSemTypeKind::Range: { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::Range; }
    case NkSemTypeKind::Iter:  { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::Iter; }
    case NkSemTypeKind::Box:   { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::Box; }
    case NkSemTypeKind::Fn:    { const auto *p = nkTryPayload(v); return (p && p->nkTag() == NkPayloadTag::Closure) || v.isFuncHandle(); }
    case NkSemTypeKind::Struct: { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::Struct && static_cast<const NkStructPayload *>(p)->typeId == targetTy; }
    case NkSemTypeKind::Enum:   { const auto *p = nkTryPayload(v); return p && p->nkTag() == NkPayloadTag::Enum && static_cast<const NkEnumPayload *>(p)->typeId == targetTy; }
    case NkSemTypeKind::ExtHandle: {
        const auto *p = nkTryPayload(v);
        if (!p) return false;
        if (p->nkTag() == NkPayloadTag::Struct &&
            static_cast<const NkStructPayload *>(p)->structName == t.handleTag) {
            return true;
        }
        return p->concreteClassName() == t.handleTag.as_ref();
    }
    case NkSemTypeKind::Mat: {
        if (const auto *p = nkTryPayload(v); p && p->nkTag() == NkPayloadTag::BoxedMat) {
            const auto *bm = static_cast<const NkBoxedMatPayload *>(p);
            if (!t.dims.empty() && bm->nkRank != t.dims.size()) return false;
            for (keel::usize k = 0u; k < t.dims.size(); ++k) {
                if (t.dims[k].kind == NkShapeDimKind::Fixed && bm->dim(k) != keel::as<keel::usize>(t.dims[k].fixedVal))
                    return false;
            }
            return true;
        }
        if (!isDenseMatCoerce(v)) return false;
        if (t.elemType != kNkTypeAny && v.type() != typeIdToVtCoerce(t.elemType)) return false;
        if (!t.dims.empty()) {
            const keel::u8 r = rankOfCoerce(v);
            if (r != t.dims.size()) return false;
            for (keel::usize k = 0u; k < t.dims.size(); ++k) {
                if (t.dims[k].kind == NkShapeDimKind::Fixed && nkDim(v.dims(), k) != keel::as<keel::usize>(t.dims[k].fixedVal))
                    return false;
            }
        }
        return true;
    }
    default:
        return false;
    }
}

} // namespace numkit
