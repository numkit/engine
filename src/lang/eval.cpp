// runtime/src/eval.cpp
//
// Language-runtime eval-family builtins (run / eval / evalin), extracted from
// toolboxes/builtin's registerWorkspaceBuiltins into the runtime layer
// (L2, engine-coupled scripting runtime — NOT a math/io toolbox). The shared
// resolveEvalScope helper moved with them. Behaviour is unchanged; only the
// owning translation unit / layer differs. registerEvalFamily is composed by
// installRuntimeLibrary (runtime.cpp), which bundle/installStandardLibrary calls.
#include <keel/core.h>
#include <keel/format.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/error.hpp>
#include "lang/lang_internal.hpp"

#include "common/callback_builtin.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "common/environment.hpp"
#include "engine/func_registry.hpp"
#include "engine/session_context.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>

#include <keel/io.h>
#include <keel/array.h>

namespace numkit::lang {

namespace {

struct FevalCallbackBuiltin : CallbackBuiltin
{
    keel::Arc<VmContinuation> tryStart(keel::ArrayRef<Value> args, keel::usize nargout,
                                       Value *dest, Engine &eng) override
    {
        if (args.empty() || nargout > 1)
            return nullptr;
        if (!engineImpl(eng).eval->isUserCodeHandle(args[0]))
            return nullptr;
        keel::Array<Value> callArgs;
        callArgs.reserve(args.size() - 1);
        for (keel::usize i = 1; i < args.size(); ++i)
            callArgs.push_back(args[i]);
        auto cont = keel::make_arc<LoopContinuation>();
        cont->handle = args[0];
        cont->n = 1;
        cont->dest = dest;
        cont->makeArgs = [callArgs = keel::move(callArgs)](keel::usize) -> keel::Array<Value> {
            return callArgs.clone();
        };
        cont->pack = [](keel::Array<Value> &results) -> Value {
            return results.empty() ? Value() : keel::move(results[0]);
        };
        cont->results.reserve(1);
        return cont;
    }
};

void builtin_feval(keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1, "feval");
    Value handle;
    if (args[0].isFuncHandle()) {
        handle = args[0];
    } else if (args[0].isText()) {
        handle = fn_handle::create(args[0].toString(), ctx.engine->allocator());
    } else {
        throw numkit::Error("feval: first argument must be a function handle or name");
    }
    keel::ArrayRef<Value> callArgs(args.data() + 1, args.size() - 1);
    if (nargout <= 1) {
        outs[0] = ctx.engine->callFunctionHandle(handle, callArgs, ctx.env);
    } else {
        auto rs = ctx.engine->callFunctionHandleMulti(handle, callArgs, nargout, ctx.env);
        for (keel::usize i = 0; i < nargout && i < outs.size() && i < rs.size(); ++i)
            outs[i] = keel::move(rs[i]);
    }
}

void builtin_fwdCall(keel::ArrayRef<Value> args, keel::usize,
                     keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2, "__numkit_fwd_call__");
    keel::i64 nll = keel::as<keel::i64>(args[0].toScalar());
    const bool zeroOut = (nll <= 0);
    const keel::usize n = zeroOut ? 0u : keel::as<keel::usize>(nll);
    const keel::usize bufN = zeroOut ? 1u : n;
    keel::ArrayRef<Value> callArgs(args.data() + 2, args.size() - 2);
    keel::Array<Value> rs(ctx.engine->allocator());
    bool done = false;
    if (args[1].isText()) {
        const keel::String fname = args[1].toString();
        bool clsHasMethodFn = false;
        if (!callArgs.empty() && callArgs[0].isObject()) {
            if (const BuiltinClass *cls = ctx.engine->findClass(objects::classNameRef(callArgs[0]))) {
                if (cls->methodFns.get(fname)) {
                    clsHasMethodFn = true;
                } else if (const auto *mfn = cls->methods.get(fname)) {
                    Value self = callArgs[0];
                    keel::ArrayRef<Value> rest = (callArgs.size() > 1u)
                        ? keel::ArrayRef<Value>(callArgs.data() + 1u, callArgs.size() - 1u)
                        : keel::ArrayRef<Value>{};
                    rs.resize(bufN);
                    (*mfn)(self, rest, n, keel::MutArrayRef<Value>(rs.data(), bufN), ctx);
                    done = true;
                }
            }
        }
        const BuiltinClass *ctorCls = ctx.engine->findClass(fname);
        const bool clsHasCtor = (ctorCls && ctorCls->construct);
        auto *eng = static_cast<Engine *>(ctx.engine);
        if (!done && !clsHasMethodFn && !clsHasCtor && !(eng && engineImpl(*eng).funcs->hasUserFunction(fname))) {
            if (const ExternalFunc *ef = ctx.engine->findExternal(fname, ctx.env)) {
                rs.resize(bufN);
                (*ef)(callArgs, n, keel::MutArrayRef<Value>(rs.data(), bufN), ctx);
                done = true;
            }
        }
    }
    if (!done) {
        Value handle = args[1].isFuncHandle()
                           ? args[1]
                           : fn_handle::create(args[1].toString(), ctx.engine->allocator());
        rs = ctx.engine->callFunctionHandleMulti(handle, callArgs, n, ctx.env);
    }
    if (zeroOut) {
        if (!rs.empty() && !rs[0].isUnset()) {
            Value cell = cells::create(1u, 1u, ctx.engine->allocator());
            cells::atMut(cell, 0u) = keel::move(rs[0]);
            outs[0] = keel::move(cell);
        } else {
            outs[0] = cells::create(1u, 0u, ctx.engine->allocator());
        }
        return;
    }
    Value cell = cells::create(1, n, ctx.engine->allocator());
    for (keel::usize i = 0; i < n && i < rs.size(); ++i)
        cells::atMut(cell, i) = keel::move(rs[i]);
    outs[0] = keel::move(cell);
}

