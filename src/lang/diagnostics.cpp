// toolboxes/builtin/src/programming/errors/diagnostics.cpp

#include <keel/core.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/session_context.hpp"
#include "lang/lang_internal.hpp"
#include <numkit/value/text_format.hpp>
#include <numkit/engine/engine.hpp>

#include <numkit/value/argcheck.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::lang {
using numkit::formatOnce;

namespace {

bool isMExceptionObj(const Value &v) noexcept
{
    return v.isObject() && objects::classNameRef(v) == "MException";
}

bool isMExceptionLike(const Value &v) noexcept
{
    return v.isStruct() || isMExceptionObj(v);
}

const Value *getExField(const Value &v, keel::StringRef name)
{
    if (v.isStruct())
        return structs::hasField(v, name) ? &structs::field(v, name) : nullptr;
    if (isMExceptionObj(v)) {
        const ObjectState *st = objects::stateAt(v, 0u);
        return st ? st->props.get(name) : nullptr;
    }
    return nullptr;
}

bool isValidExceptionId(keel::StringRef id) noexcept
{
    if (id.empty())
        return true;
    keel::usize nColons = 0u;
    keel::usize start = 0u;
    for (keel::usize i = 0u; i <= id.size(); ++i) {
        if (i == id.size() || id[i] == ':') {
            if (i == start)
                return false;
            const char first = id[start];
            if (!keel::is_ascii_alpha(first))
                return false;
            for (keel::usize k = start + 1u; k < i; ++k) {
                const char c = id[k];
                if (!keel::is_ascii_alnum(c) && c != '_')
                    return false;
            }
            if (i < id.size())
                ++nColons;
            start = i + 1u;
        }
    }
    return nColons >= 1u;
}

} // namespace

// ════════════════════════════════════════════════════════════════════════
// Public API
// ════════════════════════════════════════════════════════════════════════

void error(keel::ArrayRef<Value> args)
{
    if (args.empty())
        throw Error("Error");

    if (args.size() == 1
        && ((args[0].isStruct() && args[0].isEmpty())
            || (args[0].isChar() && args[0].toString().empty()))) {
        return;
    }

    // error(MException object or struct)
    if (isMExceptionLike(args[0])) {
        const Value *mf = getExField(args[0], "message");
        const Value *idf = getExField(args[0], "identifier");
        keel::String msg = mf ? mf->toString() : keel::String::from("Error");
        keel::String id = idf ? idf->toString() : keel::String();
        throw Error(msg, 0, 0, "", "", id);
    }

    keel::String first = args[0].toString();

    // error(id, msg, ...) — identifier contains ':'
    if (args.size() >= 2 && first.find(':') != keel::kInvalidIndex
        && args[1].isText()) {
        keel::String id = keel::move(first);
        keel::String second = args[1].toString();
        keel::String msg = (args.size() > 2)
                               ? formatOnce(second, args, 2)
                               : keel::move(second);
        throw Error(msg, 0, 0, "", "", id);
    }

    // error(msg) or error(msg, arg1, ...)
    keel::String msg = (args.size() > 1)
                           ? formatOnce(first, args, 1)
                           : keel::move(first);
    throw Error(msg);
}

void emitWarning(Engine &engine, keel::StringRef id, keel::StringRef msg)
{
    engineImpl(engine).session->setLastWarn(msg, id);
    const auto *ss = &engineImpl(engine).session->state();
    bool suppressed = ss ? ss->warnAllOff : false;
    if (ss && !id.empty()) {
        if (const bool *st = ss->warnStates.get(id))
            suppressed = !(*st);
    }
    if (!suppressed)
        engine.outputText(keel::format("Warning: {}\n", msg));
}

