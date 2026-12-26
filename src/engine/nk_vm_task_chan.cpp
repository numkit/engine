// src/engine/nk_vm_task_chan.cpp
// Thread-safe MPMC Channel, Mutex/Handle payload glue, worker cancel TLS, and detach-for-send.
#include "engine/nk_vm_task.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <keel/time.h>
#include <numkit/engine/nk_ui_host.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

thread_local keel::Atomic<bool> *t_workerCancelFlag = nullptr;
thread_local bool t_inFlightCancelSignal = false;
thread_local Value t_inFlightErrorVal;

template <typename T>
Value wrapTaskPayload(keel::StringRef cls, keel::Arc<T> p, bool isHandle = true)
{
    auto st = keel::make_arc<ObjectState>();
    st->className = keel::String::from(cls);
    st->native = keel::move(p);
    return objects::create(cls, keel::move(st), isHandle);
}

keel::f64 requireNonNegTimeout(keel::f64 sec, keel::StringRef api)
{
    if (keel::is_nan(sec) || sec < 0.0) {
        throw Error(keel::format("{} timeout must be finite/non-negative", api),
                    0, 0, "", "", "task:invalid_timeout");
    }
    return sec;
}

keel::u64 timeoutSecToMs(keel::f64 sec) noexcept
{
    if (sec <= 0.0) return 0u;
    if (keel::is_inf(sec) || sec >= 1.0e9) return 0xFFFFFFFFULL;
    const keel::f64 ms = sec * 1000.0;
    return ms < 1.0 ? 1u : keel::as<keel::u64>(ms);
}

Value makeDetachedDenseCopy(const Value &v, keel::Allocator *alloc)
{
    const keel::usize nbytes = v.rawBytes();
    Value out = v.isNkMatrix()
        ? Value::nkMatrixUninit(v.dims(), v.type(), v.nkRank(), alloc)
        : Value::forDimsUninit(v.dims(), v.type(), alloc);
    if (nbytes > 0u) {
        const void *src = v.rawData();
        void *dst = out.rawDataMut();
        if (src && dst) keel::mem_copy(dst, src, nbytes);
    }
    return out;
}

bool needsSendDetach(const Value &v) noexcept
{
    if (nkDenseNeedsSendDetach(v)) return true;
    const NkBasePayload *bp = nkTryPayload(v);
    if (!bp) return false;
    switch (bp->nkTag()) {
    case NkPayloadTag::Struct: {
        const auto *sp = static_cast<const NkStructPayload *>(bp);
        if (!sp->storage) return false;
        if (sp->storage->borrowPinCount > 0u) return true;
        for (const auto &f : sp->storage->fields)
            if (needsSendDetach(f)) return true;
        return false;
    }
    case NkPayloadTag::List: {
        const auto *lp = static_cast<const NkListPayload *>(bp);
        if (!lp->storage) return false;
        if (lp->storage->borrowPinCount > 0u) return true;
        for (const auto &el : lp->storage->items)
            if (needsSendDetach(el)) return true;
        return false;
    }
    case NkPayloadTag::Dict: {
        const auto *dp = static_cast<const NkDictPayload *>(bp);
        if (!dp->storage) return false;
        if (dp->storage->borrowPinCount > 0u) return true;
        for (const auto &en : dp->storage->entries)
            if (en.alive && (needsSendDetach(en.key) || needsSendDetach(en.val))) return true;
        return false;
    }
    case NkPayloadTag::BoxedMat: {
        const auto *bm = static_cast<const NkBoxedMatPayload *>(bp);
        if (!bm->buf) return false;
        if (bm->buf->borrowPinCount > 0u) return true;
        for (const auto &el : bm->buf->elems)
            if (needsSendDetach(el)) return true;
        return false;
    }
    default:
        return false;
    }
}

void wakeUiHostIfAny(NkUiHost *ui) noexcept { if (ui) ui->wake(); }

