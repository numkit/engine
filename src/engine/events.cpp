// modules/numkit/src/engine/engine_events.cpp
// Handle event runtime: event.EventData, event.listener, addlistener, and notify.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/engine_attachment.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"
#include "common/runtime_utils.hpp"
#include "engine/session_context.hpp"

namespace numkit {

namespace {

struct EventListenerEntry
{
    const ObjectState *sourcePtr = nullptr;
    keel::String eventName;
    Value callback;
    keel::Arc<ObjectState> listenerState;
};

class EventListenerRegistry final : public EngineAttachment
{
public:
    keel::Array<EventListenerEntry> entries;

    void onClearAll() override { entries.clear(); }

    bool deleteObjectHandles(const Value &obj) override
    {
        if (!obj.isObject() || !objects::isHandle(obj))
            return false;
        const keel::usize n = objects::count(obj);
        for (keel::usize i = 0u; i < n; ++i) {
            const ObjectState *st = objects::stateAt(obj, i);
            if (!st)
                continue;
            for (keel::usize k = entries.size(); k > 0u; --k) {
                if (entries[k - 1u].sourcePtr == st
                    || entries[k - 1u].listenerState.get() == st) {
                    entries.remove_at(k - 1u);
                }
            }
        }
        return false;
    }

    void removeListener(const ObjectState *listenerPtr)
    {
        for (keel::usize k = entries.size(); k > 0u; --k) {
            if (entries[k - 1u].listenerState.get() == listenerPtr)
                entries.remove_at(k - 1u);
        }
    }
};

EventListenerRegistry &ensureEventRegistry(Engine &eng)
{
    static constexpr keel::StringRef kKey = "__numkit_event_registry__";
    if (auto *att = dynamic_cast<EventListenerRegistry *>(eng.findAttachment(kKey)))
        return *att;
    auto reg = keel::make_unique<EventListenerRegistry>();
    return dynamic_cast<EventListenerRegistry &>(eng.setAttachment(kKey, keel::move(reg)));
}

bool eventPropGet(const Value &self, keel::StringRef name, Value &out, CallContext &)
{
    ensureValidHandleObject(self);
    const ObjectState *st = objects::stateConst(self);
    if (!st)
        return false;
    const Value *vp = st->props.get(name);
    if (!vp)
        return false;
    out = *vp;
    return true;
}

bool eventPropSet(Value &self, keel::StringRef name, const Value &val, CallContext &)
{
    ensureValidHandleObject(self);
    ObjectState *st = objects::stateMut(self);
    if (!st)
        return false;
    if (name == "Source" || name == "EventName" || name == "Callback")
        throw Error(keel::format("Cannot set read-only property '{}' of '{}'.",
                                 name, objects::classNameRef(self)).c_str());
    st->props.put(keel::String::from(name, st->props.allocator()), val);
    return true;
}

void eventHandleEq(Value &self, keel::ArrayRef<Value> args, keel::usize,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    const Value &lhs = (args.size() >= 2u) ? args[0] : self;
    const Value &rhs = (args.size() >= 2u) ? args[1] : (args.size() == 1u ? args[0] : Value::Empty);
    bool eq = false;
    if (lhs.isObject() && rhs.isObject() && objects::count(lhs) == 1u && objects::count(rhs) == 1u)
        eq = (objects::stateConst(lhs) == objects::stateConst(rhs));
    if (!outs.empty())
        outs[0] = Value::logicalScalar(eq, ctx.engine->allocator());
}

void eventHandleNe(Value &self, keel::ArrayRef<Value> args, keel::usize no,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    eventHandleEq(self, args, no, outs, ctx);
    if (!outs.empty())
        outs[0] = Value::logicalScalar(!outs[0].toBool(), ctx.engine->allocator());
}

void eventIsValidMethod(Value &self, keel::ArrayRef<Value>, keel::usize,
                        keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (!outs.empty())
        outs[0] = coreEngine(ctx).isValidHandleObject(self);
}

void eventDataDeleteMethod(Value &self, keel::ArrayRef<Value>, keel::usize,
                           keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    engineImpl(coreEngine(ctx)).classes->deleteHandleObject(self);
    if (!outs.empty())
        outs[0] = Value();
}

void listenerDeleteMethod(Value &self, keel::ArrayRef<Value>, keel::usize,
                          keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    EventListenerRegistry &reg = ensureEventRegistry(eng);
    for (keel::usize i = 0u; i < objects::count(self); ++i) {
        keel::Arc<ObjectState> arc = objects::stateArcAt(self, i);
        if (ObjectState *st = arc.get()) {
            reg.removeListener(st);
            st->deleted = true;
            st->props.clear();
        }
    }
    if (!outs.empty())
        outs[0] = Value();
}

Value makeHandleInstance(keel::StringRef clsName, keel::Allocator *mr)
{
    auto st = keel::make_arc_in<ObjectState>(mr, mr);
    st->className = keel::String::from(clsName, mr);
    if (clsName == "event.EventData") {
        st->props.put(keel::String::from("Source", mr), Value::matrix(0u, 0u, ValueType::DOUBLE, mr));
        st->props.put(keel::String::from("EventName", mr), Value::fromString("", mr));
    }
    return objects::create(clsName, keel::move(st), /*isHandle=*/true, mr);
}

bool isEventDataObject(const Engine &eng, const Value &v)
{
    if (!v.isObject())
        return false;
    const keel::StringRef cn = objects::classNameRef(v);
    if (cn == "event.EventData")
        return true;
    if (const BuiltinClass *cls = eng.findClass(cn)) {
        for (const auto &s : cls->superclasses)
            if (s == "event.EventData")
                return true;
    }
    return false;
}

void validateEventDeclared(const Engine &eng, const Value &src, keel::StringRef evtName)
{
    const BuiltinClass *cls = eng.findClass(objects::classNameRef(src));
    if (!cls)
        return;
    if (keel::find(cls->events.begin(), cls->events.end(), evtName) == cls->events.end()) {
        throw Error(keel::format("No public event named '{}' on class '{}'.",
                                 evtName, objects::classNameRef(src)).c_str(),
                    0, 0, "notify", "", "numkit:event:UnknownEvent");
    }
}

void builtinAddListener(keel::ArrayRef<Value> args, keel::usize,
                        keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 3u, 3u, "addlistener");
    const Value &src = args[0];
    if (!src.isObject() || !objects::isHandle(src) || objects::count(src) != 1u)
        throw Error("addlistener: first argument must be a scalar handle object.",
                    0, 0, "addlistener", "", "numkit:addlistener:InvalidSource");
    ensureValidHandleObject(src);
    if (!args[1].isText())
        throw Error("addlistener: second argument must be an event name.",
                    0, 0, "addlistener", "", "numkit:addlistener:InvalidEventName");
    if (!args[2].isFuncHandle())
        throw Error("addlistener: third argument must be a function handle callback.",
                    0, 0, "addlistener", "", "numkit:addlistener:InvalidCallback");

