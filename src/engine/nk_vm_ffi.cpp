// src/engine/nk_vm_ffi.cpp
// Runtime use("ffi") bridge: library loading, Arc keep-alive, ptr/mutPtr/cstr, callback, and call.
#include "engine/nk_vm_ffi.hpp"
#include "engine/nk_vm.hpp"

#include <cstdlib> // keel-lint: ignore
#include <keel/format.h>
#include <keel/fs.h>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

template <typename T>
Value wrapFfiPayload(keel::StringRef cls, keel::Arc<T> p)
{
    auto st = keel::make_arc<ObjectState>();
    st->className = keel::String::from(cls);
    st->native = keel::move(p);
    return objects::create(cls, keel::move(st), true);
}

bool tryOpenDynLib(keel::DynLib &lib, keel::StringRef path)
{
    auto r = keel::DynLib::open(path);
    if (!r.is_ok()) return false;
    lib = keel::move(*r);
    return true;
}

keel::Arc<NkDynLibHolder> openLibraryWithFallback(keel::StringRef rawPath)
{
    auto holder = keel::make_arc<NkDynLibHolder>();
    if (rawPath.empty() || rawPath == "@self") {
        auto r = keel::DynLib::open_self();
        if (!r.is_ok())
            throw Error("Cannot open current process symbol table for FFI",
                        0, 0, "", "", "ffi:open_failed");
        holder->lib = keel::move(*r);
        holder->open = true;
        holder->path = keel::String::from("@self");
        return holder;
    }
    if (tryOpenDynLib(holder->lib, rawPath)) {
        holder->open = true;
        holder->path = keel::String::from(rawPath);
        return holder;
    }
    const keel::StringRef ext = keel::dynlib_extension();
    const keel::StringRef pfx = keel::dynlib_prefix();
    const keel::StringRef dir = keel::path_dirname(rawPath);
    const keel::StringRef base = keel::path_basename(rawPath);
    keel::Array<keel::String> candidates;
    candidates.push_back(keel::format("{}{}", rawPath, ext));
    if (!pfx.empty() && !base.starts_with(pfx)) {
        if (dir.empty()) candidates.push_back(keel::format("{}{}{}", pfx, base, ext));
        else candidates.push_back(keel::format("{}/{}{}{}", dir, pfx, base, ext));
    }
    for (const auto &c : candidates) {
        if (tryOpenDynLib(holder->lib, c.as_ref())) {
            holder->open = true;
            holder->path = c.clone();
            return holder;
        }
    }
    throw Error(keel::format("Cannot open dynamic library '{}'", rawPath),
                0, 0, "", "", "ffi:open_failed");
}

} // namespace

void NkFfiPtrPayload::syncWriteBack(const NkTypePool *pool) const
{
    if (!hasStructWriteBack || !writeBackBuf || !writeBackLayout || !pool) return;
    const keel::usize n = writeBackBuf->elems.size();
    const keel::usize stride = writeBackLayout->size;
    for (keel::usize i = 0u; i < n; ++i) {
        writeBackBuf->elems[i] = nkUnpackPodStruct(*pool, *writeBackLayout, tempBytes.data() + i * stride);
    }
}

keel::Arc<NativePayload> NkFfiLibPayload::clone(keel::Allocator *) const
{
    auto cp = keel::make_arc<NkFfiLibPayload>();
    cp->holder = holder;
    return cp;
}

keel::Arc<NativePayload> NkFfiPtrPayload::clone(keel::Allocator *) const
{
    auto cp = keel::make_arc<NkFfiPtrPayload>();
    cp->ptr = ptr;
    cp->pointeeTy = pointeeTy;
    cp->isConst = isConst;
    cp->keepAliveVal = keepAliveVal;
    cp->keepAliveStr = keepAliveStr.clone();
    cp->tempBytes = tempBytes.clone();
    cp->hasStructWriteBack = hasStructWriteBack;
    cp->structElemTy = structElemTy;
    cp->writeBackBuf = writeBackBuf;
    cp->writeBackLayout = writeBackLayout;
    return cp;
}

