// src/common/nk_payloads.cpp
// Core .nk NativePayload implementations (struct, enum, error, range, box, closure, io.File).
#include "common/nk_payloads.hpp"

#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash.h>
#include <keel/math.h>
#include <keel/utf8.h>

namespace numkit {

namespace {

template <typename T>
Value wrapNkPayload(keel::StringRef cls, keel::Arc<T> payload, bool isHandle, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(a, a);
    st->className = keel::String::from(cls, a);
    st->native = keel::move(payload);
    return objects::create(cls, keel::move(st), isHandle, a);
}

bool isNkClassName(keel::StringRef cls) noexcept
{
    return cls.starts_with("__nk_");
}

} // namespace

const NkBasePayload *nkTryPayload(const Value &v) noexcept
{
    if (!v.isObject())
        return nullptr;
    const keel::StringRef cls = objects::classNameRef(v);
    if (!isNkClassName(cls))
        return nullptr;
    const ObjectState *st = objects::stateConst(v);
    if (!st || !st->native)
        return nullptr;
    return static_cast<const NkBasePayload *>(st->native.get());
}

NkBasePayload *nkTryPayloadMut(Value &v) noexcept
{
    if (!v.isObject())
        return nullptr;
    const keel::StringRef cls = objects::classNameRef(v);
    if (!isNkClassName(cls))
        return nullptr;
    ObjectState *st = objects::stateMut(v);
    if (!st || !st->native)
        return nullptr;
    return static_cast<NkBasePayload *>(st->native.get());
}

NkPayloadTag nkPayloadTag(const Value &v, bool &ok) noexcept
{
    const NkBasePayload *p = nkTryPayload(v);
    if (!p) {
        ok = false;
        return NkPayloadTag::Struct;
    }
    ok = true;
    return p->nkTag();
}

// ── NkStructPayload ──────────────────────────────────────────────────────
keel::Arc<NativePayload> NkStructPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkStructPayload>(a);
    cp->typeId = typeId;
    cp->structName = structName.clone(a);
    cp->fieldNames = fieldNames;
    if (storage && storage->borrowPinCount > 0u) {
        auto fresh = keel::make_arc_in<NkStructStorage>(a);
        fresh->fields.reserve(storage->fields.size());
        for (const auto &fv : storage->fields)
            fresh->fields.push_back(fv);
        cp->storage = keel::move(fresh);
    } else {
        cp->storage = storage;
    }
    return cp;
}

keel::String NkStructPayload::formatDisplay(keel::Allocator *alloc) const
{
    keel::String out = structName.clone(alloc);
    out.push_back('{');
    if (fieldNames && storage) {
        const keel::usize n = keel::min(fieldNames->size(), storage->fields.size());
        for (keel::usize i = 0u; i < n; ++i) {
            if (i > 0u) out.append(", ");
            out.append((*fieldNames)[i]);
            out.append(" = ");
            out.append(nkFormatValue(storage->fields[i], true));
        }
    }
    out.push_back('}');
    return out;
}

void NkStructPayload::detach(keel::Allocator *alloc)
{
    if (!storage || storage.use_count() <= 1u)
        return;
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto fresh = keel::make_arc_in<NkStructStorage>(a);
    fresh->fields.reserve(storage->fields.size());
    for (const auto &fv : storage->fields)
        fresh->fields.push_back(fv);
    storage = keel::move(fresh);
}

keel::i32 NkStructPayload::findFieldIndex(keel::StringRef name) const noexcept
{
    if (!fieldNames)
        return -1;
    for (keel::usize i = 0u; i < fieldNames->size(); ++i) {
        if ((*fieldNames)[i].as_ref() == name)
            return keel::as<keel::i32>(i);
    }
    return -1;
}

Value NkStructPayload::getField(keel::StringRef name) const
{
    const keel::i32 idx = findFieldIndex(name);
    if (idx < 0 || !storage || keel::as<keel::usize>(idx) >= storage->fields.size())
        throw Error(keel::format("Struct '{}' has no field '{}'", structName, name),
                    0, 0, "", "", "nk:unknown_field");
    return storage->fields[keel::as<keel::usize>(idx)];
}

void NkStructPayload::setField(keel::StringRef name, const Value &val, keel::Allocator *alloc)
{
    const keel::i32 idx = findFieldIndex(name);
    if (idx < 0 || !storage || keel::as<keel::usize>(idx) >= storage->fields.size())
        throw Error(keel::format("Struct '{}' has no field '{}'", structName, name),
                    0, 0, "", "", "nk:unknown_field");
    detach(alloc);
    storage->fields[keel::as<keel::usize>(idx)] = val;
}

