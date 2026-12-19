// src/lang/env_process.cpp
//
// Process environment, reserved keywords, OS command execution, workspace/session
// diagnostics, path management, and debug stub builtins for numkit::lang.

#include <keel/array.h>
#include <keel/core.h>
#include <keel/env.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/memory.h>
#include <keel/process.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <keel/utf8.h>

#include "common/environment.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include "lang/lang.hpp"
#include "lang/lang_internal.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/engine/types.hpp>
#include <numkit/sys/bind.hpp>
#include <numkit/sys/env.hpp>
#include <numkit/sys/process.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/text_format.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/struct_ops.hpp>

#include "lang/lang_internal.hpp"

namespace numkit::lang {

// ── Public C++ Language / Environment API (<numkit/engine/lang.hpp>) ─────────

void setenv(keel::StringRef name, keel::StringRef value)
{
    if (name.empty())
        throw numkit::Error("setenv: variable name cannot be empty");
    if (name.find('=') != keel::kInvalidIndex)
        throw numkit::Error("setenv: variable name cannot contain '='");
    keel::discard(keel::env_set(name, value));
}

keel::String getenv(keel::StringRef name)
{
    return keel::env_get_or_empty(name);
}

Value getenv(const Value &name, keel::Allocator *mr)
{
    if (!name.isText())
        throw numkit::Error("getenv: argument must be a variable name");
    const keel::String val = sys::envGet(name.toString(), mr);
    return val.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, mr)
                       : Value::fromString(val, mr);
}

const keel::Array<keel::String> &keywords()
{
    static const keel::Array<keel::String> kw = [] {
        static constexpr keel::StringRef kNames[] = {
            "break", "case", "catch", "classdef", "continue", "else",
            "elseif", "end", "for", "function", "global", "if",
            "otherwise", "parfor", "persistent", "return", "spmd",
            "switch", "try", "while"
        };
        keel::Array<keel::String> out;
        out.reserve(sizeof(kNames) / sizeof(kNames[0]));
        for (const keel::StringRef s : kNames)
            out.push_back(keel::String::from(s));
        return out;
    }();
    return kw;
}

bool iskeyword(keel::StringRef name)
{
    const auto &kw = keywords();
    for (const auto &k : kw)
        if (k == name)
            return true;
    return false;
}

Value iskeyword(keel::ArrayRef<Value> args, keel::Allocator *mr)
{
    const auto &kw = keywords();
    if (args.empty()) {
        auto c = cells::create(kw.size(), 1, mr);
        for (keel::usize i = 0; i < kw.size(); ++i)
            cells::atMut(c, i) = Value::fromString(kw[i], mr);
        return c;
    }
    const keel::String s = args[0].toString();
    return Value::logicalScalar(iskeyword(s), mr);
}

bool isvarname(keel::StringRef s)
{
    if (s.empty() || s.size() > 2048u) return false;
    if (keel::is_ascii_alpha(s[0]) == 0) return false;
    for (keel::usize i = 1; i < s.size(); ++i) {
        const keel::u8 c = keel::as<keel::u8>(s[i]);
        if (!(keel::is_ascii_alnum(c) || c == '_')) return false;
    }
    return !iskeyword(s);
}

Value isvarname(const Value &a, keel::Allocator *mr)
{
    const bool isText = a.isChar() || (a.isString() && a.numel() == 1);
    if (!isText) return Value::logicalScalar(false, mr);
    const keel::String s = a.toString();
    return Value::logicalScalar(isvarname(s), mr);
}

Value isvarname(keel::ArrayRef<Value> args, keel::Allocator *mr)
{
    if (args.empty())
        throw numkit::Error("isvarname requires 1 argument");
    return isvarname(args[0], mr);
}

// ── Internal OS process helpers ────────────────────────────────────────────

