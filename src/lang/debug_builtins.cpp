// src/lang/debug_builtins.cpp
//
// Debugger control builtins: dbstop, dbclear, dbstatus, dbcont, dbquit.

#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/number.h>
#include <keel/string.h>

#include "common/debug_hook.hpp"
#include "engine/engine_impl.hpp"
#include "engine/session_context.hpp"
#include "lang/lang_internal.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::lang {

namespace {

bool tryParseLineNumber(keel::StringRef text, keel::u16 &outLine) noexcept
{
    auto parsed = keel::parse_i64(text);
    if (parsed.is_err() || parsed.value() < 1 || parsed.value() > 65535)
        return false;
    outLine = keel::as<keel::u16>(parsed.value());
    return true;
}

keel::u16 parsePositiveLineValue(const Value &v, keel::StringRef caller)
{
    if (v.isNumeric() && v.isScalar()) {
        const keel::f64 d = v.toScalar();
        const keel::i64 n = keel::as<keel::i64>(d);
        if (keel::as<keel::f64>(n) == d && n >= 1 && n <= 65535)
            return keel::as<keel::u16>(n);
    } else if (v.isText()) {
        keel::u16 line = 0;
        if (tryParseLineNumber(v.toString().as_ref(), line))
            return line;
    }
    throw Error(keel::format("{}: invalid line number", caller).c_str(),
                0, 0, caller, "", keel::format_small<64>("numkit:{}:badLine", caller));
}

void rt_dbstop(keel::ArrayRef<Value> args, keel::usize nargout,
               keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto &sess = *engineImpl(eng).session;
    auto &bpm = sess.breakpoints();
    if (args.empty())
        throw Error("dbstop: requires at least one argument (e.g. 'if error' or line number)",
                    0, 0, "dbstop", "", "numkit:dbstop:nargin");

    if (args.size() >= 2 && args[0].isText() && args[0].toString() == "if"
        && args[1].isText() && args[1].toString() == "error") {
        sess.setStopOnError(true);
        if (nargout > 0)
            outs[0] = Value();
        return;
    }

    keel::u16 line = 0;
    keel::String file(eng.allocator());
    keel::String cond(eng.allocator());
    bool haveLine = false;

    for (keel::usize i = 0; i < args.size(); ++i) {
        const bool isTxt = args[i].isText();
        const keel::String s = isTxt ? args[i].toString() : keel::String(eng.allocator());
        if (isTxt && s == "at" && i + 1 < args.size()) {
            line = parsePositiveLineValue(args[i + 1], "dbstop");
            haveLine = true;
            ++i;
        } else if (isTxt && s == "in" && i + 1 < args.size()) {
            if (args[i + 1].isText())
                file = args[i + 1].toString();
            ++i;
        } else if (isTxt && s == "if" && i + 1 < args.size()) {
            for (keel::usize k = i + 1; k < args.size(); ++k) {
                if (!cond.empty())
                    cond.push_back(' ');
                if (args[k].isText())
                    cond.append(args[k].toString());
                else if (args[k].isNumeric() && args[k].isScalar())
                    keel::format_into(cond, "{}", args[k].toScalar());
            }
            break;
        } else if (!haveLine) {
            if (args[i].isNumeric()) {
                line = parsePositiveLineValue(args[i], "dbstop");
                haveLine = true;
            } else if (isTxt && tryParseLineNumber(s.as_ref(), line)) {
                haveLine = true;
            }
        }
    }

    if (!haveLine) {
        throw Error("dbstop: expected line number, 'at <line>', 'in <file> at <line>', or 'if error'",
                    0, 0, "dbstop", "", "numkit:dbstop:badSyntax");
    }

    const keel::i32 id = file.empty()
        ? (cond.empty() ? bpm.addBreakpoint(line) : bpm.addBreakpoint(line, cond.as_ref()))
        : bpm.addBreakpointInFile(file.as_ref(), line, cond.as_ref());
    if (nargout > 0)
        outs[0] = Value::scalar(keel::as<keel::f64>(id), eng.allocator());
    else
        outs[0] = Value();
}

void rt_dbclear(keel::ArrayRef<Value> args, keel::usize,
                keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto &sess = *engineImpl(eng).session;
    auto &bpm = sess.breakpoints();
    if (args.empty() || (args.size() == 1 && args[0].isText() && args[0].toString() == "all")) {
        bpm.clearAll();
        sess.setStopOnError(false);
        outs[0] = Value();
        return;
    }

    if (args.size() >= 2 && args[0].isText() && args[0].toString() == "if"
        && args[1].isText() && args[1].toString() == "error") {
        sess.setStopOnError(false);
        outs[0] = Value();
        return;
    }

    keel::u16 line = 0;
    keel::String file(eng.allocator());
    bool haveLine = false;
    for (keel::usize i = 0; i < args.size(); ++i) {
        const bool isTxt = args[i].isText();
        const keel::String s = isTxt ? args[i].toString() : keel::String(eng.allocator());
        if (isTxt && s == "in" && i + 1 < args.size()) {
            if (args[i + 1].isText())
                file = args[i + 1].toString();
            ++i;
        } else if (isTxt && s == "at" && i + 1 < args.size()) {
            line = parsePositiveLineValue(args[i + 1], "dbclear");
            haveLine = true;
            ++i;
        } else if (!haveLine) {
            line = parsePositiveLineValue(args[i], "dbclear");
            haveLine = true;
        }
    }

    if (!haveLine) {
        throw Error("dbclear: expected 'all', 'if error', 'at <line>', or line number",
                    0, 0, "dbclear", "", "numkit:dbclear:badSyntax");
    }

    keel::usize removed = bpm.removeBreakpointsMatching(file.as_ref(), line);
    if (removed == 0u && !file.empty()) {
        auto rp = sess.resolvePath(file.as_ref());
        if ((!rp.fs || !rp.fs->exists(rp.path.as_ref())) && !file.as_ref().ends_with(".m")) {
            auto rpM = sess.resolvePath(keel::format("{}.m", file).as_ref());
            if (rpM.fs && rpM.fs->exists(rpM.path.as_ref()))
                rp = keel::move(rpM);
        }
        if (rp.fs && rp.fs->exists(rp.path.as_ref())) {
            const keel::String canon = rp.fs->canonicalPath(rp.path.as_ref());
            keel::discard(bpm.removeBreakpointsMatching(canon.as_ref(), line));
        }
    }
    outs[0] = Value();
}

void rt_dbstatus(keel::ArrayRef<Value>, keel::usize nargout,
                 keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto *mr = eng.allocator();
    auto &sess = *engineImpl(eng).session;
    const auto &bpm = sess.breakpoints();
    const auto bps = bpm.snapshotBreakpoints(mr);
    const bool stopErr = sess.stopOnError();

    if (nargout > 0) {
        keel::Array<BreakpointManager::Breakpoint> active(mr);
        for (const auto &bp : bps) {
            if (bp.enabled)
                active.push_back(bp.clone(mr));
        }
        const keel::usize nRows = active.size() + (stopErr ? 1u : 0u);
        Value sa = structs::createArray(nRows, 1u, mr);
        keel::usize row = 0;
        for (const auto &bp : active) {
            structs::setField(sa, row, "name", Value::fromString(bp.file.as_ref(), mr));
            structs::setField(sa, row, "file", Value::fromString(bp.file.as_ref(), mr));
            Value lineArr = Value::scalar(keel::as<keel::f64>(bp.line), mr);
            structs::setField(sa, row, "line", keel::move(lineArr));
            structs::setField(sa, row, "anonymous", Value::scalar(0.0, mr));
            structs::setField(sa, row, "expression", Value::fromString(bp.condition.as_ref(), mr));
            structs::setField(sa, row, "cond", Value::fromString(bp.condition.empty() ? "" : "if", mr));
            ++row;
        }
        if (stopErr) {
            structs::setField(sa, row, "name", Value::fromString("error", mr));
            structs::setField(sa, row, "file", Value::fromString("", mr));
            structs::setField(sa, row, "line", Value::Empty);
            structs::setField(sa, row, "anonymous", Value::scalar(0.0, mr));
            structs::setField(sa, row, "expression", Value::fromString("", mr));
            structs::setField(sa, row, "cond", Value::fromString("error", mr));
        }
        outs[0] = keel::move(sa);
        return;
    }

    keel::String out(mr);
    for (const auto &bp : bps) {
        if (!bp.enabled)
            continue;
        if (!bp.file.empty()) {
            if (bp.condition.empty())
                keel::format_into(out, "Breakpoint in {} at line {}\n", bp.file, bp.line);
            else
                keel::format_into(out, "Breakpoint in {} at line {} if {}\n",
                                  bp.file, bp.line, bp.condition);
        } else if (bp.condition.empty()) {
            keel::format_into(out, "Breakpoint at line {}\n", bp.line);
        } else {
            keel::format_into(out, "Breakpoint at line {} if {}\n", bp.line, bp.condition);
        }
    }
    if (stopErr)
        out.append("Stop if error\n");
    if (!out.empty())
        eng.outputText(out);
    outs[0] = Value();
}

void rt_dbcont(keel::ArrayRef<Value>, keel::usize,
               keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto *ctrl = engineImpl(eng).session->debugHook();
    if (!ctrl || !ctrl->isPaused()) {
        throw Error("dbcont: not currently stopped in debug mode",
                    0, 0, "dbcont", "", "numkit:dbcont:notDebugging");
    }
    ctrl->requestAction(DebugAction::Continue);
    outs[0] = Value();
}

void rt_dbquit(keel::ArrayRef<Value>, keel::usize,
               keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto *ctrl = engineImpl(eng).session->debugHook();
    if (!ctrl || !ctrl->isPaused()) {
        throw Error("dbquit: not currently stopped in debug mode",
                    0, 0, "dbquit", "", "numkit:dbquit:notDebugging");
    }
    ctrl->requestAction(DebugAction::Stop);
    outs[0] = Value();
}

} // namespace

void registerDebugBuiltins(Engine &engine)
{
    engine.registerFunction("dbstop",   &rt_dbstop);
    engine.registerFunction("dbclear",  &rt_dbclear);
    engine.registerFunction("dbstatus", &rt_dbstatus);
    engine.registerFunction("dbcont",   &rt_dbcont);
    engine.registerFunction("dbquit",   &rt_dbquit);
}

} // namespace numkit::lang
