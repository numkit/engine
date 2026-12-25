// src/common/nk_collections.cpp
// .nk COW collections (list, dict, boxed mat).
#include "common/nk_payloads.hpp"

#include <keel/format.h>
#include <keel/math.h>

namespace numkit {

namespace {

template <typename T>
Value wrapNkCol(keel::StringRef cls, keel::Arc<T> payload, bool isHandle, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(a, a);
    st->className = keel::String::from(cls, a);
    st->native = keel::move(payload);
    return objects::create(cls, keel::move(st), isHandle, a);
}

} // namespace

// ── NkListPayload ────────────────────────────────────────────────────────
keel::Arc<NativePayload> NkListPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkListPayload>(a);
    if (storage && storage->borrowPinCount > 0u) {
        auto fresh = keel::make_arc_in<NkListStorage>(a);
        fresh->elemType = storage->elemType;
        fresh->items.reserve(storage->items.size());
        for (const auto &it : storage->items) fresh->items.push_back(it);
        cp->storage = keel::move(fresh);
    } else {
        cp->storage = storage;
    }
    return cp;
}

keel::String NkListPayload::formatDisplay(keel::Allocator * /*alloc*/) const
{
    keel::String out = keel::String::from("list(");
    if (storage) {
        for (keel::usize i = 0u; i < storage->items.size(); ++i) {
            if (i > 0u) out.append(", ");
            out.append(nkFormatValue(storage->items[i], true));
        }
    }
    out.push_back(')');
    return out;
}

void NkListPayload::ensureUnpinned(keel::StringRef op) const
{
    if (storage && storage->borrowPinCount > 0u) {
        throw Error(keel::format("Cannot call '{}' on list while an element is borrowed via '&'", op),
                    0, 0, "", "", "nk:pinned_container_mutation");
    }
}

void NkListPayload::detach(keel::Allocator *alloc)
{
    if (!storage || storage.use_count() <= 1u) return;
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto fresh = keel::make_arc_in<NkListStorage>(a);
    fresh->elemType = storage->elemType;
    fresh->items.reserve(storage->items.size());
    for (const auto &it : storage->items) fresh->items.push_back(it);
    storage = keel::move(fresh);
}

void NkListPayload::push(const Value &v, keel::Allocator *alloc)
{
    ensureUnpinned("push");
    detach(alloc);
    storage->items.push_back(v);
}

Value NkListPayload::pop(keel::Allocator *alloc)
{
    ensureUnpinned("pop");
    if (!storage || storage->items.empty())
        throw Error("Cannot pop from empty list", 0, 0, "", "", "nk:empty_list");
    detach(alloc);
    Value out = storage->items.back();
    storage->items.pop_back();
    return out;
}

void NkListPayload::insert(keel::i64 idx1, const Value &v, keel::Allocator *alloc)
{
    ensureUnpinned("insert");
    if (!storage || idx1 < 1 || idx1 > keel::as<keel::i64>(storage->items.size()) + 1)
        throw Error("List insert index out of bounds", 0, 0, "", "", "nk:index_out_of_bounds");
    detach(alloc);
    const keel::usize pos = keel::as<keel::usize>(idx1 - 1);
    storage->items.push_back(v);
    for (keel::usize k = storage->items.size() - 1u; k > pos; --k)
        storage->items[k] = storage->items[k - 1u];
    storage->items[pos] = v;
}

Value NkListPayload::removeAt(keel::i64 idx1, keel::Allocator *alloc)
{
    ensureUnpinned("removeAt");
    if (!storage || idx1 < 1 || idx1 > keel::as<keel::i64>(storage->items.size()))
        throw Error("List removeAt index out of bounds", 0, 0, "", "", "nk:index_out_of_bounds");
    detach(alloc);
    const keel::usize i = keel::as<keel::usize>(idx1 - 1);
    Value out = storage->items[i];
    storage->items.remove_at(i);
    return out;
}

void NkListPayload::swap(keel::i64 i1, keel::i64 j1, keel::Allocator *alloc)
{
    if (!storage || i1 < 1 || j1 < 1
        || i1 > keel::as<keel::i64>(storage->items.size())
        || j1 > keel::as<keel::i64>(storage->items.size()))
        throw Error("List swap index out of bounds", 0, 0, "", "", "nk:index_out_of_bounds");
    detach(alloc);
    const keel::usize a = keel::as<keel::usize>(i1 - 1);
    const keel::usize b = keel::as<keel::usize>(j1 - 1);
    Value tmp = storage->items[a];
    storage->items[a] = storage->items[b];
    storage->items[b] = tmp;
}

void NkListPayload::clear(keel::Allocator *alloc)
{
    ensureUnpinned("clear");
    detach(alloc);
    storage->items.clear();
}

