// src/common/nk_payloads.hpp
// Runtime NativePayload representations for .nk types stored inside numkit::Value.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/small_array.h>
#include <keel/smart_ptr.h>
#include <keel/hash_map.h>
#include <keel/io.h>
#include <keel/string.h>
#include <numkit/engine/nk_sema_types.hpp>
#include <numkit/engine/types.hpp>
#include <numkit/sys/vfs.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

enum class NkPayloadTag : keel::u8 {
    Struct, Enum, ErrorVal, Range, List, Dict, Box, Iter, Closure, BoxedMat, IoFile, UiCanvas,
    TaskHandle, TaskChannel, TaskMutex, FfiLib, FfiPtr, FfiBoundFn, FfiCallback,
};

struct NkBasePayload : NativePayload
{
    [[nodiscard]] virtual NkPayloadTag nkTag() const noexcept = 0;
};

[[nodiscard]] const NkBasePayload *nkTryPayload(const Value &v) noexcept;
[[nodiscard]] NkBasePayload *nkTryPayloadMut(Value &v) noexcept;
[[nodiscard]] NkPayloadTag nkPayloadTag(const Value &v, bool &ok) noexcept;

// ── Struct (COW value semantics) ─────────────────────────────────────────
struct NkStructStorage
{
    keel::Array<Value> fields;
    keel::u32 borrowPinCount = 0u;
};

struct NkStructPayload final : NkBasePayload
{
    NkTypeId typeId = kNkTypeInvalid;
    keel::String structName;
    keel::Arc<const keel::Array<keel::String>> fieldNames;
    keel::Arc<NkStructStorage> storage;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Struct; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return structName.as_ref(); }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
    void detach(keel::Allocator *alloc = nullptr);
    [[nodiscard]] keel::i32 findFieldIndex(keel::StringRef name) const noexcept;
    [[nodiscard]] Value getField(keel::StringRef name) const;
    void setField(keel::StringRef name, const Value &val, keel::Allocator *alloc = nullptr);
};

[[nodiscard]] Value makeNkStruct(NkTypeId typeId, keel::StringRef name,
                                 keel::Arc<const keel::Array<keel::String>> fieldNames,
                                 keel::Array<Value> fields, keel::Allocator *alloc = nullptr);

// ── Enum<IntType> (immutable value) ──────────────────────────────────────
struct NkEnumPayload final : NkBasePayload
{
    NkTypeId typeId = kNkTypeInvalid;
    keel::String enumName;
    keel::String variantName;
    NkTypeId underlyingIntType = kNkTypeI32;
    keel::i64 signedVal = 0;
    keel::u64 unsignedBits = 0ULL;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Enum; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return enumName.as_ref(); }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] Value underlyingValue() const;
};

[[nodiscard]] Value makeNkEnum(NkTypeId typeId, keel::StringRef enumName, keel::StringRef variantName,
                               NkTypeId intType, keel::i64 sVal, keel::u64 uBits, keel::Allocator *alloc = nullptr);

// ── Error struct (value) ─────────────────────────────────────────────────
struct NkErrorPayload final : NkBasePayload
{
    keel::String id;
    keel::String message;
    keel::String file;
    keel::i64 line = 0;
    Value stackList;
    bool isCancelSignal = false;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::ErrorVal; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "Error"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
};

[[nodiscard]] Value makeNkErrorValue(const Error &err, keel::ArrayRef<CallStackFrame> stack,
                                     bool isCancel = false, keel::Allocator *alloc = nullptr);
[[nodiscard]] Error nkErrorValueToException(const Value &errVal);

// ── Range<i64 | f64> (lazy 24-byte semantics) ────────────────────────────
struct NkRangePayload final : NkBasePayload
{
    bool isFloat = false;
    keel::i64 iStart = 0, iStep = 1, iStop = -1;
    keel::f64 fStart = 0.0, fStep = 1.0, fStop = -1.0;
    keel::i64 len = 0;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Range; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "range"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] Value at1Based(keel::i64 k) const;
    [[nodiscard]] Value sliceByRange(const NkRangePayload &sub, keel::Allocator *alloc = nullptr) const;
    [[nodiscard]] Value toMat(keel::Allocator *alloc = nullptr) const;
};