    Engine &eng = coreEngine(ctx);
    keel::Allocator *mr = eng.allocator();
    const keel::StringRef evtName = args[1].asStringRef();
    validateEventDeclared(eng, src, evtName);

    auto st = keel::make_arc_in<ObjectState>(mr, mr);
    st->className = keel::String::from("event.listener", mr);
    st->props.put(keel::String::from("Source", mr), src);
    st->props.put(keel::String::from("EventName", mr), Value::fromString(evtName, mr));
    st->props.put(keel::String::from("Callback", mr), args[2]);
    st->props.put(keel::String::from("Enabled", mr), Value::logicalScalar(true, mr));

    EventListenerRegistry &reg = ensureEventRegistry(eng);
    reg.entries.push_back(EventListenerEntry{
        objects::stateConst(src),
        keel::String::from(evtName),
        args[2],
        st,
    });

    if (!outs.empty())
        outs[0] = objects::create("event.listener", keel::move(st), /*isHandle=*/true, mr);
}

void builtinNotify(keel::ArrayRef<Value> args, keel::usize,
                   keel::MutArrayRef<Value>, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2u, 3u, "notify");
    const Value &src = args[0];
    if (!src.isObject() || !objects::isHandle(src) || objects::count(src) != 1u)
        throw Error("notify: first argument must be a scalar handle object.",
                    0, 0, "notify", "", "numkit:notify:InvalidSource");
    ensureValidHandleObject(src);
    if (!args[1].isText())
        throw Error("notify: second argument must be an event name.",
                    0, 0, "notify", "", "numkit:notify:InvalidEventName");

    Engine &eng = coreEngine(ctx);
    keel::Allocator *mr = eng.allocator();
    const keel::StringRef evtName = args[1].asStringRef();
    validateEventDeclared(eng, src, evtName);

    Value evtData;
    if (args.size() >= 3u) {
        evtData = args[2];
        if (!isEventDataObject(eng, evtData) || objects::count(evtData) != 1u)
            throw Error("notify: third argument must be an event.EventData subclass instance.",
                        0, 0, "notify", "", "numkit:notify:InvalidEventData");
        ensureValidHandleObject(evtData);
    } else {
        evtData = makeHandleInstance("event.EventData", mr);
    }
    if (ObjectState *edSt = objects::stateMut(evtData)) {
        edSt->props.put(keel::String::from("Source", mr), src);
        edSt->props.put(keel::String::from("EventName", mr), Value::fromString(evtName, mr));
    }

