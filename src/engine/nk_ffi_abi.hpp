// src/engine/nk_ffi_abi.hpp
// Cross-platform C-ABI layout calculator, native call trampoline, and callback slots (no libffi / no RWX).
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/function.h>
#include <keel/smart_ptr.h>
#include <numkit/engine/nk_sema_types.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

enum class NkFfiArgKind : keel::u8 {
    Void, Bool, I8, I16, I32, I64, U8, U16, U32, U64,
    F32, F64, C32, C64, Ptr, Callback, PodStruct, FixedMat,
};

struct NkFfiStructFieldLayout
{
    keel::String name;
    NkTypeId typeId = kNkTypeInvalid;
    NkFfiArgKind kind = NkFfiArgKind::Void;
    keel::usize offset = 0u;
    keel::usize size = 0u;
    keel::usize align = 1u;
    NkTypeId elemTypeId = kNkTypeInvalid;
    NkFfiArgKind elemKind = NkFfiArgKind::Void;
    keel::usize elemCount = 0u;
    keel::usize elemSize = 0u;
    keel::SmallArray<keel::usize, 4> matDims;
};

struct NkFfiStructLayout
{
    NkTypeId typeId = kNkTypeInvalid;
    keel::usize size = 0u;
    keel::usize align = 1u;
    keel::Array<NkFfiStructFieldLayout> fields;
};

struct NkFfiTypeDesc
{
    NkFfiArgKind kind = NkFfiArgKind::Void;
    NkTypeId typeId = kNkTypeInvalid;
    keel::usize size = 0u;
    keel::usize align = 1u;
    keel::Arc<NkFfiStructLayout> structLayout;
    keel::Arc<struct NkFfiSignature> cbSig;
    NkTypeId elemTypeId = kNkTypeInvalid;
    NkFfiArgKind elemKind = NkFfiArgKind::Void;
    keel::usize elemCount = 0u;
    keel::usize elemSize = 0u;
    keel::SmallArray<keel::usize, 4> matDims;
};

struct NkFfiSignature
{
    NkTypeId fnTypeId = kNkTypeInvalid;
    NkFfiTypeDesc ret;
    keel::Array<NkFfiTypeDesc> params;
};

using NkFfiCallbackInvoker = keel::Function<Value(keel::ArrayRef<Value>)>;

[[nodiscard]] NkFfiStructLayout nkComputeFfiStructLayout(const NkTypePool &pool, NkTypeId structTy);
[[nodiscard]] keel::Arc<NkFfiSignature> nkBuildFfiSignature(const NkTypePool &pool, NkTypeId fnTy);

void nkPackPodStruct(const NkTypePool &pool, const NkFfiStructLayout &layout,
                     const Value &val, keel::u8 *dst);
[[nodiscard]] Value nkUnpackPodStruct(const NkTypePool &pool, const NkFfiStructLayout &layout,
                                      const keel::u8 *src);

[[nodiscard]] Value nkFfiCallNative(const NkFfiSignature &sig, void *fnPtr,
                                    keel::ArrayRef<Value> args, const NkTypePool &pool);

struct NkFfiCallbackSlot
{
    keel::u32 index = 0xFFFFFFFFu;
    void *codePtr = nullptr;
};

[[nodiscard]] NkFfiCallbackSlot nkFfiAllocCallbackSlot(keel::Arc<NkFfiSignature> sig,
                                                       const NkTypePool *pool,
                                                       NkFfiCallbackInvoker invoker);
void nkFfiReleaseCallbackSlot(keel::u32 slotIndex) noexcept;

// Internal helpers shared with nk_ffi_abi_sysv64.cpp
void nkFfiWriteScalarBytes(NkFfiArgKind k, const Value &v, keel::u8 *dst);
[[nodiscard]] Value nkFfiReadScalarBytes(const NkFfiTypeDesc &d, const keel::u8 *src, const NkTypePool &pool);
[[nodiscard]] Value nkFfiCallSysV64(const NkFfiSignature &sig, void *fnPtr,
                                    keel::ArrayRef<Value> args, const NkTypePool &pool);
[[nodiscard]] NkFfiCallbackSlot nkFfiAllocSysV64Callback(keel::Arc<NkFfiSignature> sig,
                                                         const NkTypePool *pool,
                                                         NkFfiCallbackInvoker invoker);
void nkFfiReleaseSysV64Callback(keel::u32 slotIndex) noexcept;

} // namespace numkit
