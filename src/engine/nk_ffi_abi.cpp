// src/engine/nk_ffi_abi.cpp
// Cross-platform C-ABI layout calculation, call marshaller, and 64-slot callback dispatcher.
#include "engine/nk_ffi_abi.hpp"
#include "engine/nk_vm_ffi.hpp"

#include <keel/format.h>
#include <keel/sync.h>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

constexpr keel::usize kMaxCbSlots = 64u;

struct CbSlotEntry
{
    bool inUse = false;
    const NkTypePool *pool = nullptr;
    keel::Arc<NkFfiSignature> sig;
    keel::Arc<NkFfiCallbackInvoker> invoker;
};

keel::Mutex &cbMutex() noexcept
{
    static keel::Mutex m;
    return m;
}

CbSlotEntry (&cbSlots())[kMaxCbSlots]
{
    static CbSlotEntry s[kMaxCbSlots];
    return s;
}

keel::usize alignUp(keel::usize v, keel::usize a) noexcept
{
    return (a <= 1u) ? v : ((v + a - 1u) & ~(a - 1u));
}

NkFfiTypeDesc buildTypeDesc(const NkTypePool &pool, NkTypeId ty)
{
    NkFfiTypeDesc d;
    d.typeId = ty;
    const NkSemType &t = pool.get(ty);
    switch (t.kind) {
    case NkSemTypeKind::Void: d.kind = NkFfiArgKind::Void; d.size = 0u; d.align = 1u; return d;
    case NkSemTypeKind::Bool: d.kind = NkFfiArgKind::Bool; d.size = 1u; d.align = 1u; return d;
    case NkSemTypeKind::I8:   d.kind = NkFfiArgKind::I8;   d.size = 1u; d.align = 1u; return d;
    case NkSemTypeKind::U8:   d.kind = NkFfiArgKind::U8;   d.size = 1u; d.align = 1u; return d;
    case NkSemTypeKind::I16:  d.kind = NkFfiArgKind::I16;  d.size = 2u; d.align = 2u; return d;
    case NkSemTypeKind::U16:  d.kind = NkFfiArgKind::U16;  d.size = 2u; d.align = 2u; return d;
    case NkSemTypeKind::I32:  d.kind = NkFfiArgKind::I32;  d.size = 4u; d.align = 4u; return d;
    case NkSemTypeKind::U32:  d.kind = NkFfiArgKind::U32;  d.size = 4u; d.align = 4u; return d;
    case NkSemTypeKind::I64:  d.kind = NkFfiArgKind::I64;  d.size = 8u; d.align = 8u; return d;
    case NkSemTypeKind::U64:  d.kind = NkFfiArgKind::U64;  d.size = 8u; d.align = 8u; return d;
    case NkSemTypeKind::F32:  d.kind = NkFfiArgKind::F32;  d.size = 4u; d.align = 4u; return d;
    case NkSemTypeKind::F64:  d.kind = NkFfiArgKind::F64;  d.size = 8u; d.align = 8u; return d;
    case NkSemTypeKind::C32:  d.kind = NkFfiArgKind::C32;  d.size = 8u; d.align = 4u; return d;
    case NkSemTypeKind::C64:  d.kind = NkFfiArgKind::C64;  d.size = 16u; d.align = 8u; return d;
    case NkSemTypeKind::Enum: return buildTypeDesc(pool, pool.enumInfo(t.defIdx).underlyingIntType);
    case NkSemTypeKind::ExtHandle:
        if (t.handleTag.as_ref() == "ffi.Callback" && !t.typeArgs.empty()) {
            d.kind = NkFfiArgKind::Callback;
            d.size = sizeof(void *);
            d.align = alignof(void *);
            d.cbSig = nkBuildFfiSignature(pool, t.typeArgs[0]);
            return d;
        }
        d.kind = NkFfiArgKind::Ptr;
        d.size = sizeof(void *);
        d.align = alignof(void *);
        return d;
    case NkSemTypeKind::Fn:
        d.kind = NkFfiArgKind::Callback;
        d.size = sizeof(void *);
        d.align = alignof(void *);
        d.cbSig = nkBuildFfiSignature(pool, ty);
        return d;
    case NkSemTypeKind::Mat: {
        if (!pool.isCAbiCompatible(ty))
            throw Error(keel::format("Type '{}' is not C-ABI compatible", pool.format(ty)),
                        0, 0, "", "", "nk:not_c_abi");
        const NkFfiTypeDesc ed = buildTypeDesc(pool, t.elemType);
        keel::usize count = 1u;
        for (const auto &dm : t.dims) {
            d.matDims.push_back(keel::as<keel::usize>(dm.fixedVal));
            count *= keel::as<keel::usize>(dm.fixedVal);
        }
        d.kind = NkFfiArgKind::FixedMat;
        d.elemTypeId = t.elemType;
        d.elemKind = ed.kind;
        d.elemCount = count;
        d.elemSize = ed.size;
        d.size = count * ed.size;
        d.align = ed.align;
        return d;
    }
    case NkSemTypeKind::Struct: {
        d.kind = NkFfiArgKind::PodStruct;
        auto lay = keel::make_arc<NkFfiStructLayout>(nkComputeFfiStructLayout(pool, ty));
        d.size = lay->size;
        d.align = lay->align;
        d.structLayout = keel::move(lay);
        return d;
    }
    default:
        throw Error(keel::format("Type '{}' is not C-ABI compatible", pool.format(ty)),
                    0, 0, "", "", "nk:not_c_abi");
    }
}

