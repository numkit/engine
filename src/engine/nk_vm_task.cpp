// src/engine/nk_vm_task.cpp
// NkVm use("task") module dispatch: spawn, parMap, sleep, every, and handle methods.
#include "engine/nk_vm_task.hpp"
#include "engine/nk_vm.hpp"
#include "engine/engine_impl.hpp"

#include <keel/format.h>
#include <keel/math.h>
#include <keel/thread_pool.h>
#include <keel/time.h>
#include <numkit/engine/nk_ui_host.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

keel::Array<keel::Arc<NkCaptureSlot>> detachCaptures(const NkClosurePayload &cl)
{
    keel::Array<keel::Arc<NkCaptureSlot>> caps;
    caps.reserve(cl.captures.size());
    for (const auto &c : cl.captures) {
        auto nc = keel::make_arc<NkCaptureSlot>();
        if (c) nc->value = nkDetachValueForSend(c->value);
        caps.push_back(keel::move(nc));
    }
    return caps;
}

keel::Array<NkModuleGlobals> snapshotGlobals(keel::ArrayRef<NkModuleGlobals> parent)
{
    keel::Array<NkModuleGlobals> gSnap;
    gSnap.reserve(parent.size());
    for (const auto &mg : parent) {
        NkModuleGlobals gc;
        gc.initialized = mg.initialized;
        gc.slots.reserve(mg.slots.size());
        for (const auto &sv : mg.slots) gc.slots.push_back(nkDetachValueForSend(sv));
        gSnap.push_back(keel::move(gc));
    }
    return gSnap;
}

Value clearCancelFlagOnError(const Value &errVal)
{
    const auto *bp = nkTryPayload(errVal);
    if (!bp || bp->nkTag() != NkPayloadTag::ErrorVal) return errVal;
    const auto *ep = static_cast<const NkErrorPayload *>(bp);
    if (!ep->isCancelSignal) return errVal;
    auto cp = keel::make_arc<NkErrorPayload>();
    cp->id = ep->id.clone(); cp->message = ep->message.clone(); cp->file = ep->file.clone();
    cp->line = ep->line; cp->stackList = ep->stackList; cp->isCancelSignal = false;
    auto st = keel::make_arc<ObjectState>();
    st->className = keel::String::from("__nk_Error");
    st->native = keel::move(cp);
    return objects::create("__nk_Error", keel::move(st), false);
}

Value packParMapResult(keel::Array<Value> &&results, const Value &src, bool isRange, bool isList)
{
    if (isList) return makeNkList(kNkTypeAny, keel::move(results));
    const keel::usize n = results.size();
    Dims outDims = isRange ? Dims(1u, n) : src.dims();
    keel::u8 outRank = isRange ? keel::u8{2}
        : (src.isNkMatrix() ? src.nkRank() : keel::max<keel::u8>(2u, keel::as<keel::u8>(src.dims().ndim())));
    if (n == 0u) return Value::nkMatrix(outDims, ValueType::DOUBLE, outRank);
    bool allDense = true;
    ValueType commonVt = results[0].type();
    for (keel::usize i = 0u; i < n; ++i) {
        const Value &rv = results[i];
        if (rv.isNone() || rv.isObject() || rv.isFuncHandle() || rv.isNkMatrix() || rv.isText() || rv.numel() != 1u) {
            allDense = false;
            break;
        }
        if (rv.type() != commonVt) {
            auto isNum = [](ValueType vt) noexcept {
                return vt == ValueType::DOUBLE || vt == ValueType::SINGLE
                    || vt == ValueType::COMPLEX || vt == ValueType::COMPLEX_SINGLE
                    || isSignedIntegerType(vt) || isUnsignedIntegerType(vt);
            };
            if (isNum(rv.type()) && isNum(commonVt))
                commonVt = (rv.type() == ValueType::COMPLEX || commonVt == ValueType::COMPLEX) ? ValueType::COMPLEX : ValueType::DOUBLE;
            else { allDense = false; break; }
        }
    }
    if (allDense && (commonVt == ValueType::DOUBLE || commonVt == ValueType::SINGLE
                     || commonVt == ValueType::COMPLEX || commonVt == ValueType::COMPLEX_SINGLE
                     || commonVt == ValueType::LOGICAL
                     || isSignedIntegerType(commonVt) || isUnsignedIntegerType(commonVt))) {
        Value out = Value::nkMatrixUninit(outDims, commonVt, outRank);
        for (keel::usize i = 0u; i < n; ++i) nkSetElem(out, i, results[i]);
        return out;
    }
    keel::SmallArray<keel::usize, 4> shape;
    for (keel::usize k = 0u; k < outRank; ++k) shape.push_back(nkDim(outDims, k));
    return makeNkBoxedMat(kNkTypeAny, "any", shape.as_ref(), outRank, keel::move(results));
}

} // namespace

