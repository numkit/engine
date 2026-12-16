// src/engine/engine_session.cpp
//
// Engine operator/callback/help hooks, display & workspace API, VFS path
// forwarding, and EngineAccess internal bridge.

#include <keel/algo.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_set.h>
#include <keel/string.h>
#include <keel/array.h>

#include "compiler/compiler.hpp"
#include "debug/debugger.hpp"
#include "engine/callback_builtin.hpp"
#include "engine/code_registry.hpp"
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/sys/env.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

struct PlannedLoopCallbackBuiltin final : CallbackBuiltin
{
    sys::PausableLoopPlanner planner;

    explicit PlannedLoopCallbackBuiltin(sys::PausableLoopPlanner p)
        : planner(keel::move(p))
    {}

    keel::Arc<VmContinuation> tryStart(keel::ArrayRef<Value> args, keel::usize nargout,
                                       Value *dest, Engine &eng) override
    {
        if (args.empty() || !planner)
            return nullptr;
        const bool isUser = eng.isUserCodeHandle(args[0]);
        sys::PausableLoopPlan plan;
        if (!planner(args, nargout, isUser, eng.allocator(), plan))
            return nullptr;
        auto cont = keel::make_arc<LoopContinuation>();
        cont->handle = keel::move(plan.handle);
        cont->n = plan.count;
        cont->dest = dest;
        cont->makeArgs = keel::move(plan.makeArgs);
        cont->pack = keel::move(plan.pack);
        cont->results.reserve(cont->n);
        return cont;
    }
};

} // namespace

void Engine::registerBinaryOpFn(keel::StringRef op, BinaryOpFn fn)
{
    if (!fn)
        return;
    session_->binaryOpFns.put(keel::String::from(op), fn);
}

void Engine::registerUnaryOpFn(keel::StringRef op, UnaryOpFn fn)
{
    if (!fn)
        return;
    session_->unaryOpFns.put(keel::String::from(op), fn);
}

void Engine::registerGemmFastPaths(MtimesTransposedFn transFn, MtimesAccumulateFn accFn)
{
    mtimesTransposedFn_ = transFn;
    mtimesAccumulateFn_ = accFn;
}

Value Engine::callMtimesTransposed(const Value &a, keel::u8 trA, const Value &b, keel::u8 trB,
                                   keel::Allocator *mr) const
{
    if (!mtimesTransposedFn_)
        throw numkit::Error("Matrix multiplication fast path unavailable: linalg module is not installed",
                            0, 0, "mtimes", "", "numkit:mtimes:notInstalled");
    return mtimesTransposedFn_(a, trA, b, trB, mr);
}

Value Engine::callMtimesAccumulate(Value &acc, bool isAdd, const Value &a, keel::u8 trA,
                                   const Value &b, keel::u8 trB, keel::Allocator *mr) const
{
    if (!mtimesAccumulateFn_)
        throw numkit::Error("Matrix multiply-accumulate fast path unavailable: linalg module is not installed",
                            0, 0, "mtimes", "", "numkit:mtimes:notInstalled");
    return mtimesAccumulateFn_(acc, isAdd, a, trA, b, trB, mr);
}

void Engine::registerPausableLoop(keel::StringRef name, sys::PausableLoopPlanner planner)
{
    if (!planner)
        return;
    registerCallbackBuiltin(name, keel::make_arc<PlannedLoopCallbackBuiltin>(keel::move(planner)));
}

void Engine::registerMatFileInspector(sys::MatFileInspectFn fn)
{
    session_->matFileInspector = fn;
}

sys::MatFileInspectFn Engine::matFileInspector() const noexcept
{
    return session_->matFileInspector;
}

bool Engine::registerFunctionImpl_(keel::StringRef fullName,
                                   keel::StringRef leafName,
                                   ExternalFunc func,
                                   bool ignoreDuplicate)
{
    if (funcReg_->externalFuncs.contains(fullName)) {
        if (ignoreDuplicate)
            return false;
        auto msg = keel::format("duplicate function registration: {}", fullName);
        throw numkit::Error(msg.c_str());
    }
    funcReg_->externalFuncs.put(keel::String::from(fullName),
                                keel::make_arc<ExternalFunc>(keel::move(func)));
    funcReg_->shortNameIndex.get_or_insert(keel::String::from(leafName),
                                           keel::SmallArray<keel::String, 2>{})
        .push_back(keel::String::from(fullName));
    bumpCallCacheEpoch();

    const keel::usize dot = fullName.find('.');
    if (dot != keel::kInvalidIndex) {
        keel::StringRef topNs = fullName.substr(0, dot);
        if (funcReg_->namespaceSet.insert(keel::String::from(topNs)))
            funcReg_->namespaceOrder.push_back(keel::String::from(topNs));
    }
    return true;
}