Value clearCancelFlagOnErrorVal(const Value &errVal)
{
    const auto *bp = nkTryPayload(errVal);
    if (!bp || bp->nkTag() != NkPayloadTag::ErrorVal) return errVal;
    const auto *ep = static_cast<const NkErrorPayload *>(bp);
    if (!ep->isCancelSignal) return errVal;
    auto cp = keel::make_arc<NkErrorPayload>();
    cp->id = ep->id.clone();
    cp->message = ep->message.clone();
    cp->file = ep->file.clone();
    cp->line = ep->line;
    cp->stackList = ep->stackList;
    cp->isCancelSignal = false;
    return wrapTaskPayload("__nk_Error", cp, false);
}

} // namespace

keel::Atomic<bool> *nkCurrentWorkerCancelFlag() noexcept { return t_workerCancelFlag; }

bool nkCurrentWorkerIsCancelled() noexcept
{
    return t_workerCancelFlag != nullptr && t_workerCancelFlag->load(keel::MemoryOrder::Acquire);
}

void nkMarkInFlightCancelSignal(bool active) noexcept { t_inFlightCancelSignal = active; }

bool nkConsumeInFlightCancelSignal() noexcept
{
    const bool v = t_inFlightCancelSignal;
    t_inFlightCancelSignal = false;
    return v;
}

void nkSetInFlightErrorValue(const Value &errVal, bool isCancel) noexcept
{
    t_inFlightErrorVal = errVal;
    t_inFlightCancelSignal = isCancel;
}

bool nkConsumeInFlightErrorValue(Value &outErrVal, bool &outIsCancel) noexcept
{
    if (t_inFlightErrorVal.isUnset() || t_inFlightErrorVal.isNone()) return false;
    outErrVal = t_inFlightErrorVal;
    outIsCancel = t_inFlightCancelSignal;
    t_inFlightErrorVal = Value();
    t_inFlightCancelSignal = false;
    return true;
}

void nkClearInFlightErrorState() noexcept
{
    t_inFlightErrorVal = Value();
    t_inFlightCancelSignal = false;
}

void nkCheckWorkerCancel()
{
    if (nkCurrentWorkerIsCancelled()) {
        nkMarkInFlightCancelSignal(true);
        throw Error("Task was cancelled", 0, 0, "", "", "task:cancelled");
    }
}

keel::Mutex &nkGlobalOutputMutex() noexcept { static keel::Mutex mtx; return mtx; }
keel::Mutex &nkGlobalCallbackMutex() noexcept { static keel::Mutex mtx; return mtx; }

NkWorkerCancelGuard::NkWorkerCancelGuard(keel::Atomic<bool> *flag) noexcept : prev(t_workerCancelFlag)
{
    t_workerCancelFlag = flag;
}
NkWorkerCancelGuard::~NkWorkerCancelGuard() noexcept { t_workerCancelFlag = prev; }

