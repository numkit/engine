// src/engine/engine.cpp
//
// Public Engine facade constructors, EngineImpl lifecycle, and clean forwarding
// to internal domain subsystems (SessionContext, FunctionRegistry, MFileResolver,
// ClassSystem, EvalDriver).
#include <keel/allocators.h>
#include <keel/core.h>
#include <keel/env.h>

#include "compiler/compiler.hpp"
#include "debug/debugger.hpp"
#include "engine/code_registry.hpp"
#include "engine/compile_host.hpp"
#include "engine/engine_impl.hpp"
#include "engine/class_system.hpp"
#include "engine/environment.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/engine_attachment.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/sys/env.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

EngineImpl::QuotaOwner::~QuotaOwner() noexcept
{
    if (ptr) {
        ptr->release_owner();
        ptr = nullptr;
    }
}

EngineImpl::EngineImpl(Engine &facadeRef, keel::Allocator *alloc)
    : quotaOwner{keel::QuotaAllocator::create(alloc ? alloc : keel::default_caching_allocator())}
    , mr(quotaOwner.ptr->allocator())
    , facade(facadeRef)
{
    numkit::installOomHandler();
    session = keel::make_unique<SessionContext>(*this);
    codeReg = keel::make_unique<CodeRegistry>();
    funcs = keel::make_unique<FunctionRegistry>(*this);
    mfiles = keel::make_unique<MFileResolver>(*this);
    classes = keel::make_unique<ClassSystem>(*this);
    compileHost = keel::make_unique<EngineCompileHost>(facade, *codeReg);
    compiler = keel::make_unique<Compiler>(*compileHost);
    vm = keel::make_unique<VM>(facade, *codeReg);
    eval = keel::make_unique<EvalDriver>(*this);

    session->pluginLoader_ = keel::make_unique<PluginLoader>(facade);
    session->reinstallConstants();
    session->registerVirtualFS(keel::make_unique<NativeFS>());

    if (auto fe = keel::env_get("NUMKIT_FUSE"))
        session->state_.fusionEnabled = (fe->as_ref() != "0");

    keel::String nm = numkit::envGet("NUMKIT_MODE");
    if (nm.empty())
        nm = numkit::envGet("NUMKIT_NAMESPACE_MODE");
    if (nm.as_ref() == "isolated" || nm.as_ref() == "namespaced" || nm.as_ref() == "strict")
        funcs->state().namespaceMode = NamespaceMode::Isolated;
}

void EngineImpl::shutdown() noexcept
{
    if (session)
        session->closeAllFiles();
    if (session && session->workspaceEnv_)
        session->workspaceEnv_->clearAll();
    if (funcs)
        funcs->clearAllPersistent();
    if (classes)
        classes->teardownAllHandleStates();
}

EngineImpl::~EngineImpl()
{
    vm.reset();
    compiler.reset();
    compileHost.reset();
    codeReg.reset();

    if (session) {
        session->debug_.reset();
        session->workspaceEnv_.reset();
        session->constantsEnv_.reset();
        session->globalsEnv_.reset();
        session->state_.userConstants.clear();
        session->state_.fusionRules.clear();
        session->state_.binaryOpFns.clear();
        session->state_.unaryOpFns.clear();
    }
    if (funcs) {
        funcs->state().scriptLocalUserFuncs.clear();
        funcs->state().savedScriptLocalUserFuncs.clear();
        funcs->state().userFuncs.clear();
        funcs->state().callbackBuiltins.clear();
        funcs->state().externalFuncs.clear();
        funcs->state().shortNameIndex.clear();
    }
    if (classes) {
        classes->state().classDefAst.clear();
        classes->state().classDefs.clear();
        classes->state().classes.clear();
    }
    eval.reset();
    classes.reset();
    mfiles.reset();
    funcs.reset();
    if (session) {
        session->pluginLoader_.reset();
        session->attachments_.clear();
    }
    session.reset();
}