void systemCmd(const Value &cmd, const Value &echoOpt, keel::MutArrayRef<Value> outs, keel::Allocator *mr)
{
    keel::unused(echoOpt);
#ifdef __EMSCRIPTEN__
    keel::unused(cmd);
    if (!outs.empty())
        outs[0] = Value::scalar(-1.0, mr);
    if (outs.size() >= 2u)
        outs[1] = Value::fromString("system: not available in a WASM build — a native "
                                    "process cannot be spawned from the browser.", mr);
    return;
#else
    if (!cmd.isText())
        throw Error("system: argument must be a char command string",
                    0, 0, "system", "", "numkit:system:nargin");
    const auto r = numkit::sys::runProcess(cmd.toString(), mr);
    if (!outs.empty())
        outs[0] = Value::scalar(keel::as<keel::f64>(r.exitCode), mr);
    if (outs.size() >= 2u)
        outs[1] = Value::fromString(r.output, mr);
#endif
}

void runNative(const Value &script, keel::MutArrayRef<Value> outs, keel::Allocator *mr)
{
#ifdef __EMSCRIPTEN__
    keel::unused(script);
    if (!outs.empty())
        outs[0] = Value::scalar(-1.0, mr);
    if (outs.size() >= 2u)
        outs[1] = Value::fromString("runNative: not available in a WASM build — a native "
                                    "process cannot be spawned from the browser.", mr);
    return;
#else
    if (!script.isText())
        throw Error("runNative: argument must be a char script path",
                    0, 0, "runNative", "", "numkit:runNative:nargin");
    const auto interpOpt = keel::env_get("NUMKIT_INTERP");
    if (!interpOpt.has_value() || interpOpt->empty())
        throw Error("runNative: NUMKIT_INTERP is not set — set it to the path "
                    "of the native numkit interpreter (e.g. "
                    "setenv('NUMKIT_INTERP','numkit')).",
                    0, 0, "runNative", "", "numkit:runNative:nointerp");
    const keel::String scriptPath = script.toString();
    const keel::StringRef argv[] = {interpOpt->as_ref(), scriptPath.as_ref()};
    keel::ProcessOptions opts;
    opts.capture_stdout = true;
    opts.capture_stderr = true;
    opts.merge_stderr = true;
    auto res = keel::process_run(keel::ArrayRef<keel::StringRef>(argv, 2u), opts, mr);
    if (res.is_ok()) {
        if (!outs.empty())
            outs[0] = Value::scalar(keel::as<keel::f64>(res->exit_code), mr);
        if (outs.size() >= 2u)
            outs[1] = Value::fromString(res->stdout_text, mr);
    } else {
        if (!outs.empty())
            outs[0] = Value::scalar(-1.0, mr);
        if (outs.size() >= 2u) {
            const keel::String errMsg = keel::format(
                "runNative: failed to spawn '{}' ({})", *interpOpt, keel::error_message(res.error()));
            outs[1] = Value::fromString(errMsg, mr);
        }
    }
#endif
}

// ── Engine Builtin Adapters ────────────────────────────────────────────────

namespace {

void rt_setenv(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 2u, "setenv");
    argcheck::checkNargout(nargout, 0u, "setenv");
    keel::unused(outs);
    if (!args[0].isText())
        throw Error("setenv: first argument must be a variable name");
    keel::String name = args[0].toString();
    if (name.empty())
        throw Error("setenv: variable name cannot be empty");
    if (name.find('=') != keel::kInvalidIndex)
        throw Error("setenv: variable name cannot contain '='");
    keel::String value;
    if (args.size() >= 2) {
        if (!args[1].isText())
            throw Error("setenv: value must be text");
        value = args[1].toString();
    }
    coreEngine(ctx).setEnvVar(name.as_ref(), value.as_ref());
}

void rt_getenv(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 1u, "getenv");
    argcheck::checkNargout(nargout, 1u, "getenv");
    if (!args[0].isText())
        throw Error("getenv: argument must be a variable name");
    const keel::String val = coreEngine(ctx).getEnvVar(args[0].toString().as_ref());
    outs[0] = val.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, ctx.engine->allocator())
                        : Value::fromString(val.as_ref(), ctx.engine->allocator());
}