void warning(Engine &engine, keel::ArrayRef<Value> args)
{
    if (args.empty())
        return;
    if (!args[0].isText())
        throw Error("warning: first argument must be a string or char vector",
                    0, 0, "warning", "", "numkit:warning:badArg");
    keel::String first = args[0].toString();
    keel::String msg;
    keel::String id;
    if (args.size() >= 2 && first.find(':') != keel::kInvalidIndex
        && args[1].isText()) {
        id = keel::move(first);
        keel::String second = args[1].toString();
        msg = (args.size() > 2) ? formatOnce(second, args, 2)
                                : keel::move(second);
    } else if (args.size() > 1) {
        msg = formatOnce(first, args, 1);
    } else {
        msg = keel::move(first);
    }
    emitWarning(engine, id.as_ref(), msg.as_ref());
}

Value mexception(keel::ArrayRef<Value> args, keel::Allocator *mr)
{
    if (args.size() < 2)
        throw Error("MException requires identifier and message", 0, 0,
                     "MException", "", "numkit:MException:nargin");
    if (!args[0].isText())
        throw Error("MException: identifier must be text", 0, 0,
                     "MException", "", "numkit:MException:badIdentifier");
    keel::String id = args[0].toString();
    if (!isValidExceptionId(id.as_ref())) {
        throw Error(keel::format("Invalid MException identifier '{}'.", id).c_str(), 0, 0,
                     "MException", "", "numkit:MException:invalidIdentifier");
    }
    keel::String second = args[1].toString();
    keel::String msg = (args.size() > 2)
                           ? formatOnce(second, args, 2)
                           : keel::move(second);
    return makeMExceptionObject(msg.as_ref(), id.as_ref(), {}, mr);
}

Value addCauseStruct(const Value &baseMe, const Value &causeMe, keel::Allocator *mr)
{
    if (!isMExceptionLike(baseMe) || !isMExceptionLike(causeMe))
        throw Error("addCause: both arguments must be MException values",
                    0, 0, "addCause", "", "numkit:MException:badCause");
    const Value *existingPtr = getExField(baseMe, "cause");
    const Value existing = existingPtr ? *existingPtr : cells::create(0, 1, mr);
    const keel::usize n = existing.isCell() ? existing.numel() : 0u;
    Value next = cells::create(n + 1u, 1u, mr);
    for (keel::usize i = 0u; i < n; ++i)
        cells::atMut(next, i) = cells::at(existing, i);
    cells::atMut(next, n) = causeMe;
    Value out = baseMe;
    if (out.isStruct()) {
        structs::fieldMut(out, "cause") = keel::move(next);
    } else if (ObjectState *st = objects::stateMut(out)) {
        st->props.put(keel::String::from("cause", mr), keel::move(next));
    }
    return out;
}

void rethrowStruct(const Value &me)
{
    if (!isMExceptionLike(me))
        throw Error("rethrow requires an MException value", 0, 0, "rethrow", "",
                     "numkit:rethrow:notMException");
    const Value *mf = getExField(me, "message");
    const Value *idf = getExField(me, "identifier");
    keel::String msg = mf ? mf->toString() : keel::String::from("Error");
    keel::String id = idf ? idf->toString() : keel::String::from("numkit:error");
    throw Error(msg, 0, 0, "", "", id);
}

void assertCond(keel::ArrayRef<Value> args)
{
    if (args.empty())
        throw Error("assert requires at least one argument", 0, 0, "assert", "",
                     "numkit:assert:nargin");
    if (args[0].toBool())
        return; // assertion passed
    if (args.size() == 1)
        throw Error("Assertion failed.", 0, 0, "", "", "numkit:assert");

    // assert(cond, MException object or struct)
    if (isMExceptionLike(args[1])) {
        const Value *mf = getExField(args[1], "message");
        const Value *idf = getExField(args[1], "identifier");
        keel::String msg = mf ? mf->toString() : keel::String::from("Assertion failed.");
        keel::String id = idf ? idf->toString() : keel::String::from("numkit:assert");
        throw Error(msg, 0, 0, "", "", id);
    }

    keel::String first = args[1].toString();

    // assert(cond, id, msg, ...) — id with ':'
    if (args.size() >= 3 && first.find(':') != keel::kInvalidIndex) {
        keel::String id = keel::move(first);
        keel::String second = args[2].toString();
        keel::String msg = (args.size() > 3)
                               ? formatOnce(second, args, 3)
                               : keel::move(second);
        throw Error(msg, 0, 0, "", "", id);
    }

    // assert(cond, msg) / assert(cond, msg, arg1, ...)
    keel::String msg = (args.size() > 2)
                           ? formatOnce(first, args, 2)
                           : keel::move(first);
    throw Error(msg, 0, 0, "", "", "numkit:assert");
}