keel::u64 EngineImpl::callCacheEpoch() const noexcept
{
    return codeReg ? codeReg->epoch() : 1u;
}

void EngineImpl::bumpCallCacheEpoch() noexcept
{
    if (codeReg)
        codeReg->bumpEpoch();
}

void EngineImpl::reinstallBuiltinSources()
{
    for (const auto &src : funcs->state().builtinMSourceTexts)
        funcs->adoptBuiltinMSource(src);
    for (const auto &src : classes->state().builtinClassSourceTexts)
        classes->adoptBuiltinClassSource(src);
}

Engine::Engine() : Engine(keel::default_caching_allocator()) {}

Engine::Engine(keel::Allocator *mr)
    : impl_(keel::make_unique<EngineImpl>(*this, mr))
{
    mr_ = impl_->mr;
}

Engine::~Engine()
{
    if (impl_)
        impl_->shutdown();
    impl_.reset();
}

// ── Public Engine forwarding layer ──────────────────────────────────────

void Engine::registerBinaryOpFn(keel::StringRef op, BinaryOpFn fn) { impl_->session->registerBinaryOpFn(op, fn); }
void Engine::registerUnaryOpFn(keel::StringRef op, UnaryOpFn fn) { impl_->session->registerUnaryOpFn(op, fn); }
void Engine::registerGemmFastPaths(MtimesTransposedFn transFn, MtimesAccumulateFn accFn)
{
    impl_->session->registerGemmFastPaths(transFn, accFn);
}
void Engine::registerPausableLoop(keel::StringRef name, sys::PausableLoopPlanner planner)
{
    impl_->session->registerPausableLoop(name, keel::move(planner));
}
void Engine::registerMatFileInspector(sys::MatFileInspectFn fn) { impl_->session->registerMatFileInspector(fn); }
sys::MatFileInspectFn Engine::matFileInspector() const noexcept { return impl_->session->matFileInspector(); }

void Engine::registerFunction(keel::StringRef name, BuiltinFn fn) { impl_->funcs->registerFunction(name, fn); }
void Engine::registerFunction(keel::StringRef ns, keel::StringRef name, BuiltinFn fn)
{
    impl_->funcs->registerFunction(ns, name, fn);
}
void Engine::registerFunctionArity(keel::StringRef ns, keel::StringRef name, keel::i32 maxOut)
{
    impl_->funcs->registerFunctionArity(ns, name, maxOut);
}
void Engine::registerFunctionArity(keel::StringRef name, keel::i32 maxOut)
{
    impl_->funcs->registerFunctionArity(name, maxOut);
}
bool Engine::registerFunctionIfAbsent(keel::StringRef name, BuiltinFn fn)
{
    return impl_->funcs->registerFunctionIfAbsent(name, fn);
}
bool Engine::registerFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, BuiltinFn fn)
{
    return impl_->funcs->registerFunctionIfAbsent(ns, name, fn);
}
void Engine::registerHostCallback(keel::StringRef ns, keel::StringRef name,
                                  HostCallbackFn fn, OpaqueFnPtr targetFn, void *userData)
{
    impl_->funcs->registerHostCallback(ns, name, fn, targetFn, userData);
}

void Engine::registerDynamicFunction(keel::StringRef name, ExternalFunc func)
{
    impl_->funcs->registerDynamicFunction(name, keel::move(func));
}
void Engine::registerDynamicFunction(keel::StringRef ns, keel::StringRef name, ExternalFunc func)
{
    impl_->funcs->registerDynamicFunction(ns, name, keel::move(func));
}
bool Engine::registerDynamicFunctionIfAbsent(keel::StringRef name, ExternalFunc func)
{
    return impl_->funcs->registerDynamicFunctionIfAbsent(name, keel::move(func));
}
bool Engine::registerDynamicFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, ExternalFunc func)
{
    return impl_->funcs->registerDynamicFunctionIfAbsent(ns, name, keel::move(func));
}