void rt_loadmodule(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.empty() || !args[0].isChar())
        throw Error("loadmodule: first argument must be a module path or library name");
    keel::String path = args[0].toString();
    keel::String targetNs;
    if (args.size() >= 2) {
        if (!args[1].isChar())
            throw Error("loadmodule: second argument must be a namespace string");
        targetNs = args[1].toString();
    }
    bool ok = coreEngine(ctx).pluginLoader().loadModule(path.as_ref(), targetNs.as_ref());
    if (nargout > 0 && !outs.empty())
        outs[0] = Value::logicalScalar(ok, ctx.engine->allocator());
}

void rt_loadedmodules(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    keel::unused(args);
    keel::unused(nargout);
    auto mods = coreEngine(ctx).pluginLoader().loadedModules();
    Value c = cells::create(1, mods.size(), ctx.engine->allocator());
    for (keel::usize i = 0; i < mods.size(); ++i)
        cells::atMut(c, i) = Value::fromString(mods[i].as_ref(), ctx.engine->allocator());
    outs[0] = keel::move(c);
}

void builtin_iskeyword(keel::ArrayRef<Value> args, keel::usize nargout,
                       keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 0, 1, "iskeyword");
    argcheck::checkNargout(nargout, 1u, "iskeyword");
    outs[0] = iskeyword(args, ctx.engine->allocator());
}

void builtin_isvarname(keel::ArrayRef<Value> args, keel::usize nargout,
                       keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1, 1, "isvarname");
    argcheck::checkNargout(nargout, 1u, "isvarname");
    outs[0] = isvarname(args, ctx.engine->allocator());
}

void builtin_nargchk(keel::ArrayRef<Value> args, keel::usize nargout,
                     keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 3, 4, "nargchk");
    argcheck::checkNargout(nargout, 1u, "nargchk");
    bool structMode = false;
    if (args.size() >= 4u) {
        if (!args[3].isText())
            throw Error("nargchk: fourth argument must be 'string' or 'struct'",
                        0, 0, "nargchk", "", "numkit:nargchk:badOutType");
        keel::String mode = args[3].toString();
        if (mode.equals_ignore_ascii_case("struct")) structMode = true;
        else if (!mode.equals_ignore_ascii_case("string"))
            throw Error("nargchk: fourth argument must be 'string' or 'struct'",
                        0, 0, "nargchk", "", "numkit:nargchk:badOutType");
    }
    auto *mr = ctx.engine->allocator();
    const keel::f64 lo = args[0].toScalar(), hi = args[1].toScalar(), n = args[2].toScalar();
    auto makeErrStruct = [&](keel::StringRef msg, keel::StringRef id) {
        Value s = structs::create(mr);
        structs::fieldMut(s, "message") = Value::fromString(msg, mr);
        structs::fieldMut(s, "identifier") = Value::fromString(id, mr);
        return s;
    };
    if (n < lo) {
        outs[0] = structMode ? makeErrStruct("Not enough input arguments.", "MATLAB:nargchk:notEnoughInputs")
                             : Value::fromString("Not enough input arguments.", mr);
    } else if (n > hi) {
        outs[0] = structMode ? makeErrStruct("Too many input arguments.", "MATLAB:nargchk:tooManyInputs")
                             : Value::fromString("Too many input arguments.", mr);
    } else {
        outs[0] = structMode ? structs::createArray(0u, 0u, mr)
                             : Value::matrix(0u, 0u, ValueType::DOUBLE, mr);
    }
}

