// modules/numkit/src/lang/oop_builtins.cpp
// Language builtins for subsref, subsasgn, numArgumentsFromSubscript, and builtin().
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/error.hpp>
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/session_context.hpp"
#include "lang/lang_internal.hpp"

namespace numkit::lang {

namespace {

struct BuiltinBypassGuard
{
    Engine &eng;
    explicit BuiltinBypassGuard(Engine &e) : eng(e) { engineImpl(eng).classes->pushBuiltinBypass(); }
    ~BuiltinBypassGuard() { engineImpl(eng).classes->popBuiltinBypass(); }
    BuiltinBypassGuard(const BuiltinBypassGuard &) = delete;
    BuiltinBypassGuard &operator=(const BuiltinBypassGuard &) = delete;
};

void builtinSubsref(keel::ArrayRef<Value> args, keel::usize nargout,
                    keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2u, 2u, "subsref");
    Engine &eng = coreEngine(ctx);
    const keel::usize nout = keel::min<keel::usize>(keel::max<keel::usize>(nargout, 1u), outs.size());
    auto res = engineImpl(eng).classes->evalSubsrefChain(args[0], args[1], nout, /*bypassCustom=*/false, ctx.env);
    for (keel::usize i = 0; i < res.size() && i < outs.size(); ++i)
        outs[i] = keel::move(res[i]);
}

void builtinSubsasgn(keel::ArrayRef<Value> args, keel::usize,
                     keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 3u, 3u, "subsasgn");
    Engine &eng = coreEngine(ctx);
    if (!outs.empty())
        outs[0] = engineImpl(eng).classes->evalSubsasgnChain(args[0], args[1], args[2], /*bypassCustom=*/false, ctx.env);
}

void builtinNumArgsFromSubscript(keel::ArrayRef<Value> args, keel::usize,
                                 keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 3u, 3u, "numArgumentsFromSubscript");
    Engine &eng = coreEngine(ctx);
    const keel::usize cnt = engineImpl(eng).classes->evalNumArgsFromSubscript(
        args[0], args[1], args[2], /*bypassCustom=*/false, ctx.env);
    if (!outs.empty())
        outs[0] = Value::scalar(keel::as<keel::f64>(cnt), eng.allocator());
}

void builtinDispatch(keel::ArrayRef<Value> args, keel::usize nargout,
                     keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, "builtin");
    if (!args[0].isText())
        throw Error("builtin: first argument must be a function name",
                    0, 0, "builtin", "", "numkit:builtin:InvalidFunctionName");
    const keel::StringRef fn = args[0].asStringRef();
    Engine &eng = coreEngine(ctx);
    const keel::ArrayRef<Value> fwd(args.size() > 1u ? &args[1] : nullptr, args.size() - 1u);

    BuiltinBypassGuard guard(eng);
    if (fn == "subsref") {
        builtinSubsref(fwd, nargout, outs, ctx);
        return;
    }
    if (fn == "subsasgn") {
        builtinSubsasgn(fwd, nargout, outs, ctx);
        return;
    }
    if (fn == "numArgumentsFromSubscript") {
        builtinNumArgsFromSubscript(fwd, nargout, outs, ctx);
        return;
    }
    const ExternalFunc *ext = eng.findExternal(fn, nullptr);
    if (!ext) {
        throw Error(keel::format("Cannot find builtin function '{}'.", fn),
                    0, 0, "builtin", "", "numkit:builtin:UndefinedFunction");
    }
    (*ext)(fwd, nargout, outs, ctx);
}

} // namespace

void registerOopBuiltins(Engine &engine)
{
    engine.registerFunction("subsref", &builtinSubsref);
    engine.registerFunction("subsasgn", &builtinSubsasgn);
    engine.registerFunction("numArgumentsFromSubscript", &builtinNumArgsFromSubscript);
    engine.registerFunction("builtin", &builtinDispatch);
    engineImpl(engine).session->registerEventAndLegacyBuiltins();
}

} // namespace numkit::lang