void Engine::registerClass(BuiltinClass cls) { impl_->classes->registerClass(keel::move(cls)); }
bool Engine::registerClassIfAbsent(BuiltinClass cls) { return impl_->classes->registerClassIfAbsent(keel::move(cls)); }
const BuiltinClass *Engine::findClass(keel::StringRef name) const { return impl_->classes->findClass(name); }

void Engine::registerBuiltinMSource(keel::StringRef src) { impl_->funcs->registerBuiltinMSource(src); }
void Engine::registerBuiltinClassSource(keel::StringRef src) { impl_->classes->registerBuiltinClassSource(src); }
void Engine::registerEventAndLegacyBuiltins() { impl_->session->registerEventAndLegacyBuiltins(); }

void Engine::deleteHandleObject(const Value &obj) { impl_->classes->deleteHandleObject(obj); }
Value Engine::isValidHandleObject(const Value &obj) const { return impl_->classes->isValidHandleObject(obj); }
keel::usize Engine::collectHandleCycles() { return impl_->classes->collectHandleCycles(); }
bool Engine::hasPendingFinalizers() const noexcept { return impl_->classes->hasPendingFinalizers(); }
void Engine::drainUnreferencedFinalizers() { impl_->classes->drainUnreferencedFinalizers(); }

keel::String Engine::formatObjectDisplay(keel::StringRef name, const Value &obj) const
{
    return impl_->classes->formatObjectDisplay(name, obj);
}
Value Engine::applyBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs)
{
    return impl_->classes->applyBinaryOp(op, lhs, rhs);
}
Value Engine::applyUnaryOp(keel::StringRef op, const Value &operand)
{
    return impl_->classes->applyUnaryOp(op, operand);
}
bool Engine::tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout, Value &out, Environment *env)
{
    return impl_->classes->tryObjectSubsref(self, args, nargout, out, env);
}

void Engine::registerVarDeclCommand(keel::StringRef cmdName, PluginContext::VarDeclExtractor fn)
{
    impl_->session->registerVarDeclCommand(cmdName, keel::move(fn));
}

void Engine::setNamespaceMode(NamespaceMode mode) noexcept { impl_->funcs->setNamespaceMode(mode); }
NamespaceMode Engine::namespaceMode() const noexcept { return impl_->funcs->namespaceMode(); }
void Engine::markPluginNamespace(keel::StringRef topNs, bool isolated) { impl_->funcs->markPluginNamespace(topNs, isolated); }
bool Engine::isPluginNamespace(keel::StringRef topNs) const { return impl_->funcs->isPluginNamespace(topNs); }
bool Engine::isIsolatedPluginNamespace(keel::StringRef topNs) const { return impl_->funcs->isIsolatedPluginNamespace(topNs); }
keel::String Engine::formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const
{
    return impl_->funcs->formatUndefinedFunctionError(funcName, baseMsg);
}
const keel::Array<keel::String> &Engine::namespaces() const { return impl_->funcs->namespaces(); }
const keel::HashMap<keel::String, keel::SmallArray<keel::String, 2>> &Engine::shortNameIndex() const
{
    return impl_->funcs->shortNameIndex();
}

const ExternalFunc *Engine::findExternal(keel::StringRef name, const Environment *env) const
{
    return impl_->mfiles->findExternal(name, env);
}
keel::String Engine::bareNameSource(keel::StringRef name) const { return impl_->mfiles->bareNameSource(name); }
bool Engine::isKnownLeafName(keel::StringRef name) const { return impl_->mfiles->isKnownLeafName(name); }

void Engine::setVariable(keel::StringRef name, Value val) { impl_->session->setVariable(name, keel::move(val)); }
Value *Engine::getVariable(keel::StringRef name) { return impl_->session->getVariable(name); }
bool Engine::removeVariable(keel::StringRef name) { return impl_->session->removeVariable(name); }
keel::Array<keel::String> Engine::workspaceVarNames(bool includeGlobals) const
{
    return impl_->session->workspaceVarNames(includeGlobals);
}