// ════════════════════════════════════════════════════════════════════════
// Adapters
// ════════════════════════════════════════════════════════════════════════

namespace detail {

void restoreExceptionStack(const Value &me, CallContext &ctx)
{
    if (!ctx.engine || !isMExceptionLike(me))
        return;
    const Value *stPtr = getExField(me, "stack");
    if (!stPtr || !stPtr->isStruct() || stPtr->numel() == 0)
        return;
    const Value &st = *stPtr;
    keel::Array<CallStackFrame> frames;
    frames.reserve(st.numel());
    const bool isArr = structs::isArray(st);
    for (keel::usize i = 0; i < st.numel(); ++i) {
        const auto &fields = isArr ? structs::arrayElem(st, i) : structs::fields(st);
        CallStackFrame fr;
        if (const Value *fv = fields.get("file"))
            fr.file = fv->toString();
        if (const Value *nv = fields.get("name"))
            fr.name = nv->toString();
        if (const Value *lv = fields.get("line"))
            fr.line = keel::as<keel::i32>(lv->toScalar());
        frames.push_back(keel::move(fr));
    }
    if (!frames.empty())
        engineImpl(coreEngine(ctx)).session->setLastErrorStack(keel::move(frames));
}

void rt_error(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value>, CallContext &ctx)
{
    if (!args.empty() && isMExceptionLike(args[0]))
        restoreExceptionStack(args[0], ctx);
    error(args);
}

void rt_warning(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto *mr = eng.allocator();
    auto *ss = &engineImpl(eng).session->state();
    auto makeStateStruct = [&](keel::StringRef id, bool isOn) {
        Value s = structs::create(mr);
        structs::fieldMut(s, "identifier") = Value::fromString(id, mr);
        structs::fieldMut(s, "state") = Value::fromString(isOn ? "on" : "off", mr);
        return s;
    };
    auto queryOneState = [&](keel::StringRef id) -> bool {
        if (id.equals_ignore_ascii_case("all"))
            return !(ss && ss->warnAllOff);
        if (ss) {
            if (const bool *st = ss->warnStates.get(id))
                return *st;
            if (ss->warnAllOff) return false;
        }
        return true;
    };
    auto snapshotAllStates = [&]() -> Value {
        keel::Array<keel::String> ids;
        ids.push_back(keel::String::from("all"));
        if (ss) {
            for (const auto &[k, _] : ss->warnStates)
                if (!k.equals_ignore_ascii_case("all")) ids.push_back(k.clone());
        }
        Value sa = structs::createArray(ids.size(), 1u, mr);
        for (keel::usize i = 0u; i < ids.size(); ++i) {
            structs::setField(sa, i, "identifier", Value::fromString(ids[i].as_ref(), mr));
            structs::setField(sa, i, "state", Value::fromString(queryOneState(ids[i].as_ref()) ? "on" : "off", mr));
        }
        return sa;
    };

    if (args.empty()) {
        if (nargout > 0u) outs[0] = snapshotAllStates();
        else eng.outputText(ss && ss->warnAllOff ? "All warnings are 'off'.\n" : "All warnings are 'on'.\n");
        return;
    }

    if (args.size() == 1u && args[0].isStruct()) {
        const Value &sv = args[0];
        Value prev = snapshotAllStates();
        for (keel::usize i = 0u; i < sv.numel(); ++i) {
            const auto &fields = structs::isArray(sv) ? structs::arrayElem(sv, i) : structs::fields(sv);
            const Value *idVal = fields.get("identifier");
            const Value *stVal = fields.get("state");
            const keel::String id = idVal ? idVal->toString() : keel::String::from("all");
            const keel::String st = stVal ? stVal->toString() : keel::String::from("on");
            const bool isOn = !st.equals_ignore_ascii_case("off");
            if (id.equals_ignore_ascii_case("all")) {
                if (ss) ss->warnAllOff = !isOn;
            } else if (ss) {
                ss->warnStates.put(id.clone(), isOn);
            }
        }
        if (nargout > 0u) outs[0] = keel::move(prev);
        return;
    }

    if (!args[0].isText())
        throw Error("warning: first argument must be a string, char vector, or state struct",
                    0, 0, "warning", "", "numkit:warning:badArg");

    const keel::String first = args[0].toString();
    const bool isCtrl = first.is_one_of_ignore_ascii_case({"on", "off", "query"});
    if (isCtrl && args.size() <= 2u) {
        const keel::String targetId = (args.size() == 2u)
            ? (args[1].isText() ? args[1].toString() : throw Error("warning: identifier must be text", 0, 0, "warning", "", "numkit:warning:badId"))
            : keel::String::from("all");
        const bool wasOn = queryOneState(targetId.as_ref());
        Value prev = (first.equals_ignore_ascii_case("query") && targetId.equals_ignore_ascii_case("all"))
            ? snapshotAllStates()
            : makeStateStruct(targetId.as_ref(), wasOn);
        if (first.equals_ignore_ascii_case("on")) {
            if (targetId.equals_ignore_ascii_case("all")) {
                if (ss) { ss->warnAllOff = false; ss->warnStates.clear(); }
            } else if (ss) {
                ss->warnStates.put(targetId.clone(), true);
            }
        } else if (first.equals_ignore_ascii_case("off")) {
            if (targetId.equals_ignore_ascii_case("all")) {
                if (ss) ss->warnAllOff = true;
            } else if (ss) {
                ss->warnStates.put(targetId.clone(), false);
            }
        } else if (nargout == 0u) {
            eng.outputText(keel::format("The state of warning '{}' is '{}'.\n", targetId, wasOn ? "on" : "off"));
        }
        if (nargout > 0u) outs[0] = keel::move(prev);
        return;
    }

    warning(eng, args);
    if (nargout > 0u) outs[0] = Value();
}

void rt_lastwarn(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                 CallContext &ctx)
{
    argcheck::checkNargout(nargout, 2u, "lastwarn");
    auto *mr = ctx.engine->allocator();
    auto charOrEmpty = [mr](keel::StringRef s) {
        return s.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, mr)
                         : Value::fromString(s, mr);
    };
    if (args.empty()) {
        outs[0] = charOrEmpty(engineImpl(coreEngine(ctx)).session->lastWarnMsg().as_ref());
        if (nargout > 1u) outs[1] = charOrEmpty(engineImpl(coreEngine(ctx)).session->lastWarnId().as_ref());
        return;
    }
    if (!args[0].isText())
        throw Error("lastwarn: msg must be a char or string",
                     0, 0, "lastwarn", "", "numkit:lastwarn:badArg");
    keel::String msg = args[0].toString();
    keel::String id;
    if (args.size() >= 2) {
        if (!args[1].isText())
            throw Error("lastwarn: id must be a char or string",
                         0, 0, "lastwarn", "", "numkit:lastwarn:badId");
        id = args[1].toString();
    }
    const keel::String prevMsg = engineImpl(coreEngine(ctx)).session->lastWarnMsg().clone();
    const keel::String prevId  = engineImpl(coreEngine(ctx)).session->lastWarnId().clone();
    engineImpl(coreEngine(ctx)).session->setLastWarn(msg, id);
    if (nargout > 0u) outs[0] = charOrEmpty(prevMsg.as_ref());
    if (nargout > 1u) outs[1] = charOrEmpty(prevId.as_ref());
}