void builtin_str2num(keel::ArrayRef<Value> args, keel::usize nargout,
                     keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1, "str2num");
    if (!args[0].isText())
        throw Error("str2num: first input must be a character array or string",
                    0, 0, "str2num", "", "numkit:str2num:InvalidArgument");
    bool ok = false;
    Value result = Value::Empty;
    auto *mr = ctx.engine->allocator();
    if (args[0].isText()) {
        const Value &s = args[0];
        const keel::usize rows = s.dims().rows();
        const keel::usize cols = s.dims().cols();
        if (s.isChar() && !s.dims().is3D() && rows > 1 && cols == 1) {
            const keel::ArrayRef<char> cd = s.span<char>();
            bool allDigits = true;
            for (keel::usize r = 0; r < rows; ++r) {
                if (cd[r] < '0' || cd[r] > '9') {
                    allDigits = false;
                    break;
                }
            }
            if (allDigits) {
                result = Value::matrix(rows, 1, ValueType::DOUBLE, mr);
                keel::f64 *dd = result.dataMut<keel::f64>();
                for (keel::usize r = 0; r < rows; ++r)
                    dd[r] = keel::as<keel::f64>(cd[r] - '0');
                ok = true;
            }
        }
        if (!ok) {
            try {
                keel::String expr = keel::String::from("[", mr);
                if (s.isChar() && !s.dims().is3D() && rows > 1) {
                    const keel::ArrayRef<char> cd = s.span<char>();
                    expr.reserve(rows * (cols + 1) + 2);
                    for (keel::usize r = 0; r < rows; ++r) {
                        if (r > 0) expr.push_back(';');
                        for (keel::usize c = 0; c < cols; ++c)
                            expr.push_back(cd[r + c * rows]);
                    }
                } else {
                    const keel::String ts = s.toString();
                    expr.append(ts.as_ref());
                }
                expr.push_back(']');
                Value v = coreEngine(ctx).eval(expr, /*suppressTopLevelDisplay=*/true);
                if (v.isNumeric() || v.isLogical()) {
                    result = keel::move(v);
                    ok = true;
                }
            } catch (...) {
                ok = false;
            }
        }
    }
    outs[0] = ok ? keel::move(result) : Value::Empty;
    if (nargout >= 2 && outs.size() >= 2)
        outs[1] = Value::logicalScalar(ok, mr);
}

Environment *resolveEvalScope(CallContext &ctx)
{
    keel::String legacy = coreEngine(ctx).getEnvVar("NUMKIT_LEGACY_EVAL_SCOPE");
    if (legacy == "1")
        return &coreEngine(ctx).workspaceEnv();
    return ctx.env;
}