[[nodiscard]] Value makeNkIntRange(keel::i64 start, keel::i64 step, keel::i64 stop, keel::Allocator *alloc = nullptr);
[[nodiscard]] Value makeNkFloatRange(keel::f64 start, keel::f64 step, keel::f64 stop, keel::Allocator *alloc = nullptr);

// ── List<T> (COW 1D array with borrowPinCount) ───────────────────────────
struct NkListStorage
{
    NkTypeId elemType = kNkTypeAny;
    keel::Array<Value> items;
    keel::u32 borrowPinCount = 0u;
};

struct NkListPayload final : NkBasePayload
{
    keel::Arc<NkListStorage> storage;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::List; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "list"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
    void detach(keel::Allocator *alloc = nullptr);
    void ensureUnpinned(keel::StringRef op) const;
    void push(const Value &v, keel::Allocator *alloc = nullptr);
    Value pop(keel::Allocator *alloc = nullptr);
    void insert(keel::i64 idx1, const Value &v, keel::Allocator *alloc = nullptr);
    Value removeAt(keel::i64 idx1, keel::Allocator *alloc = nullptr);
    void swap(keel::i64 i1, keel::i64 j1, keel::Allocator *alloc = nullptr);
    void clear(keel::Allocator *alloc = nullptr);
};

[[nodiscard]] Value makeNkList(NkTypeId elemType, keel::Array<Value> items, keel::Allocator *alloc = nullptr);

// ── Dict<K, V> (COW insertion-ordered map with borrowPinCount) ───────────
struct NkDictEntry
{
    Value key;
    Value val;
    keel::u64 hash = 0ULL;
    bool alive = false;
};

struct NkDictStorage
{
    NkTypeId keyType = kNkTypeAny;
    NkTypeId valType = kNkTypeAny;
    keel::u32 borrowPinCount = 0u;
    keel::usize liveCount = 0u;
    keel::Array<NkDictEntry> entries;
    keel::HashMap<keel::u64, keel::SmallArray<keel::u32, 2>> buckets;

    [[nodiscard]] keel::i32 findSlot(const Value &key, keel::u64 h) const;
    void rebuildBuckets();
};

struct NkDictPayload final : NkBasePayload
{
    keel::Arc<NkDictStorage> storage;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Dict; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "dict"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
    void detach(keel::Allocator *alloc = nullptr);
    [[nodiscard]] bool has(const Value &key) const;
    [[nodiscard]] Value getOpt(const Value &key) const;
    [[nodiscard]] Value getRequired(const Value &key) const;
    void set(const Value &key, const Value &val, keel::Allocator *alloc = nullptr);
    bool remove(const Value &key, keel::Allocator *alloc = nullptr);
    void clear(keel::Allocator *alloc = nullptr);
    [[nodiscard]] Value keys(keel::Allocator *alloc = nullptr) const;
    [[nodiscard]] Value values(keel::Allocator *alloc = nullptr) const;
};

[[nodiscard]] Value makeNkDict(NkTypeId keyType, NkTypeId valType, keel::Allocator *alloc = nullptr);

// ── Box<T> (single-threaded shared mutable cell) ─────────────────────────
struct NkBoxCell
{
    Value value;
    keel::u32 borrowPinCount = 0u;
};

struct NkBoxPayload final : NkBasePayload
{
    NkTypeId innerType = kNkTypeAny;
    keel::Arc<NkBoxCell> cell;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Box; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "box"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
};

[[nodiscard]] Value makeNkBox(NkTypeId innerType, const Value &initial, keel::Allocator *alloc = nullptr);

// ── BoxedMat (mat<Struct>, mat<any>, mat<mat<T>>, ...) ───────────────────
struct NkElemBuffer
{
    keel::Array<Value> elems;
    keel::u32 borrowPinCount = 0u;
};

struct NkBoxedMatPayload final : NkBasePayload
{
    NkTypeId elemType = kNkTypeAny;
    keel::String elemTypeName;
    keel::SmallArray<keel::usize, 4> dims;
    keel::u8 nkRank = 2u;
    keel::Arc<NkElemBuffer> buf;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::BoxedMat; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "nk_mat"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
    void detach(keel::Allocator *alloc = nullptr);
    [[nodiscard]] keel::usize numel() const noexcept;
    [[nodiscard]] keel::usize dim(keel::usize axis0) const noexcept;
};