void writeScalarBytes(NkFfiArgKind k, const Value &v, keel::u8 *dst)
{
    switch (k) {
    case NkFfiArgKind::Bool: { const keel::u8 b = v.toBool() ? 1u : 0u; keel::mem_copy(dst, &b, 1u); break; }
    case NkFfiArgKind::I8:   { const keel::i8 x = keel::as<keel::i8>(nkReadI64(v)); keel::mem_copy(dst, &x, 1u); break; }
    case NkFfiArgKind::U8:   { const keel::u8 x = keel::as<keel::u8>(nkReadU64(v)); keel::mem_copy(dst, &x, 1u); break; }
    case NkFfiArgKind::I16:  { const keel::i16 x = keel::as<keel::i16>(nkReadI64(v)); keel::mem_copy(dst, &x, 2u); break; }
    case NkFfiArgKind::U16:  { const keel::u16 x = keel::as<keel::u16>(nkReadU64(v)); keel::mem_copy(dst, &x, 2u); break; }
    case NkFfiArgKind::I32:  { const keel::i32 x = keel::as<keel::i32>(nkReadI64(v)); keel::mem_copy(dst, &x, 4u); break; }
    case NkFfiArgKind::U32:  { const keel::u32 x = keel::as<keel::u32>(nkReadU64(v)); keel::mem_copy(dst, &x, 4u); break; }
    case NkFfiArgKind::I64:  { const keel::i64 x = nkReadI64(v); keel::mem_copy(dst, &x, 8u); break; }
    case NkFfiArgKind::U64:  { const keel::u64 x = nkReadU64(v); keel::mem_copy(dst, &x, 8u); break; }
    case NkFfiArgKind::F32:  { const keel::f32 x = nkReadF32(v); keel::mem_copy(dst, &x, 4u); break; }
    case NkFfiArgKind::F64:  { const keel::f64 x = nkReadF64(v); keel::mem_copy(dst, &x, 8u); break; }
    case NkFfiArgKind::C32:  { const keel::c32 x = nkReadC32(v); keel::mem_copy(dst, &x, 8u); break; }
    case NkFfiArgKind::C64:  { const keel::c64 x = nkReadC64(v); keel::mem_copy(dst, &x, 16u); break; }
    case NkFfiArgKind::Ptr:
    case NkFfiArgKind::Callback: {
        void *p = nullptr;
        if (!nkFfiExtractPtr(v, p)) {
            if (const auto *bp = nkTryPayload(v); bp && bp->nkTag() == NkPayloadTag::FfiCallback) {
                const auto *cb = static_cast<const NkFfiCallbackPayload *>(bp);
                p = (cb->state && !cb->state->closed.load(keel::MemoryOrder::Acquire)) ? cb->state->codePtr : nullptr;
            }
        }
        keel::mem_copy(dst, &p, sizeof(void *));
        break;
    }
    default: break;
    }
}