keel::String NkFfiPtrPayload::formatDisplay(keel::Allocator *) const
{
    if (!ptr) return keel::String::from("ffi.null");
    return keel::format("ffi.Ptr(0x{:x})", reinterpret_cast<keel::usize>(ptr));
}

keel::Arc<NativePayload> NkFfiBoundFnPayload::clone(keel::Allocator *) const
{
    auto cp = keel::make_arc<NkFfiBoundFnPayload>();
    cp->libHolder = libHolder;
    cp->fnPtr = fnPtr;
    cp->symbol = symbol.clone();
    cp->sig = sig;
    return cp;
}

void NkFfiCallbackState::close() noexcept
{
    if (!closed.exchange(true, keel::MemoryOrder::AcqRel)) {
        if (slotIndex != 0xFFFFFFFFu) {
            nkFfiReleaseCallbackSlot(slotIndex);
            slotIndex = 0xFFFFFFFFu;
            codePtr = nullptr;
        }
    }
}

keel::Arc<NativePayload> NkFfiCallbackPayload::clone(keel::Allocator *) const
{
    auto cp = keel::make_arc<NkFfiCallbackPayload>();
    cp->fnTypeId = fnTypeId;
    cp->state = state;
    return cp;
}

Value makeNkFfiPtr(void *ptr, NkTypeId pointeeTy, bool isConst)
{
    auto p = keel::make_arc<NkFfiPtrPayload>();
    p->ptr = ptr;
    p->pointeeTy = pointeeTy;
    p->isConst = isConst;
    return wrapFfiPayload("__nk_ffi.Ptr", p);
}

bool nkFfiExtractPtr(const Value &v, void *&outPtr) noexcept
{
    const NkBasePayload *bp = nkTryPayload(v);
    if (!bp || bp->nkTag() != NkPayloadTag::FfiPtr) return false;
    outPtr = static_cast<const NkFfiPtrPayload *>(bp)->ptr;
    return true;
}

bool nkFfiPtrEqual(const Value &a, const Value &b) noexcept
{
    void *pa = nullptr, *pb = nullptr;
    if (!nkFfiExtractPtr(a, pa) || !nkFfiExtractPtr(b, pb)) return false;
    return pa == pb;
}