[[nodiscard]] Value makeNkBoxedMat(NkTypeId elemType, keel::StringRef elemName,
                                   keel::ArrayRef<keel::usize> dims, keel::u8 nkRank,
                                   keel::Array<Value> elems, keel::Allocator *alloc = nullptr);

// ── Iter<T> (single-pass shared cursor) ──────────────────────────────────
enum class NkIterKind : keel::u8 {
    Range, List, Mat1D, MatCol, MatRow, MatSlice, Utf8Chars, Utf8CharIndices, FileLines,
};

struct NkIterCursor
{
    NkIterKind kind = NkIterKind::Range;
    Value source;
    keel::i64 pos = 0;
    keel::i64 total = 0;
    keel::usize sliceDim = 1u;
    keel::usize bytePos = 0u;
    keel::String text;
    [[nodiscard]] Value next(keel::Allocator *alloc = nullptr);
};

struct NkIterPayload final : NkBasePayload
{
    NkTypeId elemType = kNkTypeAny;
    keel::Arc<NkIterCursor> cursor;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Iter; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "iter"; }
};

[[nodiscard]] Value makeNkIter(NkTypeId elemType, keel::Arc<NkIterCursor> cursor, keel::Allocator *alloc = nullptr);

// ── Closure / first-class .nk fn value ───────────────────────────────────
struct NkCaptureSlot { Value value; };

struct NkClosurePayload final : NkBasePayload
{
    keel::u32 chunkId = kNkInvalidId;
    NkTypeId fnTypeId = kNkTypeInvalid;
    keel::String debugName;
    keel::Array<keel::Arc<NkCaptureSlot>> captures;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Closure; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "fn"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
};

[[nodiscard]] Value makeNkClosure(keel::u32 chunkId, NkTypeId fnTypeId, keel::StringRef name,
                                  keel::Array<keel::Arc<NkCaptureSlot>> captures, keel::Allocator *alloc = nullptr);

// ── io.File handle ───────────────────────────────────────────────────────
struct NkIoFileState
{
    bool isOpen = false;
    bool writable = false;
    bool binary = false;
    bool appendMode = false;
    bool dirty = false;
    sys::VirtualFS *vfs = nullptr;
    keel::String path;
    keel::String mode;
    keel::String readBuf;
    keel::usize readPos = 0u;
    keel::String writeBuf;
    void flushToDisk();
    void close();
};

struct NkIoFilePayload final : NkBasePayload
{
    keel::Arc<NkIoFileState> file;
    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::IoFile; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "io.File"; }
};

[[nodiscard]] Value makeNkIoFile(keel::Arc<NkIoFileState> st, keel::Allocator *alloc = nullptr);

// ── Shared hashing & structural equality helpers ─────────────────────────
[[nodiscard]] keel::u64 nkHashValue(const Value &v);
[[nodiscard]] bool nkValuesEqualScalar(const Value &a, const Value &b);
[[nodiscard]] bool nkValuesEqualNaN(const Value &a, const Value &b);
[[nodiscard]] keel::String nkFormatValue(const Value &v, bool debugRepr = false);
[[nodiscard]] keel::i64 nkRequireI64Index(const Value &v, keel::StringRef ctx);

// ── Typed Value element/scalar helpers (nk_value_helpers.cpp) ────────────
[[nodiscard]] Dims nkMakeDims(keel::ArrayRef<keel::usize> shape) noexcept;
[[nodiscard]] keel::usize nkDim(const Dims &d, keel::usize axis0) noexcept;
[[nodiscard]] bool nkIsDouble(const Value &v) noexcept;
[[nodiscard]] bool nkIsSingle(const Value &v) noexcept;
[[nodiscard]] keel::f64 nkReadF64(const Value &v);
[[nodiscard]] keel::f32 nkReadF32(const Value &v);
[[nodiscard]] keel::c64 nkReadC64(const Value &v);
[[nodiscard]] keel::c32 nkReadC32(const Value &v);
[[nodiscard]] keel::i64 nkReadI64(const Value &v);
[[nodiscard]] keel::u64 nkReadU64(const Value &v);
[[nodiscard]] Value nkMakeStr(keel::StringRef s, keel::Allocator *alloc = nullptr);
[[nodiscard]] Value nkGetElem(const Value &v, keel::usize i);
void nkSetElem(Value &v, keel::usize i, const Value &elem);
void nkWritePinnedElem(void *rawBuf, ValueType vt, keel::usize i, const Value &elem);

} // namespace numkit