void rt_run(keel::ArrayRef<Value> args, keel::usize,
             keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.empty() || !args[0].isText())
        throw numkit::Error("run requires a string filename");
    keel::String p = args[0].toString();
    auto rp = ctx.engine->resolvePath(p.as_ref());
    if ((!rp.fs || !rp.fs->exists(rp.path.as_ref())) && !p.as_ref().ends_with(".m")) {
        auto rpM = ctx.engine->resolvePath(keel::format("{}.m", p).as_ref());
        if (rpM.fs && rpM.fs->exists(rpM.path.as_ref()))
            rp = keel::move(rpM);
    }
    if (!rp.fs || !rp.fs->exists(rp.path.as_ref()))
        throw numkit::Error(keel::format("run: file not found: {}", p).c_str());
    keel::String content = rp.fs->readFile(rp.path.as_ref());

    const keel::String canonPath = rp.fs->canonicalPath(rp.path.as_ref());
    keel::String scriptDir;
    {
        keel::StringRef rpPath = canonPath.as_ref();
        keel::usize slash = keel::kInvalidIndex;
        for (keel::usize i = rpPath.size(); i > 0; --i) {
            if (rpPath[i - 1] == '/' || rpPath[i - 1] == '\\') {
                slash = i - 1;
                break;
            }
        }
        if (slash == 0)
            scriptDir.push_back(rpPath[0]);
        else if (slash != keel::kInvalidIndex)
            scriptDir.assign(rpPath.substr(0, slash));
    }
    coreEngine(ctx).pushScriptOrigin(rp.fs->name().as_ref(), scriptDir.as_ref(), canonPath.as_ref());
    Environment *scope = resolveEvalScope(ctx);
    try {
        engineImpl(coreEngine(ctx)).eval->evalFileSource(content.as_ref(), scope, /*suppressEntryDisplay=*/true);
    } catch (...) {
        coreEngine(ctx).popScriptOrigin();
        throw;
    }
    coreEngine(ctx).popScriptOrigin();
    const Value *ansVal = scope ? scope->getLocal("ans") : nullptr;
    outs[0] = (ansVal && !ansVal->isDeleted()) ? *ansVal : Value();
}

void rt_mfilename(keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargout(nargout, 1u, "mfilename");
    bool fullpath = false;
    bool wantClass = false;
    if (args.size() > 1)
        throw numkit::Error("mfilename: too many arguments (expected at most 1)");
    if (args.size() == 1) {
        if (!args[0].isText())
            throw numkit::Error("mfilename: argument must be 'fullpath' or 'class'");
        const keel::String opt = args[0].toString();
        if (opt.equals_ignore_ascii_case("fullpath"))
            fullpath = true;
        else if (opt.equals_ignore_ascii_case("class"))
            wantClass = true;
        else
            throw numkit::Error(
                keel::format("mfilename: unrecognized option '{}' (expected 'fullpath' or 'class')",
                             opt)
                    .c_str());
    }
    auto *mr = ctx.engine->allocator();
    auto charOrEmpty = [mr](keel::StringRef s) {
        return s.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, mr)
                         : Value::fromString(s, mr);
    };
    const keel::String *file = engineImpl(coreEngine(ctx)).session->currentScriptFile();
    if (wantClass) {
        outs[0] = charOrEmpty("");
        return;
    }
    if (!file || file->empty()) {
        outs[0] = charOrEmpty("");
        return;
    }
    keel::StringRef p = file->as_ref();
    keel::usize slash = keel::kInvalidIndex;
    for (keel::usize i = p.size(); i > 0; --i) {
        if (p[i - 1] == '/' || p[i - 1] == '\\') {
            slash = i - 1;
            break;
        }
    }
    keel::StringRef base = (slash == keel::kInvalidIndex) ? p : p.substr(slash + 1);
    keel::usize dot = base.rfind('.');
    if (dot != keel::kInvalidIndex && dot > 0)
        base = base.substr(0, dot);
    if (fullpath && slash != keel::kInvalidIndex) {
        keel::String out;
        out.reserve(slash + 1 + base.size());
        out.append(p.substr(0, slash + 1));
        out.append(base);
        outs[0] = charOrEmpty(out.as_ref());
    } else {
        outs[0] = charOrEmpty(base);
    }
}

