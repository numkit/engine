// src/core/engine/handle_lifecycle.cpp
//
// Handle-object (`classdef < handle`) lifecycle, explicit & scope-exit
// `delete(obj)` destructors, `isvalid(obj)`, O(1) finalizer pool management,
// and 3-pass Trial-Deletion reference-cycle collection.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/time.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>

#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/session_context.hpp"

namespace numkit {

void ClassRegistryState::registerFinalizer(const keel::Arc<ObjectState> &st)
{
    if (!st || st->hasFinalizerRef)
        return;
    const keel::usize idx = finalizerPool.size();
    finalizerPool.push_back(st);
    finalizerIndex.put(st.get(), idx);
    st->hasFinalizerRef = true;
}

void ClassRegistryState::unregisterFinalizer(ObjectState *raw) noexcept
{
    if (!raw || !raw->hasFinalizerRef)
        return;
    raw->hasFinalizerRef = false;
    const keel::usize *idxPtr = finalizerIndex.get(raw);
    if (!idxPtr)
        return;
    const keel::usize idx = *idxPtr;
    finalizerIndex.remove(raw);
    const keel::usize last = finalizerPool.size() - 1;
    if (idx < last) {
        finalizerPool[idx] = keel::move(finalizerPool[last]);
        if (finalizerPool[idx])
            finalizerIndex.put(finalizerPool[idx].get(), idx);
    }
    finalizerPool.pop_back();
}

void ClassSystem::deleteSingleHandleState(const keel::Arc<ObjectState> &st)
{
    if (!st || st->deleted)
        return;

    for (const ObjectState *active : state_.deletingStates) {
        if (active == st.get())
            return;
    }

    state_.unregisterFinalizer(st.get());

    struct FinalizeStateGuard {
        ClassRegistryState *reg;
        ObjectState *raw;
        ~FinalizeStateGuard() noexcept {
            if (reg && !reg->deletingStates.empty() && reg->deletingStates.back() == raw)
                reg->deletingStates.pop_back();
            raw->unlinkFromRegistry();
            raw->deleted = true;
            // Move property/native owners out before clearing so cyclic destruction
            // cannot mutate or free *raw mid-clear.
            keel::HashMap<keel::String, Value> propsTmp = keel::move(raw->props);
            keel::Arc<NativePayload> nativeTmp = keel::move(raw->native);
            propsTmp.clear();
            nativeTmp.reset();
        }
    } _finGuard{&state_, st.get()};

    state_.deletingStates.push_back(st.get());

    if (!st->className.empty()) {
        if (const auto *dp = state_.classDefs.get(st->className)) {
            if (const auto *mp = (*dp)->methods.get("delete"); mp && *mp) {
                keel::Arc<UserFunction> delFn = *mp;
                try {
                    Value selfVal = objects::create(st->className, st, /*isHandle=*/true, eng_.mr);
                    invokeClassMethod(*delFn, keel::ArrayRef<Value>(&selfVal, 1), 0);
                } catch (const Error &e) {
                    // Never allow a user destructor to swallow cooperative
                    // cancellation or wall-clock execution timeouts!
                    if (!state_.inTeardown
                        && (e.identifier() == "numkit:interrupted"
                            || e.identifier() == "numkit:ExecutionTimeout")) {
                        throw;
                    }
                } catch (...) {
                    // Ordinary destructor errors never abort handle invalidation
                    // or cycle breaking (_finGuard still clears state).
                }
            }
        } else if (const auto *cp = state_.classes.get(st->className); cp && *cp) {
            if (const auto *mp = (*cp)->methods.get("delete"); mp && *mp) {
                try {
                    Value selfVal = objects::create(st->className, st, /*isHandle=*/true, eng_.mr);
                    Value outBuf[1];
                    CallContext ctx{&eng_.facade, &eng_.session->workspaceEnv()};
                    (*mp)(selfVal, keel::ArrayRef<Value>(), 0,
                          keel::MutArrayRef<Value>(outBuf, 1), ctx);
                } catch (const Error &e) {
                    if (!state_.inTeardown
                        && (e.identifier() == "numkit:interrupted"
                            || e.identifier() == "numkit:ExecutionTimeout")) {
                        throw;
                    }
                } catch (...) {
                }
            }
        }
    }
}

Value ClassSystem::makeOnCleanup(const Value &task)
{
    auto *res = eng_.mr ? eng_.mr : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(res, res);
    st->className = keel::String::from("onCleanup", res);
    st->props.put(keel::String::from("task", res), task);
    st->linkToRegistry(state_.liveHandleHead);
    state_.registerFinalizer(st);
    return objects::create("onCleanup", keel::move(st), /*isHandle=*/true, eng_.mr);
}

void ClassSystem::deleteHandleObject(const Value &obj)
{
    if (!obj.isObject() || !objects::isHandle(obj))
        return;
    const keel::usize n = objects::count(obj);
    for (keel::usize i = 0; i < n; ++i) {
        keel::Arc<ObjectState> st = objects::stateArcAt(obj, i);
        if (st && !st->deleted)
            deleteSingleHandleState(st);
    }
}

Value ClassSystem::isValidHandleObject(const Value &obj) const
{
    if (!obj.isObject() || !objects::isHandle(obj))
        return Value::logicalScalar(false, eng_.mr);
    const Dims &d = obj.dims();
    const keel::usize n = d.numel();
    Value res = Value::forDims(d, ValueType::LOGICAL, eng_.mr);
    keel::u8 *out = res.logicalSpanMut().data();
    const keel::usize count = objects::count(obj);
    for (keel::usize i = 0; i < n; ++i) {
        const ObjectState *st = (i < count) ? objects::stateAt(obj, i) : nullptr;
        out[i] = (st && !st->deleted) ? 1u : 0u;
    }
    return res;
}

void ClassSystem::drainUnreferencedFinalizers()
{
    if (state_.inHandleGc || state_.finalizerPool.empty())
        return;

    struct GcReentryGuard {
        bool &flag;
        explicit GcReentryGuard(bool &f) noexcept : flag(f) { flag = true; }
        ~GcReentryGuard() noexcept { flag = false; }
    } _guard{state_.inHandleGc};

    // Scan in reverse (LIFO) order and restart after each deletion so nested
    // destructors and cleanup handles execute deterministically in stack order.
    bool progressed = true;
    while (progressed && !state_.finalizerPool.empty()) {
        progressed = false;
        for (keel::usize i = state_.finalizerPool.size(); i > 0;) {
            --i;
            const auto &arc = state_.finalizerPool[i];
            if (!arc || arc->deleted) {
                if (arc)
                    state_.unregisterFinalizer(arc.get());
                else {
                    const keel::usize last = state_.finalizerPool.size() - 1;
                    if (i < last) {
                        state_.finalizerPool[i] = keel::move(state_.finalizerPool[last]);
                        if (state_.finalizerPool[i])
                            state_.finalizerIndex.put(state_.finalizerPool[i].get(), i);
                    }
                    state_.finalizerPool.pop_back();
                }
                continue;
            }
            if (arc.use_count() == 1u) {
                keel::Arc<ObjectState> ready = arc;
                deleteSingleHandleState(ready);
                progressed = true;
                break;
            }
        }
    }
}

keel::usize ClassSystem::collectHandleCycles()
{
    if (state_.inHandleGc)
        return 0;
    state_.handleAllocsSinceGc = 0;
    if (!state_.liveHandleHead && state_.finalizerPool.empty())
        return 0;

    struct GcReentryGuard {
        bool &flag;
        explicit GcReentryGuard(bool &f) noexcept : flag(f) { flag = true; }
        ~GcReentryGuard() noexcept { flag = false; }
    } _guard{state_.inHandleGc};

    keel::Array<keel::Arc<ObjectState>> garbage(keel::default_allocator());
    findUnreachableHandleCycles(state_.liveHandleHead,
                                state_.finalizerPool.as_ref(),
                                garbage,
                                keel::default_allocator());
    for (const auto &st : garbage) {
        if (st && !st->deleted)
            deleteSingleHandleState(st);
    }
    return garbage.size();
}

void ClassSystem::teardownAllHandleStates()
{
    state_.inHandleGc = true;
    state_.inTeardown = true;

    // Bound total user-destructor execution during ~Engine() so a runaway loop
    // inside `function delete(obj)` can never hang engine destruction.
    const keel::u64 cfgMs = eng_.session->timeoutMs_.load(keel::MemoryOrder::Acquire);
    const keel::u64 budgetMs = (cfgMs > 0 && cfgMs < 250ULL) ? cfgMs : 250ULL;
    eng_.session->deadlineNs_ = keel::monotonic_ns() + budgetMs * 1000000ULL;
    eng_.session->timeoutCheckTick_ = 0;

    // Run destructors on remaining finalizable handles while VM and classDefs live.
    while (!state_.finalizerPool.empty()) {
        keel::Arc<ObjectState> arc = state_.finalizerPool.back();
        if (arc) {
            state_.unregisterFinalizer(arc.get());
            if (!arc->deleted && keel::monotonic_ns() < eng_.session->deadlineNs_)
                deleteSingleHandleState(arc);
        } else {
            state_.finalizerPool.pop_back();
        }
    }
    eng_.session->deadlineNs_ = 0;
    state_.finalizerIndex.clear();

    // Deterministically break any remaining handle property cycles and unlink
    // surviving ObjectStates BEFORE destroying any props/native payloads, so
    // cascading cycle destruction cannot free a partner node while its own
    // HashMap is still being cleared via raw ObjectState*.
    keel::Array<keel::HashMap<keel::String, Value>> detachedProps(keel::default_allocator());
    keel::Array<keel::Arc<NativePayload>> detachedNatives(keel::default_allocator());
    while (state_.liveHandleHead) {
        ObjectState *st = state_.liveHandleHead;
        st->unlinkFromRegistry();
        st->deleted = true;
        detachedProps.push_back(keel::move(st->props));
        if (st->native)
            detachedNatives.push_back(keel::move(st->native));
    }
    detachedProps.clear();
    detachedNatives.clear();
    state_.inTeardown = false;
    state_.inHandleGc = false;
}

} // namespace numkit