void builtin_narginchk(keel::ArrayRef<Value> args, keel::usize,
                       keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2, 2, "narginchk");
    const keel::f64 lo = args[0].toScalar();
    const keel::f64 hi = args[1].toScalar();
    const keel::i64 n = engineImpl(coreEngine(ctx)).eval->currentFunctionNargin();
    if (n >= 0) {
        if (keel::as<keel::f64>(n) < lo)
            throw Error("Not enough input arguments.",
                        0, 0, "narginchk", "", "numkit:narginchk:notEnoughInputs");
        if (keel::as<keel::f64>(n) > hi)
            throw Error("Too many input arguments.",
                        0, 0, "narginchk", "", "numkit:narginchk:tooManyInputs");
    }
    outs[0] = Value();
}

void builtin_nargoutchk(keel::ArrayRef<Value> args, keel::usize,
                        keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2, 4, "nargoutchk");
    auto *mr = ctx.engine->allocator();
    const keel::f64 lo = args[0].toScalar();
    const keel::f64 hi = args[1].toScalar();
    if (args.size() >= 3) {
        const keel::f64 n = args[2].toScalar();
        if (n < lo) outs[0] = Value::fromString("Not enough output arguments.", mr);
        else if (n > hi) outs[0] = Value::fromString("Too many output arguments.", mr);
        else outs[0] = Value::fromString("", mr);
        return;
    }
    const keel::i64 n = engineImpl(coreEngine(ctx)).eval->currentFunctionNargout();
    if (n >= 0) {
        if (keel::as<keel::f64>(n) < lo)
            throw Error("Not enough output arguments.",
                        0, 0, "nargoutchk", "", "numkit:nargoutchk:notEnoughOutputs");
        if (keel::as<keel::f64>(n) > hi)
            throw Error("Too many output arguments.",
                        0, 0, "nargoutchk", "", "numkit:nargoutchk:tooManyOutputs");
    }
    outs[0] = Value();
}

void builtin_clc(keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    ctx.engine->clearScreen();
    outs[0] = Value();
}

void builtin_which(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                   CallContext &ctx)
{
    if (args.empty())
        throw numkit::Error("which requires a name argument");
    auto *mr = ctx.engine->allocator();
    keel::String qname = args[0].isText() ? args[0].toString() : keel::String(mr);
    keel::StringRef baseName = qname.as_ref();
    if (baseName.size() > 2 && baseName.ends_with(".m"))
        baseName = baseName.substr(0, baseName.size() - 2);
    auto *env = ctx.env;

    keel::String res(mr);
    bool isFound = true;
    if (env->getLocal(baseName)
        || (env->isGlobal(baseName) && env->globalsEnv()
            && env->globalsEnv()->get(baseName)))
        res.assign("variable");
    else if (engineImpl(coreEngine(ctx)).funcs->hasUserFunction(baseName))
        res = keel::format("{} is a user-defined function.", baseName);
    else if (engineImpl(coreEngine(ctx)).funcs->hasExternalFunction(baseName))
        res = keel::format("built-in ({})", baseName);
    else {
        auto *ext = ctx.engine->findExternal(baseName, env);
        if (ext) {
            auto qualified = engineImpl(coreEngine(ctx)).mfiles->bareNameSource(baseName);
            if (qualified.empty())
                res = keel::format("built-in ({})", baseName);
            else
                res.assign(qualified);
        } else {
            bool found = false;
            const bool hasNonMExt = (qname.find('.') != keel::kInvalidIndex && qname.as_ref() == baseName);
            const keel::String candName = hasNonMExt ? qname.clone(mr) : keel::format("{}.m", baseName);
            try {
                auto rp = ctx.engine->resolvePath(candName);
                if (rp.fs && rp.fs->exists(rp.path)) {
                    res.assign(rp.path);
                    found = true;
                }
            } catch (...) {}
            if (!found) {
                for (const auto &dir : coreEngine(ctx).path()) {
                    keel::String p = dir.clone(mr);
                    if (!p.empty() && p.back() != '/' && p.back() != '\\') p.push_back('/');
                    p.append(candName);
                    try {
                        auto rp = ctx.engine->resolvePath(p);
                        if (rp.fs && rp.fs->exists(rp.path)) {
                            res.assign(rp.path);
                            found = true;
                            break;
                        }
                    } catch (...) {}
                }
            }
            if (!found) {
                isFound = false;
                res = keel::format("'{}' not found.", qname);
            }
        }
    }

    if (nargout == 0) {
        res.push_back('\n');
        coreEngine(ctx).outputText(res);
        outs[0] = Value();
    } else {
        outs[0] = Value::fromString(isFound ? res.as_ref() : keel::StringRef(""), mr);
    }
}