void rt_MException(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargout(nargout, 1u, "MException");
    outs[0] = mexception(args, ctx.engine->allocator());
}

void rt_rethrow(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value>, CallContext &ctx)
{
    if (args.empty())
        throw Error("rethrow requires an MException value", 0, 0, "rethrow", "",
                     "numkit:rethrow:nargin");
    restoreExceptionStack(args[0], ctx);
    if (ctx.engine) {
        if (const Value *cf = getExField(args[0], "cause"))
            engineImpl(coreEngine(ctx)).session->state().pendingThrowCause = *cf;
    }
    rethrowStruct(args[0]);
}

void rt_throw(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value>, CallContext &ctx)
{
    if (args.empty())
        throw Error("throw requires an MException value", 0, 0, "throw", "",
                     "numkit:throw:nargin");
    restoreExceptionStack(args[0], ctx);
    if (ctx.engine) {
        if (const Value *cf = getExField(args[0], "cause"))
            engineImpl(coreEngine(ctx)).session->state().pendingThrowCause = *cf;
    }
    rethrowStruct(args[0]);
}

void rt_addCause(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.size() != 2u)
        throw Error("addCause: requires 2 arguments (base, cause)",
                    0, 0, "addCause", "", "numkit:addCause:nargin");
    outs[0] = addCauseStruct(args[0], args[1], ctx.engine->allocator());
}

