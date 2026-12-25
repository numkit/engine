// src/common/nk_iter_fmt.cpp
// .nk iter<T> cursor, value hashing, structural equality, formatting, and index coercion.
#include "common/nk_payloads.hpp"

#include <keel/format.h>
#include <keel/hash.h>
#include <keel/math.h>
#include <keel/utf8.h>

namespace numkit {

namespace {

template <typename T>
Value wrapNkIterObj(keel::StringRef cls, keel::Arc<T> payload, bool isHandle, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(a, a);
    st->className = keel::String::from(cls, a);
    st->native = keel::move(payload);
    return objects::create(cls, keel::move(st), isHandle, a);
}

bool numericAsF64(const Value &v, keel::f64 &out) noexcept
{
    if (v.isNone() || !v.isNkScalar()) return false;
    switch (v.type()) {
    case ValueType::DOUBLE:
    case ValueType::SINGLE:
    case ValueType::LOGICAL:
    case ValueType::INT8:
    case ValueType::INT16:
    case ValueType::INT32:
    case ValueType::INT64:
    case ValueType::UINT8:
    case ValueType::UINT16:
    case ValueType::UINT32:
    case ValueType::UINT64: out = nkReadF64(v); return true;
    default: return false;
    }
}

bool numericAsI64Exact(const Value &v, keel::i64 &out) noexcept
{
    if (v.isNone() || !v.isNkScalar()) return false;
    switch (v.type()) {
    case ValueType::INT8:
    case ValueType::INT16:
    case ValueType::INT32:
    case ValueType::INT64:
    case ValueType::UINT8:
    case ValueType::UINT16:
    case ValueType::UINT32: out = nkReadI64(v); return true;
    case ValueType::UINT64: {
        const keel::u64 u = nkReadU64(v);
        if (u > 9223372036854775807ULL) return false;
        out = keel::as<keel::i64>(u);
        return true;
    }
    default: return false;
    }
}

bool isDenseMatEq(const Value &v) noexcept
{
    if (v.isNone() || v.isObject() || v.isFuncHandle() || v.type() == ValueType::EMPTY) return false;
    if (v.isText() && !v.isNkMatrix()) return false;
    return v.isNkMatrix() || v.numel() != 1u;
}

keel::String escapeDebugString(keel::StringRef s)
{
    keel::String out;
    out.reserve(s.size() + 2u);
    out.push_back('"');
    for (char ch : s) {
        if (ch == '\\') out.append("\\\\");
        else if (ch == '"') out.append("\\\"");
        else if (ch == '\n') out.append("\\n");
        else if (ch == '\r') out.append("\\r");
        else if (ch == '\t') out.append("\\t");
        else out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

bool equalWithMode(const Value &a, const Value &b, bool nanEq)
{
    if (a.isNone() || b.isNone()) return a.isNone() && b.isNone();
    if (a.type() == ValueType::LOGICAL || b.type() == ValueType::LOGICAL) {
        if (a.isNkScalar() && b.isNkScalar() && a.type() == ValueType::LOGICAL && b.type() == ValueType::LOGICAL)
            return a.toBool() == b.toBool();
    }
    const NkBasePayload *pa = nkTryPayload(a);
    const NkBasePayload *pb = nkTryPayload(b);
    if (pa || pb) {
        if (!pa || !pb || pa->nkTag() != pb->nkTag()) return false;
        switch (pa->nkTag()) {
        case NkPayloadTag::Enum: {
            const auto *ea = static_cast<const NkEnumPayload *>(pa);
            const auto *eb = static_cast<const NkEnumPayload *>(pb);
            return ea->typeId == eb->typeId && ea->unsignedBits == eb->unsignedBits;
        }
        case NkPayloadTag::Box:
            return static_cast<const NkBoxPayload *>(pa)->cell.get()
                == static_cast<const NkBoxPayload *>(pb)->cell.get();
        case NkPayloadTag::Range: {
            const auto *ra = static_cast<const NkRangePayload *>(pa);
            const auto *rb = static_cast<const NkRangePayload *>(pb);
            if (ra->isFloat != rb->isFloat || ra->len != rb->len) return false;
            if (ra->len == 0) return true;
            if (ra->isFloat)
                return ra->fStart == rb->fStart && (ra->len == 1 || ra->fStep == rb->fStep);
            return ra->iStart == rb->iStart && (ra->len == 1 || ra->iStep == rb->iStep);
        }
        case NkPayloadTag::Struct: {
            const auto *sa = static_cast<const NkStructPayload *>(pa);
            const auto *sb = static_cast<const NkStructPayload *>(pb);
            if (sa->typeId != sb->typeId || !sa->storage || !sb->storage) return false;
            if (sa->storage->fields.size() != sb->storage->fields.size()) return false;
            for (keel::usize i = 0u; i < sa->storage->fields.size(); ++i) {
                if (!equalWithMode(sa->storage->fields[i], sb->storage->fields[i], nanEq)) return false;
            }
            return true;
        }
        case NkPayloadTag::List: {
            const auto *la = static_cast<const NkListPayload *>(pa);
            const auto *lb = static_cast<const NkListPayload *>(pb);
            if (!la->storage || !lb->storage) return false;
            if (la->storage->items.size() != lb->storage->items.size()) return false;
            for (keel::usize i = 0u; i < la->storage->items.size(); ++i) {
                if (!equalWithMode(la->storage->items[i], lb->storage->items[i], nanEq)) return false;
            }
            return true;
        }
        case NkPayloadTag::Dict: {
            const auto *da = static_cast<const NkDictPayload *>(pa);
            const auto *db = static_cast<const NkDictPayload *>(pb);
            if (!da->storage || !db->storage || da->storage->liveCount != db->storage->liveCount) return false;
            for (const auto &e : da->storage->entries) {
                if (!e.alive) continue;
                const keel::i32 slot = db->storage->findSlot(e.key, e.hash);
                if (slot < 0 || !equalWithMode(e.val, db->storage->entries[keel::as<keel::usize>(slot)].val, nanEq))
                    return false;
            }
            return true;
        }
        case NkPayloadTag::ErrorVal: {
            const auto *ea = static_cast<const NkErrorPayload *>(pa);
            const auto *eb = static_cast<const NkErrorPayload *>(pb);
            return ea->id == eb->id && ea->message == eb->message;
        }
        case NkPayloadTag::Closure:
            return pa == pb;
        case NkPayloadTag::BoxedMat: {
            const auto *ma = static_cast<const NkBoxedMatPayload *>(pa);
            const auto *mb = static_cast<const NkBoxedMatPayload *>(pb);
            if (ma->dims.size() != mb->dims.size()) return false;
            for (keel::usize i = 0u; i < ma->dims.size(); ++i) if (ma->dims[i] != mb->dims[i]) return false;
            const keel::usize n = ma->numel();
            for (keel::usize i = 0u; i < n; ++i)
                if (!equalWithMode(ma->buf->elems[i], mb->buf->elems[i], nanEq)) return false;
            return true;
        }
        default:
            return pa == pb;
        }
    }
    if (a.isText() && b.isText() && !a.isNkMatrix() && !b.isNkMatrix()) return a.toString() == b.toString();
    const bool matA = isDenseMatEq(a), matB = isDenseMatEq(b);
    if (matA || matB) {
        if (matA != matB) return false;
        const keel::u8 ra = (a.isNkMatrix() && a.nkRank() >= 2u)
            ? a.nkRank() : keel::max<keel::u8>(2u, keel::as<keel::u8>(a.dims().ndim()));
        const keel::u8 rb = (b.isNkMatrix() && b.nkRank() >= 2u)
            ? b.nkRank() : keel::max<keel::u8>(2u, keel::as<keel::u8>(b.dims().ndim()));
        if (ra != rb) return false;
        for (keel::usize k = 0u; k < ra; ++k) if (nkDim(a.dims(), k) != nkDim(b.dims(), k)) return false;
        const keel::usize n = a.numel();
        for (keel::usize i = 0u; i < n; ++i)
            if (!equalWithMode(nkGetElem(a, i), nkGetElem(b, i), nanEq)) return false;
        return true;
    }
    if (a.isComplex() || b.isComplex()) {
        const keel::c64 ca = nkReadC64(a);
        const keel::c64 cb = nkReadC64(b);
        const bool reEq = (nanEq && keel::is_nan(ca.re) && keel::is_nan(cb.re)) || (ca.re == cb.re);
        const bool imEq = (nanEq && keel::is_nan(ca.im) && keel::is_nan(cb.im)) || (ca.im == cb.im);
        return reEq && imEq;
    }
    keel::i64 ia = 0, ib = 0;
    if (numericAsI64Exact(a, ia) && numericAsI64Exact(b, ib)) return ia == ib;
    if (a.type() == ValueType::UINT64 && b.type() == ValueType::UINT64)
        return nkReadU64(a) == nkReadU64(b);
    keel::f64 fa = 0.0, fb = 0.0;
    if (numericAsF64(a, fa) && numericAsF64(b, fb)) {
        if (nanEq && keel::is_nan(fa) && keel::is_nan(fb)) return true;
        return fa == fb;
    }
    return false;
}

} // namespace

// ── NkIterPayload ────────────────────────────────────────────────────────
Value NkIterCursor::next(keel::Allocator *alloc)
{
    switch (kind) {
    case NkIterKind::Range: {
        if (pos >= total) return Value::none();
        const auto *rp = static_cast<const NkRangePayload *>(nkTryPayload(source));
        return rp->at1Based(++pos);
    }
    case NkIterKind::List: {
        if (pos >= total) return Value::none();
        const auto *lp = static_cast<const NkListPayload *>(nkTryPayload(source));
        return lp->storage->items[keel::as<keel::usize>(pos++)];
    }
    case NkIterKind::Utf8Chars: {
        if (bytePos >= text.size()) return Value::none();
        const keel::usize start = bytePos;
        const keel::u8 b0 = keel::as<keel::u8>(text[bytePos]);
        keel::usize step = 1u;
        if ((b0 & 0xE0u) == 0xC0u) step = 2u;
        else if ((b0 & 0xF0u) == 0xE0u) step = 3u;
        else if ((b0 & 0xF8u) == 0xF0u) step = 4u;
        bytePos = keel::min(bytePos + step, text.size());
        return nkMakeStr(text.as_ref().substr(start, bytePos - start), alloc);
    }
    case NkIterKind::Utf8CharIndices: {
        if (bytePos >= text.size()) return Value::none();
        const keel::i64 idx1 = keel::as<keel::i64>(bytePos + 1u);
        const keel::u8 b0 = keel::as<keel::u8>(text[bytePos]);
        keel::usize step = 1u;
        if ((b0 & 0xE0u) == 0xC0u) step = 2u;
        else if ((b0 & 0xF0u) == 0xE0u) step = 3u;
        else if ((b0 & 0xF8u) == 0xF0u) step = 4u;
        bytePos = keel::min(bytePos + step, text.size());
        return Value::intScalar(idx1);
    }
    case NkIterKind::FileLines: {
        if (bytePos >= text.size()) return Value::none();
        const keel::usize start = bytePos;
        const keel::usize nl = text.as_ref().find('\n', start);
        if (nl == keel::npos) {
            bytePos = text.size();
            keel::StringRef line = text.as_ref().substr(start);
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
            return nkMakeStr(line, alloc);
        }
        bytePos = nl + 1u;
        keel::StringRef line = text.as_ref().substr(start, nl - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);
        return nkMakeStr(line, alloc);
    }
    case NkIterKind::Mat1D: {
        if (pos >= total) return Value::none();
        const keel::usize idx = keel::as<keel::usize>(pos++);
        if (const auto *bp = nkTryPayload(source); bp && bp->nkTag() == NkPayloadTag::BoxedMat)
            return static_cast<const NkBoxedMatPayload *>(bp)->buf->elems[idx];
        return nkGetElem(source, idx);
    }
    case NkIterKind::MatCol:
    case NkIterKind::MatRow:
    case NkIterKind::MatSlice: {
        if (pos >= total) return Value::none();
        const keel::usize sIdx = keel::as<keel::usize>(pos++);
        const keel::usize ax = (kind == NkIterKind::MatCol) ? 1u
                             : (kind == NkIterKind::MatRow) ? 0u : (sliceDim - 1u);
        const Dims d = source.dims();
        const keel::u8 srcRank = keel::max<keel::u8>(2u, source.nkRank() >= 2u ? source.nkRank() : keel::as<keel::u8>(d.ndims()));
        keel::SmallArray<keel::usize, 4> shape, outShape, srcStrides;
        keel::usize st = 1u;
        for (keel::usize k = 0u; k < srcRank; ++k) {
            const keel::usize dk = d.dim(k);
            shape.push_back(dk);
            outShape.push_back((k == ax) ? 1u : dk);
            srcStrides.push_back(st);
            st *= dk;
        }
        keel::u8 outRank = srcRank;
        if (kind == NkIterKind::MatSlice && srcRank >= 3u && ax == keel::as<keel::usize>(srcRank - 1u)) {
            outShape.pop_back();
            outRank = keel::as<keel::u8>(outShape.size());
        }
        Dims outDims = nkMakeDims(outShape.as_ref());
        Value out = Value::nkMatrixUninit(outDims, source.type(), outRank, alloc);
        const keel::usize outN = out.numel();
        for (keel::usize oi = 0u; oi < outN; ++oi) {
            keel::usize rem = oi, srcLin = 0u;
            for (keel::usize k = 0u; k < shape.size(); ++k) {
                const keel::usize coord = (k == ax) ? sIdx : (rem % outShape[k]);
                if (k != ax) rem /= outShape[k];
                srcLin += coord * srcStrides[k];
            }
            nkSetElem(out, oi, nkGetElem(source, srcLin));
        }
        return out;
    }
    }
    return Value::none();
}

keel::Arc<NativePayload> NkIterPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkIterPayload>(a);
    cp->elemType = elemType;
    cp->cursor = cursor;
    return cp;
}

Value makeNkIter(NkTypeId elemType, keel::Arc<NkIterCursor> cursor, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto p = keel::make_arc_in<NkIterPayload>(a);
    p->elemType = elemType;
    p->cursor = keel::move(cursor);
    return wrapNkIterObj("__nk_iter", keel::move(p), true, a);
}

// ── Hashing, Equality & Formatting ───────────────────────────────────────
keel::u64 nkHashValue(const Value &v)
{
    if (v.isNone()) return 0x9e3779b97f4a7c15ULL;
    if (const NkBasePayload *bp = nkTryPayload(v)) {
        if (bp->nkTag() == NkPayloadTag::Enum) {
            const auto *ep = static_cast<const NkEnumPayload *>(bp);
            return keel::hash_combine(keel::as<keel::u64>(ep->typeId), ep->unsignedBits);
        }
        if (bp->nkTag() == NkPayloadTag::Struct) {
            const auto *sp = static_cast<const NkStructPayload *>(bp);
            keel::u64 h = keel::as<keel::u64>(sp->typeId);
            if (sp->storage) for (const auto &fv : sp->storage->fields) h = keel::hash_combine(h, nkHashValue(fv));
            return h;
        }
        throw Error("Value is not hashable as a dict key", 0, 0, "", "", "nk:unhashable_key");
    }
    if (v.isText()) {
        const keel::String s = v.toString();
        return keel::fnv1a64_chars(s.data(), s.size());
    }
    if (v.type() == ValueType::LOGICAL) return v.toBool() ? 1ULL : 0ULL;
    keel::i64 iv = 0;
    if (numericAsI64Exact(v, iv)) return keel::as<keel::u64>(iv) * 0x9e3779b97f4a7c15ULL;
    if (v.type() == ValueType::UINT64) return nkReadU64(v) * 0x9e3779b97f4a7c15ULL;
    if (nkIsDouble(v) || nkIsSingle(v)) {
        keel::f64 fv = nkReadF64(v);
        if (fv == 0.0) fv = 0.0;
        keel::u64 bits = 0ULL;
        keel::mem_copy(&bits, &fv, sizeof(bits));
        return bits;
    }
    throw Error("Value is not hashable as a dict key", 0, 0, "", "", "nk:unhashable_key");
}

bool nkValuesEqualScalar(const Value &a, const Value &b) { return equalWithMode(a, b, false); }
bool nkValuesEqualNaN(const Value &a, const Value &b) { return equalWithMode(a, b, true); }

keel::String nkFormatValue(const Value &v, bool debugRepr)
{
    if (v.isUnset()) return keel::String::from("<unset>");
    if (v.isNone()) return keel::String::from("none");
    if (const NkBasePayload *bp = nkTryPayload(v)) {
        keel::String s = bp->formatDisplay();
        if (!s.empty()) return s;
        return keel::String::from(bp->concreteClassName());
    }
    if (v.isText() && !v.isNkMatrix()) {
        keel::String s = v.toString();
        return debugRepr ? escapeDebugString(s.as_ref()) : keel::move(s);
    }
    if (v.type() == ValueType::LOGICAL && !v.isNkMatrix() && v.numel() == 1u)
        return keel::String::from(v.toBool() ? "true" : "false");
    if (v.isNkScalar()) {
        switch (v.type()) {
        case ValueType::INT8:
        case ValueType::INT16:
        case ValueType::INT32:
        case ValueType::INT64: return keel::format("{}", nkReadI64(v));
        case ValueType::UINT8:
        case ValueType::UINT16:
        case ValueType::UINT32:
        case ValueType::UINT64: return keel::format("{}", nkReadU64(v));
        case ValueType::SINGLE: return keel::format("{}", nkReadF64(v));
        case ValueType::DOUBLE: return keel::format("{}", nkReadF64(v));
        case ValueType::COMPLEX_SINGLE:
        case ValueType::COMPLEX: {
            const keel::c64 c = nkReadC64(v);
            return keel::format("{}+{}i", c.re, c.im);
        }
        default: break;
        }
    }
    return keel::format("mat({}x{}, n={})", v.dims().rows(), v.dims().cols(), v.numel());
}

keel::i64 nkRequireI64Index(const Value &v, keel::StringRef ctx)
{
    if (v.isNone()) throw Error(keel::format("Cannot use 'none' as index in {}", ctx), 0, 0, "", "", "nk:index_type");
    keel::i64 out = 0;
    if (numericAsI64Exact(v, out)) return out;
    if (v.type() == ValueType::DOUBLE || v.type() == ValueType::SINGLE) {
        const keel::f64 d = nkReadF64(v);
        if (keel::is_finite(d) && keel::floor(d) == d && d >= -9007199254740992.0 && d <= 9007199254740992.0)
            return keel::as<keel::i64>(d);
    }
    throw Error(keel::format("Index in {} must be an integer", ctx), 0, 0, "", "", "nk:index_type");
}

} // namespace numkit