Value Engine::eval(keel::StringRef code, bool suppressTopLevelDisplay)
{
    return impl_->eval->eval(code, suppressTopLevelDisplay);
}
Value Engine::eval(keel::StringRef code, Environment *scope, bool suppressTopLevelDisplay)
{
    return impl_->eval->eval(code, scope, suppressTopLevelDisplay);
}
Value Engine::evalFileSource(keel::StringRef code, Environment *scope, bool suppressEntryDisplay)
{
    return impl_->eval->evalFileSource(code, scope, suppressEntryDisplay);
}
void Engine::evalMulti(keel::StringRef code, Environment *scope, keel::usize nargout,
                       keel::MutArrayRef<Value> outs, bool suppressTopLevelDisplay)
{
    impl_->eval->evalMulti(code, scope, nargout, outs, suppressTopLevelDisplay);
}
Engine::EvalResult Engine::evalSafe(keel::StringRef code) { return impl_->eval->evalSafe(code); }
Engine::EvalResult Engine::evalFileSourceSafe(keel::StringRef code, bool suppressEntryDisplay)
{
    return impl_->eval->evalFileSourceSafe(code, suppressEntryDisplay);
}

keel::Array<CallStackFrame> Engine::captureCallStack() const { return impl_->eval->captureCallStack(); }
void Engine::setLastError(const Value &errStruct) { impl_->session->setLastError(errStruct); }
void Engine::resetLastError() { impl_->session->resetLastError(); }
Value Engine::lastError() const { return impl_->session->lastError(); }

void Engine::addFusionRule(FusionRule rule) { impl_->session->addFusionRule(keel::move(rule)); }
const keel::Array<FusionRule> &Engine::fusionRules() const { return impl_->session->fusionRules(); }
void Engine::setFusion(bool on) { impl_->session->setFusion(on); }
bool Engine::fusionEnabled() const { return impl_->session->fusionEnabled(); }
void Engine::noteFusionHit() { impl_->session->noteFusionHit(); }
keel::usize Engine::fusionHits() const { return impl_->session->fusionHits(); }
void Engine::resetFusionHits() { impl_->session->resetFusionHits(); }
void Engine::setTreeFusion(TreeFusionMatchFn matchFn, TreeFusionExecFn execFn)
{
    impl_->session->setTreeFusion(keel::move(matchFn), keel::move(execFn));
}
keel::Optional<Engine::TreeFusionMatch> Engine::tryMatchTreeFusion(const ASTNode *node) const
{
    return impl_->session->tryMatchTreeFusion(node);
}
bool Engine::execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                            Value &out, keel::Allocator *mr) const
{
    return impl_->session->execTreeFusion(planId, operands, nOperands, out, mr);
}

void Engine::setTieredJitHook(TieredJitHook hook) { impl_->session->setTieredJitHook(keel::move(hook)); }
void Engine::setTieredJitFastHook(TieredJitFastHook hook) { impl_->session->setTieredJitFastHook(keel::move(hook)); }
const Engine::TieredJitHook &Engine::tieredJitHook() const noexcept { return impl_->session->tieredJitHook(); }
const Engine::TieredJitFastHook &Engine::tieredJitFastHook() const noexcept { return impl_->session->tieredJitFastHook(); }
bool Engine::hasTieredJitHook() const noexcept { return impl_->session->hasTieredJitHook(); }

