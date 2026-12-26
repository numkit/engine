// src/engine/nk_ffi_abi_sysv64.cpp
// SysV AMD64 dynamic FFI call trampoline and 64-slot callback pool (Linux/macOS x86_64).
#include "engine/nk_ffi_abi.hpp"

#include <keel/sync.h>
#include <numkit/value/error.hpp>

namespace numkit {

#if defined(__x86_64__) && !defined(_WIN32) && (defined(__GNUC__) || defined(__clang__))

namespace {

enum class SysVClass : keel::u8 { NoClass = 0u, Integer = 1u, Sse = 2u, Memory = 3u };

constexpr keel::usize kSysVMaxCbSlots = 64u;

struct SysVCbEntry {
    bool inUse = false;
    const NkTypePool *pool = nullptr;
    keel::Arc<NkFfiSignature> sig;
    keel::Arc<NkFfiCallbackInvoker> invoker;
};

keel::Mutex &sysvCbMutex() noexcept { static keel::Mutex m; return m; }
SysVCbEntry (&sysvCbSlots())[kSysVMaxCbSlots] { static SysVCbEntry s[kSysVMaxCbSlots]; return s; }

SysVClass mergeClass(SysVClass a, SysVClass b) noexcept {
    if (a == b) return a;
    if (a == SysVClass::NoClass) return b;
    if (b == SysVClass::NoClass) return a;
    if (a == SysVClass::Memory || b == SysVClass::Memory) return SysVClass::Memory;
    if (a == SysVClass::Integer || b == SysVClass::Integer) return SysVClass::Integer;
    return SysVClass::Sse;
}

void classifyStructBytes(const NkTypePool &pool, const NkFfiStructLayout &lay,
                         keel::usize baseOff, SysVClass cls[2]) noexcept {
    for (const auto &fl : lay.fields) {
        if (fl.kind == NkFfiArgKind::PodStruct) {
            const NkFfiStructLayout sub = nkComputeFfiStructLayout(pool, fl.typeId);
            classifyStructBytes(pool, sub, baseOff + fl.offset, cls);
        } else if (fl.kind == NkFfiArgKind::FixedMat) {
            const SysVClass ec = (fl.elemKind == NkFfiArgKind::F32 || fl.elemKind == NkFfiArgKind::F64
                                  || fl.elemKind == NkFfiArgKind::C32 || fl.elemKind == NkFfiArgKind::C64)
                ? SysVClass::Sse : SysVClass::Integer;
            for (keel::usize i = 0u; i < fl.elemCount; ++i) {
                const keel::usize eb = (baseOff + fl.offset + i * fl.elemSize) / 8u;
                if (eb < 2u) cls[eb] = mergeClass(cls[eb], ec);
            }
        } else {
            const SysVClass fc = (fl.kind == NkFfiArgKind::F32 || fl.kind == NkFfiArgKind::F64
                                  || fl.kind == NkFfiArgKind::C32 || fl.kind == NkFfiArgKind::C64)
                ? SysVClass::Sse : SysVClass::Integer;
            const keel::usize eb0 = (baseOff + fl.offset) / 8u;
            const keel::usize eb1 = (baseOff + fl.offset + (fl.size > 0u ? fl.size - 1u : 0u)) / 8u;
            if (eb0 < 2u) cls[eb0] = mergeClass(cls[eb0], fc);
            if (eb1 < 2u && eb1 != eb0) cls[eb1] = mergeClass(cls[eb1], fc);
        }
    }
}

struct SysVArgClass {
    keel::u8 nEight = 0u;
    SysVClass cls[2] = {SysVClass::NoClass, SysVClass::NoClass};
    bool isMem = false;
};

SysVArgClass classifyType(const NkTypePool &pool, const NkFfiTypeDesc &d) noexcept {
    SysVArgClass out;
    if (d.kind == NkFfiArgKind::Void) return out;
    if (d.size > 16u) { out.isMem = true; return out; }
    if (d.kind == NkFfiArgKind::F32 || d.kind == NkFfiArgKind::F64 || d.kind == NkFfiArgKind::C32) {
        out.nEight = 1u; out.cls[0] = SysVClass::Sse; return out;
    }
    if (d.kind == NkFfiArgKind::C64) {
        out.nEight = 2u; out.cls[0] = SysVClass::Sse; out.cls[1] = SysVClass::Sse; return out;
    }
    if (d.kind == NkFfiArgKind::PodStruct && d.structLayout) {
        out.nEight = d.size <= 8u ? 1u : 2u;
        classifyStructBytes(pool, *d.structLayout, 0u, out.cls);
        if (out.cls[0] == SysVClass::Memory || out.cls[1] == SysVClass::Memory) out.isMem = true;
        return out;
    }
    out.nEight = 1u; out.cls[0] = SysVClass::Integer;
    return out;
}

struct SysVAbiFrame {
    keel::u64 gpr[6];
    keel::f64 xmm[8];
    keel::u64 *stackArgs;
    keel::u64 retGpr[2];
    keel::f64 retXmm[2];
};

extern "C" void nk_ffi_sysv64_call_asm(void *fn, const keel::u64 *gpr6, const keel::f64 *xmm8,
                                       const keel::u64 *stackArgs, keel::u64 stackCount,
                                       keel::u64 *outGpr2, keel::f64 *outXmm2) {
    keel::u64 r0 = 0ULL, r1 = 0ULL;
    keel::f64 x0 = 0.0, x1 = 0.0;
    const keel::u64 alignedCnt = (stackCount + 1ULL) & ~1ULL;
    __asm__ volatile(
        "subq %[spBytes], %%rsp\n\t"
        "testq %[cnt], %[cnt]\n\t"
        "jz 2f\n\t"
        "xorq %%r11, %%r11\n\t"
        "1:\n\t"
        "movq (%[sa], %%r11, 8), %%r10\n\t"
        "movq %%r10, (%%rsp, %%r11, 8)\n\t"
        "incq %%r11\n\t"
        "cmpq %[cnt], %%r11\n\t"
        "jb 1b\n\t"
        "2:\n\t"
        "movsd 0(%[xp]), %%xmm0\n\t"
        "movsd 8(%[xp]), %%xmm1\n\t"
        "movsd 16(%[xp]), %%xmm2\n\t"
        "movsd 24(%[xp]), %%xmm3\n\t"
        "movsd 32(%[xp]), %%xmm4\n\t"
        "movsd 40(%[xp]), %%xmm5\n\t"
        "movsd 48(%[xp]), %%xmm6\n\t"
        "movsd 56(%[xp]), %%xmm7\n\t"
        "movq 0(%[gp]), %%rdi\n\t"
        "movq 8(%[gp]), %%rsi\n\t"
        "movq 16(%[gp]), %%rdx\n\t"
        "movq 24(%[gp]), %%rcx\n\t"
        "movq 32(%[gp]), %%r8\n\t"
        "movq 40(%[gp]), %%r9\n\t"
        "movl $8, %%eax\n\t"
        "call *%[fn]\n\t"
        "addq %[spBytes], %%rsp\n\t"
        "movq %%rax, %[r0]\n\t"
        "movq %%rdx, %[r1]\n\t"
        "movsd %%xmm0, %[x0]\n\t"
        "movsd %%xmm1, %[x1]\n\t"
        : [r0]"=m"(r0), [r1]"=m"(r1), [x0]"=m"(x0), [x1]"=m"(x1)
        : [fn]"r"(fn), [gp]"r"(gpr6), [xp]"r"(xmm8), [sa]"r"(stackArgs),
          [cnt]"r"(stackCount), [spBytes]"r"(alignedCnt * 8ULL)
        : "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "cc", "memory");
    outGpr2[0] = r0; outGpr2[1] = r1;
    outXmm2[0] = x0; outXmm2[1] = x1;
}

extern "C" void nk_ffi_sysv64_cb_dispatch(keel::u64 slot, void *rawFr) {
    auto *fr = static_cast<SysVAbiFrame *>(rawFr);
    if (slot >= kSysVMaxCbSlots || !fr) return;
    keel::Arc<NkFfiSignature> sig;
    const NkTypePool *pool = nullptr;
    keel::Arc<NkFfiCallbackInvoker> inv;
    {
        keel::LockGuard<keel::Mutex> lk(sysvCbMutex());
        auto &e = sysvCbSlots()[slot];
        if (!e.inUse || !e.sig || !e.invoker) return;
        sig = e.sig; pool = e.pool; inv = e.invoker;
    }
    keel::usize gi = 0u, xi = 0u, si = 0u;
    const SysVArgClass retCls = classifyType(*pool, sig->ret);
    void *sretPtr = retCls.isMem ? reinterpret_cast<void *>(fr->gpr[gi++]) : nullptr;
    keel::Array<Value> args;
    args.reserve(sig->params.size());
    for (const auto &pd : sig->params) {
        const SysVArgClass pc = classifyType(*pool, pd);
        keel::u8 buf[16] = {};
        if (pc.isMem) {
            const keel::u8 *src = reinterpret_cast<const keel::u8 *>(&fr->stackArgs[si]);
            si += (pd.size + 7u) / 8u;
            if (pd.kind == NkFfiArgKind::PodStruct && pd.structLayout)
                args.push_back(nkUnpackPodStruct(*pool, *pd.structLayout, src));
            else
                args.push_back(nkFfiReadScalarBytes(pd, src, *pool));
            continue;
        }
        keel::u8 needG = 0u, needX = 0u;
        for (keel::u8 k = 0u; k < pc.nEight; ++k) {
            if (pc.cls[k] == SysVClass::Sse) ++needX; else ++needG;
        }
        if (gi + needG <= 6u && xi + needX <= 8u) {
            for (keel::u8 k = 0u; k < pc.nEight; ++k) {
                if (pc.cls[k] == SysVClass::Sse) keel::mem_copy(buf + k * 8u, &fr->xmm[xi++], 8u);
                else keel::mem_copy(buf + k * 8u, &fr->gpr[gi++], 8u);
            }
        } else {
            for (keel::u8 k = 0u; k < pc.nEight; ++k)
                keel::mem_copy(buf + k * 8u, &fr->stackArgs[si++], 8u);
        }
        if (pd.kind == NkFfiArgKind::PodStruct && pd.structLayout)
            args.push_back(nkUnpackPodStruct(*pool, *pd.structLayout, buf));
        else
            args.push_back(nkFfiReadScalarBytes(pd, buf, *pool));
    }
    Value rv = (*inv)(args.as_ref());
    if (sig->ret.kind == NkFfiArgKind::Void) return;
    if (retCls.isMem && sretPtr) {
        if (sig->ret.structLayout) nkPackPodStruct(*pool, *sig->ret.structLayout, rv, static_cast<keel::u8 *>(sretPtr));
        fr->retGpr[0] = reinterpret_cast<keel::u64>(sretPtr);
        return;
    }
    keel::u8 rbuf[16] = {};
    if (sig->ret.kind == NkFfiArgKind::PodStruct && sig->ret.structLayout)
        nkPackPodStruct(*pool, *sig->ret.structLayout, rv, rbuf);
    else
        nkFfiWriteScalarBytes(sig->ret.kind, rv, rbuf);
    keel::usize rg = 0u, rx = 0u;
    for (keel::u8 k = 0u; k < retCls.nEight; ++k) {
        if (retCls.cls[k] == SysVClass::Sse) keel::mem_copy(&fr->retXmm[rx++], rbuf + k * 8u, 8u);
        else keel::mem_copy(&fr->retGpr[rg++], rbuf + k * 8u, 8u);
    }
}

extern "C" void nk_ffi_sysv64_cb_common() __attribute__((naked));
extern "C" void nk_ffi_sysv64_cb_common() {
    __asm__ volatile(
        "leaq 16(%%rsp), %%r11\n\t"
        "subq $144, %%rsp\n\t"
        "movq %%rdi, 0(%%rsp)\n\t"
        "movq %%rsi, 8(%%rsp)\n\t"
        "movq %%rdx, 16(%%rsp)\n\t"
        "movq %%rcx, 24(%%rsp)\n\t"
        "movq %%r8, 32(%%rsp)\n\t"
        "movq %%r9, 40(%%rsp)\n\t"
        "movsd %%xmm0, 48(%%rsp)\n\t"
        "movsd %%xmm1, 56(%%rsp)\n\t"
        "movsd %%xmm2, 64(%%rsp)\n\t"
        "movsd %%xmm3, 72(%%rsp)\n\t"
        "movsd %%xmm4, 80(%%rsp)\n\t"
        "movsd %%xmm5, 88(%%rsp)\n\t"
        "movsd %%xmm6, 96(%%rsp)\n\t"
        "movsd %%xmm7, 104(%%rsp)\n\t"
        "movq %%r11, 112(%%rsp)\n\t"
        "movq $0, 120(%%rsp)\n\t"
        "movq $0, 128(%%rsp)\n\t"
        "movq %%r10, %%rdi\n\t"
        "movq %%rsp, %%rsi\n\t"
        "call nk_ffi_sysv64_cb_dispatch\n\t"
        "movq 120(%%rsp), %%rax\n\t"
        "movq 128(%%rsp), %%rdx\n\t"
        "movsd 136(%%rsp), %%xmm0\n\t"
        "addq $144, %%rsp\n\t"
        "popq %%r10\n\t"
        "ret\n\t"
        ::: "memory");
}

template <keel::usize I>
void nkSysVCbStub() __attribute__((naked));

template <keel::usize I>
void nkSysVCbStub() {
    __asm__ volatile(
        "pushq %%r10\n\t"
        "movq %0, %%r10\n\t"
        "jmp nk_ffi_sysv64_cb_common\n\t"
        :: "i"(I) : "memory");
}

void *sysvCbStubPtr(keel::usize i) noexcept {
    static void (*const kTbl[64])() = {
        &nkSysVCbStub<0>, &nkSysVCbStub<1>, &nkSysVCbStub<2>, &nkSysVCbStub<3>,
        &nkSysVCbStub<4>, &nkSysVCbStub<5>, &nkSysVCbStub<6>, &nkSysVCbStub<7>,
        &nkSysVCbStub<8>, &nkSysVCbStub<9>, &nkSysVCbStub<10>, &nkSysVCbStub<11>,
        &nkSysVCbStub<12>, &nkSysVCbStub<13>, &nkSysVCbStub<14>, &nkSysVCbStub<15>,
        &nkSysVCbStub<16>, &nkSysVCbStub<17>, &nkSysVCbStub<18>, &nkSysVCbStub<19>,
        &nkSysVCbStub<20>, &nkSysVCbStub<21>, &nkSysVCbStub<22>, &nkSysVCbStub<23>,
        &nkSysVCbStub<24>, &nkSysVCbStub<25>, &nkSysVCbStub<26>, &nkSysVCbStub<27>,
        &nkSysVCbStub<28>, &nkSysVCbStub<29>, &nkSysVCbStub<30>, &nkSysVCbStub<31>,
        &nkSysVCbStub<32>, &nkSysVCbStub<33>, &nkSysVCbStub<34>, &nkSysVCbStub<35>,
        &nkSysVCbStub<36>, &nkSysVCbStub<37>, &nkSysVCbStub<38>, &nkSysVCbStub<39>,
        &nkSysVCbStub<40>, &nkSysVCbStub<41>, &nkSysVCbStub<42>, &nkSysVCbStub<43>,
        &nkSysVCbStub<44>, &nkSysVCbStub<45>, &nkSysVCbStub<46>, &nkSysVCbStub<47>,
        &nkSysVCbStub<48>, &nkSysVCbStub<49>, &nkSysVCbStub<50>, &nkSysVCbStub<51>,
        &nkSysVCbStub<52>, &nkSysVCbStub<53>, &nkSysVCbStub<54>, &nkSysVCbStub<55>,
        &nkSysVCbStub<56>, &nkSysVCbStub<57>, &nkSysVCbStub<58>, &nkSysVCbStub<59>,
        &nkSysVCbStub<60>, &nkSysVCbStub<61>, &nkSysVCbStub<62>, &nkSysVCbStub<63>,
    };
    return reinterpret_cast<void *>(kTbl[i]);
}

} // namespace

Value nkFfiCallSysV64(const NkFfiSignature &sig, void *fnPtr,
                      keel::ArrayRef<Value> args, const NkTypePool &pool) {
    keel::u64 gpr[6] = {};
    keel::f64 xmm[8] = {};
    keel::Array<keel::u64> stackArgs;
    keel::usize gi = 0u, xi = 0u;
    const SysVArgClass retCls = classifyType(pool, sig.ret);
    keel::Array<keel::u8> sretBuf;
    if (retCls.isMem) {
        sretBuf.resize(sig.ret.size, 0u);
        gpr[gi++] = reinterpret_cast<keel::u64>(sretBuf.data());
    }
    for (keel::usize i = 0u; i < sig.params.size(); ++i) {
        const NkFfiTypeDesc &pd = sig.params[i];
        const Value &av = (i < args.size()) ? args[i] : Value::none();
        const SysVArgClass pc = classifyType(pool, pd);
        keel::Array<keel::u8> buf;
        buf.resize(keel::max<keel::usize>(16u, pd.size), 0u);
        if (pd.kind == NkFfiArgKind::PodStruct && pd.structLayout)
            nkPackPodStruct(pool, *pd.structLayout, av, buf.data());
        else
            nkFfiWriteScalarBytes(pd.kind, av, buf.data());
        if (pc.isMem) {
            const keel::usize nq = (pd.size + 7u) / 8u;
            for (keel::usize q = 0u; q < nq; ++q) {
                keel::u64 w = 0ULL;
                keel::mem_copy(&w, buf.data() + q * 8u, 8u);
                stackArgs.push_back(w);
            }
            continue;
        }
        keel::u8 needG = 0u, needX = 0u;
        for (keel::u8 k = 0u; k < pc.nEight; ++k) {
            if (pc.cls[k] == SysVClass::Sse) ++needX; else ++needG;
        }
        if (gi + needG <= 6u && xi + needX <= 8u) {
            for (keel::u8 k = 0u; k < pc.nEight; ++k) {
                if (pc.cls[k] == SysVClass::Sse) keel::mem_copy(&xmm[xi++], buf.data() + k * 8u, 8u);
                else keel::mem_copy(&gpr[gi++], buf.data() + k * 8u, 8u);
            }
        } else {
            for (keel::u8 k = 0u; k < pc.nEight; ++k) {
                keel::u64 w = 0ULL;
                keel::mem_copy(&w, buf.data() + k * 8u, 8u);
                stackArgs.push_back(w);
            }
        }
    }
    keel::u64 outGpr[2] = {};
    keel::f64 outXmm[2] = {};
    nk_ffi_sysv64_call_asm(fnPtr, gpr, xmm, stackArgs.data(), stackArgs.size(), outGpr, outXmm);
    if (sig.ret.kind == NkFfiArgKind::Void) return Value::none();
    if (retCls.isMem) return nkUnpackPodStruct(pool, *sig.ret.structLayout, sretBuf.data());
    keel::u8 rbuf[16] = {};
    keel::usize rg = 0u, rx = 0u;
    for (keel::u8 k = 0u; k < retCls.nEight; ++k) {
        if (retCls.cls[k] == SysVClass::Sse) keel::mem_copy(rbuf + k * 8u, &outXmm[rx++], 8u);
        else keel::mem_copy(rbuf + k * 8u, &outGpr[rg++], 8u);
    }
    if (sig.ret.kind == NkFfiArgKind::PodStruct && sig.ret.structLayout)
        return nkUnpackPodStruct(pool, *sig.ret.structLayout, rbuf);
    return nkFfiReadScalarBytes(sig.ret, rbuf, pool);
}

NkFfiCallbackSlot nkFfiAllocSysV64Callback(keel::Arc<NkFfiSignature> sig,
                                           const NkTypePool *pool,
                                           NkFfiCallbackInvoker invoker) {
    keel::LockGuard<keel::Mutex> lk(sysvCbMutex());
    for (keel::usize i = 0u; i < kSysVMaxCbSlots; ++i) {
        if (!sysvCbSlots()[i].inUse) {
            sysvCbSlots()[i].inUse = true;
            sysvCbSlots()[i].pool = pool;
            sysvCbSlots()[i].sig = keel::move(sig);
            sysvCbSlots()[i].invoker = keel::make_arc<NkFfiCallbackInvoker>(keel::move(invoker));
            return NkFfiCallbackSlot{keel::as<keel::u32>(i), sysvCbStubPtr(i)};
        }
    }
    throw Error("Exhausted all 64 SysV AMD64 ffi.callback slots", 0, 0, "", "", "ffi:callback_pool_full");
}

void nkFfiReleaseSysV64Callback(keel::u32 slotIndex) noexcept {
    if (slotIndex >= kSysVMaxCbSlots) return;
    keel::LockGuard<keel::Mutex> lk(sysvCbMutex());
    sysvCbSlots()[slotIndex].inUse = false;
    sysvCbSlots()[slotIndex].pool = nullptr;
    sysvCbSlots()[slotIndex].sig.reset();
    sysvCbSlots()[slotIndex].invoker.reset();
}

#else

Value nkFfiCallSysV64(const NkFfiSignature &, void *, keel::ArrayRef<Value>, const NkTypePool &) {
    throw Error("SysV AMD64 FFI trampoline is unavailable on this platform", 0, 0, "", "", "ffi:unsupported_abi");
}

NkFfiCallbackSlot nkFfiAllocSysV64Callback(keel::Arc<NkFfiSignature>, const NkTypePool *, NkFfiCallbackInvoker) {
    throw Error("SysV AMD64 ffi.callback is unavailable on this platform", 0, 0, "", "", "ffi:unsupported_abi");
}

void nkFfiReleaseSysV64Callback(keel::u32) noexcept {}

#endif

} // namespace numkit
