// src/engine/nk_vm_ffi.hpp
// Runtime use("ffi") payloads (Lib, Ptr, CPtr, BoundFn, Callback) retaining Arc<DynLib>.
#pragma once

#include <keel/dynlib.h>
#include <keel/sync.h>
#include "common/nk_payloads.hpp"
#include "engine/nk_ffi_abi.hpp"

namespace numkit {

struct NkDynLibHolder
{
    keel::Mutex mtx;
    keel::DynLib lib;
    bool open = false;
    keel::String path;
};

struct NkFfiLibPayload final : NkBasePayload
{
    keel::Arc<NkDynLibHolder> holder;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::FfiLib; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "ffi.Lib"; }
};

struct NkFfiPtrPayload final : NkBasePayload
{
    void *ptr = nullptr;
    NkTypeId pointeeTy = kNkTypeInvalid;
    bool isConst = false;
    Value keepAliveVal;
    keel::String keepAliveStr;
    keel::Array<keel::u8> tempBytes;
    bool hasStructWriteBack = false;
    NkTypeId structElemTy = kNkTypeInvalid;
    keel::Arc<NkElemBuffer> writeBackBuf;
    keel::Arc<NkFfiStructLayout> writeBackLayout;

    void syncWriteBack(const NkTypePool *pool) const;
    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::FfiPtr; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "ffi.Ptr"; }
    [[nodiscard]] keel::String formatDisplay(keel::Allocator *alloc = nullptr) const override;
};

struct NkFfiBoundFnPayload final : NkBasePayload
{
    keel::Arc<NkDynLibHolder> libHolder;
    void *fnPtr = nullptr;
    keel::String symbol;
    keel::Arc<NkFfiSignature> sig;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::FfiBoundFn; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "ffi.BoundFn"; }
};

struct NkFfiCallbackState
{
    keel::u32 slotIndex = 0xFFFFFFFFu;
    void *codePtr = nullptr;
    keel::Atomic<bool> closed{false};
    void close() noexcept;
    ~NkFfiCallbackState() noexcept { close(); }
};

struct NkFfiCallbackPayload final : NkBasePayload
{
    NkTypeId fnTypeId = kNkTypeInvalid;
    keel::Arc<NkFfiCallbackState> state;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::FfiCallback; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "ffi.Callback"; }
};

[[nodiscard]] Value makeNkFfiPtr(void *ptr, NkTypeId pointeeTy = kNkTypeInvalid, bool isConst = false);
[[nodiscard]] bool nkFfiExtractPtr(const Value &v, void *&outPtr) noexcept;
[[nodiscard]] bool nkFfiPtrEqual(const Value &a, const Value &b) noexcept;
[[nodiscard]] bool nkIsHeapDense(const Value &v) noexcept;
[[nodiscard]] bool nkDenseNeedsFfiCopy(const Value &v) noexcept;
void nkDetachDenseValue(Value &v);

} // namespace numkit