Value nkDetachValueForSend(const Value &v, keel::Allocator *alloc)
{
    keel::Allocator *dstAlloc = alloc ? alloc : keel::default_allocator();
    if (!needsSendDetach(v)) return v;
    if (nkDenseNeedsSendDetach(v)) return makeDetachedDenseCopy(v, dstAlloc);
    const NkBasePayload *bp = nkTryPayload(v);
    if (!bp) return v;
    switch (bp->nkTag()) {
    case NkPayloadTag::Struct: {
        const auto *sp = static_cast<const NkStructPayload *>(bp);
        keel::Array<Value> fields;
        if (sp->storage) {
            fields.reserve(sp->storage->fields.size());
            for (const auto &f : sp->storage->fields) fields.push_back(nkDetachValueForSend(f, dstAlloc));
        }
        return makeNkStruct(sp->typeId, sp->structName.as_ref(), sp->fieldNames, keel::move(fields), dstAlloc);
    }
    case NkPayloadTag::List: {
        const auto *lp = static_cast<const NkListPayload *>(bp);
        keel::Array<Value> items;
        NkTypeId elemTy = kNkTypeAny;
        if (lp->storage) {
            elemTy = lp->storage->elemType;
            items.reserve(lp->storage->items.size());
            for (const auto &el : lp->storage->items) items.push_back(nkDetachValueForSend(el, dstAlloc));
        }
        return makeNkList(elemTy, keel::move(items), dstAlloc);
    }
    case NkPayloadTag::Dict: {
        const auto *dp = static_cast<const NkDictPayload *>(bp);
        NkTypeId kt = kNkTypeAny, vt = kNkTypeAny;
        if (dp->storage) { kt = dp->storage->keyType; vt = dp->storage->valType; }
        Value out = makeNkDict(kt, vt, dstAlloc);
        auto *od = static_cast<NkDictPayload *>(nkTryPayloadMut(out));
        if (dp->storage && od) {
            for (const auto &en : dp->storage->entries) {
                if (en.alive)
                    od->set(nkDetachValueForSend(en.key, dstAlloc), nkDetachValueForSend(en.val, dstAlloc), dstAlloc);
            }
        }
        return out;
    }
    case NkPayloadTag::BoxedMat: {
        const auto *bm = static_cast<const NkBoxedMatPayload *>(bp);
        keel::Array<Value> elems;
        if (bm->buf) {
            elems.reserve(bm->buf->elems.size());
            for (const auto &el : bm->buf->elems) elems.push_back(nkDetachValueForSend(el, dstAlloc));
        }
        return makeNkBoxedMat(bm->elemType, bm->elemTypeName.as_ref(), bm->dims.as_ref(), bm->nkRank, keel::move(elems), dstAlloc);
    }
    default:
        return v;
    }
}

NkTaskChannelState::NkTaskChannelState(keel::i64 cap, NkUiHost *ui) : capacity(cap), uiHost(ui)
{
    if (capacity < 0)
        throw Error("task.Channel capacity must be >= 0", 0, 0, "", "", "task:invalid_capacity");
    if (capacity > 0)
        ring = keel::MpmcRing<Value>(keel::as<keel::usize>(capacity), keel::default_allocator());
}

void NkTaskChannelState::send(const Value &v)
{
    Value msg = nkDetachValueForSend(v);
    if (capacity == 0) {
        keel::UniqueLock<keel::Mutex> lk(waitMtx);
        for (;;) {
            if (isClosed()) throw Error("Cannot send on closed task.Channel", 0, 0, "", "", "task:channel_closed");
            if (!hasRendezvousItem) {
                rendezvousVal = msg; hasRendezvousItem = true; rendezvousTaken = false;
                if (rdvWaitReceivers > 0u) notEmptyCv.notify_one();
                wakeUiHostIfAny(uiHost);
                while (!rendezvousTaken && !isClosed()) rdvTakenCv.wait(lk);
                if (rendezvousTaken) return;
                hasRendezvousItem = false; rendezvousVal = Value();
                throw Error("Cannot send on closed task.Channel", 0, 0, "", "", "task:channel_closed");
            }
            ++rdvWaitSenders; notFullCv.wait(lk); --rdvWaitSenders;
        }
    }
    if (isClosed()) throw Error("Cannot send on closed task.Channel", 0, 0, "", "", "task:channel_closed");
    if (ring.try_push(keel::move(msg))) {
        if (waitingReceivers.load(keel::MemoryOrder::Acquire) > 0u) {
            keel::LockGuard<keel::Mutex> lk(waitMtx);
            notEmptyCv.notify_one();
        }
        wakeUiHostIfAny(uiHost);
        return;
    }
    keel::UniqueLock<keel::Mutex> lk(waitMtx);
    waitingSenders.fetch_add(1u, keel::MemoryOrder::AcqRel);
    for (;;) {
        if (isClosed()) {
            waitingSenders.fetch_sub(1u, keel::MemoryOrder::AcqRel);
            throw Error("Cannot send on closed task.Channel", 0, 0, "", "", "task:channel_closed");
        }
        if (ring.try_push(msg)) {
            waitingSenders.fetch_sub(1u, keel::MemoryOrder::AcqRel);
            notEmptyCv.notify_one();
            wakeUiHostIfAny(uiHost);
            return;
        }
        notFullCv.wait(lk);
    }
}