Value readScalarBytes(const NkFfiTypeDesc &d, const keel::u8 *src, const NkTypePool &pool)
{
    switch (d.kind) {
    case NkFfiArgKind::Void: return Value::none();
    case NkFfiArgKind::Bool: { keel::u8 b = 0u; keel::mem_copy(&b, src, 1u); return Value::logicalScalar(b != 0u); }
    case NkFfiArgKind::I8:   { keel::i8 x = 0; keel::mem_copy(&x, src, 1u); return Value::intScalar(x); }
    case NkFfiArgKind::U8:   { keel::u8 x = 0u; keel::mem_copy(&x, src, 1u); return Value::intScalar(x); }
    case NkFfiArgKind::I16:  { keel::i16 x = 0; keel::mem_copy(&x, src, 2u); return Value::intScalar(x); }
    case NkFfiArgKind::U16:  { keel::u16 x = 0u; keel::mem_copy(&x, src, 2u); return Value::intScalar(x); }
    case NkFfiArgKind::I32:  { keel::i32 x = 0; keel::mem_copy(&x, src, 4u); return Value::intScalar(x); }
    case NkFfiArgKind::U32:  { keel::u32 x = 0u; keel::mem_copy(&x, src, 4u); return Value::intScalar(x); }
    case NkFfiArgKind::I64:  { keel::i64 x = 0; keel::mem_copy(&x, src, 8u); return Value::intScalar(x); }
    case NkFfiArgKind::U64:  { keel::u64 x = 0u; keel::mem_copy(&x, src, 8u); return Value::intScalar(x); }
    case NkFfiArgKind::F32:  { keel::f32 x = 0.0f; keel::mem_copy(&x, src, 4u); return Value::singleScalar(x); }
    case NkFfiArgKind::F64:  { keel::f64 x = 0.0; keel::mem_copy(&x, src, 8u); return Value::scalar(x); }
    case NkFfiArgKind::C32:  { keel::c32 x{0.0f, 0.0f}; keel::mem_copy(&x, src, 8u); return Value::complexSingleScalar(x.re, x.im); }
    case NkFfiArgKind::C64:  { keel::c64 x{0.0, 0.0}; keel::mem_copy(&x, src, 16u); return Value::complexScalar(x.re, x.im); }
    case NkFfiArgKind::Ptr:  { void *p = nullptr; keel::mem_copy(&p, src, sizeof(void *)); return makeNkFfiPtr(p); }
    case NkFfiArgKind::PodStruct:
        if (d.structLayout) return nkUnpackPodStruct(pool, *d.structLayout, src);
        return Value::none();
    default: return Value::none();
    }
}

keel::u64 packToU64(const NkFfiTypeDesc &d, const Value &v)
{
    keel::u64 bits = 0ULL;
    writeScalarBytes(d.kind, v, reinterpret_cast<keel::u8 *>(&bits));
    return bits;
}

keel::f64 packToXmm64(const NkFfiTypeDesc &d, const Value &v)
{
    keel::u64 bits = 0ULL;
    writeScalarBytes(d.kind, v, reinterpret_cast<keel::u8 *>(&bits));
    keel::f64 out = 0.0;
    keel::mem_copy(&out, &bits, 8u);
    return out;
}

Value unpackFromRegs(const NkFfiTypeDesc &d, keel::u64 gpr, keel::f64 xmm, const NkTypePool &pool)
{
    keel::u64 bits = (d.kind == NkFfiArgKind::F32 || d.kind == NkFfiArgKind::F64)
        ? [&]() { keel::u64 b = 0ULL; keel::mem_copy(&b, &xmm, 8u); return b; }()
        : gpr;
    return readScalarBytes(d, reinterpret_cast<const keel::u8 *>(&bits), pool);
}

bool isWin64Indirect(const NkFfiTypeDesc &d) noexcept
{
    if (d.kind == NkFfiArgKind::C64) return true;
    if (d.kind == NkFfiArgKind::PodStruct) {
        return d.size != 1u && d.size != 2u && d.size != 4u && d.size != 8u;
    }
    return false;
}

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))

struct NkWin64AbiFrame
{
    keel::u64 gpr[4];
    keel::f64 xmm[4];
    keel::u64 *stackArgs;
    keel::u64 retGpr;
    keel::f64 retXmm;
};

