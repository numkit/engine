// src/engine/engine_internal.hpp
// Temporary Wave-E3 bridge for EngineAccess (deleted completely in Wave E4).
#pragma once

#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/runtime_utils.hpp"
#include "engine/session_context.hpp"
#include <numkit/engine/engine.hpp>

namespace numkit {

class BreakpointManager;
class CodeRegistry;
class Compiler;
class DebugController;
class DebugObserver;
class VM;
struct CallbackBuiltin;
struct Import;

struct EngineAccess
{
    static BreakpointManager &breakpoints(Engine &e);
    static DebugController *debugController(Engine &e) noexcept;
    static void setDebugObserver(Engine &e, keel::Arc<DebugObserver> obs);
    static ExecStatus debugResume(Engine &e, DebugAction action);
    static void abortPausedExecution(Engine &e) noexcept;
    static bool stopOnError(const Engine &e) noexcept;
    static void setStopOnError(Engine &e, bool enabled) noexcept;
    static const keel::Array<DynamicHelpTopic> &dynamicHelpTopics(const Engine &e) noexcept;
    static SessionState *sessionStateMut(Engine &e) noexcept { return &engineImpl(e).session->state(); }
    static bool importTargetExists(Engine &e, const Import &imp);
    static keel::Array<keel::String> externalFunctionNames(const Engine &e, keel::Allocator *alloc = nullptr);
    static keel::Array<keel::String> userFunctionNames(const Engine &e, keel::Allocator *alloc = nullptr);
    static bool hasExternalFunction(const Engine &e, keel::StringRef name) noexcept;
    static bool hasUserFunction(const Engine &e, keel::StringRef name) noexcept;
    static void syncFrameToEnv(Engine &e, Environment *env);
    static void syncEnvRemovalsToFrame(Engine &e, Environment *env);
    static void markClearAll(Engine &e);
    static void clearClassDefs(Engine &e);
    static void clearUserFunctions(Engine &e);
    static void clearAllPersistent(Engine &e);
    static void clearPersistentForFunc(Engine &e, keel::StringRef funcName);
    static void reinstallBuiltinSources(Engine &e);
    static void setLastErrorStack(Engine &e, keel::Array<CallStackFrame> stack);
    static void setPendingThrowCause(Engine &e, const Value &cause);
    static Value takePendingThrowCause(Engine &e);
    static const UserFunction *lookupUserFunction(Engine &e, keel::StringRef name, const Environment *env);
    static void registerCallbackBuiltin(Engine &e, keel::StringRef name, keel::Arc<CallbackBuiltin> cb);
    static Compiler *compilerPtr(Engine &e) noexcept;
    static const CodeRegistry *codeRegistryPtr(const Engine &e) noexcept;
    static VM *vmPtr(Engine &e) noexcept { return engineImpl(e).vm.get(); }
    static void beginScript(Engine &e, const ASTNode *ast, keel::Arc<const keel::String> src)
    {
        engineImpl(e).eval->beginScript(ast, keel::move(src));
    }
    static void endScript(Engine &e) { engineImpl(e).eval->endScript(); }

    static void pushPropAccessor(Engine &e, keel::StringRef name) { engineImpl(e).classes->pushPropAccessor(name); }
    static void popPropAccessor(Engine &e) { engineImpl(e).classes->popPropAccessor(); }
    static bool isPropAccessorActive(const Engine &e, keel::StringRef name)
    {
        return engineImpl(e).classes->isPropAccessorActive(name);
    }
    static keel::Array<Value> invokeClassMethod(Engine &e, const UserFunction &uf,
                                                keel::ArrayRef<Value> args, keel::usize nout)
    {
        return engineImpl(e).classes->invokeClassMethod(uf, args, nout);
    }
    static Value makeDefaultInstance(Engine &e, keel::StringRef className)
    {
        return engineImpl(e).classes->makeDefaultInstance(className);
    }
    static Value invokeClassCtor(Engine &e, const UserFunction &ctor,
                                 const Value &seed, keel::ArrayRef<Value> args)
    {
        return engineImpl(e).classes->invokeClassCtor(ctor, seed, args);
    }
    static bool classCtxAllows(const Engine &e, keel::StringRef declClass, bool privateOnly)
    {
        return engineImpl(e).classes->classCtxAllows(declClass, privateOnly);
    }
    static bool classCtxInCtorOf(const Engine &e, keel::StringRef declClass)
    {
        return engineImpl(e).classes->classCtxInCtorOf(declClass);
    }
    static Value evalStatement(Engine &e, ASTNode *stmt, keel::Arc<const keel::String> src)
    {
        return engineImpl(e).eval->evalStatement(stmt, keel::move(src));
    }
    static keel::HashMap<keel::String, Value> &persistentBucket(Engine &e, keel::StringRef funcName)
    {
        return engineImpl(e).funcs->persistentBucket(funcName);
    }
    static void pushBuiltinBypass(Engine &e) noexcept { engineImpl(e).classes->pushBuiltinBypass(); }
    static void popBuiltinBypass(Engine &e) noexcept { engineImpl(e).classes->popBuiltinBypass(); }
    static keel::Array<Value> evalSubsrefChain(Engine &e, const Value &obj, const Value &S,
                                               keel::usize nout, bool bypassCustom, Environment *env)
    {
        return engineImpl(e).classes->evalSubsrefChain(obj, S, nout, bypassCustom, env);
    }
    static Value evalSubsasgnChain(Engine &e, Value obj, const Value &S, const Value &rhsVal,
                                   bool bypassCustom, Environment *env)
    {
        return engineImpl(e).classes->evalSubsasgnChain(keel::move(obj), S, rhsVal, bypassCustom, env);
    }
    static keel::usize evalNumArgsFromSubscript(Engine &e, const Value &obj, const Value &S,
                                                const Value &ctxArg, bool bypassCustom, Environment *env)
    {
        return engineImpl(e).classes->evalNumArgsFromSubscript(obj, S, ctxArg, bypassCustom, env);
    }
    static Value objectPropGet(Engine &e, const Value &obj, keel::StringRef name, Environment *env)
    {
        return engineImpl(e).classes->objectPropGet(obj, name, env);
    }
    static void objectPropSet(Engine &e, Value &objSlot, keel::StringRef name, const Value &rhs, Environment *env)
    {
        engineImpl(e).classes->objectPropSet(objSlot, name, rhs, env);
    }
    static const UserFunction *classSetter(const Engine &e, keel::StringRef cn, keel::StringRef prop)
    {
        return engineImpl(e).classes->classSetter(cn, prop);
    }
    static void enforcePropSetAccess(Engine &e, keel::StringRef cn, keel::StringRef prop)
    {
        engineImpl(e).classes->enforcePropSetAccess(cn, prop);
    }
    static bool prepareObjectArrayStore(const Engine &e, Value &dst, const Value &rhs)
    {
        return engineImpl(e).classes->prepareObjectArrayStore(dst, rhs);
    }
    static void objectStoreSlice(Engine &e, Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim,
                                 const Value &val, Environment *env)
    {
        engineImpl(e).classes->objectStoreSlice(dst, perDim, val, env);
    }
};

inline bool hasPathSepOrColon(keel::StringRef s) noexcept
{
    for (char c : s) {
        if (c == '/' || c == '\\' || c == ':')
            return true;
    }
    return false;
}

} // namespace numkit