Value makeNkStruct(NkTypeId typeId, keel::StringRef name,
                   keel::Arc<const keel::Array<keel::String>> fieldNames,
                   keel::Array<Value> fields, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto st = keel::make_arc_in<NkStructStorage>(a);
    st->fields = keel::move(fields);
    auto p = keel::make_arc_in<NkStructPayload>(a);
    p->typeId = typeId;
    p->structName = keel::String::from(name, a);
    p->fieldNames = keel::move(fieldNames);
    p->storage = keel::move(st);
    return wrapNkPayload("__nk_struct", keel::move(p), false, a);
}

// ── NkEnumPayload ────────────────────────────────────────────────────────
keel::Arc<NativePayload> NkEnumPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkEnumPayload>(a);
    cp->typeId = typeId;
    cp->enumName = enumName.clone(a);
    cp->variantName = variantName.clone(a);
    cp->underlyingIntType = underlyingIntType;
    cp->signedVal = signedVal;
    cp->unsignedBits = unsignedBits;
    return cp;
}

keel::String NkEnumPayload::formatDisplay(keel::Allocator *alloc) const
{
    keel::String out = enumName.clone(alloc);
    out.push_back('.');
    out.append(variantName);
    return out;
}

Value NkEnumPayload::underlyingValue() const
{
    switch (underlyingIntType) {
    case kNkTypeI8:  return Value::intScalar(keel::as<keel::i8>(signedVal));
    case kNkTypeI16: return Value::intScalar(keel::as<keel::i16>(signedVal));
    case kNkTypeI32: return Value::intScalar(keel::as<keel::i32>(signedVal));
    case kNkTypeI64: return Value::intScalar(signedVal);
    case kNkTypeU8:  return Value::intScalar(keel::as<keel::u8>(unsignedBits));
    case kNkTypeU16: return Value::intScalar(keel::as<keel::u16>(unsignedBits));
    case kNkTypeU32: return Value::intScalar(keel::as<keel::u32>(unsignedBits));
    case kNkTypeU64: return Value::intScalar(unsignedBits);
    default:         return Value::intScalar(signedVal);
    }
}

Value makeNkEnum(NkTypeId typeId, keel::StringRef enumName, keel::StringRef variantName,
                 NkTypeId intType, keel::i64 sVal, keel::u64 uBits, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto p = keel::make_arc_in<NkEnumPayload>(a);
    p->typeId = typeId;
    p->enumName = keel::String::from(enumName, a);
    p->variantName = keel::String::from(variantName, a);
    p->underlyingIntType = intType;
    p->signedVal = sVal;
    p->unsignedBits = uBits;
    return wrapNkPayload("__nk_enum", keel::move(p), false, a);
}

// ── NkErrorPayload ───────────────────────────────────────────────────────
keel::Arc<NativePayload> NkErrorPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkErrorPayload>(a);
    cp->id = id.clone(a);
    cp->message = message.clone(a);
    cp->file = file.clone(a);
    cp->line = line;
    cp->stackList = stackList;
    cp->isCancelSignal = isCancelSignal;
    return cp;
}

keel::String NkErrorPayload::formatDisplay(keel::Allocator *alloc) const
{
    if (id.empty()) return message.clone(alloc);
    return keel::format("[{}] {}", id, message);
}

Value makeNkErrorValue(const Error &err, keel::ArrayRef<CallStackFrame> stack,
                       bool isCancel, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto p = keel::make_arc_in<NkErrorPayload>(a);
    p->id = keel::String::from(err.identifier().as_ref(), a);
    p->message = keel::String::from(err.what(), a);
    p->line = err.line();
    if (!stack.empty()) {
        p->file = stack[0].file.clone(a);
        if (p->line == 0) p->line = stack[0].line;
    }
    keel::Array<Value> sItems;
    sItems.reserve(stack.size());
    for (const auto &fr : stack)
        sItems.push_back(nkMakeStr(keel::format("{} ({}:{})", fr.name, fr.file, fr.line), a));
    p->stackList = makeNkList(kNkTypeStr, keel::move(sItems), a);
    p->isCancelSignal = isCancel;
    return wrapNkPayload("__nk_error", keel::move(p), false, a);
}

Error nkErrorValueToException(const Value &errVal)
{
    if (const NkBasePayload *bp = nkTryPayload(errVal); bp && bp->nkTag() == NkPayloadTag::ErrorVal) {
        const auto *ep = static_cast<const NkErrorPayload *>(bp);
        return Error(ep->message, keel::as<keel::i32>(ep->line), 0, "", "", ep->id);
    }
    return Error(nkFormatValue(errVal, false), 0, 0, "", "", "nk:runtime_error");
}