#  if defined(_MSC_VER) && !defined(__clang__)
extern "C" {
void nk_ffi_win64_call(void *fn, const keel::u64 *gpr4, const keel::f64 *xmm4,
                       const keel::u64 *stackArgs, keel::u64 stackCount,
                       keel::u64 *outRax, keel::f64 *outXmm0);
extern void *const nk_ffi_win64_cb_table[64];
}
#  else
void nk_ffi_win64_call(void *fn, const keel::u64 *gpr4, const keel::f64 *xmm4,
                       const keel::u64 *stackArgs, keel::u64 stackCount,
                       keel::u64 *outRax, keel::f64 *outXmm0)
{
    keel::u64 raxOut = 0ULL;
    keel::f64 xmmOut = 0.0;
    const keel::u64 g0 = gpr4[0], g1 = gpr4[1], g2 = gpr4[2], g3 = gpr4[3];
    const keel::f64 x0 = xmm4[0], x1 = xmm4[1], x2 = xmm4[2], x3 = xmm4[3];
    if (stackCount == 0u) {
        using Fn4 = keel::u64 (*)(keel::u64, keel::u64, keel::u64, keel::u64);
        keel::unused(x0, x1, x2, x3);
        __asm__ volatile(
            "movsd %[x0], %%xmm0\n\t"
            "movsd %[x1], %%xmm1\n\t"
            "movsd %[x2], %%xmm2\n\t"
            "movsd %[x3], %%xmm3\n\t"
            "call *%[fn]\n\t"
            "movsd %%xmm0, %[xo]\n\t"
            : "=a"(raxOut), [xo]"=m"(xmmOut)
            : [fn]"r"(fn), "c"(g0), "d"(g1), "S"(g2), "D"(g3),
              [x0]"m"(x0), [x1]"m"(x1), [x2]"m"(x2), [x3]"m"(x3)
            : "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "memory");
        keel::discard(static_cast<Fn4>(nullptr));
    } else {
        using Fn8 = keel::u64 (*)(keel::u64, keel::u64, keel::u64, keel::u64,
                                  keel::u64, keel::u64, keel::u64, keel::u64);
        keel::u64 s[8] = {};
        for (keel::usize i = 0u; i < keel::min<keel::usize>(stackCount, 8u); ++i) s[i] = stackArgs[i];
        keel::discard(x0, x1, x2, x3, s);
        raxOut = reinterpret_cast<Fn8>(fn)(g0, g1, g2, g3, s[0], s[1], s[2], s[3]);
    }
    if (outRax) *outRax = raxOut;
    if (outXmm0) *outXmm0 = xmmOut;
}
#  endif

extern "C" void nk_ffi_win64_cb_dispatch(keel::u64 slot, void *rawFrame)
{
    auto *fr = static_cast<NkWin64AbiFrame *>(rawFrame);
    if (slot >= kMaxCbSlots || !fr) return;
    keel::Arc<NkFfiSignature> sig;
    const NkTypePool *pool = nullptr;
    keel::Arc<NkFfiCallbackInvoker> inv;
    {
        keel::LockGuard<keel::Mutex> lk(cbMutex());
        auto &e = cbSlots()[slot];
        if (!e.inUse || !e.sig || !e.invoker) return;
        sig = e.sig;
        pool = e.pool;
        inv = e.invoker;
    }
    const bool sret = isWin64Indirect(sig->ret);
    keel::usize pos = sret ? 1u : 0u;
    void *sretPtr = sret ? reinterpret_cast<void *>(fr->gpr[0]) : nullptr;
    auto readArgSlot = [&](keel::usize idx) -> keel::u64 {
        return (idx < 4u) ? fr->gpr[idx] : fr->stackArgs[idx - 4u];
    };
    auto readXmmSlot = [&](keel::usize idx) -> keel::f64 {
        if (idx < 4u) return fr->xmm[idx];
        keel::f64 f = 0.0;
        keel::mem_copy(&f, &fr->stackArgs[idx - 4u], 8u);
        return f;
    };
    keel::Array<Value> args;
    args.reserve(sig->params.size());
    for (const auto &pd : sig->params) {
        if (isWin64Indirect(pd)) {
            const void *p = reinterpret_cast<const void *>(readArgSlot(pos));
            if (pd.kind == NkFfiArgKind::C64) {
                keel::c64 z{0.0, 0.0};
                if (p) keel::mem_copy(&z, p, 16u);
                args.push_back(Value::complexScalar(z.re, z.im));
            } else if (pd.structLayout && p && pool) {
                args.push_back(nkUnpackPodStruct(*pool, *pd.structLayout,
                                                 static_cast<const keel::u8 *>(p)));
            } else {
                args.push_back(Value::none());
            }
        } else if (pd.kind == NkFfiArgKind::F32 || pd.kind == NkFfiArgKind::F64) {
            const keel::f64 xv = readXmmSlot(pos);
            keel::u64 bits = 0ULL;
            keel::mem_copy(&bits, &xv, 8u);
            args.push_back(readScalarBytes(pd, reinterpret_cast<const keel::u8 *>(&bits), *pool));
        } else {
            const keel::u64 gv = readArgSlot(pos);
            args.push_back(readScalarBytes(pd, reinterpret_cast<const keel::u8 *>(&gv), *pool));
        }
        ++pos;
    }
    Value rv = (*inv)(args.as_ref());
    if (sig->ret.kind == NkFfiArgKind::Void) return;
    if (sret && sretPtr) {
        if (sig->ret.kind == NkFfiArgKind::C64) {
            const keel::c64 z = nkReadC64(rv);
            keel::mem_copy(sretPtr, &z, 16u);
        } else if (sig->ret.structLayout && pool) {
            nkPackPodStruct(*pool, *sig->ret.structLayout, rv,
                            static_cast<keel::u8 *>(sretPtr));
        }
        fr->retGpr = reinterpret_cast<keel::u64>(sretPtr);
    } else if (sig->ret.kind == NkFfiArgKind::F32 || sig->ret.kind == NkFfiArgKind::F64) {
        fr->retXmm = packToXmm64(sig->ret, rv);
    } else {
        fr->retGpr = packToU64(sig->ret, rv);
    }
}

#endif

bool mapDenseElemValueType(const NkTypePool &pool, NkTypeId ty, ValueType &outVt) noexcept
{
    switch (pool.get(ty).kind) {
    case NkSemTypeKind::Bool: outVt = ValueType::LOGICAL; return true;
    case NkSemTypeKind::I8:   outVt = ValueType::INT8; return true;
    case NkSemTypeKind::U8:   outVt = ValueType::UINT8; return true;
    case NkSemTypeKind::I16:  outVt = ValueType::INT16; return true;
    case NkSemTypeKind::U16:  outVt = ValueType::UINT16; return true;
    case NkSemTypeKind::I32:  outVt = ValueType::INT32; return true;
    case NkSemTypeKind::U32:  outVt = ValueType::UINT32; return true;
    case NkSemTypeKind::I64:  outVt = ValueType::INT64; return true;
    case NkSemTypeKind::U64:  outVt = ValueType::UINT64; return true;
    case NkSemTypeKind::F32:  outVt = ValueType::SINGLE; return true;
    case NkSemTypeKind::F64:  outVt = ValueType::DOUBLE; return true;
    case NkSemTypeKind::C32:  outVt = ValueType::COMPLEX_SINGLE; return true;
    case NkSemTypeKind::C64:  outVt = ValueType::COMPLEX; return true;
    default: return false;
    }
}

} // namespace