void rt_eval(keel::ArrayRef<Value> args, keel::usize nargout,
              keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (!args.empty() && args[0].isObject()) {
        if (const BuiltinClass *cls = ctx.engine->findClass(objects::className(args[0]))) {
            if (const ObjectMethod *m = cls->methods.get(keel::StringRef("eval"))) {
                Value selfCopy = args[0];
                keel::ArrayRef<Value> tail =
                    args.size() > 1 ? keel::ArrayRef<Value>(args.data() + 1, args.size() - 1)
                                    : keel::ArrayRef<Value>{};
                (*m)(selfCopy, tail, nargout, outs, ctx);
                return;
            }
        }
    }
    argcheck::checkNargin(args.size(), 1u, 2u, "eval");
    auto isScalarText = [](const Value &v) {
        return v.isChar() || (v.isString() && v.isScalar());
    };
    if (!isScalarText(args[0]))
        throw numkit::Error("eval requires a string");
    const bool suppress = (nargout >= 1);
    Environment *scope = resolveEvalScope(ctx);
    const bool isInlineCallerScope = (scope == ctx.env);
    auto runCode = [&](keel::StringRef code) {
        if (nargout >= 2u) {
            engineImpl(coreEngine(ctx)).eval->evalMulti(code, scope, nargout, outs, suppress);
        } else {
            bool returnedEarly = false;
            Value res = engineImpl(coreEngine(ctx)).eval->evalInline(code, scope, suppress, returnedEarly);
            if (returnedEarly) {
                if (nargout >= 1u)
                    throw numkit::Error("Too many output arguments.");
                if (isInlineCallerScope)
                    engineImpl(coreEngine(ctx)).eval->requestCallerReturnFromEval();
            }
            if (nargout >= 1u && !outs.empty())
                outs[0] = keel::move(res);
        }
    };
    if (args.size() >= 2u) {
        if (!isScalarText(args[1]))
            throw numkit::Error("eval: catch expression must be a string");
        try {
            runCode(args[0].toString().as_ref());
        } catch (const Error &e) {
            if (e.identifier() == "numkit:interrupted" || e.identifier() == "numkit:ExecutionTimeout")
                throw;
            runCode(args[1].toString().as_ref());
        }
        return;
    }
    runCode(args[0].toString().as_ref());
}

void rt_evalc(keel::ArrayRef<Value> args, keel::usize nargout,
              keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 2u, "evalc");
    auto isScalarText = [](const Value &v) {
        return v.isChar() || (v.isString() && v.isScalar());
    };
    if (!isScalarText(args[0]) || (args.size() >= 2u && !isScalarText(args[1])))
        throw numkit::Error("evalc requires a string");
    keel::String captured;
    struct EvalcIoGuard {
        Engine &engine;
        Engine::OutputFunc prevOut;
        Engine::ClearScreenFunc prevClear;

        ~EvalcIoGuard() {
            engine.setClearScreenFunc(keel::move(prevClear));
            engine.setOutputFunc(keel::move(prevOut));
        }
    } ioGuard{
        coreEngine(ctx),
        coreEngine(ctx).swapOutputFunc(
            [&captured](keel::StringRef s) { captured.append(s); }),
        coreEngine(ctx).swapClearScreenFunc([]() {})
    };
    const bool suppress = (nargout >= 2);
    Environment *scope = resolveEvalScope(ctx);
    const bool isInlineCallerScope = (scope == ctx.env);
    auto runExpr = [&](keel::StringRef code) {
        if (nargout <= 2u) {
            bool returnedEarly = false;
            Value res = engineImpl(coreEngine(ctx)).eval->evalInline(code, scope, suppress, returnedEarly);
            if (returnedEarly) {
                if (nargout >= 2u)
                    throw numkit::Error("Too many output arguments.");
                if (isInlineCallerScope)
                    engineImpl(coreEngine(ctx)).eval->requestCallerReturnFromEval();
            }
            if (nargout == 2u && outs.size() >= 2u)
                outs[1] = keel::move(res);
        } else {
            engineImpl(coreEngine(ctx)).eval->evalMulti(code, scope, nargout - 1u,
                                                        keel::MutArrayRef<Value>(outs.data() + 1u, outs.size() - 1u),
                                                        suppress);
        }
    };
    try {
        runExpr(args[0].toString().as_ref());
    } catch (const Error &e) {
        if (args.size() < 2u || e.identifier() == "numkit:interrupted"
            || e.identifier() == "numkit:ExecutionTimeout")
            throw;
        runExpr(args[1].toString().as_ref());
    }
    outs[0] = Value::fromString(captured.as_ref(), ctx.engine->allocator());
}