bool NkTaskChannelState::trySend(const Value &v)
{
    if (isClosed()) return false;
    Value msg = nkDetachValueForSend(v);
    if (capacity == 0) {
        keel::LockGuard<keel::Mutex> lk(waitMtx);
        if (isClosed() || hasRendezvousItem || rdvWaitReceivers == 0u) return false;
        rendezvousVal = msg; hasRendezvousItem = true; rendezvousTaken = false;
        notEmptyCv.notify_one(); wakeUiHostIfAny(uiHost);
        return true;
    }
    if (!ring.try_push(keel::move(msg))) return false;
    if (waitingReceivers.load(keel::MemoryOrder::Acquire) > 0u) {
        keel::LockGuard<keel::Mutex> lk(waitMtx);
        notEmptyCv.notify_one();
    }
    wakeUiHostIfAny(uiHost);
    return true;
}

bool NkTaskChannelState::sendTimeout(const Value &v, keel::f64 seconds)
{
    keel::discard(requireNonNegTimeout(seconds, "task.Channel.sendTimeout"));
    if (isClosed()) return false;
    if (trySend(v)) return true;
    const keel::u64 deadline = keel::monotonic_ns() + timeoutSecToMs(seconds) * 1000000ULL;
    Value msg = nkDetachValueForSend(v);
    keel::UniqueLock<keel::Mutex> lk(waitMtx);
    if (capacity == 0) {
        for (;;) {
            if (isClosed()) return false;
            if (!hasRendezvousItem) {
                rendezvousVal = msg; hasRendezvousItem = true; rendezvousTaken = false;
                if (rdvWaitReceivers > 0u) notEmptyCv.notify_one();
                wakeUiHostIfAny(uiHost);
                while (!rendezvousTaken && !isClosed()) {
                    const keel::u64 now = keel::monotonic_ns();
                    if (now >= deadline) { hasRendezvousItem = false; rendezvousVal = Value(); return false; }
                    keel::discard(rdvTakenCv.wait_for_ms(lk, (deadline - now) / 1000000ULL + 1ULL));
                }
                return rendezvousTaken;
            }
            const keel::u64 now = keel::monotonic_ns();
            if (now >= deadline) return false;
            ++rdvWaitSenders;
            keel::discard(notFullCv.wait_for_ms(lk, (deadline - now) / 1000000ULL + 1ULL));
            --rdvWaitSenders;
        }
    }
    waitingSenders.fetch_add(1u, keel::MemoryOrder::AcqRel);
    for (;;) {
        if (isClosed()) { waitingSenders.fetch_sub(1u, keel::MemoryOrder::AcqRel); return false; }
        if (ring.try_push(msg)) {
            waitingSenders.fetch_sub(1u, keel::MemoryOrder::AcqRel);
            notEmptyCv.notify_one(); wakeUiHostIfAny(uiHost);
            return true;
        }
        const keel::u64 now = keel::monotonic_ns();
        if (now >= deadline) { waitingSenders.fetch_sub(1u, keel::MemoryOrder::AcqRel); return false; }
        keel::discard(notFullCv.wait_for_ms(lk, (deadline - now) / 1000000ULL + 1ULL));
    }
}

Value NkTaskChannelState::recv()
{
    if (capacity == 0) {
        keel::UniqueLock<keel::Mutex> lk(waitMtx);
        for (;;) {
            if (hasRendezvousItem) {
                Value out = rendezvousVal; rendezvousVal = Value();
                hasRendezvousItem = false; rendezvousTaken = true;
                rdvTakenCv.notify_all();
                if (rdvWaitSenders > 0u) notFullCv.notify_one();
                return out;
            }
            if (isClosed()) return Value::none();
            ++rdvWaitReceivers; notEmptyCv.wait(lk); --rdvWaitReceivers;
        }
    }
    Value out;
    if (ring.try_pop(out)) {
        if (waitingSenders.load(keel::MemoryOrder::Acquire) > 0u) {
            keel::LockGuard<keel::Mutex> lk(waitMtx);
            notFullCv.notify_one();
        }
        return out;
    }
    keel::UniqueLock<keel::Mutex> lk(waitMtx);
    waitingReceivers.fetch_add(1u, keel::MemoryOrder::AcqRel);
    for (;;) {
        if (ring.try_pop(out)) {
            waitingReceivers.fetch_sub(1u, keel::MemoryOrder::AcqRel);
            notFullCv.notify_one();
            return out;
        }
        if (isClosed()) { waitingReceivers.fetch_sub(1u, keel::MemoryOrder::AcqRel); return Value::none(); }
        notEmptyCv.wait(lk);
    }
}