    struct PendingCall
    {
        Value callback;
        keel::Arc<ObjectState> listenerState;
    };
    EventListenerRegistry &reg = ensureEventRegistry(eng);
    const ObjectState *srcPtr = objects::stateConst(src);
    keel::Array<PendingCall> snapshot;
    for (keel::usize i = 0u; i < reg.entries.size(); ++i) {
        const auto &e = reg.entries[i];
        if (e.sourcePtr != srcPtr || e.eventName != evtName)
            continue;
        if (!e.listenerState || e.listenerState->deleted)
            continue;
        bool enabled = true;
        if (const Value *ep = e.listenerState->props.get("Enabled"))
            enabled = ep->toBool();
        if (enabled)
            snapshot.push_back(PendingCall{e.callback, e.listenerState});
    }

    Value cbArgs[2] = {src, evtData};
    for (keel::usize i = 0u; i < snapshot.size(); ++i) {
        if (!snapshot[i].listenerState || snapshot[i].listenerState->deleted)
            continue;
        keel::discard(eng.callFunctionHandleMulti(
            snapshot[i].callback, keel::ArrayRef<Value>(cbArgs, 2u), 0u, ctx.env));
    }
}

void installHandleBaseOps(BuiltinClass &cls, ObjectMethod delMethod)
{
    cls.isHandle = true;
    cls.propGet = &eventPropGet;
    cls.propSet = &eventPropSet;
    cls.methods.put(keel::String::from("isvalid"), &eventIsValidMethod);
    cls.methods.put(keel::String::from("delete"), keel::move(delMethod));
    cls.methods.put(keel::String::from("eq"), &eventHandleEq);
    cls.methods.put(keel::String::from("ne"), &eventHandleNe);
    cls.ops.put(keel::String::from("eq"), &eventHandleEq);
    cls.ops.put(keel::String::from("ne"), &eventHandleNe);
}

} // namespace

void SessionContext::registerEventAndLegacyBuiltins()
{
    ensureEventRegistry(eng_.facade);

    BuiltinClass ed;
    ed.name = keel::String::from("event.EventData");
    ed.propNames.push_back(keel::String::from("Source"));
    ed.propNames.push_back(keel::String::from("EventName"));
    ed.construct = [](keel::ArrayRef<Value> args, CallContext &ctx) -> Value {
        argcheck::checkNargin(args.size(), 0u, 0u, "event.EventData");
        return makeHandleInstance("event.EventData", ctx.engine->allocator());
    };
    installHandleBaseOps(ed, &eventDataDeleteMethod);
    eng_.classes->registerClassIfAbsent(keel::move(ed));

    BuiltinClass el;
    el.name = keel::String::from("event.listener");
    el.propNames.push_back(keel::String::from("Source"));
    el.propNames.push_back(keel::String::from("EventName"));
    el.propNames.push_back(keel::String::from("Callback"));
    el.propNames.push_back(keel::String::from("Enabled"));
    installHandleBaseOps(el, &listenerDeleteMethod);
    eng_.classes->registerClassIfAbsent(keel::move(el));

    eng_.funcs->registerFunctionIfAbsent("addlistener", &builtinAddListener);
    eng_.funcs->registerFunctionIfAbsent("notify", &builtinNotify);

    // Preserve 1-arg `class(x)` while enabling 2-arg `class(s, 'ClassName')`.
    auto &fstate = eng_.funcs->state();
    const auto *origPtr = fstate.externalFuncs.get("class");
    keel::Arc<ExternalFunc> origClassArc = origPtr ? *origPtr : nullptr;
    auto wrappedClass = [origClassArc](keel::ArrayRef<Value> args, keel::usize nargout,
                                       keel::MutArrayRef<Value> outs, CallContext &ctx) {
        argcheck::checkNargin(args.size(), 1u, 2u, "class");
        if (args.size() == 1u) {
            if (origClassArc && *origClassArc) {
                (*origClassArc)(args, nargout, outs, ctx);
                return;
            }
            if (!outs.empty())
                outs[0] = Value::fromString(
                    args[0].isObject() ? objects::classNameRef(args[0]) : mtypeName(args[0].type()),
                    ctx.engine->allocator());
            return;
        }
        if (!args[1].isText())
            throw Error("class: second argument must be a class name.",
                        0, 0, "class", "", "numkit:class:InvalidClassName");
        if (!outs.empty())
            outs[0] = engineImpl(coreEngine(ctx)).classes->constructLegacyObject(args[0], args[1].asStringRef());
    };
    fstate.externalFuncs.put(keel::String::from("class"),
                             keel::make_arc<ExternalFunc>(keel::move(wrappedClass)));
    eng_.bumpCallCacheEpoch();
}

} // namespace numkit