void rt_input(keel::ArrayRef<Value> args, keel::usize nargout,
              keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.empty() || !args[0].isText())
        throw numkit::Error(
            "input: prompt must be a character vector or string scalar");
    bool asText = false;
    if (args.size() > 1) {
        if (!args[1].isText())
            throw numkit::Error("input: format must be the character 's'");
        const keel::String fmt = args[1].toString();
        if (fmt != "s")
            throw numkit::Error("input: format must be the character 's'");
        asText = true;
    }
    if (nargout > 1)
        throw numkit::Error("input: Too many output arguments");

    coreEngine(ctx).outputText(args[0].toString().as_ref());
    keel::String line;
    const auto &provider = engineImpl(coreEngine(ctx)).session->inputProvider();
    if (provider) {
        line = provider();
    } else {
        keel::u8 ch = 0;
        while (true) {
            auto r = keel::stdin_read(keel::MutArrayRef<keel::u8>(&ch, 1));
            if (!r.is_ok() || r.value() == 0)
                break;
            if (ch == '\n') {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                break;
            }
            line.push_back(keel::as<char>(ch));
        }
    }
    if (asText)
        outs[0] = Value::fromString(line.as_ref(), ctx.engine->allocator());
    else if (line.empty())
        outs[0] = Value::Empty;
    else
        outs[0] = coreEngine(ctx).eval(line.as_ref(), resolveEvalScope(ctx),
                                   /*suppressDisplay=*/true);
}

void rt_evalin(keel::ArrayRef<Value> args, keel::usize nargout,
                keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.size() < 2)
        throw numkit::Error("evalin: requires (workspace, code)");
    auto isScalarText = [](const Value &v) {
        return v.isChar() || (v.isString() && v.isScalar());
    };
    if (!isScalarText(args[0]) || !isScalarText(args[1]))
        throw numkit::Error("evalin: arguments must be strings");
    keel::String where = args[0].toString();
    keel::String code = args[1].toString();
    Environment *target = nullptr;
    if (where == "base") {
        target = &coreEngine(ctx).workspaceEnv();
    } else if (where == "caller") {
        if (coreEngine(ctx).callerDepth() < 1)
            throw numkit::Error(
                "evalin: 'caller' is not valid in the base workspace");
        target = coreEngine(ctx).callerEnv(1u);
        if (!target) target = &coreEngine(ctx).workspaceEnv();
    } else {
        throw numkit::Error(
            keel::format("evalin: workspace must be 'base' or 'caller', got '{}'", where)
                .c_str());
    }
    const bool suppress = (nargout >= 1);
    if (nargout >= 2u) {
        engineImpl(coreEngine(ctx)).eval->evalMulti(code.as_ref(), target, nargout, outs, suppress);
    } else {
        Value res = coreEngine(ctx).eval(code.as_ref(), target, suppress);
        if (nargout >= 1u && !outs.empty())
            outs[0] = keel::move(res);
    }
}

} // namespace

void registerEvalFamily(Engine &engine)
{
    engine.registerFunction("run",                 &rt_run);
    engine.registerFunction("mfilename",           &rt_mfilename);
    engine.registerFunction("eval",                &rt_eval);
    engine.registerFunction("evalc",               &rt_evalc);
    engine.registerFunction("input",               &rt_input);
    engine.registerFunction("evalin",              &rt_evalin);
    engine.registerFunction("feval",               &builtin_feval);
    engineImpl(engine).funcs->registerCallbackBuiltin("feval", keel::make_arc<FevalCallbackBuiltin>());
    engine.registerFunction("__numkit_fwd_call__", &builtin_fwdCall);
    engine.registerFunction("str2num",             &builtin_str2num);
}

} // namespace numkit::lang