keel::Array<Value> NkVm::callFfiMod(keel::StringRef fnName, NkTypeId typeArg,
                                    keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                    keel::u32 nRequested)
{
    keel::discard(argNames);
    keel::discard(nRequested);
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };

    if (fnName == "__null") return ret1(makeNkFfiPtr(nullptr));
    if (fnName == "open" && !args.empty()) {
        auto lp = keel::make_arc<NkFfiLibPayload>();
        lp->holder = openLibraryWithFallback(args[0].toString().as_ref());
        return ret1(wrapFfiPayload("__nk_ffi.Lib", lp));
    }
    if (fnName == "cstr" && !args.empty()) {
        auto pp = keel::make_arc<NkFfiPtrPayload>();
        pp->keepAliveStr = args[0].toString();
        pp->ptr = const_cast<void *>(static_cast<const void *>(pp->keepAliveStr.c_str()));
        pp->pointeeTy = kNkTypeU8;
        pp->isConst = true;
        return ret1(wrapFfiPayload("__nk_ffi.Ptr", pp));
    }
    if (fnName == "free" && !args.empty()) {
        void *p = nullptr;
        if (!nkFfiExtractPtr(args[0], p))
            throw Error("ffi.free expects ffi.Ptr or ffi.CPtr<T>", 0, 0, "", "", "ffi:type_mismatch");
        if (p) ::free(p); // keel-lint: ignore
        return out;
    }
    if (fnName == "ptr" && !args.empty()) {
        const Value &m = args[0];
        auto pp = keel::make_arc<NkFfiPtrPayload>();
        pp->isConst = true;
        if (const auto *bp = nkTryPayload(m); bp && bp->nkTag() == NkPayloadTag::BoxedMat) {
            const auto *bm = static_cast<const NkBoxedMatPayload *>(bp);
            if (!prog_ || prog_->types.get(bm->elemType).kind != NkSemTypeKind::Struct)
                throw Error("ffi.ptr requires dense numeric or POD struct matrix", 0, 0, "", "", "nk:not_c_abi");
            const NkFfiStructLayout lay = nkComputeFfiStructLayout(prog_->types, bm->elemType);
            pp->tempBytes.resize(bm->numel() * lay.size, 0u);
            for (keel::usize i = 0u; i < bm->numel(); ++i)
                nkPackPodStruct(prog_->types, lay, bm->buf->elems[i], pp->tempBytes.data() + i * lay.size);
            pp->ptr = pp->tempBytes.data();
            pp->pointeeTy = bm->elemType;
            return ret1(wrapFfiPayload("__nk_ffi.Ptr", pp));
        }
        Value kept = m;
        if (nkDenseNeedsFfiCopy(m)) {
            kept = Value::nkMatrixUninit(m.dims(), m.type(), m.nkRank());
            if (m.rawBytes() > 0u) keel::mem_copy(kept.rawDataMut(), m.rawData(), m.rawBytes());
        }
        pp->keepAliveVal = kept;
        pp->ptr = const_cast<void *>(kept.rawData());
        return ret1(wrapFfiPayload("__nk_ffi.Ptr", pp));
    }
    if (fnName == "mutPtr" && !args.empty()) {
        Value refArg = args[0];
        Value *target = unwrapRefTarget(refArg);
        if (!target) throw Error("ffi.mutPtr requires a mutable borrow '&M'", 0, 0, "", "", "ffi:type_mismatch");
        auto pp = keel::make_arc<NkFfiPtrPayload>();
        pp->isConst = false;
        if (auto *bp = nkTryPayloadMut(*target); bp && bp->nkTag() == NkPayloadTag::BoxedMat) {
            auto *bm = static_cast<NkBoxedMatPayload *>(bp);
            if (!prog_ || prog_->types.get(bm->elemType).kind != NkSemTypeKind::Struct)
                throw Error("ffi.mutPtr requires dense numeric or POD struct matrix", 0, 0, "", "", "nk:not_c_abi");
            bm->detach();
            auto lay = keel::make_arc<NkFfiStructLayout>(nkComputeFfiStructLayout(prog_->types, bm->elemType));
            pp->tempBytes.resize(bm->numel() * lay->size, 0u);
            for (keel::usize i = 0u; i < bm->numel(); ++i)
                nkPackPodStruct(prog_->types, *lay, bm->buf->elems[i], pp->tempBytes.data() + i * lay->size);
            pp->ptr = pp->tempBytes.data();
            pp->pointeeTy = bm->elemType;
            pp->hasStructWriteBack = true;
            pp->structElemTy = bm->elemType;
            pp->writeBackBuf = bm->buf;
            pp->writeBackLayout = lay;
            return ret1(wrapFfiPayload("__nk_ffi.Ptr", pp));
        }
        if (!nkIsHeapDense(*target)) {
            Value prom = Value::nkMatrixUninit(1u, 1u, target->type());
            nkSetElem(prom, 0u, *target);
            *target = prom;
        } else {
            nkDetachDenseValue(*target);
        }
        pp->keepAliveVal = *target;
        pp->ptr = target->rawDataMut();
        return ret1(wrapFfiPayload("__nk_ffi.Ptr", pp));
    }
    if (fnName == "callback" && !args.empty()) {
        if (!prog_) throw Error("ffi.callback requires active .nk program", 0, 0, "", "", "nk:internal");
        NkTypeId fnTy = typeArg;
        if (prog_->types.get(fnTy).kind == NkSemTypeKind::ExtHandle && !prog_->types.get(fnTy).typeArgs.empty())
            fnTy = prog_->types.get(fnTy).typeArgs[0];
        auto sig = nkBuildFfiSignature(prog_->types, fnTy);
        Value cbVal = args[0];
        NkVm *ownerVm = this;
        auto slot = nkFfiAllocCallbackSlot(sig, &prog_->types,
            [ownerVm, cbVal](keel::ArrayRef<Value> cbArgs) -> Value {
            auto r = ownerVm->invokeValueSync(cbVal, cbArgs, 1u);
            return r.empty() ? Value::none() : r[0];
        });
        auto cp = keel::make_arc<NkFfiCallbackPayload>();
        cp->fnTypeId = fnTy;
        cp->state = keel::make_arc<NkFfiCallbackState>();
        cp->state->slotIndex = slot.index;
        cp->state->codePtr = slot.codePtr;
        return ret1(wrapFfiPayload("__nk_ffi.Callback", cp));
    }
    throw Error(keel::format("Unknown ffi function '{}'", fnName), 0, 0, "", "", "nk:unknown_member");
}