void rt_assert(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value>, CallContext &)
{
    assertCond(args);
}

void rt_dbstack(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                CallContext &ctx)
{
    keel::usize omit = 0;
    bool completeNames = false;
    for (const auto &a : args) {
        if (a.isText()) {
            keel::String s = a.toString();
            if (s == "-completenames") {
                completeNames = true;
            } else {
                throw Error("dbstack: unknown option", 0, 0, "dbstack", "",
                            "numkit:dbstack:badOption");
            }
        } else if (a.isNumeric() && a.isScalar()) {
            keel::f64 v = a.toScalar();
            if (v < 0.0 || !keel::is_finite(v))
                throw Error("dbstack: omit count must be a non-negative integer",
                            0, 0, "dbstack", "", "numkit:dbstack:badOmit");
            omit = keel::as<keel::usize>(v);
        } else {
            throw Error("dbstack: invalid argument", 0, 0, "dbstack", "",
                        "numkit:dbstack:badArg");
        }
    }

    auto fullStack = engineImpl(coreEngine(ctx)).eval->captureCallStack();
    const keel::usize startIdx = (omit < fullStack.size()) ? omit : fullStack.size();
    const keel::usize count = fullStack.size() - startIdx;
    keel::Allocator *mr = ctx.engine->allocator();

    auto displayName = [&](const keel::String &nm) -> keel::StringRef {
        if (completeNames)
            return nm.as_ref();
        keel::usize gt = nm.rfind('>');
        if (gt != keel::kInvalidIndex && gt + 1 < nm.size())
            return nm.as_ref().substr(gt + 1);
        return nm.as_ref();
    };

    if (nargout == 0) {
        for (keel::usize i = 0; i < count; ++i) {
            const auto &fr = fullStack[startIdx + i];
            const keel::StringRef prefix = (i == 0) ? "> In " : "  In ";
            if (fr.line > 0)
                coreEngine(ctx).outputText(keel::format("{}{} (line {})\n",
                                                    prefix, displayName(fr.name), fr.line));
            else
                coreEngine(ctx).outputText(keel::format("{}{}\n", prefix, displayName(fr.name)));
        }
        return;
    }

    Value st = structs::createArray(count, 1, mr);
    for (keel::usize i = 0; i < count; ++i) {
        const auto &fr = fullStack[startIdx + i];
        structs::setField(st, i, "file", Value::fromString(fr.file, mr));
        structs::setField(st, i, "name", Value::fromString(displayName(fr.name), mr));
        structs::setField(st, i, "line", Value::scalar(keel::as<keel::f64>(fr.line), mr));
    }
    outs[0] = keel::move(st);
    if (nargout >= 2)
        outs[1] = Value::scalar(count > 0 ? 1.0 : 0.0, mr);
}