Value makeNkList(NkTypeId elemType, keel::Array<Value> items, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto st = keel::make_arc_in<NkListStorage>(a);
    st->elemType = elemType;
    st->items = keel::move(items);
    auto p = keel::make_arc_in<NkListPayload>(a);
    p->storage = keel::move(st);
    return wrapNkCol("__nk_list", keel::move(p), false, a);
}

// ── NkDictPayload ────────────────────────────────────────────────────────
keel::i32 NkDictStorage::findSlot(const Value &key, keel::u64 h) const
{
    const auto *b = buckets.get(h);
    if (!b) return -1;
    for (keel::u32 idx : *b) {
        if (idx < entries.size() && entries[idx].alive && nkValuesEqualScalar(entries[idx].key, key))
            return keel::as<keel::i32>(idx);
    }
    return -1;
}

void NkDictStorage::rebuildBuckets()
{
    buckets.clear();
    liveCount = 0u;
    for (keel::u32 i = 0u; i < keel::as<keel::u32>(entries.size()); ++i) {
        if (!entries[i].alive) continue;
        ++liveCount;
        if (auto *b = buckets.get(entries[i].hash)) b->push_back(i);
        else {
            keel::SmallArray<keel::u32, 2> nb;
            nb.push_back(i);
            buckets.put(entries[i].hash, keel::move(nb));
        }
    }
}

keel::Arc<NativePayload> NkDictPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkDictPayload>(a);
    if (storage && storage->borrowPinCount > 0u) {
        auto fresh = keel::make_arc_in<NkDictStorage>(a);
        fresh->keyType = storage->keyType;
        fresh->valType = storage->valType;
        fresh->entries.reserve(storage->entries.size());
        for (const auto &e : storage->entries) fresh->entries.push_back(e);
        fresh->rebuildBuckets();
        cp->storage = keel::move(fresh);
    } else {
        cp->storage = storage;
    }
    return cp;
}

keel::String NkDictPayload::formatDisplay(keel::Allocator * /*alloc*/) const
{
    keel::String out = keel::String::from("dict(");
    bool first = true;
    if (storage) {
        for (const auto &e : storage->entries) {
            if (!e.alive) continue;
            if (!first) out.append("; ");
            first = false;
            out.append(nkFormatValue(e.key, true));
            out.append(", ");
            out.append(nkFormatValue(e.val, true));
        }
    }
    out.push_back(')');
    return out;
}

void NkDictPayload::detach(keel::Allocator *alloc)
{
    if (!storage || storage.use_count() <= 1u) return;
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto fresh = keel::make_arc_in<NkDictStorage>(a);
    fresh->keyType = storage->keyType;
    fresh->valType = storage->valType;
    fresh->entries.reserve(storage->entries.size());
    for (const auto &e : storage->entries) fresh->entries.push_back(e);
    fresh->rebuildBuckets();
    storage = keel::move(fresh);
}

bool NkDictPayload::has(const Value &key) const
{
    if (!storage) return false;
    return storage->findSlot(key, nkHashValue(key)) >= 0;
}

Value NkDictPayload::getOpt(const Value &key) const
{
    if (!storage) return Value::none();
    const keel::i32 s = storage->findSlot(key, nkHashValue(key));
    return (s >= 0) ? storage->entries[keel::as<keel::usize>(s)].val : Value::none();
}

Value NkDictPayload::getRequired(const Value &key) const
{
    if (!storage)
        throw Error(keel::format("Key '{}' not found in dict", nkFormatValue(key, true)),
                    0, 0, "", "", "nk:key_not_found");
    const keel::i32 s = storage->findSlot(key, nkHashValue(key));
    if (s < 0)
        throw Error(keel::format("Key '{}' not found in dict", nkFormatValue(key, true)),
                    0, 0, "", "", "nk:key_not_found");
    return storage->entries[keel::as<keel::usize>(s)].val;
}

void NkDictPayload::set(const Value &key, const Value &val, keel::Allocator *alloc)
{
    const keel::u64 h = nkHashValue(key);
    const keel::i32 s = storage->findSlot(key, h);
    if (s >= 0) {
        detach(alloc);
        storage->entries[keel::as<keel::usize>(s)].val = val;
        return;
    }
    if (storage->borrowPinCount > 0u)
        throw Error("Cannot insert new key into dict while an element is borrowed via '&'",
                    0, 0, "", "", "nk:pinned_container_mutation");
    detach(alloc);
    const keel::u32 idx = keel::as<keel::u32>(storage->entries.size());
    storage->entries.push_back(NkDictEntry{key, val, h, true});
    ++storage->liveCount;
    if (auto *b = storage->buckets.get(h)) b->push_back(idx);
    else {
        keel::SmallArray<keel::u32, 2> nb;
        nb.push_back(idx);
        storage->buckets.put(h, keel::move(nb));
    }
}