Value NkTaskChannelState::tryRecv()
{
    if (capacity == 0) {
        keel::LockGuard<keel::Mutex> lk(waitMtx);
        if (!hasRendezvousItem) return Value::none();
        Value out = rendezvousVal; rendezvousVal = Value();
        hasRendezvousItem = false; rendezvousTaken = true;
        rdvTakenCv.notify_all();
        if (rdvWaitSenders > 0u) notFullCv.notify_one();
        return out;
    }
    Value out;
    if (!ring.try_pop(out)) return Value::none();
    if (waitingSenders.load(keel::MemoryOrder::Acquire) > 0u) {
        keel::LockGuard<keel::Mutex> lk(waitMtx);
        notFullCv.notify_one();
    }
    return out;
}

Value NkTaskChannelState::recvTimeout(keel::f64 seconds)
{
    keel::discard(requireNonNegTimeout(seconds, "task.Channel.recvTimeout"));
    Value out = tryRecv();
    if (!out.isNone()) return out;
    if (isClosed()) return Value::none();
    const keel::u64 deadline = keel::monotonic_ns() + timeoutSecToMs(seconds) * 1000000ULL;
    keel::UniqueLock<keel::Mutex> lk(waitMtx);
    if (capacity == 0) {
        for (;;) {
            if (hasRendezvousItem) {
                Value r = rendezvousVal; rendezvousVal = Value();
                hasRendezvousItem = false; rendezvousTaken = true;
                rdvTakenCv.notify_all();
                if (rdvWaitSenders > 0u) notFullCv.notify_one();
                return r;
            }
            if (isClosed()) return Value::none();
            const keel::u64 now = keel::monotonic_ns();
            if (now >= deadline) return Value::none();
            ++rdvWaitReceivers;
            keel::discard(notEmptyCv.wait_for_ms(lk, (deadline - now) / 1000000ULL + 1ULL));
            --rdvWaitReceivers;
        }
    }
    waitingReceivers.fetch_add(1u, keel::MemoryOrder::AcqRel);
    for (;;) {
        if (ring.try_pop(out)) {
            waitingReceivers.fetch_sub(1u, keel::MemoryOrder::AcqRel);
            notFullCv.notify_one();
            return out;
        }
        if (isClosed()) { waitingReceivers.fetch_sub(1u, keel::MemoryOrder::AcqRel); return Value::none(); }
        const keel::u64 now = keel::monotonic_ns();
        if (now >= deadline) { waitingReceivers.fetch_sub(1u, keel::MemoryOrder::AcqRel); return Value::none(); }
        keel::discard(notEmptyCv.wait_for_ms(lk, (deadline - now) / 1000000ULL + 1ULL));
    }
}

void NkTaskChannelState::close() noexcept
{
    keel::LockGuard<keel::Mutex> lk(waitMtx);
    closed.store(true, keel::MemoryOrder::Release);
    notEmptyCv.notify_all();
    notFullCv.notify_all();
    rdvTakenCv.notify_all();
    wakeUiHostIfAny(uiHost);
}

keel::Arc<NativePayload> NkTaskChannelPayload::clone(keel::Allocator *) const
{
    auto cp = keel::make_arc<NkTaskChannelPayload>();
    cp->elemType = elemType; cp->state = state;
    return cp;
}