void nkFfiWriteScalarBytes(NkFfiArgKind k, const Value &v, keel::u8 *dst) { writeScalarBytes(k, v, dst); }
Value nkFfiReadScalarBytes(const NkFfiTypeDesc &d, const keel::u8 *src, const NkTypePool &pool) { return readScalarBytes(d, src, pool); }

NkFfiStructLayout nkComputeFfiStructLayout(const NkTypePool &pool, NkTypeId structTy)
{
    NkFfiStructLayout lay;
    lay.typeId = structTy;
    const NkSemType &st = pool.get(structTy);
    if (st.kind != NkSemTypeKind::Struct) return lay;
    const auto &si = pool.structInfo(st.defIdx);
    keel::usize off = 0u;
    keel::usize maxAlign = 1u;
    for (const auto &f : si.fields) {
        const NkFfiTypeDesc fd = buildTypeDesc(pool, f.type);
        off = alignUp(off, fd.align);
        NkFfiStructFieldLayout fl;
        fl.name = f.name.clone();
        fl.typeId = f.type;
        fl.kind = fd.kind;
        fl.offset = off;
        fl.size = fd.size;
        fl.align = fd.align;
        fl.elemTypeId = fd.elemTypeId;
        fl.elemKind = fd.elemKind;
        fl.elemCount = fd.elemCount;
        fl.elemSize = fd.elemSize;
        for (keel::usize d : fd.matDims) fl.matDims.push_back(d);
        lay.fields.push_back(keel::move(fl));
        off += fd.size;
        if (fd.align > maxAlign) maxAlign = fd.align;
    }
    lay.align = maxAlign;
    lay.size = alignUp(off, maxAlign);
    return lay;
}