DisplayFormat Engine::displayFormat() const noexcept { return impl_->session->displayFormat(); }
void Engine::setDisplayFormat(DisplayFormat fmt) noexcept { impl_->session->setDisplayFormat(fmt); }
void Engine::setClearScreenFunc(ClearScreenFunc f) { impl_->session->setClearScreenFunc(keel::move(f)); }
Engine::ClearScreenFunc Engine::swapClearScreenFunc(ClearScreenFunc f)
{
    return impl_->session->swapClearScreenFunc(keel::move(f));
}
void Engine::clearScreen() { impl_->session->clearScreen(); }
void Engine::setOutputFunc(OutputFunc f) { impl_->session->setOutputFunc(keel::move(f)); }
Engine::OutputFunc Engine::swapOutputFunc(OutputFunc f) { return impl_->session->swapOutputFunc(keel::move(f)); }
const Engine::OutputFunc &Engine::outputFunc() const { return impl_->session->outputFunc(); }
void Engine::setInputProvider(InputProvider p) { impl_->session->setInputProvider(keel::move(p)); }
const Engine::InputProvider &Engine::inputProvider() const { return impl_->session->inputProvider(); }

void Engine::setMaxRecursionDepth(keel::i32 depth) { impl_->session->setMaxRecursionDepth(depth); }
keel::i32 Engine::maxRecursionDepth() const noexcept { return impl_->session->maxRecursionDepth(); }
void Engine::setMaxMemoryBytes(keel::usize maxBytes) noexcept
{
    if (impl_->quotaOwner.ptr)
        impl_->quotaOwner.ptr->set_max_bytes(maxBytes);
}
keel::usize Engine::maxMemoryBytes() const noexcept
{
    return impl_->quotaOwner.ptr ? impl_->quotaOwner.ptr->max_bytes() : 0;
}
keel::usize Engine::memoryUsageBytes() const noexcept
{
    return impl_->quotaOwner.ptr ? impl_->quotaOwner.ptr->used_bytes() : 0;
}
void Engine::setExecutionTimeoutMs(keel::u64 timeoutMs) noexcept { impl_->session->setExecutionTimeoutMs(timeoutMs); }
keel::u64 Engine::executionTimeoutMs() const noexcept { return impl_->session->executionTimeoutMs(); }
bool Engine::pauseEnabled() const noexcept { return impl_->session->pauseEnabled(); }
void Engine::setPauseEnabled(bool on) noexcept { impl_->session->setPauseEnabled(on); }
void Engine::requestCancel() noexcept { impl_->session->requestCancel(); }
void Engine::clearCancel() noexcept { impl_->session->clearCancel(); }
bool Engine::isCancelRequested() const noexcept { return impl_->session->isCancelRequested(); }
void Engine::checkCancelled() const { impl_->session->checkCancelled(); }
void Engine::checkCancelledNow() const { impl_->session->checkCancelledNow(); }

void Engine::outputText(keel::StringRef s) { impl_->session->outputText(s); }
PluginLoader &Engine::pluginLoader() { return impl_->session->pluginLoader(); }
const PluginLoader &Engine::pluginLoader() const { return impl_->session->pluginLoader(); }

Environment &Engine::workspaceEnv() { return impl_->session->workspaceEnv(); }
Environment &Engine::constantsEnv() { return impl_->session->constantsEnv(); }
Environment &Engine::globalsEnv() { return impl_->session->globalsEnv(); }

bool Engine::hasFunction(keel::StringRef name) const { return impl_->funcs->hasFunction(name); }
bool Engine::hasUserFunction(keel::StringRef name) const { return impl_->funcs->hasUserFunction(name); }
bool Engine::hasExternalFunction(keel::StringRef name) const { return impl_->funcs->hasExternalFunction(name); }
bool Engine::hasCallableName(keel::StringRef name) const { return impl_->funcs->hasCallableName(name); }

Value Engine::callFunctionHandle(const Value &handle, keel::ArrayRef<Value> args, Environment *env)
{
    return impl_->eval->callFunctionHandle(handle, args, env);
}
keel::Array<Value> Engine::callFunctionHandleMulti(const Value &handle, keel::ArrayRef<Value> args,
                                                   keel::usize nout, Environment *env)
{
    return impl_->eval->callFunctionHandleMulti(handle, args, nout, env);
}
bool Engine::isUserCodeHandle(const Value &handle) const { return impl_->eval->isUserCodeHandle(handle); }