bool isPathOptionFlag(keel::StringRef s) noexcept
{
    return s.equals_ignore_ascii_case("-begin")
        || s.equals_ignore_ascii_case("-end")
        || s.equals_ignore_ascii_case("-frozen");
}

keel::String formatSearchPathString(const Engine &eng, keel::Allocator *mr)
{
    const auto &paths = eng.path();
    keel::String out(mr);
    for (keel::usize i = 0u; i < paths.size(); ++i) {
        if (i > 0u) out.push_back(';');
        out.append(paths[i]);
    }
    return out;
}

void extractPathTextArgs(const Value &v, keel::Array<keel::String> &out,
                         keel::StringRef fnName, keel::StringRef errId)
{
    if (v.isChar()) {
        out.push_back(v.isEmpty() ? keel::String{} : v.toString());
        return;
    }
    if (v.type() == ValueType::STRING) {
        for (keel::usize i = 0u; i < v.numel(); ++i)
            out.push_back(keel::String::from(strings::elemRef(v, i)));
        return;
    }
    if (v.isCell()) {
        for (keel::usize i = 0u; i < v.numel(); ++i) {
            const Value &elem = cells::at(v, i);
            if (!elem.isText()) {
                throw Error(
                    "Input arguments must be character vectors, string arrays, or cell arrays of character vectors.",
                    0, 0, fnName, "", errId);
            }
            out.push_back(elem.toString());
        }
        return;
    }
    throw Error(
        "Input arguments must be character vectors, string arrays, or cell arrays of character vectors.",
        0, 0, fnName, "", errId);
}

void splitPathSegments(keel::StringRef raw, keel::Array<keel::StringRef> &out)
{
    if (raw.empty()) {
        out.push_back(raw);
        return;
    }
    keel::usize start = 0u;
    while (start <= raw.size()) {
        const keel::usize pos = raw.find(';', start);
        const keel::StringRef part = (pos == keel::kInvalidIndex)
            ? raw.substr(start)
            : raw.substr(start, pos - start);
        if (!part.empty())
            out.push_back(part);
        if (pos == keel::kInvalidIndex)
            break;
        start = pos + 1u;
    }
}