keel::Arc<NkFfiSignature> nkBuildFfiSignature(const NkTypePool &pool, NkTypeId fnTy)
{
    auto sig = keel::make_arc<NkFfiSignature>();
    sig->fnTypeId = fnTy;
    const NkSemType &ft = pool.get(fnTy);
    if (ft.returnTypes.empty()) sig->ret = buildTypeDesc(pool, kNkTypeVoid);
    else sig->ret = buildTypeDesc(pool, ft.returnTypes[0]);
    for (const auto &p : ft.fnParams) sig->params.push_back(buildTypeDesc(pool, p.type));
    return sig;
}

void nkPackPodStruct(const NkTypePool &pool, const NkFfiStructLayout &layout,
                     const Value &val, keel::u8 *dst)
{
    keel::mem_set(dst, 0u, layout.size);
    const NkBasePayload *bp = nkTryPayload(val);
    if (!bp || bp->nkTag() != NkPayloadTag::Struct) return;
    const auto *sp = static_cast<const NkStructPayload *>(bp);
    for (const auto &fl : layout.fields) {
        const Value fv = sp->getField(fl.name.as_ref());
        if (fl.kind == NkFfiArgKind::PodStruct) {
            const NkFfiStructLayout sub = nkComputeFfiStructLayout(pool, fl.typeId);
            nkPackPodStruct(pool, sub, fv, dst + fl.offset);
        } else if (fl.kind == NkFfiArgKind::FixedMat) {
            const NkBasePayload *fbp = nkTryPayload(fv);
            const auto *bm = (fbp && fbp->nkTag() == NkPayloadTag::BoxedMat)
                ? static_cast<const NkBoxedMatPayload *>(fbp) : nullptr;
            const NkFfiStructLayout subLay = (fl.elemKind == NkFfiArgKind::PodStruct)
                ? nkComputeFfiStructLayout(pool, fl.elemTypeId) : NkFfiStructLayout{};
            for (keel::usize i = 0u; i < fl.elemCount; ++i) {
                Value ev = Value::none();
                if (bm && bm->buf && i < bm->buf->elems.size()) ev = bm->buf->elems[i];
                else if (i < fv.numel()) ev = nkGetElem(fv, i);
                if (fl.elemKind == NkFfiArgKind::PodStruct)
                    nkPackPodStruct(pool, subLay, ev, dst + fl.offset + i * fl.elemSize);
                else
                    writeScalarBytes(fl.elemKind, ev, dst + fl.offset + i * fl.elemSize);
            }
        } else {
            writeScalarBytes(fl.kind, fv, dst + fl.offset);
        }
    }
}