void Engine::registerFunction(keel::StringRef name, BuiltinFn fn)
{
    registerFunctionImpl_(name, name, ExternalFunc(fn), false);
}

bool Engine::registerFunctionIfAbsent(keel::StringRef name, BuiltinFn fn)
{
    return registerFunctionImpl_(name, name, ExternalFunc(fn), true);
}

void Engine::registerDynamicFunction(keel::StringRef name, ExternalFunc func)
{
    registerFunctionImpl_(name, name, keel::move(func), false);
}

bool Engine::registerDynamicFunctionIfAbsent(keel::StringRef name, ExternalFunc func)
{
    return registerFunctionImpl_(name, name, keel::move(func), true);
}

void Engine::registerCallbackBuiltin(keel::StringRef name, keel::Arc<CallbackBuiltin> cb)
{
    funcReg_->callbackBuiltins.put(keel::String::from(name), keel::move(cb));
    bumpCallCacheEpoch();
}

CallbackBuiltin *Engine::callbackBuiltin(keel::StringRef name) const
{
    const auto *p = funcReg_->callbackBuiltins.get(name);
    return p ? p->get() : nullptr;
}

void Engine::registerHelpTopic(keel::StringRef category, keel::StringRef title,
                               bool isToolbox, keel::ArrayRef<HelpItem> items)
{
    keel::String lowerCat = keel::String::from(category);
    lowerCat.to_ascii_lower_in_place();
    for (auto &existing : session_->dynamicHelpTopics) {
        keel::String el = existing.category.clone();
        el.to_ascii_lower_in_place();
        if (el == lowerCat) {
            if (!title.empty())
                existing.title.assign(title);
            existing.isToolbox = isToolbox;
            for (const auto &it : items) {
                existing.items.push_back(DynamicHelpItem{
                    keel::String::from(it.name ? it.name : ""),
                    keel::String::from(it.signature ? it.signature : ""),
                    keel::String::from(it.summary ? it.summary : ""),
                });
            }
            return;
        }
    }
    DynamicHelpTopic topic;
    topic.category = keel::String::from(category);
    topic.title = keel::String::from(title);
    topic.isToolbox = isToolbox;
    topic.items.reserve(items.size());
    for (const auto &it : items) {
        topic.items.push_back(DynamicHelpItem{
            keel::String::from(it.name ? it.name : ""),
            keel::String::from(it.signature ? it.signature : ""),
            keel::String::from(it.summary ? it.summary : ""),
        });
    }
    session_->dynamicHelpTopics.push_back(keel::move(topic));
}

void Engine::clearPersistentForFunc(keel::StringRef funcName)
{
    if (auto *bp = funcReg_->persistentStore.get(funcName); bp && *bp)
        (*bp)->clear();
    const keel::String prefix = keel::format("{}>", funcName);
    for (auto [key, bucket] : funcReg_->persistentStore) {
        if (bucket && key.starts_with(prefix))
            bucket->clear();
    }
}

keel::String Engine::getEnvVar(keel::StringRef name) const
{
    if (const auto *v = session_->envOverlay.get(name))
        return v->clone();
    return numkit::envGet(name);
}

void Engine::clearUserFunctions()
{
    funcReg_->userFuncs.clear();
    clearAllPersistent();
    if (codeReg_)
        codeReg_->clearWorkspace();
    bumpCallCacheEpoch();
}

DisplayFormat Engine::displayFormat() const noexcept
{
    return session_->displayFormat;
}

void Engine::setDisplayFormat(DisplayFormat fmt) noexcept
{
    session_->displayFormat = fmt;
}

void Engine::setClearScreenFunc(ClearScreenFunc f)
{
    session_->clearScreenFunc = keel::move(f);
}

