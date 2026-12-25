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
#include <keel/small_array.h>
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

// ── Engine Builtin Adapters ────────────────────────────────────────────────

namespace {

bool isScalarText(const Value &v) noexcept
{
    if (v.isChar())
        return !v.dims().is3D() && (v.isEmpty() || v.dims().rows() <= 1u);
    return v.isString() && v.isScalar();
}

[[maybe_unused]] keel::String resolveNativeSessionCwd(CallContext &ctx, keel::Allocator *mr)
{
    if (!ctx.engine)
        return keel::String(mr);
    try {
        auto rp = ctx.engine->resolvePath(".");
        if (rp.fs && rp.fs->name() == "native" && !rp.path.empty())
            return rp.path.clone(mr);
    } catch (...) {
    }
    return keel::String(mr);
}

[[maybe_unused]] void collectSessionEnv(CallContext &ctx, keel::SmallArray<keel::ProcessEnvVar, 8> &out)
{
    out.clear();
    const auto &overlay = engineImpl(coreEngine(ctx)).session->state().envOverlay;
    for (const auto &[k, v] : overlay)
        out.push_back(keel::ProcessEnvVar{k.as_ref(), v.as_ref()});
}

void runSystemBuiltin(keel::StringRef fnName,
                      keel::ArrayRef<Value> args,
                      keel::usize nargout,
                      keel::MutArrayRef<Value> outs,
                      CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 2u, fnName);
    argcheck::checkNargout(nargout, 2u, fnName);
    if (!isScalarText(args[0]))
        throw Error(keel::format("{}: command must be a character vector or string scalar", fnName).c_str(),
                    0, 0, fnName, "", "numkit:system:nargin");

    bool echoOut = false;
    if (args.size() >= 2u) {
        if (!isScalarText(args[1]))
            throw Error(keel::format("{}: option must be a character vector or string scalar", fnName).c_str(),
                        0, 0, fnName, "", "numkit:system:unrecognizedOption");
        const keel::String opt = args[1].toString();
        if (!opt.equals_ignore_ascii_case("-echo"))
            throw Error(keel::format("{}: unrecognized option '{}' (expected '-echo')", fnName, opt).c_str(),
                        0, 0, fnName, "", "numkit:system:unrecognizedOption");
        echoOut = true;
    }

    auto *mr = ctx.engine->allocator();
#ifdef __EMSCRIPTEN__
    const keel::String msg(
        "system: not available in a WASM build — a native "
        "process cannot be spawned from the browser.",
        mr);
    if ((nargout < 2u || echoOut) && !msg.empty())
        coreEngine(ctx).outputText(msg.as_ref());
    if (!outs.empty())
        outs[0] = Value::scalar(-1.0, mr);
    if (outs.size() >= 2u && nargout >= 2u)
        outs[1] = Value::fromString(msg.as_ref(), mr);
    return;
#else
    const keel::String cmd = args[0].toString();
    const keel::String cwd = resolveNativeSessionCwd(ctx, mr);
    keel::SmallArray<keel::ProcessEnvVar, 8> envVars;
    collectSessionEnv(ctx, envVars);
    const auto r = numkit::sys::runProcess(
        cmd.as_ref(),
        cwd.as_ref(),
        keel::ArrayRef<keel::ProcessEnvVar>(envVars.data(), envVars.size()),
        mr);
    if ((nargout < 2u || echoOut) && !r.output.empty())
        coreEngine(ctx).outputText(r.output.as_ref());
    if (!outs.empty())
        outs[0] = Value::scalar(keel::as<keel::f64>(r.exitCode), mr);
    if (outs.size() >= 2u && nargout >= 2u)
        outs[1] = Value::fromString(r.output.as_ref(), mr);
#endif
}

void builtin_system(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    runSystemBuiltin("system", args, nargout, outs, ctx);
}

void builtin_dos(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    runSystemBuiltin("dos", args, nargout, outs, ctx);
}

void builtin_unix(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    runSystemBuiltin("unix", args, nargout, outs, ctx);
}

void builtin_runNative(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 1u, "runNative");
    argcheck::checkNargout(nargout, 2u, "runNative");
    auto *mr = ctx.engine->allocator();
#ifdef __EMSCRIPTEN__
    keel::unused(args);
    if (!outs.empty())
        outs[0] = Value::scalar(-1.0, mr);
    if (outs.size() >= 2u && nargout >= 2u)
        outs[1] = Value::fromString("runNative: not available in a WASM build — a native "
                                    "process cannot be spawned from the browser.", mr);
    return;
#else
    if (!isScalarText(args[0]))
        throw Error("runNative: argument must be a char script path",
                    0, 0, "runNative", "", "numkit:runNative:nargin");
    const keel::String interp = coreEngine(ctx).getEnvVar("NUMKIT_INTERP");
    if (interp.empty())
        throw Error("runNative: NUMKIT_INTERP is not set — set it to the path "
                    "of the native numkit interpreter (e.g. "
                    "setenv('NUMKIT_INTERP','numkit')).",
                    0, 0, "runNative", "", "numkit:runNative:nointerp");
    const keel::String scriptPath = args[0].toString();
    const keel::String cwd = resolveNativeSessionCwd(ctx, mr);
    keel::SmallArray<keel::ProcessEnvVar, 8> envVars;
    collectSessionEnv(ctx, envVars);
    const keel::StringRef argv[] = {interp.as_ref(), scriptPath.as_ref()};
    keel::ProcessOptions opts;
    opts.cwd = cwd.as_ref();
    opts.env = keel::ArrayRef<keel::ProcessEnvVar>(envVars.data(), envVars.size());
    opts.capture_stdout = true;
    opts.capture_stderr = true;
    opts.merge_stderr = true;
    auto res = keel::process_run(keel::ArrayRef<keel::StringRef>(argv, 2u), opts, mr);
    if (res.is_ok()) {
        if (!outs.empty())
            outs[0] = Value::scalar(keel::as<keel::f64>(res->exit_code), mr);
        if (outs.size() >= 2u && nargout >= 2u)
            outs[1] = Value::fromString(res->stdout_text, mr);
    } else {
        if (!outs.empty())
            outs[0] = Value::scalar(-1.0, mr);
        if (outs.size() >= 2u && nargout >= 2u) {
            const keel::String errMsg = keel::format(
                "runNative: failed to spawn '{}' ({})", interp, keel::error_message(res.error()));
            outs[1] = Value::fromString(errMsg, mr);
        }
    }
#endif
}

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

    engine.registerFunction("system",               &builtin_system);
    engine.registerFunction("dos",                  &builtin_dos);
    engine.registerFunction("unix",                 &builtin_unix);
    engine.registerFunction("runNative",            &builtin_runNative);

    engine.registerFunction("iskeyword",            &builtin_iskeyword);
    engine.registerFunction("isvarname",            &builtin_isvarname);
    engine.registerFunction("nargchk",              &builtin_nargchk);
    engine.registerFunction("narginchk",            &builtin_narginchk);
    engine.registerFunction("nargoutchk",           &builtin_nargoutchk);

    engine.registerFunction("clc",                  &builtin_clc);
    engine.registerFunction("home",                 &builtin_clc);
    engine.registerFunction("version",              &builtin_version);
    engine.registerFunction("delete",               &builtin_delete);
    engine.registerFunction("formatteddisplaytext", &builtin_formatteddisplaytext);
    engine.registerFunction("format",               &builtin_format);
}

} // namespace numkit::lang