Value nkUnpackPodStruct(const NkTypePool &pool, const NkFfiStructLayout &layout,
                        const keel::u8 *src)
{
    keel::String name = keel::String::from("Struct");
    if (pool.get(layout.typeId).kind == NkSemTypeKind::Struct)
        name = pool.structInfo(pool.get(layout.typeId).defIdx).name.clone();
    auto fnames = keel::make_arc<keel::Array<keel::String>>();
    keel::Array<Value> vals;
    for (const auto &fl : layout.fields) {
        fnames->push_back(fl.name.clone());
        if (fl.kind == NkFfiArgKind::PodStruct) {
            const NkFfiStructLayout sub = nkComputeFfiStructLayout(pool, fl.typeId);
            vals.push_back(nkUnpackPodStruct(pool, sub, src + fl.offset));
        } else if (fl.kind == NkFfiArgKind::FixedMat) {
            const keel::u8 rank = keel::max<keel::u8>(2u, keel::as<keel::u8>(fl.matDims.size()));
            ValueType vt = ValueType::DOUBLE;
            if (mapDenseElemValueType(pool, fl.elemTypeId, vt)) {
                Dims dims = nkMakeDims(fl.matDims.as_ref());
                Value mat = Value::nkMatrixUninit(dims, vt, rank);
                NkFfiTypeDesc ed;
                ed.kind = fl.elemKind; ed.typeId = fl.elemTypeId; ed.size = fl.elemSize;
                for (keel::usize i = 0u; i < fl.elemCount; ++i)
                    nkSetElem(mat, i, readScalarBytes(ed, src + fl.offset + i * fl.elemSize, pool));
                vals.push_back(keel::move(mat));
            } else {
                keel::Array<Value> elems;
                elems.reserve(fl.elemCount);
                const NkFfiStructLayout subLay = (fl.elemKind == NkFfiArgKind::PodStruct)
                    ? nkComputeFfiStructLayout(pool, fl.elemTypeId) : NkFfiStructLayout{};
                NkFfiTypeDesc ed;
                ed.kind = fl.elemKind; ed.typeId = fl.elemTypeId; ed.size = fl.elemSize;
                for (keel::usize i = 0u; i < fl.elemCount; ++i) {
                    if (fl.elemKind == NkFfiArgKind::PodStruct)
                        elems.push_back(nkUnpackPodStruct(pool, subLay, src + fl.offset + i * fl.elemSize));
                    else
                        elems.push_back(readScalarBytes(ed, src + fl.offset + i * fl.elemSize, pool));
                }
                vals.push_back(makeNkBoxedMat(fl.elemTypeId, pool.format(fl.elemTypeId).as_ref(),
                                              fl.matDims.as_ref(), rank, keel::move(elems)));
            }
        } else {
            NkFfiTypeDesc td;
            td.kind = fl.kind;
            td.typeId = fl.typeId;
            td.size = fl.size;
            td.align = fl.align;
            vals.push_back(readScalarBytes(td, src + fl.offset, pool));
        }
    }
    return makeNkStruct(layout.typeId, name.as_ref(), keel::move(fnames), keel::move(vals));
}