void builtin_addpath(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                     CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, keel::Limits<keel::usize>::kMax, "addpath");
    argcheck::checkNargout(nargout, 1u, "addpath");
    Engine &eng = coreEngine(ctx);
    auto *mr = ctx.engine->allocator();
    const keel::String oldPath = (nargout > 0u) ? formatSearchPathString(eng, mr) : keel::String(mr);

    SearchPathPos pos = SearchPathPos::Begin;
    keel::usize endArgCount = args.size();
    if (args.size() >= 2u && (args.back().isNumeric() || args.back().isLogical())) {
        if (args.back().numel() != 1u) {
            throw Error(
                "Option argument must be '-begin', '-end', '-frozen', 0, or 1.",
                0, 0, "addpath", "", "MATLAB:addpath:InvalidInput");
        }
        const keel::f64 flag = args.back().toScalar();
        if (flag == 1.0) {
            pos = SearchPathPos::End;
        } else if (flag == 0.0) {
            pos = SearchPathPos::Begin;
        } else {
            throw Error(
                "Option argument must be '-begin', '-end', '-frozen', 0, or 1.",
                0, 0, "addpath", "", "MATLAB:addpath:InvalidInput");
        }
        endArgCount = args.size() - 1u;
    }

    keel::Array<keel::String> dirItems;
    for (keel::usize ai = 0u; ai < endArgCount; ++ai) {
        const Value &a = args[ai];
        if (a.isText() && a.numel() > 0u && a.isChar()) {
            const keel::String s = a.toString();
            if (isPathOptionFlag(s.as_ref())) {
                if (s.equals_ignore_ascii_case("-end")) pos = SearchPathPos::End;
                else if (s.equals_ignore_ascii_case("-begin")) pos = SearchPathPos::Begin;
                continue;
            }
        } else if (a.type() == ValueType::STRING && a.numel() == 1u) {
            const keel::StringRef sr = strings::elemRef(a, 0u);
            if (isPathOptionFlag(sr)) {
                if (sr.equals_ignore_ascii_case("-end")) pos = SearchPathPos::End;
                else if (sr.equals_ignore_ascii_case("-begin")) pos = SearchPathPos::Begin;
                continue;
            }
        }
        extractPathTextArgs(a, dirItems, "addpath", "MATLAB:addpath:InvalidInput");
    }

    MFileResolver &mfiles = *engineImpl(eng).mfiles;
    keel::usize frontIdx = 0u;
    keel::Array<keel::StringRef> parts;
    for (keel::usize i = 0u; i < dirItems.size(); ++i) {
        parts.clear();
        splitPathSegments(dirItems[i].as_ref(), parts);
        for (const keel::StringRef part : parts) {
            if (isPathOptionFlag(part))
                continue;
            if (!mfiles.addValidatedDirectory(part, pos, &frontIdx)) {
                emitWarning(
                    eng,
                    "MATLAB:mpath:nameNonexistentOrNotADirectory",
                    keel::format("Name is nonexistent or not a directory: {}", part));
            }
        }
    }

    outs[0] = (nargout > 0u) ? Value::fromString(oldPath.as_ref(), mr) : Value();
}

void builtin_rmpath(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                    CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, keel::Limits<keel::usize>::kMax, "rmpath");
    argcheck::checkNargout(nargout, 1u, "rmpath");
    Engine &eng = coreEngine(ctx);
    auto *mr = ctx.engine->allocator();
    const keel::String oldPath = (nargout > 0u) ? formatSearchPathString(eng, mr) : keel::String(mr);

    keel::Array<keel::String> dirItems;
    for (const auto &a : args)
        extractPathTextArgs(a, dirItems, "rmpath", "MATLAB:rmpath:InvalidInput");

    MFileResolver &mfiles = *engineImpl(eng).mfiles;
    keel::Array<keel::StringRef> parts;
    for (keel::usize i = 0u; i < dirItems.size(); ++i) {
        parts.clear();
        splitPathSegments(dirItems[i].as_ref(), parts);
        for (const keel::StringRef part : parts) {
            if (!mfiles.rmValidatedDirectory(part)) {
                emitWarning(
                    eng,
                    "MATLAB:rmpath:DirNotFound",
                    keel::format("\"{}\" not found in path.", part));
            }
        }
    }

    outs[0] = (nargout > 0u) ? Value::fromString(oldPath.as_ref(), mr) : Value();
}