keel::Arc<NativePayload> NkTaskMutexPayload::clone(keel::Allocator *) const
{
    auto cp = keel::make_arc<NkTaskMutexPayload>();
    cp->innerType = innerType; cp->state = state;
    return cp;
}

NkTaskShared::~NkTaskShared() noexcept
{
    cancelFlag.store(true, keel::MemoryOrder::Release);
    if (isTimer) {
        joinThread();
    } else {
        keel::LockGuard<keel::Mutex> lk(joinMtx);
        if (thread.joinable()) thread.detach();
    }
}

void NkTaskShared::cancel() noexcept { cancelFlag.store(true, keel::MemoryOrder::Release); }

void NkTaskShared::joinThread() noexcept
{
    keel::LockGuard<keel::Mutex> lk(joinMtx);
    if (thread.joinable()) thread.join();
}

Value NkTaskShared::join()
{
    joinThread();
    keel::UniqueLock<keel::Mutex> lk(mtx);
    while (!done.load(keel::MemoryOrder::Acquire)) doneCv.wait(lk);
    joined = true;
    if (hasError) {
        Value errVal = resultOrErr;
        bool keepCancel = false;
        if (!nkCurrentWorkerIsCancelled()) {
            errVal = clearCancelFlagOnErrorVal(errVal);
        } else if (const auto *bp = nkTryPayload(errVal);
                   bp && bp->nkTag() == NkPayloadTag::ErrorVal
                   && static_cast<const NkErrorPayload *>(bp)->isCancelSignal) {
            keepCancel = true;
        }
        nkSetInFlightErrorValue(errVal, keepCancel);
        throw nkErrorValueToException(errVal);
    }
    return resultOrErr;
}

void NkTaskRegistry::track(keel::Arc<NkTaskShared> shared)
{
    keel::Array<keel::Arc<NkTaskShared>> finished;
    {
        keel::LockGuard<keel::Mutex> lk(mtx);
        keel::usize w = 0u;
        for (keel::usize i = 0u; i < active.size(); ++i) {
            if (active[i] && active[i]->done.load(keel::MemoryOrder::Acquire))
                finished.push_back(keel::move(active[i]));
            else
                active[w++] = keel::move(active[i]);
        }
        active.resize(w);
        active.push_back(keel::move(shared));
    }
    for (auto &f : finished) f->joinThread();
}

void NkTaskRegistry::cancelAndJoinAll() noexcept
{
    keel::Array<keel::Arc<NkTaskShared>> pending;
    {
        keel::LockGuard<keel::Mutex> lk(mtx);
        pending = keel::move(active);
        active.clear();
    }
    for (auto &t : pending) {
        if (t) t->cancelFlag.store(true, keel::MemoryOrder::Release);
    }
    for (auto &t : pending) {
        if (t) t->joinThread();
    }
}

keel::Arc<NativePayload> NkTaskHandlePayload::clone(keel::Allocator *) const
{
    auto cp = keel::make_arc<NkTaskHandlePayload>();
    cp->retType = retType; cp->shared = shared;
    return cp;
}

Value makeNkTaskChannel(NkTypeId elemType, keel::i64 capacity, NkUiHost *uiHost)
{
    auto p = keel::make_arc<NkTaskChannelPayload>();
    p->elemType = elemType;
    p->state = keel::make_arc<NkTaskChannelState>(capacity, uiHost);
    return wrapTaskPayload("__nk_task.Channel", p);
}

Value makeNkTaskMutex(NkTypeId innerType, const Value &initial)
{
    auto p = keel::make_arc<NkTaskMutexPayload>();
    p->innerType = innerType;
    p->state = keel::make_arc<NkTaskMutexState>();
    p->state->value = nkDetachValueForSend(initial);
    return wrapTaskPayload("__nk_task.Mutex", p);
}

Value makeNkTaskHandle(NkTypeId retType, keel::Arc<NkTaskShared> shared)
{
    auto p = keel::make_arc<NkTaskHandlePayload>();
    p->retType = retType;
    p->shared = keel::move(shared);
    return wrapTaskPayload("__nk_task.Handle", p);
}

} // namespace numkit
