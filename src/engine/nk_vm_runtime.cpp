// src/engine/nk_vm_runtime.cpp
// NkVm lifecycle, PausedState save/restore, frame stack, exception/defer unwinder,
// debug session control, and callable sync invocation.
#include "engine/nk_vm.hpp"
#include "engine/nk_vm_ffi.hpp"
#include "engine/nk_vm_task.hpp"
#include "common/debug_hook.hpp"
#include "common/environment.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/session_context.hpp"

#include <keel/format.h>
#include <numkit/value/error.hpp>

namespace numkit {

struct NkVm::PausedState
{
    const NkCompiledProgram *prog = nullptr;
    keel::Array<NkModuleGlobals> modGlobals;
    keel::Array<Value> regStack;
    keel::Array<NkFrame> frames;
    keel::Array<keel::u32> pendingInitOrder;
    keel::usize pendingInitPos = 0u;
    bool paused = false;
    bool waitingForMVm = false;
    keel::usize pendingMReg = 0u;
    keel::u32 pendingMReq = 0u;
    bool allowInternal = false;
    Value result;
};

NkVm::NkVm(EngineImpl &eng) noexcept
    : eng_(eng)
    , taskReg_(keel::make_unique<NkTaskRegistry>())
{}

NkVm::~NkVm()
{
    cancelAndJoinBackgroundTasks();
    if (eng_.funcs) {
        keel::LockGuard<keel::Mutex> lk(nkGlobalCallbackMutex());
        for (const auto &nm : registeredCbNames_)
            eng_.funcs->state().externalFuncs.remove(nm.as_ref());
    }
    registeredCbNames_.clear();
}

void NkVm::cancelAndJoinBackgroundTasks() noexcept
{
    if (taskReg_) taskReg_->cancelAndJoinAll();
}

keel::UniquePtr<NkVm::PausedState> NkVm::savePausedState()
{
    auto st = keel::make_unique<PausedState>();
    st->prog = prog_;
    st->modGlobals.reserve(modGlobals_.size());
    for (const auto &mg : modGlobals_) {
        NkModuleGlobals cp;
        cp.initialized = mg.initialized;
        cp.slots = mg.slots.clone();
        st->modGlobals.push_back(keel::move(cp));
    }
    st->regStack = regStack_.clone();
    st->frames.reserve(frames_.size());
    for (const auto &fr : frames_) {
        NkFrame fc;
        fc.chunk = fr.chunk;
        fc.pc = fr.pc;
        fc.regBase = fr.regBase;
        fc.retDstBase = fr.retDstBase;
        fc.retRequested = fr.retRequested;
        fc.isTopLevel = fr.isTopLevel;
        fc.activeCaptures = fr.activeCaptures.clone();
        fc.defers = fr.defers.clone();
        fc.tries = fr.tries.clone();
        fc.borrows = fr.borrows.clone();
        fc.unwind = fr.unwind;
        fc.savedDeferUnwinds = fr.savedDeferUnwinds.clone();
        fc.inDefer = fr.inDefer;
        st->frames.push_back(keel::move(fc));
    }
    st->pendingInitOrder = pendingInitOrder_.clone();
    st->pendingInitPos = pendingInitPos_;
    st->paused = paused_;
    st->waitingForMVm = waitingForMVm_;
    st->pendingMReg = pendingMReg_;
    st->pendingMReq = pendingMReq_;
    st->allowInternal = allowInternal_;
    st->result = result_;
    return st;
}

void NkVm::restorePausedState(keel::UniquePtr<PausedState> st)
{
    if (!st) return;
    prog_ = st->prog;
    modGlobals_ = keel::move(st->modGlobals);
    regStack_ = keel::move(st->regStack);
    frames_ = keel::move(st->frames);
    pendingInitOrder_ = keel::move(st->pendingInitOrder);
    pendingInitPos_ = st->pendingInitPos;
    paused_ = st->paused;
    waitingForMVm_ = st->waitingForMVm;
    pendingMReg_ = st->pendingMReg;
    pendingMReq_ = st->pendingMReq;
    allowInternal_ = st->allowInternal;
    result_ = st->result;
}

void NkVm::completePausedMCall(const Value &val)
{
    if (!waitingForMVm_) return;
    waitingForMVm_ = false;
    if (pendingMReq_ >= 1u && pendingMReg_ < regStack_.size())
        regStack_[pendingMReg_] = marshalMToNk(val, false);
}

void NkVm::prepareProgram(const NkCompiledProgram &prog)
{
    prog_ = &prog;
    modGlobals_.clear();
    modGlobals_.resize(prog.modules.size());
    for (keel::usize i = 0u; i < prog.modules.size(); ++i)
        modGlobals_[i].slots.resize(prog.modules[i].numGlobals);
    regStack_.clear();
    regStack_.reserve(2048u);
    frames_.clear();
    pendingInitOrder_ = prog.initOrder.clone();
    pendingInitPos_ = 0u;
    paused_ = false;
    waitingForMVm_ = false;
    pendingMReg_ = 0u;
    pendingMReq_ = 0u;
    result_ = Value();
}

void NkVm::pushFrame(keel::u32 chunkId, keel::ArrayRef<Value> args, keel::u32 retDstBase,
                     keel::u32 retReq, bool isTopLevel,
                     keel::ArrayRef<keel::Arc<NkCaptureSlot>> captures)
{
    if (!prog_ || chunkId >= prog_->chunks.size())
        throw Error("Invalid .nk chunk id", 0, 0, "", "", "nk:internal");
    if (frames_.size() >= 1024u)
        throw Error("Stack overflow in .nk execution", 0, 0, "", "", "nk:stack_overflow");
    const NkChunk &ch = prog_->chunks[chunkId];
    const keel::usize base = regStack_.size();
    regStack_.resize(base + ch.numRegs);
    for (keel::usize i = 0u; i < keel::min<keel::usize>(args.size(), ch.numParams); ++i)
        regStack_[base + i] = args[i];
    NkFrame fr;
    fr.chunk = &ch;
    fr.regBase = base;
    fr.retDstBase = retDstBase;
    fr.retRequested = retReq;
    fr.isTopLevel = isTopLevel;
    fr.activeCaptures.reserve(captures.size());
    for (const auto &c : captures) fr.activeCaptures.push_back(c);
    frames_.push_back(keel::move(fr));
    if (!isWorkerVm_) {
        if (DebugHook *dh = eng_.session->debugHook()) {
            DebugCallFrame dcf;
            dcf.file = ch.filePath.clone();
            dcf.functionName = ch.name.clone();
            dcf.line = ch.sourceMap.empty() ? keel::u16{1} : keel::as<keel::u16>(ch.sourceMap[0].line);
            dh->pushFrame(keel::move(dcf));
        }
    }
}

void NkVm::beginDeferUnwind(NkFrame &fr, keel::u16 targetScope)
{
    if (!fr.defers.empty() && fr.defers.back().scopeDepth >= targetScope) {
        const NkDeferEntry de = fr.defers.back();
        fr.defers.pop_back();
        fr.inDefer = true;
        fr.pc = de.handlerPc;
        return;
    }
    fr.inDefer = false;
}

keel::Array<CallStackFrame> NkVm::captureCurrentStack(keel::i32 &outLine, keel::i32 &outCol) const
{
    outLine = 0;
    outCol = 0;
    keel::Array<CallStackFrame> stack;
    stack.reserve(frames_.size());
    for (keel::usize idx = frames_.size(); idx > 0u; --idx) {
        const NkFrame &fr = frames_[idx - 1u];
        if (!fr.chunk) continue;
        const keel::usize pcIdx = (fr.pc > 0u && fr.pc <= fr.chunk->sourceMap.size()) ? (fr.pc - 1u) : 0u;
        const NkSourceLoc loc = (pcIdx < fr.chunk->sourceMap.size()) ? fr.chunk->sourceMap[pcIdx] : NkSourceLoc{};
        CallStackFrame sf;
        sf.file = fr.chunk->filePath.clone();
        sf.name = fr.chunk->name.clone();
        sf.line = keel::as<keel::i32>(loc.line);
        sf.col = keel::as<keel::i32>(loc.col);
        if (stack.empty()) {
            outLine = sf.line;
            outCol = sf.col;
        }
        stack.push_back(keel::move(sf));
    }
    return stack;
}

void NkVm::handleRuntimeException(const Value &errVal, bool isCancel)
{
    Value curErr = errVal;
    bool curCancel = isCancel;
    auto stampCancel = [](const Value &ev) -> Value {
        const auto *bp = nkTryPayload(ev);
        if (!bp || bp->nkTag() != NkPayloadTag::ErrorVal) return ev;
        const auto *ep = static_cast<const NkErrorPayload *>(bp);
        if (ep->isCancelSignal) return ev;
        auto cp = keel::make_arc<NkErrorPayload>();
        cp->id = ep->id.clone();
        cp->message = ep->message.clone();
        cp->file = ep->file.clone();
        cp->line = ep->line;
        cp->stackList = ep->stackList;
        cp->isCancelSignal = true;
        auto st = keel::make_arc<ObjectState>();
        st->className = keel::String::from("__nk_Error");
        st->native = keel::move(cp);
        return objects::create("__nk_Error", keel::move(st), false);
    };

    auto appendSuppressed = [](const Value &secVal, const Value &primVal) -> Value {
        const auto *sbp = nkTryPayload(secVal);
        const auto *pbp = nkTryPayload(primVal);
        if (!sbp || sbp->nkTag() != NkPayloadTag::ErrorVal || !pbp || pbp->nkTag() != NkPayloadTag::ErrorVal)
            return secVal;
        const auto *sep = static_cast<const NkErrorPayload *>(sbp);
        const auto *pep = static_cast<const NkErrorPayload *>(pbp);
        keel::Array<Value> items;
        if (const auto *lbp = nkTryPayload(sep->stackList); lbp && lbp->nkTag() == NkPayloadTag::List) {
            const auto *lp = static_cast<const NkListPayload *>(lbp);
            if (lp->storage) items = lp->storage->items.clone();
        }
        items.push_back(nkMakeStr(keel::format("suppressed [{}]: {}", pep->id, pep->message)));
        auto cp = keel::make_arc<NkErrorPayload>();
        cp->id = sep->id.clone();
        cp->message = sep->message.clone();
        cp->file = sep->file.clone();
        cp->line = sep->line;
        cp->stackList = makeNkList(kNkTypeStr, keel::move(items));
        cp->isCancelSignal = sep->isCancelSignal;
        auto st = keel::make_arc<ObjectState>();
        st->className = keel::String::from("__nk_Error");
        st->native = keel::move(cp);
        return objects::create("__nk_Error", keel::move(st), false);
    };

    while (!frames_.empty()) {
        NkFrame &fr = frames_.back();
        const keel::usize curDeferDepth = fr.savedDeferUnwinds.size();
        bool inAnyActiveDefer = false;
        for (const auto &af : frames_) {
            if (!af.savedDeferUnwinds.empty()) { inAnyActiveDefer = true; break; }
        }

        // 1. Local try/catch at the current defer depth catches non-cancel exceptions
        //    and also suspends cancel piercing while inside any active defer body (§4.6.2, §6.2).
        if ((!curCancel || inAnyActiveDefer) && !fr.tries.empty() && fr.tries.back().deferDepth == curDeferDepth) {
            const NkTryHandler th = fr.tries.back();
            if (fr.defers.size() > th.deferCount) {
                const NkDeferEntry de = fr.defers.back();
                fr.defers.pop_back();
                NkUnwindState uw;
                uw.mode = NkUnwindState::Mode::Exception;
                uw.hasError = true;
                uw.errorVal = curErr;
                uw.isCancelSignal = curCancel;
                fr.savedDeferUnwinds.push_back(keel::move(uw));
                fr.unwind = NkUnwindState{};
                fr.inDefer = true;
                fr.pc = de.handlerPc;
                return;
            }
            abortBorrows(fr, th.borrowDepth);
            fr.tries.pop_back();
            *regPtr(fr, th.catchReg) = curErr;
            fr.unwind = NkUnwindState{};
            fr.inDefer = !fr.savedDeferUnwinds.empty();
            fr.pc = th.catchPc;
            return;
        }

        // 2. Exception escaping out of an active defer body records suppressed primary error
        //    and inherits outer isCancelSignal (§4.6.2, §6.2).
        if (!fr.savedDeferUnwinds.empty()) {
            while (!fr.tries.empty() && fr.tries.back().deferDepth == curDeferDepth)
                fr.tries.pop_back();
            NkUnwindState outer = fr.savedDeferUnwinds.back();
            fr.savedDeferUnwinds.pop_back();
            fr.inDefer = !fr.savedDeferUnwinds.empty();
            if (outer.mode == NkUnwindState::Mode::Exception && outer.hasError) {
                curErr = appendSuppressed(curErr, outer.errorVal);
            }
            if (outer.isCancelSignal) {
                curCancel = true;
                curErr = stampCancel(curErr);
            }
            continue;
        }

        // 3. Top-level frame unwind (deferDepth == 0): cancel pierces all remaining tries.
        if (curCancel) fr.tries.clear();
        fr.unwind.mode = NkUnwindState::Mode::Exception;
        fr.unwind.hasError = true;
        fr.unwind.errorVal = curErr;
        fr.unwind.isCancelSignal = curCancel;
        if (!fr.defers.empty()) {
            const NkDeferEntry de = fr.defers.back();
            fr.defers.pop_back();
            fr.savedDeferUnwinds.push_back(fr.unwind);
            fr.unwind = NkUnwindState{};
            fr.inDefer = true;
            fr.pc = de.handlerPc;
            return;
        }
        abortBorrows(fr, 0u);
        if (!isWorkerVm_) {
            if (DebugHook *dh = eng_.session->debugHook()) dh->popFrame();
        }
        const bool wasTop = fr.isTopLevel;
        const keel::usize base = fr.regBase;
        frames_.pop_back();
        regStack_.resize(base);
        if (wasTop) break;
    }
    nkSetInFlightErrorValue(curErr, curCancel);
    throw nkErrorValueToException(curErr);
}

Value NkVm::executeProgram(keel::Arc<const NkCompiledProgram> progArc, bool allowInternal)
{
    progArc_ = progArc;
    return executeProgram(*progArc, allowInternal);
}

Value NkVm::executeProgram(const NkCompiledProgram &prog, bool allowInternal)
{
    nkClearInFlightErrorState();
    struct ErrClearGuard { ~ErrClearGuard() noexcept { nkClearInFlightErrorState(); } } _ecg;
    allowInternal_ = allowInternal;
    prepareProgram(prog);
    while (pendingInitPos_ < pendingInitOrder_.size()) {
        const keel::u32 mi = pendingInitOrder_[pendingInitPos_++];
        if (!modGlobals_[mi].initialized && prog.modules[mi].initChunkId != kNkInvalidId) {
            modGlobals_[mi].initialized = true;
            pushFrame(prog.modules[mi].initChunkId, {}, 0u, 0u, true);
            keel::discard(runLoop(false));
        }
    }
    const keel::u32 mainCid = prog.modules[prog.entryModuleId].mainChunkId;
    if (mainCid != kNkInvalidId) {
        pushFrame(mainCid, {}, 0u, 1u, true);
        keel::discard(runLoop(false));
    }
    return takeResult();
}

void NkVm::syncEntryGlobalsToWorkspace()
{
    if (!prog_ || prog_->entryModuleId >= prog_->modules.size()
        || prog_->entryModuleId >= modGlobals_.size())
        return;
    const auto &entryMod = prog_->modules[prog_->entryModuleId];
    const auto &gSlots = modGlobals_[prog_->entryModuleId].slots;
    Environment &wenv = eng_.session->workspaceEnv();
    for (const auto &[nm, slot] : entryMod.globalSlots) {
        if (slot < gSlots.size() && !gSlots[slot].isUnset() && !gSlots[slot].isDeleted())
            wenv.set(nm.as_ref(), gSlots[slot]);
    }
}

ExecStatus NkVm::startDebug(keel::Arc<const NkCompiledProgram> progArc, DebugAction initialAction)
{
    progArc_ = progArc;
    return startDebug(*progArc, initialAction);
}

ExecStatus NkVm::startDebug(const NkCompiledProgram &prog, DebugAction initialAction)
{
    allowInternal_ = true;
    prepareProgram(prog);
    if (DebugHook *dh = eng_.session->debugHook()) dh->reset(initialAction);
    while (pendingInitPos_ < pendingInitOrder_.size()) {
        const keel::u32 mi = pendingInitOrder_[pendingInitPos_++];
        if (!modGlobals_[mi].initialized && prog.modules[mi].initChunkId != kNkInvalidId) {
            modGlobals_[mi].initialized = true;
            pushFrame(prog.modules[mi].initChunkId, {}, 0u, 0u, true);
            const ExecStatus st = runLoop(true);
            if (st == ExecStatus::Paused) { paused_ = true; return ExecStatus::Paused; }
        }
    }
    const keel::u32 mainCid = prog.modules[prog.entryModuleId].mainChunkId;
    if (mainCid != kNkInvalidId) {
        pushFrame(mainCid, {}, 0u, 1u, true);
        const ExecStatus st = runLoop(true);
        paused_ = (st == ExecStatus::Paused);
        return st;
    }
    paused_ = false;
    return ExecStatus::Completed;
}

ExecStatus NkVm::resumeDebug(DebugAction action)
{
    if (DebugHook *dh = eng_.session->debugHook())
        dh->setResumeAction(action, keel::as<keel::i32>(frames_.size()));
    paused_ = false;
    while (true) {
        if (!frames_.empty()) {
            const ExecStatus st = runLoop(true);
            if (st == ExecStatus::Paused) { paused_ = true; return ExecStatus::Paused; }
        }
        if (pendingInitPos_ < pendingInitOrder_.size()) {
            const keel::u32 mi = pendingInitOrder_[pendingInitPos_++];
            if (!modGlobals_[mi].initialized && prog_->modules[mi].initChunkId != kNkInvalidId) {
                modGlobals_[mi].initialized = true;
                pushFrame(prog_->modules[mi].initChunkId, {}, 0u, 0u, true);
                continue;
            }
            continue;
        }
        break;
    }
    return ExecStatus::Completed;
}

void NkVm::abortDebug()
{
    while (!frames_.empty()) {
        abortBorrows(frames_.back(), 0u);
        if (DebugHook *dh = eng_.session->debugHook()) dh->popFrame();
        frames_.pop_back();
    }
    regStack_.clear();
    paused_ = false;
    waitingForMVm_ = false;
}

keel::Array<Value> NkVm::invokeChunkSync(const NkCompiledProgram &prog, keel::u32 chunkId,
                                         keel::ArrayRef<Value> args, keel::u32 nRequested,
                                         keel::ArrayRef<keel::Arc<NkCaptureSlot>> captures)
{
    const NkCompiledProgram *prevProg = prog_;
    prog_ = &prog;
    const keel::usize targetDepth = frames_.size();
    const keel::usize outBase = regStack_.size();
    regStack_.resize(outBase + keel::max<keel::u32>(1u, nRequested));
    pushFrame(chunkId, args, keel::as<keel::u32>(outBase), nRequested, false, captures);
    while (frames_.size() > targetDepth) {
        try {
            keel::discard(runLoop(false, targetDepth));
        } catch (...) {
            prog_ = prevProg;
            throw;
        }
    }
    keel::Array<Value> outs;
    outs.reserve(nRequested);
    for (keel::u32 i = 0u; i < nRequested; ++i) outs.push_back(regStack_[outBase + i]);
    regStack_.resize(outBase);
    prog_ = prevProg;
    return outs;
}

keel::Array<Value> NkVm::invokeValueSync(const Value &fnVal, keel::ArrayRef<Value> args,
                                         keel::u32 nRequested)
{
    if (const auto *bp = nkTryPayload(fnVal); bp && bp->nkTag() == NkPayloadTag::Closure) {
        const auto *cl = static_cast<const NkClosurePayload *>(bp);
        return invokeChunkSync(*prog_, cl->chunkId, args, nRequested, cl->captures.as_ref());
    }
    if (const auto *bp = nkTryPayload(fnVal); bp && bp->nkTag() == NkPayloadTag::FfiBoundFn) {
        return invokeFfiBoundFn(fnVal, args, nRequested);
    }
    if (fnVal.isFuncHandle())
        return eng_.eval->callFunctionHandleMulti(fnVal, args, nRequested);
    throw Error("Value is not callable", 0, 0, "", "", "nk:not_callable");
}

const NkChunk *NkVm::frameChunkAt(keel::usize depthFromTop) const noexcept
{
    if (depthFromTop >= frames_.size()) return nullptr;
    return frames_[frames_.size() - 1u - depthFromTop].chunk;
}

keel::u32 NkVm::framePcAt(keel::usize depthFromTop) const noexcept
{
    if (depthFromTop >= frames_.size()) return 0u;
    return frames_[frames_.size() - 1u - depthFromTop].pc;
}

Value *NkVm::frameRegPtr(keel::usize depthFromTop, keel::u16 reg) noexcept
{
    if (depthFromTop >= frames_.size()) return nullptr;
    const NkFrame &fr = frames_[frames_.size() - 1u - depthFromTop];
    if (reg >= fr.chunk->numRegs) return nullptr;
    return &regStack_[fr.regBase + reg];
}

} // namespace numkit