void NkVm::initAsWorkerFrom(const NkCompiledProgram &prog, keel::ArrayRef<NkModuleGlobals> parentGlobals,
                            keel::Atomic<bool> *cancelFlag, bool allowInternal)
{
    prog_ = &prog;
    isWorkerVm_ = true;
    workerCancelFlag_ = cancelFlag;
    allowInternal_ = allowInternal;
    modGlobals_ = snapshotGlobals(parentGlobals);
    regStack_.clear();
    regStack_.reserve(512u);
    frames_.clear();
}

keel::Array<Value> NkVm::callTaskMod(keel::StringRef fnName, NkTypeId typeArg,
                                     keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                     keel::u32 nRequested)
{
    keel::discard(nRequested);
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };

    if (fnName == "Channel") {
        keel::i64 cap = 0;
        if (!args.empty()) cap = nkRequireI64Index(args[0], "task.Channel");
        NkTypeId elTy = kNkTypeAny;
        if (prog_ && typeArg != kNkTypeInvalid && prog_->types.get(typeArg).kind == NkSemTypeKind::ExtHandle
            && !prog_->types.get(typeArg).typeArgs.empty()) {
            elTy = prog_->types.get(typeArg).typeArgs[0];
        }
        return ret1(makeNkTaskChannel(elTy, cap, eng_.nkUiHost));
    }
    if (fnName == "Mutex") {
        NkTypeId inTy = kNkTypeAny;
        if (prog_ && typeArg != kNkTypeInvalid && prog_->types.get(typeArg).kind == NkSemTypeKind::ExtHandle
            && !prog_->types.get(typeArg).typeArgs.empty()) {
            inTy = prog_->types.get(typeArg).typeArgs[0];
        }
        return ret1(makeNkTaskMutex(inTy, args.empty() ? Value::none() : args[0]));
    }
    if (fnName == "isCancelled") return ret1(Value::logicalScalar(nkCurrentWorkerIsCancelled()));
    if (fnName == "checkCancel") { nkCheckWorkerCancel(); return out; }
    if (fnName == "sleep" && !args.empty()) {
        const keel::f64 sec = nkReadF64(args[0]);
        if (keel::is_nan(sec) || sec < 0.0)
            throw Error("task.sleep seconds must be >= 0", 0, 0, "", "", "task:invalid_timeout");
        keel::u64 remNs = (sec >= 1.0e9) ? 1000000000000000000ULL : keel::as<keel::u64>(sec * 1.0e9);
        constexpr keel::u64 kSliceNs = 10000000ULL;
        while (remNs > 0u) {
            nkCheckWorkerCancel();
            const keel::u64 step = remNs < kSliceNs ? remNs : kSliceNs;
            keel::sleep_ns(step);
            remNs -= step;
        }
        return out;
    }
    if (fnName == "spawn" && !args.empty()) {
        if (!prog_) throw Error("task.spawn requires active .nk program", 0, 0, "", "", "nk:internal");
        const NkBasePayload *bp = nkTryPayload(args[0]);
        if (!bp || bp->nkTag() != NkPayloadTag::Closure)
            throw Error("task.spawn expects a .nk function or closure", 0, 0, "", "", "task:invalid_fn");
        const auto *cl = static_cast<const NkClosurePayload *>(bp);
        const keel::u32 chunkId = cl->chunkId;
        auto caps = detachCaptures(*cl);
        auto gSnap = snapshotGlobals(modGlobals_.as_ref());
        auto shared = keel::make_arc<NkTaskShared>();
        shared->progKeepAlive = progArc_;
        EngineImpl *engPtr = &eng_;
        const NkCompiledProgram *progPtr = shared->progKeepAlive ? shared->progKeepAlive.get() : prog_;
        const bool allowInt = allowInternal_;
        auto thRes = keel::Thread::spawn([engPtr, progPtr, allowInt, progKeepAlive = shared->progKeepAlive,
                                          chunkId, caps = keel::move(caps), gSnap = keel::move(gSnap), shared]() mutable {
            NkWorkerCancelGuard cg(&shared->cancelFlag);
            try {
                NkVm worker(*engPtr);
                worker.initAsWorkerFrom(*progPtr, gSnap.as_ref(), &shared->cancelFlag, allowInt);
                auto res = worker.invokeChunkSync(*progPtr, chunkId, {}, 1u, caps.as_ref());
                Value rv = res.empty() ? Value::none() : nkDetachValueForSend(res[0]);
                keel::LockGuard<keel::Mutex> lk(shared->mtx);
                shared->resultOrErr = rv;
                shared->hasError = false;
                shared->done.store(true, keel::MemoryOrder::Release);
            } catch (const Error &e) {
                Value savedErr;
                bool savedCancel = false;
                const bool hasSaved = nkConsumeInFlightErrorValue(savedErr, savedCancel);
                const auto *sbp = hasSaved ? nkTryPayload(savedErr) : nullptr;
                const bool matchSaved = sbp && sbp->nkTag() == NkPayloadTag::ErrorVal
                    && static_cast<const NkErrorPayload *>(sbp)->id.as_ref() == e.identifier().as_ref();
                if (matchSaved) {
                    const bool keepCancel = savedCancel && shared->cancelFlag.load(keel::MemoryOrder::Acquire);
                    if (!keepCancel) savedErr = clearCancelFlagOnError(savedErr);
                    keel::LockGuard<keel::Mutex> lk(shared->mtx);
                    shared->resultOrErr = savedErr;
                    shared->hasError = true;
                    shared->done.store(true, keel::MemoryOrder::Release);
                } else {
                    const bool isCancel = (hasSaved ? savedCancel : nkConsumeInFlightCancelSignal())
                        && shared->cancelFlag.load(keel::MemoryOrder::Acquire);
                    keel::LockGuard<keel::Mutex> lk(shared->mtx);
                    shared->resultOrErr = makeNkErrorValue(e, {}, isCancel);
                    shared->hasError = true;
                    shared->done.store(true, keel::MemoryOrder::Release);
                }
            } catch (const keel::Exception &e) {
                nkClearInFlightErrorState();
                Error err(e.what(), 0, 0, "", "", "nk:runtime_error");
                keel::LockGuard<keel::Mutex> lk(shared->mtx);
                shared->resultOrErr = makeNkErrorValue(err, {}, false);
                shared->hasError = true;
                shared->done.store(true, keel::MemoryOrder::Release);
            }
            shared->doneCv.notify_all();
        });
        if (!thRes.is_ok()) throw Error("Failed to spawn worker thread", 0, 0, "", "", "task:spawn_failed");
        shared->thread = keel::move(*thRes);
        if (taskReg_) taskReg_->track(shared);
        return ret1(makeNkTaskHandle(kNkTypeAny, shared));
    }
    if (fnName == "every" && args.size() >= 2u) {
        const keel::f64 sec = nkReadF64(args[0]);
        if (keel::is_nan(sec) || sec <= 0.0)
            throw Error("task.every intervalSec must be > 0", 0, 0, "", "", "task:invalid_timeout");
        const NkBasePayload *bp = nkTryPayload(args[1]);
        if (!bp || bp->nkTag() != NkPayloadTag::Closure)
            throw Error("task.every expects a .nk function or closure", 0, 0, "", "", "task:invalid_fn");
        const auto *cl = static_cast<const NkClosurePayload *>(bp);
        const keel::u32 chunkId = cl->chunkId;
        auto caps = detachCaptures(*cl);
        auto gSnap = snapshotGlobals(modGlobals_.as_ref());
        auto shared = keel::make_arc<NkTaskShared>();
        shared->isTimer = true;
        shared->progKeepAlive = progArc_;
        EngineImpl *engPtr = &eng_;
        const NkCompiledProgram *progPtr = shared->progKeepAlive ? shared->progKeepAlive.get() : prog_;
        const bool allowInt = allowInternal_;
        const keel::u64 intervalNs = keel::max<keel::u64>(1000000ULL, keel::as<keel::u64>(sec * 1.0e9));
        auto thRes = keel::Thread::spawn([engPtr, progPtr, chunkId, allowInt, intervalNs, progKeepAlive = shared->progKeepAlive,
                                          caps = keel::move(caps), gSnap = keel::move(gSnap), shared]() mutable {
            NkWorkerCancelGuard cg(&shared->cancelFlag);
            NkVm worker(*engPtr);
            worker.initAsWorkerFrom(*progPtr, gSnap.as_ref(), &shared->cancelFlag, allowInt);
            while (!shared->cancelFlag.load(keel::MemoryOrder::Acquire)) {
                keel::u64 rem = intervalNs;
                constexpr keel::u64 kSliceNs = 5000000ULL;
                while (rem > 0u && !shared->cancelFlag.load(keel::MemoryOrder::Acquire)) {
                    const keel::u64 st = rem < kSliceNs ? rem : kSliceNs;
                    keel::sleep_ns(st);
                    rem -= st;
                }
                if (shared->cancelFlag.load(keel::MemoryOrder::Acquire)) break;
                try {
                    keel::discard(worker.invokeChunkSync(*progPtr, chunkId, {}, 0u, caps.as_ref()));
                    if (engPtr->nkUiHost) engPtr->nkUiHost->wake();
                } catch (...) { break; }
            }
            keel::LockGuard<keel::Mutex> lk(shared->mtx);
            shared->resultOrErr = Value::none();
            shared->done.store(true, keel::MemoryOrder::Release);
            shared->doneCv.notify_all();
        });
        if (!thRes.is_ok()) throw Error("Failed to spawn timer thread", 0, 0, "", "", "task:spawn_failed");
        shared->thread = keel::move(*thRes);
        if (taskReg_) taskReg_->track(shared);
        return ret1(makeNkTaskHandle(kNkTypeVoid, shared));
    }
    if (fnName == "parMap" && args.size() >= 2u) {
        if (!prog_) throw Error("task.parMap requires active .nk program", 0, 0, "", "", "nk:internal");
        Value src = args[0], fnArg = args[1];
        keel::usize maxWorkers = 0u;
        for (keel::usize i = 0u; i < args.size(); ++i) {
            if (i < argNames.size() && !argNames[i].empty()) {
                if (argNames[i] == "src") src = args[i];
                else if (argNames[i] == "fn") fnArg = args[i];
                else if (argNames[i] == "workers") {
                    const keel::i64 w = nkRequireI64Index(args[i], "task.parMap");
                    if (w > 0) maxWorkers = keel::as<keel::usize>(w);
                }
            } else if (i == 2u) {
                const keel::i64 w = nkRequireI64Index(args[i], "task.parMap");
                if (w > 0) maxWorkers = keel::as<keel::usize>(w);
            }
        }
        const NkBasePayload *cbp = nkTryPayload(fnArg);
        if (!cbp || cbp->nkTag() != NkPayloadTag::Closure)
            throw Error("task.parMap expects a .nk function or closure", 0, 0, "", "", "task:invalid_fn");
        const auto *cl = static_cast<const NkClosurePayload *>(cbp);
        const NkBasePayload *sbp = nkTryPayload(src);
        const bool isRange = (sbp && sbp->nkTag() == NkPayloadTag::Range);
        const bool isList = (sbp && sbp->nkTag() == NkPayloadTag::List);
        const bool isBoxedMat = (sbp && sbp->nkTag() == NkPayloadTag::BoxedMat);
        keel::usize n = isRange ? keel::as<keel::usize>(keel::max<keel::i64>(0, static_cast<const NkRangePayload *>(sbp)->len))
            : (isList ? static_cast<const NkListPayload *>(sbp)->storage->items.size()
            : (isBoxedMat ? static_cast<const NkBoxedMatPayload *>(sbp)->numel() : src.numel()));
        keel::Array<Value> results;
        results.resize(n);
        if (n == 0u) return ret1(packParMapResult(keel::move(results), src, isRange, isList));

        Value detachedSrc = nkDetachValueForSend(src);
        const keel::u32 chunkId = cl->chunkId;
        auto caps = detachCaptures(*cl);
        auto gSnap = snapshotGlobals(modGlobals_.as_ref());
        keel::Atomic<bool> abortFlag{false};
        keel::Mutex errMtx;
        bool hasErr = false;
        keel::usize firstErrIdx = n;
        Value firstErrVal;
        EngineImpl *engPtr = &eng_;
        const NkCompiledProgram *progPtr = prog_;
        const bool allowInt = allowInternal_;
        keel::Atomic<bool> *parentCancel = workerCancelFlag_;

        keel::parallel_for(n, 1u, [&](keel::usize begin, keel::usize end) {
            NkWorkerCancelGuard cg(&abortFlag);
            NkVm worker(*engPtr);
            worker.initAsWorkerFrom(*progPtr, gSnap.as_ref(), &abortFlag, allowInt);
            for (keel::usize i = begin; i < end; ++i) {
                if (abortFlag.load(keel::MemoryOrder::Acquire)) return;
                if (parentCancel && parentCancel->load(keel::MemoryOrder::Acquire)) {
                    abortFlag.store(true, keel::MemoryOrder::Release);
                    keel::LockGuard<keel::Mutex> lk(errMtx);
                    if (!hasErr) {
                        hasErr = true; firstErrIdx = i;
                        Error e("Task was cancelled", 0, 0, "", "", "task:cancelled");
                        firstErrVal = makeNkErrorValue(e, {}, true);
                    }
                    return;
                }
                const NkBasePayload *dbp = nkTryPayload(detachedSrc);
                Value elem = isRange ? static_cast<const NkRangePayload *>(dbp)->at1Based(keel::as<keel::i64>(i + 1u))
                    : (isList ? static_cast<const NkListPayload *>(dbp)->storage->items[i]
                    : (isBoxedMat ? static_cast<const NkBoxedMatPayload *>(dbp)->buf->elems[i]
                    : nkGetElem(detachedSrc, i)));
                try {
                    Value arg1[1] = {elem};
                    auto outs = worker.invokeChunkSync(*progPtr, chunkId, keel::ArrayRef<Value>(arg1, 1), 1u, caps.as_ref());
                    results[i] = outs.empty() ? Value::none() : nkDetachValueForSend(outs[0]);
                } catch (const Error &e) {
                    Value savedErr;
                    bool savedCancel = false;
                    const bool hasSaved = nkConsumeInFlightErrorValue(savedErr, savedCancel);
                    const auto *sbp = hasSaved ? nkTryPayload(savedErr) : nullptr;
                    const bool matchSaved = sbp && sbp->nkTag() == NkPayloadTag::ErrorVal
                        && static_cast<const NkErrorPayload *>(sbp)->id.as_ref() == e.identifier().as_ref();
                    const bool inFlight = hasSaved ? savedCancel : nkConsumeInFlightCancelSignal();
                    const bool isCancel = inFlight
                        && (abortFlag.load(keel::MemoryOrder::Acquire)
                            || (parentCancel && parentCancel->load(keel::MemoryOrder::Acquire)));
                    abortFlag.store(true, keel::MemoryOrder::Release);
                    keel::LockGuard<keel::Mutex> lk(errMtx);
                    if (!hasErr || i < firstErrIdx) {
                        hasErr = true; firstErrIdx = i;
                        if (matchSaved) firstErrVal = isCancel ? savedErr : clearCancelFlagOnError(savedErr);
                        else firstErrVal = makeNkErrorValue(e, {}, isCancel);
                    }
                    return;
                } catch (const keel::Exception &e) {
                    nkClearInFlightErrorState();
                    abortFlag.store(true, keel::MemoryOrder::Release);
                    keel::LockGuard<keel::Mutex> lk(errMtx);
                    if (!hasErr || i < firstErrIdx) {
                        hasErr = true; firstErrIdx = i;
                        Error err(e.what(), 0, 0, "", "", "nk:runtime_error");
                        firstErrVal = makeNkErrorValue(err, {}, false);
                    }
                    return;
                }
            }
        }, maxWorkers);

        if (hasErr) {
            bool keepCancel = false;
            if (!nkCurrentWorkerIsCancelled()) {
                firstErrVal = clearCancelFlagOnError(firstErrVal);
            } else if (const auto *bp = nkTryPayload(firstErrVal);
                       bp && bp->nkTag() == NkPayloadTag::ErrorVal
                       && static_cast<const NkErrorPayload *>(bp)->isCancelSignal) {
                keepCancel = true;
            }
            nkSetInFlightErrorValue(firstErrVal, keepCancel);
            throw nkErrorValueToException(firstErrVal);
        }
        return ret1(packParMapResult(keel::move(results), src, isRange, isList));
    }
    throw Error(keel::format("Unknown task function '{}'", fnName), 0, 0, "", "", "nk:unknown_member");
}