void builtin_path(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                  CallContext &ctx)
{
    argcheck::checkNargout(nargout, 1u, "path");
    Engine &eng = coreEngine(ctx);
    auto *mr = ctx.engine->allocator();
    if (args.empty()) {
        const auto &paths = eng.path();
        if (nargout == 0u) {
            keel::String out(mr);
            for (const auto &p : paths) {
                out.append(p);
                out.push_back('\n');
            }
            eng.outputText(out);
            outs[0] = Value();
        } else {
            outs[0] = Value::fromString(formatSearchPathString(eng, mr).as_ref(), mr);
        }
        return;
    }

    const keel::String oldPath = (nargout > 0u) ? formatSearchPathString(eng, mr) : keel::String(mr);
    keel::Array<keel::String> dirItems;
    for (const auto &a : args)
        extractPathTextArgs(a, dirItems, "path", "MATLAB:path:InvalidInput");

    auto current = eng.path().clone(mr);
    for (const auto &p : current) eng.rmPath(p);

    MFileResolver &mfiles = *engineImpl(eng).mfiles;
    keel::Array<keel::StringRef> parts;
    for (keel::usize i = 0u; i < dirItems.size(); ++i) {
        if (dirItems[i].empty())
            continue;
        parts.clear();
        splitPathSegments(dirItems[i].as_ref(), parts);
        for (const keel::StringRef part : parts) {
            if (!mfiles.addValidatedDirectory(part, SearchPathPos::End)) {
                emitWarning(
                    eng,
                    "MATLAB:mpath:nameNonexistentOrNotADirectory",
                    keel::format("Name is nonexistent or not a directory: {}", part));
            }
        }
    }

    outs[0] = (nargout > 0u) ? Value::fromString(oldPath.as_ref(), mr) : Value();
}

void builtin_rehash(keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> outs,
                    CallContext &ctx)
{
    coreEngine(ctx).rehashMFiles();
    outs[0] = Value();
}

void builtin_version(keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> outs,
                     CallContext &ctx)
{
    outs[0] = Value::fromString("1.0.0", ctx.engine->allocator());
}

void builtin_delete(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                    CallContext &ctx)
{
    for (const auto &a : args) {
        if (a.isObject() && objects::count(a) > 0) {
            if (engineImpl(coreEngine(ctx)).session->notifyAttachmentsDeleteObject(a))
                continue;
            if (objects::isHandle(a)) {
                engineImpl(coreEngine(ctx)).classes->deleteHandleObject(a);
                continue;
            }
        } else if (a.isObject() && objects::isHandle(a)) {
            continue;
        }
        if (a.isNumeric() || a.isEmpty())
            continue;
        if (!a.isText())
            throw numkit::Error("delete: filename must be a string");
        keel::String p = a.toString();
        auto rp = ctx.engine->resolvePath(p);
        if (!rp.fs)
            throw numkit::Error(keel::format("delete: cannot resolve '{}'", p).c_str());
        rp.fs->unlink(rp.path);
    }
    outs[0] = Value();
}

void builtin_formatteddisplaytext(keel::ArrayRef<Value> args, keel::usize,
                                  keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 1u, "formatteddisplaytext");
    const DisplayFormat fmt = coreEngine(ctx).displayFormat();
    if (args[0].isObject()) {
        outs[0] = Value::fromString(engineImpl(coreEngine(ctx)).classes->formatObjectDisplay("", args[0]),
                                    ctx.engine->allocator());
        return;
    }
    outs[0] = Value::fromString(formatDisplay(args[0], "", fmt, ctx.engine->allocator()),
                                ctx.engine->allocator());
}

keel::String asciiLower(keel::StringRef raw)
{
    keel::String s = keel::String::from(raw);
    s.to_ascii_lower_in_place();
    return s;
}

bool applyFormatToken(keel::StringRef raw, DisplayFormat &fmt)
{
    const keel::String s = asciiLower(raw);
    const keel::StringRef k = s.as_ref();
    if (k == "default") {
        fmt = DisplayFormat{};
        return true;
    }
    if (k == "short")  { fmt.style = NumericDisplayStyle::Short;  return true; }
    if (k == "long")   { fmt.style = NumericDisplayStyle::Long;   return true; }
    if (k == "shorte") { fmt.style = NumericDisplayStyle::ShortE; return true; }
    if (k == "longe")  { fmt.style = NumericDisplayStyle::LongE;  return true; }
    if (k == "shortg") { fmt.style = NumericDisplayStyle::ShortG; return true; }
    if (k == "longg")  { fmt.style = NumericDisplayStyle::LongG;  return true; }
    if (k == "hex")    { fmt.style = NumericDisplayStyle::Hex;    return true; }
    if (k == "bank")   { fmt.style = NumericDisplayStyle::Bank;   return true; }
    if (k == "+")      { fmt.style = NumericDisplayStyle::Plus;   return true; }
    if (k == "rat")    { fmt.style = NumericDisplayStyle::Rat;    return true; }
    if (k == "compact") {
        fmt.spacing = DisplayLineSpacing::Compact;
        return true;
    }
    if (k == "loose") {
        fmt.spacing = DisplayLineSpacing::Loose;
        return true;
    }
    return false;
}