Engine::ClearScreenFunc Engine::swapClearScreenFunc(ClearScreenFunc f)
{
    ClearScreenFunc prev = keel::move(session_->clearScreenFunc);
    session_->clearScreenFunc = keel::move(f);
    return prev;
}

void Engine::clearScreen()
{
    if (session_->clearScreenFunc)
        session_->clearScreenFunc();
}

keel::Array<keel::String> Engine::workspaceVarNames(bool includeGlobals) const
{
    auto names = workspaceEnv_->localNames();
    if (includeGlobals && globalsEnv_) {
        keel::HashSet<keel::String> seen;
        for (const auto &n : names)
            seen.insert(n.clone());
        for (const auto &g : workspaceEnv_->globalNames()) {
            const Value *gv = globalsEnv_->getLocal(g.as_ref());
            if (!gv || gv->isDeleted() || gv->isUnset())
                continue;
            if (!seen.contains(g)) {
                seen.insert(g.clone());
                names.push_back(g.clone());
            }
        }
    }
    keel::sort(names.begin(), names.end());
    return names;
}

bool Engine::removeVariable(keel::StringRef name)
{
    const bool hadLocal = workspaceEnv_->getLocal(name) != nullptr;
    const bool isGlob = workspaceEnv_->isGlobal(name);
    const bool hadGlob = isGlob && globalsEnv_ && globalsEnv_->getLocal(name) != nullptr;
    if (!hadLocal && !hadGlob)
        return false;
    workspaceEnv_->remove(name);
    if (isGlob && globalsEnv_)
        globalsEnv_->remove(name);
    syncEnvRemovalsToFrame(workspaceEnv_.get());
    return true;
}

void Engine::registerVirtualFS(keel::UniquePtr<VirtualFS> fs)
{
    fsCtx_.registerVirtualFS(keel::move(fs));
    bumpCallCacheEpoch();
}

VirtualFS *Engine::findVirtualFS(keel::StringRef name) const
{
    return fsCtx_.findVirtualFS(name);
}

void Engine::pushScriptOrigin(keel::StringRef fsName) { fsCtx_.pushScriptOrigin(fsName); }
void Engine::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir) { fsCtx_.pushScriptOrigin(fsName, scriptDir); }
void Engine::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile)
{
    fsCtx_.pushScriptOrigin(fsName, scriptDir, scriptFile);
}
void Engine::popScriptOrigin() { fsCtx_.popScriptOrigin(); }
const keel::String *Engine::currentScriptOrigin() const { return fsCtx_.currentScriptOrigin(); }
const keel::String *Engine::currentScriptDir() const { return fsCtx_.currentScriptDir(); }
const keel::String *Engine::currentScriptFile() const { return fsCtx_.currentScriptFile(); }

void Engine::captureScriptOrigin(UserFunction &uf) const
{
    uf.originKnown = true;
    if (const keel::String *f = fsCtx_.currentScriptFile())
        uf.sourceFile.assign(f->as_ref());
    if (const keel::String *d = fsCtx_.currentScriptDir())
        uf.sourceDir.assign(d->as_ref());
    if (const keel::String *o = fsCtx_.currentScriptOrigin())
        uf.sourceFs.assign(o->as_ref());
}

Engine::ResolvedPath Engine::resolvePath(keel::StringRef userPath) const
{
    try {
        ResolvedPath rp = fsCtx_.resolvePath(userPath);
        if ((!rp.fs || !rp.fs->exists(rp.path))
            && !userPath.empty()
            && !hasPathSepOrColon(userPath)) {
            if (rp.fs && rp.fs->exists(userPath)) {
                rp.path = keel::String::from(userPath);
                return rp;
            }
            for (const auto &dir : mFileReg_->mPath) {
                if (dir.empty())
                    continue;
                keel::String candPath = dir.clone();
                if (candPath.back() != '/' && candPath.back() != '\\')
                    candPath.push_back('/');
                candPath.append(userPath);
                ResolvedPath cand = fsCtx_.resolvePath(candPath);
                if (cand.fs && cand.fs->exists(cand.path))
                    return cand;
                if (rp.fs && rp.fs->exists(candPath)) {
                    rp.path = keel::move(candPath);
                    return rp;
                }
            }
        }
        return rp;
    } catch (const keel::Exception &e) {
        throw Error(e.what());
    }
}