keel::Array<Value> NkVm::callTaskMethod(Value &self, keel::StringRef method,
                                        keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                        keel::u32 nRequested)
{
    keel::unused(argNames, nRequested);
    keel::Array<Value> out;
    auto ret1 = [&](Value v) { out.push_back(keel::move(v)); return keel::move(out); };
    const NkBasePayload *bp = nkTryPayload(self);
    if (!bp) return out;
    if (bp->nkTag() == NkPayloadTag::TaskHandle) {
        auto *hp = static_cast<const NkTaskHandlePayload *>(bp);
        if (method == "join") return ret1(hp->shared->join());
        if (method == "cancel") { hp->shared->cancel(); return out; }
        if (method == "isDone") return ret1(Value::logicalScalar(hp->shared->done.load(keel::MemoryOrder::Acquire)));
    } else if (bp->nkTag() == NkPayloadTag::TaskChannel) {
        auto *cp = static_cast<const NkTaskChannelPayload *>(bp);
        if (method == "send" && !args.empty()) { cp->state->send(args[0]); return out; }
        if (method == "trySend" && !args.empty()) return ret1(Value::logicalScalar(cp->state->trySend(args[0])));
        if (method == "sendTimeout" && args.size() >= 2u)
            return ret1(Value::logicalScalar(cp->state->sendTimeout(args[0], nkReadF64(args[1]))));
        if (method == "recv") return ret1(cp->state->recv());
        if (method == "tryRecv") return ret1(cp->state->tryRecv());
        if (method == "recvTimeout" && !args.empty()) return ret1(cp->state->recvTimeout(nkReadF64(args[0])));
        if (method == "close") { cp->state->close(); return out; }
        if (method == "isClosed") return ret1(Value::logicalScalar(cp->state->isClosed()));
    } else if (bp->nkTag() == NkPayloadTag::TaskMutex) {
        auto *mp = static_cast<const NkTaskMutexPayload *>(bp);
        if (method == "withLock" && !args.empty()) {
            keel::LockGuard<keel::Mutex> lk(mp->state->mtx);
            auto cell = keel::make_arc<NkRefCell>();
            cell->kind = NkRefCell::Kind::DirectPtr;
            cell->directPtr = &mp->state->value;
            Value refVal = makeNkRefHandle(cell);
            Value arg1[1] = {refVal};
            keel::Array<Value> res;
            try {
                res = invokeValueSync(args[0], keel::ArrayRef<Value>(arg1, 1), 1u);
            } catch (...) {
                cell->directPtr = nullptr;
                mp->state->value = nkDetachValueForSend(mp->state->value);
                throw;
            }
            cell->directPtr = nullptr;
            mp->state->value = nkDetachValueForSend(mp->state->value);
            return res;
        }
    }
    throw Error(keel::format("Unknown task method '{}'", method), 0, 0, "", "", "nk:unknown_member");
}

} // namespace numkit