// ── NkRangePayload ───────────────────────────────────────────────────────
keel::Arc<NativePayload> NkRangePayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkRangePayload>(a);
    *cp = *this;
    return cp;
}

keel::String NkRangePayload::formatDisplay(keel::Allocator * /*alloc*/) const
{
    if (isFloat) return keel::format("{}:{}:{}", fStart, fStep, fStop);
    return (iStep == 1) ? keel::format("{}:{}", iStart, iStop)
                        : keel::format("{}:{}:{}", iStart, iStep, iStop);
}

Value NkRangePayload::at1Based(keel::i64 k) const
{
    if (k < 1 || k > len)
        throw Error(keel::format("Range index {} out of bounds (length {})", k, len),
                    0, 0, "", "", "nk:index_out_of_bounds");
    if (isFloat) return Value::scalar(fStart + keel::as<keel::f64>(k - 1) * fStep);
    const keel::u64 delta = keel::as<keel::u64>(k - 1) * keel::as<keel::u64>(iStep);
    return Value::intScalar(keel::as<keel::i64>(keel::as<keel::u64>(iStart) + delta));
}

Value NkRangePayload::sliceByRange(const NkRangePayload &sub, keel::Allocator *alloc) const
{
    if (sub.isFloat)
        throw Error("Range slice index must be integer range", 0, 0, "", "", "nk:index_type");
    if (sub.len == 0)
        return isFloat ? makeNkFloatRange(0.0, 1.0, -1.0, alloc) : makeNkIntRange(0, 1, -1, alloc);
    const keel::i64 first = sub.iStart;
    const keel::i64 last = keel::as<keel::i64>(
        keel::as<keel::u64>(sub.iStart) + keel::as<keel::u64>(sub.len - 1) * keel::as<keel::u64>(sub.iStep));
    if (first < 1 || first > len || last < 1 || last > len)
        throw Error("Range slice index out of bounds", 0, 0, "", "", "nk:index_out_of_bounds");
    if (isFloat) {
        return makeNkFloatRange(fStart + keel::as<keel::f64>(first - 1) * fStep,
                                fStep * keel::as<keel::f64>(sub.iStep),
                                fStart + keel::as<keel::f64>(last - 1) * fStep, alloc);
    }
    const keel::i64 nStart = keel::as<keel::i64>(
        keel::as<keel::u64>(iStart) + keel::as<keel::u64>(first - 1) * keel::as<keel::u64>(iStep));
    const keel::i64 nStep = keel::as<keel::i64>(keel::as<keel::u64>(iStep) * keel::as<keel::u64>(sub.iStep));
    const keel::i64 nStop = keel::as<keel::i64>(
        keel::as<keel::u64>(iStart) + keel::as<keel::u64>(last - 1) * keel::as<keel::u64>(iStep));
    return makeNkIntRange(nStart, nStep, nStop, alloc);
}

Value NkRangePayload::toMat(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    const keel::usize n = (len > 0) ? keel::as<keel::usize>(len) : 0u;
    if (isFloat) {
        Value m = Value::nkMatrixUninit(1u, n, ValueType::DOUBLE, a);
        keel::f64 *d = m.dataMut<keel::f64>();
        for (keel::usize i = 0u; i < n; ++i)
            d[i] = fStart + keel::as<keel::f64>(i) * fStep;
        return m;
    }
    Value m = Value::nkMatrixUninit(1u, n, ValueType::INT64, a);
    keel::i64 *d = m.dataMut<keel::i64>();
    for (keel::usize i = 0u; i < n; ++i)
        d[i] = keel::as<keel::i64>(keel::as<keel::u64>(iStart) + keel::as<keel::u64>(i) * keel::as<keel::u64>(iStep));
    return m;
}

Value makeNkIntRange(keel::i64 start, keel::i64 step, keel::i64 stop, keel::Allocator *alloc)
{
    if (step == 0)
        throw Error("Range step cannot be zero", 0, 0, "", "", "nk:zero_range_step");
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto p = keel::make_arc_in<NkRangePayload>(a);
    p->isFloat = false;
    p->iStart = start;
    p->iStep = step;
    p->iStop = stop;
    if ((step > 0 && start > stop) || (step < 0 && start < stop)) {
        p->len = 0;
    } else if (step > 0) {
        const keel::u64 dist = keel::as<keel::u64>(stop) - keel::as<keel::u64>(start);
        p->len = keel::as<keel::i64>(dist / keel::as<keel::u64>(step) + 1ULL);
    } else {
        const keel::u64 dist = keel::as<keel::u64>(start) - keel::as<keel::u64>(stop);
        const keel::u64 absStep = 0ULL - keel::as<keel::u64>(step);
        p->len = keel::as<keel::i64>(dist / absStep + 1ULL);
    }
    return wrapNkPayload("__nk_range", keel::move(p), false, a);
}

