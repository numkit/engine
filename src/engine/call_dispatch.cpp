// src/engine/engine_call.cpp
// Script parsing, function handle dispatch, frame/scope sync, and script-scope nesting.

#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/array.h>

#include "common/user_function.hpp"
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "common/code_registry.hpp"
#include "engine/engine_impl.hpp"
#include "common/environment.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>

namespace numkit {

keel::UniquePtr<ASTNode> EvalDriver::parseCode(keel::StringRef code, keel::i32 initialLine)
{
    try {
        Lexer lexer(code, initialLine);
        auto tokens = lexer.tokenize();
        Parser parser(keel::move(tokens));
        return parser.parse();
    } catch (const Error &e) {
        keel::StringRef id = e.identifier().empty()
                                 ? keel::StringRef("numkit:syntaxError")
                                 : e.identifier().as_ref();
        eng_.session->recordLastError(e.what(), id, {});
        throw;
    } catch (const keel::Exception &e) {
        eng_.session->recordLastError(e.what(), "numkit:syntaxError", {});
        throw;
    }
}

bool EvalDriver::isUserCodeHandle(const Value &handle) const
{
    if (!handle.isFuncHandle())
        return false;
    keel::StringRef fn = fn_handle::nameRef(handle);
    if (eng_.funcs->lookupUserFunctionLocal(fn) != nullptr
        || (eng_.codeReg && eng_.codeReg->find(fn) != nullptr))
        return true;
    const BytecodeChunk *curChunk = eng_.vm ? eng_.vm->currentFrameView().chunk : nullptr;
    if (curChunk && curChunk->fileSubfuncs) {
        if (const keel::String *q = curChunk->fileSubfuncs->get(fn)) {
            return eng_.funcs->lookupUserFunctionLocal(*q) != nullptr
                   || (eng_.codeReg && eng_.codeReg->find(*q) != nullptr);
        }
    }
    return false;
}

Value EvalDriver::callFunctionHandle(const Value &handle,
                                     keel::ArrayRef<Value> args,
                                     Environment *env)
{
    auto results = callFunctionHandleMulti(handle, args, 1, env);
    return results.empty() ? Value() : results[0];
}

keel::Array<Value> EvalDriver::callFunctionHandleMulti(const Value &handle,
                                                       keel::ArrayRef<Value> args,
                                                       keel::usize nout,
                                                       Environment *env)
{
    eng_.session->checkCancelled();
    if (!handle.isFuncHandle())
        throw numkit::Error("callFunctionHandleMulti: argument is not a function handle");
    Environment *e = env ? env : &eng_.session->workspaceEnv();

    if (!eng_.vm)
        throw numkit::Error("callFunctionHandleMulti: VM backend is unavailable");

    keel::Array<Value> withCaptures;
    if (fn_handle::captureCount(handle) > 0) {
        const keel::usize ncaps = fn_handle::captureCount(handle);
        withCaptures.reserve(args.size() + ncaps);
        for (const auto &a : args)
            withCaptures.push_back(a);
        for (keel::usize i = 0; i < ncaps; ++i)
            withCaptures.push_back(fn_handle::capture(handle, i));
        args = keel::ArrayRef<Value>(withCaptures.data(), withCaptures.size());
    }
    const keel::StringRef name = fn_handle::nameRef(handle);
    const BytecodeChunk *curChunk = eng_.vm ? eng_.vm->currentFrameView().chunk : nullptr;
    const auto res = resolveFuncHandle(
        name, e,
        (curChunk && curChunk->fileSubfuncs) ? curChunk->fileSubfuncs.get() : nullptr,
        /*includeCompiled=*/eng_.compiler != nullptr);

    switch (res.kind) {
    case ResolvedHandle::Kind::CompiledChunk:
        return eng_.vm->callReentrant(*res.chunk, args, nout);
    case ResolvedHandle::Kind::UserFunc:
        return eng_.classes->invokeUserFunction(*res.userFunc, args, nout);
    case ResolvedHandle::Kind::External: {
        keel::Array<Value> out(nout);
        CallContext ctx{&eng_.facade, e};
        (*res.extFunc)(args, nout, keel::MutArrayRef<Value>(out.data(), out.size()), ctx);
        return out;
    }
    case ResolvedHandle::Kind::ClassCtor: {
        keel::Array<Value> out(nout);
        CallContext ctx{&eng_.facade, e};
        Value obj = res.builtinClass->construct(args, ctx);
        if (nout > 0)
            out[0] = keel::move(obj);
        return out;
    }
    case ResolvedHandle::Kind::None:
        break;
    }

    auto msg = keel::format("Undefined function in handle: @{}", name);
    throw numkit::Error(msg.c_str());
}

void EvalDriver::writeThroughScopeVar(Environment *env, keel::StringRef name, const Value &val)
{
    if (eng_.vm)
        eng_.vm->writeToFrameMatchingEnv(env, name, val);
}

void EvalDriver::syncScopeClearAll(Environment *env)
{
    if (eng_.vm)
        eng_.vm->syncEnvRemovalsToFrame(env);
}

bool EvalDriver::isInsideFunctionCall() const
{
    return eng_.vm && eng_.vm->callDepth() > 0;
}

keel::i32 EvalDriver::callerDepth() const
{
    return eng_.vm ? eng_.vm->callDepth() : 0;
}

Environment *EvalDriver::callerEnv(keel::usize depth) const noexcept
{
    return eng_.vm ? eng_.vm->callerEnvAtDepth(keel::as<keel::i32>(depth)) : &eng_.session->workspaceEnv();
}

void EvalDriver::assignToCaller(keel::i32 n, keel::StringRef name, Value val)
{
    Environment *env = callerEnv(n > 0 ? keel::as<keel::usize>(n) : 0u);
    if (!env) env = &eng_.session->workspaceEnv();
    if (eng_.vm)
        eng_.vm->assignInCallerFrame(n, name, val);
    env->set(name, keel::move(val));
}

void EvalDriver::assignInBase(keel::StringRef name, Value val)
{
    writeThroughScopeVar(&eng_.session->workspaceEnv(), name, val);
    eng_.session->workspaceEnv().set(name, keel::move(val));
}

void EvalDriver::syncFrameToEnv(Environment *env)
{
    if (eng_.vm)
        eng_.vm->syncFrameToEnv(env);
}

void EvalDriver::syncEnvRemovalsToFrame(Environment *env)
{
    syncScopeClearAll(env);
}

void EvalDriver::syncEnv(Environment *env)
{
    syncFrameToEnv(env ? env : &eng_.session->workspaceEnv());
}

void EvalDriver::forEachEnvVar(Environment *env,
                               keel::FunctionRef<void(keel::StringRef, const Value &)> fn) const
{
    const Environment *target = env ? env : &eng_.session->workspaceEnv();
    if (!target)
        return;
    target->forEachLocal([&fn](const keel::String &name, const Value &val) {
        fn(name.as_ref(), val);
    });
}

const Value *EvalDriver::getEnvVar(Environment *env, keel::StringRef name) const
{
    Environment *target = env ? env : &eng_.session->workspaceEnv();
    return target ? target->get(name) : nullptr;
}

void EvalDriver::setEnvVar(Environment *env, keel::StringRef name, Value val)
{
    Environment *target = env ? env : &eng_.session->workspaceEnv();
    if (!target)
        return;
    writeThroughScopeVar(target, name, val);
    target->set(name, keel::move(val));
}

keel::String EvalDriver::inputName(keel::i32 k)
{
    if (k < 1)
        throw numkit::Error("inputname: argument index must be >= 1");
    if (callerDepth() < 1)
        throw numkit::Error("inputname: must be called from within a function");
    const keel::i32 maxArgs = eng_.vm ? eng_.vm->currentFrameMaxInputArgs() : -1;
    if (maxArgs >= 0 && k > maxArgs)
        throw numkit::Error("inputname: argument index exceeds number of function inputs",
                            0, 0, "inputname", "", "numkit:inputname:argNumOutOfRange");

    const auto names = eng_.vm ? eng_.vm->currentFrameCallerArgNames()
                               : keel::ArrayRef<keel::String>{};
    if (k > keel::as<keel::i32>(names.size()))
        return {};
    return names[k - 1].clone();
}

keel::String EvalDriver::currentBuiltinArgName(keel::usize k) const
{
    return eng_.vm ? eng_.vm->currentBuiltinCallArgName(k) : keel::String{};
}

keel::i64 EvalDriver::currentFunctionNargin() const
{
    return eng_.vm ? eng_.vm->currentFunctionNargin() : -1;
}

keel::i64 EvalDriver::currentFunctionNargout() const
{
    return eng_.vm ? eng_.vm->currentFunctionNargout() : -1;
}

keel::i64 EvalDriver::queryFunctionArity(const Value &target, bool isNargout)
{
    keel::StringRef name;
    if (target.isFuncHandle()) {
        name = fn_handle::nameRef(target);
    } else if (target.isText()) {
        name = target.asStringRef();
    } else {
        throw numkit::Error("nargin/nargout: argument must be a function handle or function name");
    }

    const BytecodeChunk *curChunk = eng_.vm ? eng_.vm->currentFrameView().chunk : nullptr;
    const auto res = resolveFuncHandle(
        name, &eng_.session->workspaceEnv(),
        (curChunk && curChunk->fileSubfuncs) ? curChunk->fileSubfuncs.get() : nullptr,
        /*includeCompiled=*/eng_.compiler != nullptr);

    auto computeArity = [isNargout](const keel::Array<keel::String> &params,
                                    const keel::Array<keel::String> &returns) -> keel::i64 {
        const auto &list = isNargout ? returns : params;
        keel::StringRef variadic = isNargout ? keel::StringRef("varargout")
                                             : keel::StringRef("varargin");
        if (!list.empty() && list.back() == variadic)
            return -(keel::as<keel::i64>(list.size() - 1) + 1);
        return keel::as<keel::i64>(list.size());
    };

    switch (res.kind) {
    case ResolvedHandle::Kind::CompiledChunk:
        return computeArity(res.chunk->paramNames, res.chunk->returnNames);
    case ResolvedHandle::Kind::UserFunc:
        return computeArity(res.userFunc->params, res.userFunc->returns);
    case ResolvedHandle::Kind::External:
        if (isNargout && res.extFunc) {
            if (const auto *mo = eng_.funcs->state().externalMaxOuts.get(
                    reinterpret_cast<keel::usize>(res.extFunc))) {
                return keel::as<keel::i64>(*mo);
            }
        }
        return 1;
    case ResolvedHandle::Kind::ClassCtor:
        return 1;
    case ResolvedHandle::Kind::None:
        break;
    }

    throw numkit::Error(
        eng_.funcs->formatUndefinedFunctionError(
            name, keel::format("Undefined function '{}'.", name)),
        0, 0, "", "", "numkit:UndefinedFunction");
}

void EvalDriver::beginScript(const ASTNode *ast, keel::Arc<const keel::String> sourceCode)
{
    auto &fstate = eng_.funcs->state();
    fstate.savedScriptLocalUserFuncs.push_back(keel::move(fstate.scriptLocalUserFuncs));
    fstate.scriptLocalUserFuncs.clear();
    if (eng_.codeReg)
        eng_.codeReg->beginScriptScope();
    eng_.bumpCallCacheEpoch();
    if (!ast)
        return;
    auto adoptLocal = [&](const ASTNode *f) {
        if (!f || f->type != NodeType::FUNCTION_DEF || f->children.empty())
            return;
        if (eng_.compiler) {
            try {
                eng_.compiler->registerFunction(f, sourceCode);
                return;
            } catch (const keel::Exception &) {
            }
        }
        UserFunction uf;
        uf.name = f->strValue.clone();
        uf.params = f->paramNames.clone();
        uf.returns = f->returnNames.clone();
        uf.body = keel::Arc<const ASTNode>(cloneNode(f->children[0].get()));
        uf.closureEnv = nullptr;
        keel::String key = uf.name.clone();
        fstate.scriptLocalUserFuncs.put(keel::move(key), keel::make_arc<UserFunction>(keel::move(uf)));
    };
    if (ast->type == NodeType::BLOCK) {
        for (const auto &c : ast->children)
            adoptLocal(c.get());
    } else {
        adoptLocal(ast);
    }
}

void EvalDriver::endScript()
{
    if (eng_.codeReg)
        eng_.codeReg->endScriptScope();
    eng_.bumpCallCacheEpoch();
    auto &fstate = eng_.funcs->state();
    if (fstate.savedScriptLocalUserFuncs.empty()) {
        fstate.scriptLocalUserFuncs.clear();
        return;
    }
    fstate.scriptLocalUserFuncs = keel::move(fstate.savedScriptLocalUserFuncs.back());
    fstate.savedScriptLocalUserFuncs.pop_back();
}

void EvalDriver::promoteScriptLocalsToWorkspace()
{
    auto &fstate = eng_.funcs->state();
    for (auto [k, v] : fstate.scriptLocalUserFuncs)
        fstate.userFuncs.put(k.clone(), keel::move(v));
    fstate.scriptLocalUserFuncs.clear();
    if (eng_.codeReg)
        eng_.codeReg->promoteScriptLocalsToWorkspace();
    eng_.bumpCallCacheEpoch();
}

} // namespace numkit