Value nkFfiCallNative(const NkFfiSignature &sig, void *fnPtr,
                      keel::ArrayRef<Value> args, const NkTypePool &pool)
{
    if (!fnPtr) throw Error("Cannot call null FFI symbol", 0, 0, "", "", "ffi:null_symbol");
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    keel::u64 gpr[4] = {};
    keel::f64 xmm[4] = {};
    keel::Array<keel::u64> stackArgs;
    keel::Array<keel::Array<keel::u8>> tempBufs;

    const bool sret = isWin64Indirect(sig.ret);
    keel::Array<keel::u8> sretBuf;
    keel::usize slot = 0u;
    if (sret) {
        sretBuf.resize(sig.ret.size, 0u);
        gpr[slot++] = reinterpret_cast<keel::u64>(sretBuf.data());
    }
    auto pushArgSlot = [&](keel::u64 gv, keel::f64 xv) {
        if (slot < 4u) { gpr[slot] = gv; xmm[slot] = xv; }
        else stackArgs.push_back(gv);
        ++slot;
    };
    for (keel::usize i = 0u; i < sig.params.size(); ++i) {
        const NkFfiTypeDesc &pd = sig.params[i];
        const Value &av = (i < args.size()) ? args[i] : Value::none();
        if (isWin64Indirect(pd)) {
            keel::Array<keel::u8> buf;
            buf.resize(pd.size, 0u);
            if (pd.kind == NkFfiArgKind::C64) {
                const keel::c64 z = nkReadC64(av);
                keel::mem_copy(buf.data(), &z, 16u);
            } else if (pd.structLayout) {
                nkPackPodStruct(pool, *pd.structLayout, av, buf.data());
            }
            const keel::u64 ptrBits = reinterpret_cast<keel::u64>(buf.data());
            pushArgSlot(ptrBits, 0.0);
            tempBufs.push_back(keel::move(buf));
        } else if (pd.kind == NkFfiArgKind::PodStruct && pd.structLayout) {
            keel::u64 bits = 0ULL;
            nkPackPodStruct(pool, *pd.structLayout, av, reinterpret_cast<keel::u8 *>(&bits));
            pushArgSlot(bits, 0.0);
        } else if (pd.kind == NkFfiArgKind::F32 || pd.kind == NkFfiArgKind::F64) {
            const keel::f64 xv = packToXmm64(pd, av);
            keel::u64 gv = 0ULL;
            keel::mem_copy(&gv, &xv, 8u);
            pushArgSlot(gv, xv);
        } else {
            const keel::u64 gv = packToU64(pd, av);
            pushArgSlot(gv, 0.0);
        }
    }
    keel::u64 raxOut = 0ULL;
    keel::f64 xmmOut = 0.0;
    nk_ffi_win64_call(fnPtr, gpr, xmm, stackArgs.data(), stackArgs.size(), &raxOut, &xmmOut);
    if (sig.ret.kind == NkFfiArgKind::Void) return Value::none();
    if (sret) {
        if (sig.ret.kind == NkFfiArgKind::C64) {
            keel::c64 z{0.0, 0.0};
            keel::mem_copy(&z, sretBuf.data(), 16u);
            return Value::complexScalar(z.re, z.im);
        }
        return nkUnpackPodStruct(pool, *sig.ret.structLayout, sretBuf.data());
    }
    if (sig.ret.kind == NkFfiArgKind::PodStruct && sig.ret.structLayout) {
        return nkUnpackPodStruct(pool, *sig.ret.structLayout, reinterpret_cast<const keel::u8 *>(&raxOut));
    }
    return unpackFromRegs(sig.ret, raxOut, xmmOut, pool);
#elif defined(__x86_64__) && !defined(_WIN32)
    return nkFfiCallSysV64(sig, fnPtr, args, pool);
#else
    keel::discard(sig, fnPtr, args, pool);
    throw Error("Dynamic FFI calls require x86_64 ABI", 0, 0, "", "", "ffi:unsupported_abi");
#endif
}

NkFfiCallbackSlot nkFfiAllocCallbackSlot(keel::Arc<NkFfiSignature> sig,
                                         const NkTypePool *pool,
                                         NkFfiCallbackInvoker invoker)
{
    NkFfiCallbackSlot res;
#if defined(_WIN32) && defined(_MSC_VER) && defined(_M_X64) && !defined(__clang__)
    keel::LockGuard<keel::Mutex> lk(cbMutex());
    for (keel::usize i = 0u; i < kMaxCbSlots; ++i) {
        if (!cbSlots()[i].inUse) {
            cbSlots()[i].inUse = true;
            cbSlots()[i].pool = pool;
            cbSlots()[i].sig = keel::move(sig);
            cbSlots()[i].invoker = keel::make_arc<NkFfiCallbackInvoker>(keel::move(invoker));
            res.index = keel::as<keel::u32>(i);
            res.codePtr = nk_ffi_win64_cb_table[i];
            return res;
        }
    }
    throw Error("Exhausted all 64 dynamic ffi.callback slots", 0, 0, "", "", "ffi:callback_pool_full");
#elif defined(__x86_64__) && !defined(_WIN32)
    return nkFfiAllocSysV64Callback(keel::move(sig), pool, keel::move(invoker));
#else
    keel::discard(sig, pool, invoker);
    throw Error("Dynamic ffi.callback requires Win64 MSVC x64 or SysV AMD64 or AOT mode", 0, 0, "", "", "ffi:unsupported_abi");
#endif
}

void nkFfiReleaseCallbackSlot(keel::u32 slotIndex) noexcept
{
#if defined(__x86_64__) && !defined(_WIN32)
    nkFfiReleaseSysV64Callback(slotIndex);
#else
    if (slotIndex >= kMaxCbSlots) return;
    keel::LockGuard<keel::Mutex> lk(cbMutex());
    cbSlots()[slotIndex].inUse = false;
    cbSlots()[slotIndex].pool = nullptr;
    cbSlots()[slotIndex].sig.reset();
    cbSlots()[slotIndex].invoker.reset();
#endif
}

} // namespace numkit