keel::Array<Value> NkVm::callFfiMethod(Value &self, keel::StringRef method, NkTypeId typeArg,
                                       keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                       keel::u32 nRequested)
{
    keel::discard(argNames);
    keel::discard(nRequested);
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };
    const NkBasePayload *bp = nkTryPayload(self);
    if (!bp) return out;

    if (bp->nkTag() == NkPayloadTag::FfiLib) {
        const auto *lp = static_cast<const NkFfiLibPayload *>(bp);
        if (method == "close") {
            keel::LockGuard<keel::Mutex> lk(lp->holder->mtx);
            lp->holder->open = false;
            return out;
        }
        if (method == "bind" && !args.empty()) {
            if (!prog_) throw Error("ffi.Lib.bind requires active .nk program", 0, 0, "", "", "nk:internal");
            const keel::String sym = args[0].toString();
            void *addr = nullptr;
            {
                keel::LockGuard<keel::Mutex> lk(lp->holder->mtx);
                if (!lp->holder->open)
                    throw Error("Cannot bind symbol on closed ffi.Lib", 0, 0, "", "", "ffi:lib_closed");
                addr = lp->holder->lib.symbol_raw(sym.as_ref());
                if (addr == nullptr)
                    throw Error(keel::format("Symbol '{}' not found in '{}'", sym, lp->holder->path),
                                0, 0, "", "", "ffi:symbol_not_found");
            }
            auto bf = keel::make_arc<NkFfiBoundFnPayload>();
            bf->libHolder = lp->holder; // Keep DynLib alive even after lib.close() (§12.1)!
            bf->fnPtr = addr;
            bf->symbol = sym.clone();
            bf->sig = nkBuildFfiSignature(prog_->types, typeArg);
            return ret1(wrapFfiPayload("__nk_ffi.BoundFn", bf));
        }
    } else if (bp->nkTag() == NkPayloadTag::FfiCallback) {
        const auto *cp = static_cast<const NkFfiCallbackPayload *>(bp);
        if (method == "close") { if (cp->state) cp->state->close(); return out; }
    }
    throw Error(keel::format("Unknown ffi method '{}'", method), 0, 0, "", "", "nk:unknown_member");
}

keel::Array<Value> NkVm::invokeFfiBoundFn(const Value &boundVal, keel::ArrayRef<Value> args,
                                          keel::u32 nRequested)
{
    keel::discard(nRequested);
    const NkBasePayload *bp = nkTryPayload(boundVal);
    if (!bp || bp->nkTag() != NkPayloadTag::FfiBoundFn)
        throw Error("Expected ffi.BoundFn", 0, 0, "", "", "nk:internal");
    const auto *bf = static_cast<const NkFfiBoundFnPayload *>(bp);
    Value rv = nkFfiCallNative(*bf->sig, bf->fnPtr, args, prog_->types);
    for (const auto &a : args) {
        if (const auto *abp = nkTryPayload(a); abp && abp->nkTag() == NkPayloadTag::FfiPtr) {
            static_cast<const NkFfiPtrPayload *>(abp)->syncWriteBack(&prog_->types);
        }
    }
    keel::Array<Value> out;
    if (bf->sig->ret.kind != NkFfiArgKind::Void) out.push_back(rv);
    return out;
}

} // namespace numkit