Value makeNkFloatRange(keel::f64 start, keel::f64 step, keel::f64 stop, keel::Allocator *alloc)
{
    if (!keel::is_finite(start) || !keel::is_finite(step) || !keel::is_finite(stop))
        throw Error("Range endpoints and step must be finite", 0, 0, "", "", "nk:invalid_range");
    if (step == 0.0)
        throw Error("Range step cannot be zero", 0, 0, "", "", "nk:zero_range_step");
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto p = keel::make_arc_in<NkRangePayload>(a);
    p->isFloat = true;
    p->fStart = start;
    p->fStep = step;
    p->fStop = stop;
    if ((step > 0.0 && start > stop) || (step < 0.0 && start < stop)) {
        p->len = 0;
    } else {
        const keel::f64 span = (stop - start) / step;
        keel::i64 n = keel::as<keel::i64>(keel::floor(span + 1e-12)) + 1;
        if (n < 0) n = 0;
        const keel::f64 tol = 1e-12 * keel::abs(step);
        while (n > 0) {
            const keel::f64 last = start + keel::as<keel::f64>(n - 1) * step;
            if ((step > 0.0 && last > stop + tol) || (step < 0.0 && last < stop - tol)) --n;
            else break;
        }
        p->len = n;
    }
    return wrapNkPayload("__nk_range", keel::move(p), false, a);
}

// ── NkBoxPayload ─────────────────────────────────────────────────────────
keel::Arc<NativePayload> NkBoxPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkBoxPayload>(a);
    cp->innerType = innerType;
    cp->cell = cell; // reference semantics
    return cp;
}

keel::String NkBoxPayload::formatDisplay(keel::Allocator * /*alloc*/) const
{
    return cell ? keel::format("box({})", nkFormatValue(cell->value, true)) : keel::String::from("box(none)");
}

Value makeNkBox(NkTypeId innerType, const Value &initial, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto c = keel::make_arc_in<NkBoxCell>(a);
    c->value = initial;
    auto p = keel::make_arc_in<NkBoxPayload>(a);
    p->innerType = innerType;
    p->cell = keel::move(c);
    return wrapNkPayload("__nk_box", keel::move(p), true, a);
}

// ── NkClosurePayload ─────────────────────────────────────────────────────
keel::Arc<NativePayload> NkClosurePayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkClosurePayload>(a);
    cp->chunkId = chunkId;
    cp->fnTypeId = fnTypeId;
    cp->debugName = debugName.clone(a);
    cp->captures.reserve(captures.size());
    for (const auto &c : captures) cp->captures.push_back(c);
    return cp;
}

keel::String NkClosurePayload::formatDisplay(keel::Allocator * /*alloc*/) const
{
    return keel::format("<fn {}>", debugName.empty() ? keel::StringRef("anon") : debugName.as_ref());
}

Value makeNkClosure(keel::u32 chunkId, NkTypeId fnTypeId, keel::StringRef name,
                    keel::Array<keel::Arc<NkCaptureSlot>> captures, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto p = keel::make_arc_in<NkClosurePayload>(a);
    p->chunkId = chunkId;
    p->fnTypeId = fnTypeId;
    p->debugName = keel::String::from(name, a);
    p->captures = keel::move(captures);
    return wrapNkPayload("__nk_closure", keel::move(p), true, a);
}

// ── NkIoFilePayload ──────────────────────────────────────────────────────
void NkIoFileState::flushToDisk()
{
    if (!isOpen || !writable || !dirty)
        return;
    if (vfs) {
        if (binary) vfs->writeFileBytes(path.as_ref(), writeBuf.as_ref());
        else vfs->writeFile(path.as_ref(), writeBuf.as_ref());
    } else if (binary) {
        keel::discard(keel::fs_write_file(path, keel::ByteRef(
            reinterpret_cast<const keel::u8 *>(writeBuf.data()), writeBuf.size())));
    } else {
        keel::discard(keel::fs_write_text(path, writeBuf));
    }
    dirty = false;
}

void NkIoFileState::close()
{
    if (!isOpen) return;
    flushToDisk();
    isOpen = false;
}

keel::Arc<NativePayload> NkIoFilePayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkIoFilePayload>(a);
    cp->file = file;
    return cp;
}

Value makeNkIoFile(keel::Arc<NkIoFileState> st, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto p = keel::make_arc_in<NkIoFilePayload>(a);
    p->file = keel::move(st);
    return wrapNkPayload("__nk_iofile", keel::move(p), true, a);
}

} // namespace numkit
