// src/engine/nk_vm_task.hpp
// Thread-safe use("task") payloads (Channel, Mutex, Handle) and worker helpers.
#pragma once

#include <keel/atomic.h>
#include <keel/mpmc_ring.h>
#include <keel/sync.h>
#include <keel/thread.h>
#include "common/nk_payloads.hpp"

namespace numkit {

struct NkCompiledProgram;
class NkUiHost;

struct NkTaskChannelState
{
    keel::i64 capacity = 0;
    keel::MpmcRing<Value> ring;
    keel::Atomic<bool> closed{false};
    keel::Atomic<keel::u32> waitingSenders{0u};
    keel::Atomic<keel::u32> waitingReceivers{0u};
    keel::Mutex waitMtx;
    keel::CondVar notEmptyCv;
    keel::CondVar notFullCv;
    // Rendezvous state (used only when capacity == 0)
    bool hasRendezvousItem = false;
    bool rendezvousTaken = false;
    Value rendezvousVal;
    keel::u32 rdvWaitReceivers = 0u;
    keel::u32 rdvWaitSenders = 0u;
    keel::CondVar rdvTakenCv;
    NkUiHost *uiHost = nullptr;

    explicit NkTaskChannelState(keel::i64 cap, NkUiHost *ui);
    void send(const Value &v);
    bool trySend(const Value &v);
    bool sendTimeout(const Value &v, keel::f64 seconds);
    Value recv();
    Value tryRecv();
    Value recvTimeout(keel::f64 seconds);
    void close() noexcept;
    [[nodiscard]] bool isClosed() const noexcept { return closed.load(keel::MemoryOrder::Acquire); }
};

struct NkTaskChannelPayload final : NkBasePayload
{
    NkTypeId elemType = kNkTypeAny;
    keel::Arc<NkTaskChannelState> state;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::TaskChannel; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "task.Channel"; }
};

struct NkTaskMutexState
{
    keel::Mutex mtx;
    Value value;
};

struct NkTaskMutexPayload final : NkBasePayload
{
    NkTypeId innerType = kNkTypeAny;
    keel::Arc<NkTaskMutexState> state;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::TaskMutex; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "task.Mutex"; }
};

struct NkTaskShared
{
    keel::Mutex mtx;
    keel::Mutex joinMtx;
    keel::CondVar doneCv;
    keel::Atomic<bool> cancelFlag{false};
    keel::Atomic<bool> done{false};
    bool joined = false;
    bool hasError = false;
    bool isTimer = false;
    Value resultOrErr;
    keel::Arc<const NkCompiledProgram> progKeepAlive;
    keel::Thread thread;

    ~NkTaskShared() noexcept;
    void cancel() noexcept;
    void joinThread() noexcept;
    Value join();
};

struct NkTaskRegistry
{
    keel::Mutex mtx;
    keel::Array<keel::Arc<NkTaskShared>> active;

    void track(keel::Arc<NkTaskShared> shared);
    void cancelAndJoinAll() noexcept;
};

struct NkTaskHandlePayload final : NkBasePayload
{
    NkTypeId retType = kNkTypeVoid;
    keel::Arc<NkTaskShared> shared;

    [[nodiscard]] NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::TaskHandle; }
    [[nodiscard]] keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override;
    [[nodiscard]] keel::StringRef concreteClassName() const noexcept override { return "task.Handle"; }
};

[[nodiscard]] Value makeNkTaskChannel(NkTypeId elemType, keel::i64 capacity, NkUiHost *uiHost);
[[nodiscard]] Value makeNkTaskMutex(NkTypeId innerType, const Value &initial);
[[nodiscard]] Value makeNkTaskHandle(NkTypeId retType, keel::Arc<NkTaskShared> shared);
[[nodiscard]] Value nkDetachValueForSend(const Value &v, keel::Allocator *alloc = nullptr);
[[nodiscard]] bool nkDenseNeedsSendDetach(const Value &v) noexcept;

[[nodiscard]] keel::Atomic<bool> *nkCurrentWorkerCancelFlag() noexcept;
[[nodiscard]] bool nkCurrentWorkerIsCancelled() noexcept;
void nkMarkInFlightCancelSignal(bool active) noexcept;
[[nodiscard]] bool nkConsumeInFlightCancelSignal() noexcept;
void nkSetInFlightErrorValue(const Value &errVal, bool isCancel) noexcept;
[[nodiscard]] bool nkConsumeInFlightErrorValue(Value &outErrVal, bool &outIsCancel) noexcept;
void nkClearInFlightErrorState() noexcept;
void nkCheckWorkerCancel();
keel::Mutex &nkGlobalOutputMutex() noexcept;
keel::Mutex &nkGlobalCallbackMutex() noexcept;

struct NkWorkerCancelGuard
{
    keel::Atomic<bool> *prev = nullptr;
    explicit NkWorkerCancelGuard(keel::Atomic<bool> *flag) noexcept;
    ~NkWorkerCancelGuard() noexcept;
};

} // namespace numkit