BreakpointManager &EngineAccess::breakpoints(Engine &e) { return e.debug_->breakpoints; }
DebugController *EngineAccess::debugController(Engine &e) noexcept { return e.debug_->controller.get(); }
void EngineAccess::setDebugObserver(Engine &e, keel::Arc<DebugObserver> obs)
{
    e.debug_->observer = keel::move(obs);
    if (e.debug_->observer)
        e.debug_->controller = keel::make_unique<DebugController>(e.debug_->observer.get(), &e.debug_->breakpoints);
    else
        e.debug_->controller.reset();
}
ExecStatus EngineAccess::debugResume(Engine &e, DebugAction action) { return e.debugResume(action); }
void EngineAccess::abortPausedExecution(Engine &e) noexcept
{
    if (e.vm_)
        e.vm_->abortPausedExecution();
}
bool EngineAccess::stopOnError(const Engine &e) noexcept { return e.debug_->stopOnError; }
void EngineAccess::setStopOnError(Engine &e, bool enabled) noexcept { e.debug_->stopOnError = enabled; }
const keel::Array<DynamicHelpTopic> &EngineAccess::dynamicHelpTopics(const Engine &e) noexcept
{
    return e.session_->dynamicHelpTopics;
}
keel::Array<keel::String> EngineAccess::externalFunctionNames(const Engine &e, keel::Allocator *alloc)
{
    keel::Array<keel::String> names(alloc);
    names.reserve(e.funcReg_->externalFuncs.size());
    for (const auto &[k, _] : e.funcReg_->externalFuncs)
        names.push_back(k.clone(alloc));
    return names;
}
keel::Array<keel::String> EngineAccess::userFunctionNames(const Engine &e, keel::Allocator *alloc)
{
    keel::Array<keel::String> names(alloc);
    names.reserve(e.funcReg_->userFuncs.size());
    for (const auto &[k, _] : e.funcReg_->userFuncs)
        names.push_back(k.clone(alloc));
    return names;
}
bool EngineAccess::hasExternalFunction(const Engine &e, keel::StringRef name) noexcept
{
    return e.hasExternalFunction(name);
}
bool EngineAccess::hasUserFunction(const Engine &e, keel::StringRef name) noexcept
{
    return e.hasUserFunction(name);
}
void EngineAccess::syncFrameToEnv(Engine &e, Environment *env) { e.syncFrameToEnv(env); }
void EngineAccess::syncEnvRemovalsToFrame(Engine &e, Environment *env) { e.syncEnvRemovalsToFrame(env); }
void EngineAccess::markClearAll(Engine &e) { e.markClearAll(); }
void EngineAccess::clearClassDefs(Engine &e) { e.clearClassDefs(); }
void EngineAccess::clearUserFunctions(Engine &e) { e.clearUserFunctions(); }
void EngineAccess::clearAllPersistent(Engine &e) { e.clearAllPersistent(); }
void EngineAccess::clearPersistentForFunc(Engine &e, keel::StringRef funcName) { e.clearPersistentForFunc(funcName); }
void EngineAccess::reinstallBuiltinSources(Engine &e) { e.reinstallBuiltinSources(); }
void EngineAccess::setLastErrorStack(Engine &e, keel::Array<CallStackFrame> stack) { e.setLastErrorStack(keel::move(stack)); }
void EngineAccess::setPendingThrowCause(Engine &e, const Value &cause) { e.session_->pendingThrowCause = cause; }
Value EngineAccess::takePendingThrowCause(Engine &e)
{
    Value out = keel::move(e.session_->pendingThrowCause);
    e.session_->pendingThrowCause = Value();
    return out;
}
const UserFunction *EngineAccess::lookupUserFunction(Engine &e, keel::StringRef name, const Environment *env)
{
    return e.lookupUserFunction(name, env);
}
void EngineAccess::registerCallbackBuiltin(Engine &e, keel::StringRef name, keel::Arc<CallbackBuiltin> cb)
{
    e.registerCallbackBuiltin(name, keel::move(cb));
}
Compiler *EngineAccess::compilerPtr(Engine &e) noexcept { return e.compiler_.get(); }
const CodeRegistry *EngineAccess::codeRegistryPtr(const Engine &e) noexcept { return e.codeReg_.get(); }

} // namespace numkit