void Engine::addPath(keel::StringRef dir) { impl_->mfiles->addPath(dir); }
void Engine::rmPath(keel::StringRef dir) { impl_->mfiles->rmPath(dir); }
const keel::Array<keel::String> &Engine::path() const { return impl_->mfiles->path(); }
void Engine::rehashMFiles() { impl_->mfiles->rehashMFiles(); }
void Engine::refreshStaleMFiles() { impl_->mfiles->refreshStaleMFiles(); }

void Engine::reinstallConstants() { impl_->session->reinstallConstants(); }
void Engine::registerConstant(keel::StringRef name, Value val)
{
    impl_->session->registerConstant(name, keel::move(val));
}
bool Engine::isReservedName(keel::StringRef name) const { return impl_->session->isReservedName(name); }

Environment *Engine::callerEnv(keel::usize depth) const noexcept { return impl_->eval->callerEnv(depth); }
keel::i32 Engine::callerDepth() const { return impl_->eval->callerDepth(); }
bool Engine::isInsideFunctionCall() const { return impl_->eval->isInsideFunctionCall(); }
void Engine::assignToCaller(keel::i32 n, keel::StringRef name, Value val)
{
    impl_->eval->assignToCaller(n, name, keel::move(val));
}
void Engine::assignInBase(keel::StringRef name, Value val) { impl_->eval->assignInBase(name, keel::move(val)); }
keel::String Engine::inputName(keel::i32 k) { return impl_->eval->inputName(k); }
keel::String Engine::currentBuiltinArgName(keel::usize k) const { return impl_->eval->currentBuiltinArgName(k); }
keel::i64 Engine::currentFunctionNargin() const { return impl_->eval->currentFunctionNargin(); }
keel::i64 Engine::currentFunctionNargout() const { return impl_->eval->currentFunctionNargout(); }
keel::i64 Engine::queryFunctionArity(const Value &target, bool isNargout)
{
    return impl_->eval->queryFunctionArity(target, isNargout);
}
Value Engine::makeOnCleanup(const Value &task) { return impl_->classes->makeOnCleanup(task); }

void Engine::setTicTimer(TimePoint tp) { impl_->session->setTicTimer(tp); }
TimePoint Engine::ticTimer() const { return impl_->session->ticTimer(); }
bool Engine::ticWasCalled() const { return impl_->session->ticWasCalled(); }
void Engine::setLastWarn(keel::StringRef msg, keel::StringRef id) { impl_->session->setLastWarn(msg, id); }
const keel::String &Engine::lastWarnMsg() const noexcept { return impl_->session->lastWarnMsg(); }
const keel::String &Engine::lastWarnId() const noexcept { return impl_->session->lastWarnId(); }
void Engine::setEnvVar(keel::StringRef name, keel::StringRef val) { impl_->session->setEnvVar(name, val); }
keel::String Engine::getEnvVar(keel::StringRef name) const { return impl_->session->getEnvVar(name); }

FsContext *Engine::fsContextMutPtr() noexcept { return &impl_->session->fsContext(); }
void Engine::syncEnv(Environment *env) { impl_->eval->syncEnv(env); }
void Engine::forEachEnvVar(Environment *env, keel::FunctionRef<void(keel::StringRef, const Value &)> fn) const
{
    impl_->eval->forEachEnvVar(env, keel::move(fn));
}
const Value *Engine::getEnvVar(Environment *env, keel::StringRef name) const { return impl_->eval->getEnvVar(env, name); }
void Engine::setEnvVar(Environment *env, keel::StringRef name, Value val)
{
    impl_->eval->setEnvVar(env, name, keel::move(val));
}
void Engine::registerHelpTopic(keel::StringRef category, keel::StringRef title,
                               bool isToolbox, keel::ArrayRef<HelpItem> items)
{
    impl_->session->registerHelpTopic(category, title, isToolbox, items);
}
const SessionState *Engine::sessionState() const noexcept { return &impl_->session->state(); }