void builtin_format(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                    CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 0u, 2u, "format");
    Engine &eng = coreEngine(ctx);
    if (args.empty()) {
        eng.setDisplayFormat(DisplayFormat{});
        outs[0] = Value();
        return;
    }
    DisplayFormat fmt = eng.displayFormat();
    if (args.size() == 2u) {
        if (!args[0].isText() || !args[1].isText())
            throw Error("format: arguments must be strings",
                        0, 0, "format", "", "numkit:format:notString");
        const keel::String combined = keel::format(
            "{}{}", asciiLower(args[0].toString()), asciiLower(args[1].toString()));
        if (!applyFormatToken(combined.as_ref(), fmt)) {
            if (!applyFormatToken(args[0].toString(), fmt)
                || !applyFormatToken(args[1].toString(), fmt)) {
                throw Error(keel::format("format: unrecognised format spec '{} {}'",
                                         args[0].toString(), args[1].toString()).c_str(),
                            0, 0, "format", "", "numkit:format:unknownSpec");
            }
        }
        eng.setDisplayFormat(fmt);
        outs[0] = Value();
        return;
    }
    if (!args[0].isText())
        throw Error("format: argument must be a string",
                    0, 0, "format", "", "numkit:format:notString");
    const keel::String s = args[0].toString();
    if (!applyFormatToken(s.as_ref(), fmt)) {
        throw Error(keel::format("format: unrecognised format spec '{}'", s).c_str(),
                    0, 0, "format", "", "numkit:format:unknownSpec");
    }
    eng.setDisplayFormat(fmt);
    outs[0] = Value();
}

} // namespace

void registerEnvAndProcessRuntime(Engine &engine)
{
    engine.registerFunction("setenv",               &rt_setenv);
    engine.registerFunction("getenv",               &rt_getenv);
    engine.registerFunction("loadmodule",           &rt_loadmodule);
    engine.registerFunction("loadedmodules",        &rt_loadedmodules);

    engine.registerFunction("system",               &sys::bindMulti<"system", 1u, 2u, 2u, &systemCmd>);
    engine.registerFunction("runNative",            &sys::bindMulti<"runNative", 1u, 1u, 2u, &runNative>);

    engine.registerFunction("iskeyword",            &builtin_iskeyword);
    engine.registerFunction("isvarname",            &builtin_isvarname);
    engine.registerFunction("nargchk",              &builtin_nargchk);
    engine.registerFunction("narginchk",            &builtin_narginchk);
    engine.registerFunction("nargoutchk",           &builtin_nargoutchk);

    engine.registerFunction("clc",                  &builtin_clc);
    engine.registerFunction("home",                 &builtin_clc);
    engine.registerFunction("which",                &builtin_which);
    engine.registerFunction("addpath",              &builtin_addpath);
    engine.registerFunction("rmpath",               &builtin_rmpath);
    engine.registerFunction("path",                 &builtin_path);
    engine.registerFunction("rehash",               &builtin_rehash);
    engine.registerFunction("version",              &builtin_version);
    engine.registerFunction("delete",               &builtin_delete);
    engine.registerFunction("formatteddisplaytext", &builtin_formatteddisplaytext);
    engine.registerFunction("format",               &builtin_format);
}

} // namespace numkit::lang