bool NkDictPayload::remove(const Value &key, keel::Allocator *alloc)
{
    if (storage->borrowPinCount > 0u)
        throw Error("Cannot remove key from dict while an element is borrowed via '&'",
                    0, 0, "", "", "nk:pinned_container_mutation");
    const keel::u64 h = nkHashValue(key);
    const keel::i32 s = storage->findSlot(key, h);
    if (s < 0) return false;
    detach(alloc);
    storage->entries[keel::as<keel::usize>(s)].alive = false;
    storage->entries[keel::as<keel::usize>(s)].key = Value();
    storage->entries[keel::as<keel::usize>(s)].val = Value();
    storage->rebuildBuckets();
    return true;
}

void NkDictPayload::clear(keel::Allocator *alloc)
{
    if (storage->borrowPinCount > 0u)
        throw Error("Cannot clear dict while an element is borrowed via '&'",
                    0, 0, "", "", "nk:pinned_container_mutation");
    detach(alloc);
    storage->entries.clear();
    storage->buckets.clear();
    storage->liveCount = 0u;
}

Value NkDictPayload::keys(keel::Allocator *alloc) const
{
    keel::Array<Value> out;
    if (storage) {
        out.reserve(storage->liveCount);
        for (const auto &e : storage->entries) if (e.alive) out.push_back(e.key);
    }
    return makeNkList(storage ? storage->keyType : kNkTypeAny, keel::move(out), alloc);
}

Value NkDictPayload::values(keel::Allocator *alloc) const
{
    keel::Array<Value> out;
    if (storage) {
        out.reserve(storage->liveCount);
        for (const auto &e : storage->entries) if (e.alive) out.push_back(e.val);
    }
    return makeNkList(storage ? storage->valType : kNkTypeAny, keel::move(out), alloc);
}

Value makeNkDict(NkTypeId keyType, NkTypeId valType, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto st = keel::make_arc_in<NkDictStorage>(a);
    st->keyType = keyType;
    st->valType = valType;
    auto p = keel::make_arc_in<NkDictPayload>(a);
    p->storage = keel::move(st);
    return wrapNkCol("__nk_dict", keel::move(p), false, a);
}

// ── NkBoxedMatPayload ────────────────────────────────────────────────────
keel::usize NkBoxedMatPayload::numel() const noexcept
{
    keel::usize n = 1u;
    for (keel::usize d : dims) n *= d;
    return dims.empty() ? 0u : n;
}

keel::usize NkBoxedMatPayload::dim(keel::usize axis0) const noexcept
{
    return (axis0 < dims.size()) ? dims[axis0] : 1u;
}

keel::Arc<NativePayload> NkBoxedMatPayload::clone(keel::Allocator *alloc) const
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto cp = keel::make_arc_in<NkBoxedMatPayload>(a);
    cp->elemType = elemType;
    cp->elemTypeName = elemTypeName.clone(a);
    for (keel::usize d : dims) cp->dims.push_back(d);
    cp->nkRank = nkRank;
    if (buf && buf->borrowPinCount > 0u) {
        auto fresh = keel::make_arc_in<NkElemBuffer>(a);
        fresh->elems.reserve(buf->elems.size());
        for (const auto &e : buf->elems) fresh->elems.push_back(e);
        cp->buf = keel::move(fresh);
    } else {
        cp->buf = buf;
    }
    return cp;
}

keel::String NkBoxedMatPayload::formatDisplay(keel::Allocator * /*alloc*/) const
{
    return keel::format("mat<{}>({} elements)", elemTypeName, numel());
}

void NkBoxedMatPayload::detach(keel::Allocator *alloc)
{
    if (!buf || buf.use_count() <= 1u) return;
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto fresh = keel::make_arc_in<NkElemBuffer>(a);
    fresh->elems.reserve(buf->elems.size());
    for (const auto &e : buf->elems) fresh->elems.push_back(e);
    buf = keel::move(fresh);
}

Value makeNkBoxedMat(NkTypeId elemType, keel::StringRef elemName,
                     keel::ArrayRef<keel::usize> dims, keel::u8 nkRank,
                     keel::Array<Value> elems, keel::Allocator *alloc)
{
    keel::Allocator *a = alloc ? alloc : keel::default_allocator();
    auto b = keel::make_arc_in<NkElemBuffer>(a);
    b->elems = keel::move(elems);
    auto p = keel::make_arc_in<NkBoxedMatPayload>(a);
    p->elemType = elemType;
    p->elemTypeName = keel::String::from(elemName, a);
    for (keel::usize d : dims) p->dims.push_back(d);
    p->nkRank = (nkRank >= 2u) ? nkRank : 2u;
    p->buf = keel::move(b);
    return wrapNkCol("__nk_mat", keel::move(p), false, a);
}

} // namespace numkit