void Engine::registerVirtualFS(keel::UniquePtr<VirtualFS> fs) { impl_->session->registerVirtualFS(keel::move(fs)); }
VirtualFS *Engine::findVirtualFS(keel::StringRef name) const { return impl_->session->findVirtualFS(name); }
void Engine::pushScriptOrigin(keel::StringRef fsName) { impl_->session->pushScriptOrigin(fsName); }
void Engine::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir)
{
    impl_->session->pushScriptOrigin(fsName, scriptDir);
}
void Engine::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile)
{
    impl_->session->pushScriptOrigin(fsName, scriptDir, scriptFile);
}
void Engine::popScriptOrigin() { impl_->session->popScriptOrigin(); }
const keel::String *Engine::currentScriptOrigin() const { return impl_->session->currentScriptOrigin(); }
const keel::String *Engine::currentScriptDir() const { return impl_->session->currentScriptDir(); }
const keel::String *Engine::currentScriptFile() const { return impl_->session->currentScriptFile(); }
keel::usize Engine::scriptOriginDepth() const { return impl_->session->scriptOriginDepth(); }
void Engine::truncateScriptOrigins(keel::usize depth) { impl_->session->truncateScriptOrigins(depth); }

const keel::String &Engine::cwd() const { return impl_->session->fsContext().cwd(); }
void Engine::setCwd(keel::StringRef p) { impl_->session->setCwd(p); }
Engine::ResolvedPath Engine::resolvePath(keel::StringRef userPath) const { return impl_->session->resolvePath(userPath); }
FsContext &Engine::fsContext() noexcept { return impl_->session->fsContext(); }
const FsContext &Engine::fsContext() const noexcept { return impl_->session->fsContext(); }
const FsContext *Engine::fsContextPtr() const noexcept { return &impl_->session->fsContext(); }

EngineAttachment *Engine::findAttachment(keel::StringRef key) noexcept { return impl_->session->findAttachment(key); }
const EngineAttachment *Engine::findAttachment(keel::StringRef key) const noexcept
{
    return impl_->session->findAttachment(key);
}
EngineAttachment &Engine::setAttachment(keel::StringRef key, keel::UniquePtr<EngineAttachment> att)
{
    return impl_->session->setAttachment(key, keel::move(att));
}
void Engine::notifyAttachmentsClearAll() { impl_->session->notifyAttachmentsClearAll(); }
bool Engine::queryAttachmentHasProperty(const Value &obj, keel::StringRef propName, bool &handledOut) const
{
    return impl_->session->queryAttachmentHasProperty(obj, propName, handledOut);
}
bool Engine::notifyAttachmentsDeleteObject(const Value &obj) { return impl_->session->notifyAttachmentsDeleteObject(obj); }

sys::RngContext &Engine::rng() noexcept { return impl_->session->rng(); }
const sys::RngContext &Engine::rng() const noexcept { return impl_->session->rng(); }

keel::i32 Engine::openFile(keel::StringRef userPath, keel::StringRef mode)
{
    return impl_->session->fsContext().openFile(userPath, mode);
}
bool Engine::closeFile(keel::i32 fid) { return impl_->session->closeFile(fid); }
void Engine::closeAllFiles() { impl_->session->closeAllFiles(); }
Engine::OpenFile *Engine::findFile(keel::i32 fid) { return impl_->session->fsContext().findFile(fid); }
keel::Array<keel::i32> Engine::openFileIds() const { return impl_->session->fsContext().openFileIds(); }
const keel::String &Engine::lastFopenError() const { return impl_->session->fsContext().lastFopenError(); }

} // namespace numkit