void rt_lasterror(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                  CallContext &ctx)
{
    if (args.empty()) {
        if (nargout > 0 || !outs.empty())
            outs[0] = coreEngine(ctx).lastError();
        return;
    }
    if (args[0].isText()) {
        if (args[0].toString() == "reset") {
            engineImpl(coreEngine(ctx)).session->resetLastError();
            if (nargout > 0)
                outs[0] = coreEngine(ctx).lastError();
            return;
        }
        throw Error("lasterror: expected 'reset' or an error struct",
                    0, 0, "lasterror", "", "numkit:lasterror:badArg");
    }
    if (args[0].isStruct()) {
        engineImpl(coreEngine(ctx)).session->setLastError(args[0]);
        if (nargout > 0)
            outs[0] = coreEngine(ctx).lastError();
        return;
    }
    throw Error("lasterror: expected 'reset' or an error struct",
                0, 0, "lasterror", "", "numkit:lasterror:badArg");
}

} // namespace detail

void registerDiagnosticsRuntime(Engine &engine)
{
    engine.registerFunction("error",      &detail::rt_error);
    engine.registerFunction("warning",    &detail::rt_warning);
    engine.registerFunction("lastwarn",   &detail::rt_lastwarn);
    engine.registerFunction("lasterror",  &detail::rt_lasterror);
    engine.registerFunction("dbstack",    &detail::rt_dbstack);
    engine.registerFunction("MException", &detail::rt_MException);
    engine.registerFunction("addCause",   &detail::rt_addCause);
    engine.registerFunction("rethrow",    &detail::rt_rethrow);
    engine.registerFunction("throw",      &detail::rt_throw);
    engine.registerFunction("assert",     &detail::rt_assert);

    keel::Allocator *clsAlloc = engine.allocator() ? engine.allocator() : keel::default_allocator();
    BuiltinClass meCls;
    meCls.name = keel::String::from("MException", clsAlloc);
    meCls.isHandle = false;
    for (const keel::StringRef pn : {"identifier", "message", "stack", "cause"})
        meCls.propNames.push_back(keel::String::from(pn, clsAlloc));
    meCls.construct = [](keel::ArrayRef<Value> args, CallContext &c) -> Value {
        return mexception(args, c.engine->allocator());
    };
    meCls.propGet = [](const Value &self, keel::StringRef name, Value &out, CallContext &) -> bool {
        if (name != "identifier" && name != "message" && name != "stack" && name != "cause")
            return false;
        const ObjectState *st = objects::stateAt(self, 0u);
        if (st) {
            if (const Value *v = st->props.get(name)) {
                out = *v;
                return true;
            }
        }
        out = Value();
        return true;
    };
    meCls.methods.put(keel::String::from("addCause", clsAlloc),
                      [](Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                         keel::MutArrayRef<Value> outs, CallContext &c) {
        argcheck::checkNargin(args.size(), 1u, 1u, "addCause");
        argcheck::checkNargout(nargout, 1u, "addCause");
        outs[0] = addCauseStruct(self, args[0], c.engine->allocator());
    });
    meCls.methods.put(keel::String::from("throw", clsAlloc),
                      [](Value &self, keel::ArrayRef<Value> args, keel::usize,
                         keel::MutArrayRef<Value>, CallContext &c) {
        argcheck::checkNargin(args.size(), 0u, 0u, "throw");
        detail::rt_throw(keel::ArrayRef<Value>(&self, 1u), 0u, {}, c);
    });
    meCls.methods.put(keel::String::from("rethrow", clsAlloc),
                      [](Value &self, keel::ArrayRef<Value> args, keel::usize,
                         keel::MutArrayRef<Value>, CallContext &c) {
        argcheck::checkNargin(args.size(), 0u, 0u, "rethrow");
        detail::rt_rethrow(keel::ArrayRef<Value>(&self, 1u), 0u, {}, c);
    });
    engine.registerClass(keel::move(meCls));
}

} // namespace numkit::lang
