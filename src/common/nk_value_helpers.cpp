// src/common/nk_value_helpers.cpp
// Typed scalar/element read-write helpers over numkit::Value for .nk runtime & VM.
#include "common/nk_payloads.hpp"

#include <keel/math.h>
#include <numkit/value/error.hpp>
#include <numkit/value/string_ops.hpp>

namespace numkit {

Dims nkMakeDims(keel::ArrayRef<keel::usize> shape) noexcept
{
    if (shape.empty()) return Dims(keel::usize{0}, keel::usize{0});
    if (shape.size() == 1u) return Dims(shape[0], 1u);
    if (shape.size() == 2u) return Dims(shape[0], shape[1]);
    return Dims(shape.data(), keel::as<keel::i32>(shape.size()));
}

keel::usize nkDim(const Dims &d, keel::usize axis0) noexcept
{
    return d.dim(keel::as<keel::i32>(axis0));
}

bool nkIsDouble(const Value &v) noexcept
{
    return !v.isNone() && !v.isUnset() && v.type() == ValueType::DOUBLE;
}

bool nkIsSingle(const Value &v) noexcept
{
    return !v.isNone() && !v.isUnset() && v.type() == ValueType::SINGLE;
}

keel::f64 nkReadF64(const Value &v)
{
    if (v.isNone() || v.isUnset()) return 0.0;
    switch (v.type()) {
    case ValueType::DOUBLE:  return v.toScalar();
    case ValueType::SINGLE:  return keel::as<keel::f64>(v.data<keel::f32>()[0]);
    case ValueType::LOGICAL: return v.toBool() ? 1.0 : 0.0;
    case ValueType::INT8:    return keel::as<keel::f64>(v.data<keel::i8>()[0]);
    case ValueType::INT16:   return keel::as<keel::f64>(v.data<keel::i16>()[0]);
    case ValueType::INT32:   return keel::as<keel::f64>(v.data<keel::i32>()[0]);
    case ValueType::INT64:   return keel::as<keel::f64>(v.data<keel::i64>()[0]);
    case ValueType::UINT8:   return keel::as<keel::f64>(v.data<keel::u8>()[0]);
    case ValueType::UINT16:  return keel::as<keel::f64>(v.data<keel::u16>()[0]);
    case ValueType::UINT32:  return keel::as<keel::f64>(v.data<keel::u32>()[0]);
    case ValueType::UINT64:  return keel::as<keel::f64>(v.data<keel::u64>()[0]);
    case ValueType::COMPLEX: return v.toComplexScalar().re;
    case ValueType::COMPLEX_SINGLE: return keel::as<keel::f64>(v.data<keel::c32>()[0].re);
    default: return v.toScalar();
    }
}

keel::f32 nkReadF32(const Value &v)
{
    if (v.type() == ValueType::SINGLE) return v.data<keel::f32>()[0];
    return keel::as<keel::f32>(nkReadF64(v));
}

keel::c64 nkReadC64(const Value &v)
{
    if (v.type() == ValueType::COMPLEX) return v.toComplexScalar();
    if (v.type() == ValueType::COMPLEX_SINGLE) {
        const keel::c32 c = v.data<keel::c32>()[0];
        return keel::c64{keel::as<keel::f64>(c.re), keel::as<keel::f64>(c.im)};
    }
    return keel::c64{nkReadF64(v), 0.0};
}

keel::c32 nkReadC32(const Value &v)
{
    if (v.type() == ValueType::COMPLEX_SINGLE) return v.data<keel::c32>()[0];
    const keel::c64 c = nkReadC64(v);
    return keel::c32{keel::as<keel::f32>(c.re), keel::as<keel::f32>(c.im)};
}

keel::i64 nkReadI64(const Value &v)
{
    switch (v.type()) {
    case ValueType::INT8:   return v.data<keel::i8>()[0];
    case ValueType::INT16:  return v.data<keel::i16>()[0];
    case ValueType::INT32:  return v.data<keel::i32>()[0];
    case ValueType::INT64:  return v.data<keel::i64>()[0];
    case ValueType::UINT8:  return v.data<keel::u8>()[0];
    case ValueType::UINT16: return v.data<keel::u16>()[0];
    case ValueType::UINT32: return v.data<keel::u32>()[0];
    case ValueType::UINT64: return keel::as<keel::i64>(v.data<keel::u64>()[0]);
    default:                return keel::as<keel::i64>(nkReadF64(v));
    }
}

keel::u64 nkReadU64(const Value &v)
{
    switch (v.type()) {
    case ValueType::UINT8:  return v.data<keel::u8>()[0];
    case ValueType::UINT16: return v.data<keel::u16>()[0];
    case ValueType::UINT32: return v.data<keel::u32>()[0];
    case ValueType::UINT64: return v.data<keel::u64>()[0];
    case ValueType::INT8:   return keel::as<keel::u64>(keel::as<keel::u8>(v.data<keel::i8>()[0]));
    case ValueType::INT16:  return keel::as<keel::u64>(keel::as<keel::u16>(v.data<keel::i16>()[0]));
    case ValueType::INT32:  return keel::as<keel::u64>(keel::as<keel::u32>(v.data<keel::i32>()[0]));
    case ValueType::INT64:  return keel::as<keel::u64>(v.data<keel::i64>()[0]);
    default:                return keel::as<keel::u64>(nkReadF64(v));
    }
}

Value nkMakeStr(keel::StringRef s, keel::Allocator *alloc)
{
    return strings::scalar(s, alloc);
}

Value nkGetElem(const Value &v, keel::usize i)
{
    if (const auto *bp = nkTryPayload(v); bp && bp->nkTag() == NkPayloadTag::BoxedMat)
        return static_cast<const NkBoxedMatPayload *>(bp)->buf->elems[i];
    if (v.numel() == 0u) return Value::none();
    const keel::usize idx = (v.numel() == 1u) ? 0u : i;
    switch (v.type()) {
    case ValueType::DOUBLE:         return Value::scalar(v.data<keel::f64>()[idx]);
    case ValueType::SINGLE:         return Value::singleScalar(v.data<keel::f32>()[idx]);
    case ValueType::COMPLEX:        return Value::complexScalar(v.data<keel::c64>()[idx]);
    case ValueType::COMPLEX_SINGLE: return Value::complexSingleScalar(v.data<keel::c32>()[idx]);
    case ValueType::LOGICAL:        return Value::logicalScalar(v.logicalSpan()[idx] != 0u);
    case ValueType::INT8:           return Value::intScalar(v.data<keel::i8>()[idx]);
    case ValueType::INT16:          return Value::intScalar(v.data<keel::i16>()[idx]);
    case ValueType::INT32:          return Value::intScalar(v.data<keel::i32>()[idx]);
    case ValueType::INT64:          return Value::intScalar(v.data<keel::i64>()[idx]);
    case ValueType::UINT8:          return Value::intScalar(v.data<keel::u8>()[idx]);
    case ValueType::UINT16:         return Value::intScalar(v.data<keel::u16>()[idx]);
    case ValueType::UINT32:         return Value::intScalar(v.data<keel::u32>()[idx]);
    case ValueType::UINT64:         return Value::intScalar(v.data<keel::u64>()[idx]);
    case ValueType::STRING:         return nkMakeStr(strings::elemRef(v, idx));
    default:                        return v;
    }
}

void nkSetElem(Value &v, keel::usize i, const Value &elem)
{
    if (auto *bp = nkTryPayloadMut(v); bp && bp->nkTag() == NkPayloadTag::BoxedMat) {
        auto *bm = static_cast<NkBoxedMatPayload *>(bp);
        bm->detach();
        bm->buf->elems[i] = elem;
        return;
    }
    switch (v.type()) {
    case ValueType::DOUBLE:         v.dataMut<keel::f64>()[i] = nkReadF64(elem); break;
    case ValueType::SINGLE:         v.dataMut<keel::f32>()[i] = nkReadF32(elem); break;
    case ValueType::COMPLEX:        v.dataMut<keel::c64>()[i] = nkReadC64(elem); break;
    case ValueType::COMPLEX_SINGLE: v.dataMut<keel::c32>()[i] = nkReadC32(elem); break;
    case ValueType::LOGICAL:        v.logicalSpanMut()[i] = elem.toBool() ? 1u : 0u; break;
    case ValueType::INT8:           v.dataMut<keel::i8>()[i] = keel::as<keel::i8>(nkReadI64(elem)); break;
    case ValueType::INT16:          v.dataMut<keel::i16>()[i] = keel::as<keel::i16>(nkReadI64(elem)); break;
    case ValueType::INT32:          v.dataMut<keel::i32>()[i] = keel::as<keel::i32>(nkReadI64(elem)); break;
    case ValueType::INT64:          v.dataMut<keel::i64>()[i] = nkReadI64(elem); break;
    case ValueType::UINT8:          v.dataMut<keel::u8>()[i] = keel::as<keel::u8>(nkReadU64(elem)); break;
    case ValueType::UINT16:         v.dataMut<keel::u16>()[i] = keel::as<keel::u16>(nkReadU64(elem)); break;
    case ValueType::UINT32:         v.dataMut<keel::u32>()[i] = keel::as<keel::u32>(nkReadU64(elem)); break;
    case ValueType::UINT64:         v.dataMut<keel::u64>()[i] = nkReadU64(elem); break;
    case ValueType::STRING:         { const keel::String s = elem.toString(); strings::elemSet(v, i, s.as_ref()); break; }
    default: break;
    }
}

void nkWritePinnedElem(void *rawBuf, ValueType vt, keel::usize i, const Value &elem)
{
    if (!rawBuf) return;
    switch (vt) {
    case ValueType::DOUBLE:         static_cast<keel::f64 *>(rawBuf)[i] = nkReadF64(elem); break;
    case ValueType::SINGLE:         static_cast<keel::f32 *>(rawBuf)[i] = nkReadF32(elem); break;
    case ValueType::COMPLEX:        static_cast<keel::c64 *>(rawBuf)[i] = nkReadC64(elem); break;
    case ValueType::COMPLEX_SINGLE: static_cast<keel::c32 *>(rawBuf)[i] = nkReadC32(elem); break;
    case ValueType::LOGICAL:        static_cast<keel::u8 *>(rawBuf)[i] = elem.toBool() ? 1u : 0u; break;
    case ValueType::INT8:           static_cast<keel::i8 *>(rawBuf)[i] = keel::as<keel::i8>(nkReadI64(elem)); break;
    case ValueType::INT16:          static_cast<keel::i16 *>(rawBuf)[i] = keel::as<keel::i16>(nkReadI64(elem)); break;
    case ValueType::INT32:          static_cast<keel::i32 *>(rawBuf)[i] = keel::as<keel::i32>(nkReadI64(elem)); break;
    case ValueType::INT64:          static_cast<keel::i64 *>(rawBuf)[i] = nkReadI64(elem); break;
    case ValueType::UINT8:          static_cast<keel::u8 *>(rawBuf)[i] = keel::as<keel::u8>(nkReadU64(elem)); break;
    case ValueType::UINT16:         static_cast<keel::u16 *>(rawBuf)[i] = keel::as<keel::u16>(nkReadU64(elem)); break;
    case ValueType::UINT32:         static_cast<keel::u32 *>(rawBuf)[i] = keel::as<keel::u32>(nkReadU64(elem)); break;
    case ValueType::UINT64:         static_cast<keel::u64 *>(rawBuf)[i] = nkReadU64(elem); break;
    default: break;
    }
}

} // namespace numkit
