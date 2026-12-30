// src/engine/engine.cpp
//
// Pure language-agnostic Engine facade and EngineImpl lifecycle.
#include <keel/allocators.h>
#include <keel/core.h>
#include <keel/env.h>

#include <numkit/engine/spi/debug_hook.hpp>
#include <numkit/engine/spi/engine_impl.hpp>
#include <numkit/engine/spi/environment.hpp>
#include <numkit/engine/spi/func_registry.hpp>
#include <numkit/engine/spi/session_context.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/engine_attachment.hpp>
#include <numkit/engine/lang_backend.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/sys/env.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

Engine::EvalResult toEngineEvalResult(BackendEvalResult &&br)
{
    Engine::EvalResult r;
    r.value = keel::move(br.value);
    r.ok = br.ok;
    r.debugStop = br.debugStop;
    r.errorMessage = keel::move(br.errorMessage);
    r.errorId = keel::move(br.errorId);
    r.errorLine = br.errorLine;
    r.errorCol = br.errorCol;
    r.errorFunc = keel::move(br.errorFunc);
    r.errorFile = keel::move(br.errorFile);
    r.errorContext = keel::move(br.errorContext);
    r.errorStack = keel::move(br.errorStack);
    return r;
}

} // namespace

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
    funcs = keel::make_unique<FunctionRegistry>(*this);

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
    // Backends shut down FIRST (background workers, handle finalizers, paused VMs).
    for (keel::usize i = languageBackends.size(); i-- > 0u;) {
        if (languageBackends[i])
            languageBackends[i]->shutdown();
    }
    if (session)
        session->closeAllFiles();
    if (session && session->workspaceEnv_)
        session->workspaceEnv_->clearAll();
    if (funcs)
        funcs->clearAllPersistent();
}

EngineImpl::~EngineImpl()
{
    // Destroy language backends in reverse registration order before shared state.
    while (!languageBackends.empty()) {
        languageBackends.pop_back();
    }

    if (session) {
        session->setDebugHook(nullptr);
        session->breakpoints_.clearAll();
        session->workspaceEnv_.reset();
        session->constantsEnv_.reset();
        session->globalsEnv_.reset();
        session->state_.userConstants.clear();
        session->state_.binaryOpFns.clear();
        session->state_.unaryOpFns.clear();
    }
    if (funcs) {
        funcs->state().externalFuncs.clear();
        funcs->state().shortNameIndex.clear();
        funcs->state().aotModules.clear();
    }
    funcs.reset();
    if (session) {
        session->pluginLoader_.reset();
        session->attachments_.clear();
    }
    session.reset();
}

void EngineImpl::reinstallBuiltinSources()
{
    for (auto &b : languageBackends) {
        if (b) b->reinstallBuiltinSources();
    }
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

// ── Language backend registry ───────────────────────────────────────────

void Engine::registerLanguageBackend(keel::UniquePtr<ILanguageBackend> backend)
{
    if (!backend) return;
    const keel::StringRef id = backend->langId();
    for (const auto &existing : impl_->languageBackends) {
        if (existing && existing->langId() == id)
            return;
    }
    ILanguageBackend *raw = backend.get();
    impl_->languageBackends.push_back(keel::move(backend));
    raw->onAttached(*this);
    // Replay any buffered builtin module/class sources registered before attachment.
    for (const auto &src : impl_->session->state_.builtinModuleSources)
        raw->adoptBuiltinSource(src.as_ref());
    for (const auto &src : impl_->session->state_.builtinClassSources)
        raw->adoptBuiltinClassSource(src.as_ref());
    for (const auto &[pname, planner] : impl_->session->state_.pausableLoops)
        raw->adoptPausableLoop(pname.as_ref(), planner);
    impl_->bumpCallCacheEpoch();
}

ILanguageBackend *Engine::findLanguageBackend(keel::StringRef langId) noexcept
{
    for (auto &b : impl_->languageBackends) {
        if (b && b->langId() == langId)
            return b.get();
    }
    return nullptr;
}

const ILanguageBackend *Engine::findLanguageBackend(keel::StringRef langId) const noexcept
{
    for (const auto &b : impl_->languageBackends) {
        if (b && b->langId() == langId)
            return b.get();
    }
    return nullptr;
}

ILanguageBackend *Engine::findLanguageByExtension(keel::StringRef ext) noexcept
{
    for (auto &b : impl_->languageBackends) {
        if (b && b->handlesExtension(ext))
            return b.get();
    }
    return nullptr;
}

const ILanguageBackend *Engine::findLanguageByExtension(keel::StringRef ext) const noexcept
{
    for (const auto &b : impl_->languageBackends) {
        if (b && b->handlesExtension(ext))
            return b.get();
    }
    return nullptr;
}

ILanguageBackend *Engine::defaultLanguageBackend() noexcept
{
    return impl_->languageBackends.empty() ? nullptr : impl_->languageBackends[0u].get();
}

const ILanguageBackend *Engine::defaultLanguageBackend() const noexcept
{
    return impl_->languageBackends.empty() ? nullptr : impl_->languageBackends[0u].get();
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
void Engine::registerCoreFunction(keel::StringRef ns, keel::StringRef name, BuiltinFn fn, keel::i32 maxOut)
{
    impl_->funcs->registerCoreFunction(ns, name, fn, maxOut);
}
void Engine::registerAotModule(const sys::AotModuleView &mod)
{
    impl_->funcs->registerAotModule(mod, {}, /*fromPlugin=*/false);
}
keel::ArrayRef<sys::AotModuleDef> Engine::aotModules() const noexcept
{
    return impl_->funcs->aotModules();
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
void Engine::removeDynamicFunction(keel::StringRef name)
{
    impl_->funcs->removeExternalFunction(name);
}

void Engine::registerClass(BuiltinClass cls)
{
    if (auto *b = defaultLanguageBackend())
        b->registerClass(keel::move(cls));
}

const BuiltinClass *Engine::findClass(keel::StringRef name) const
{
    for (const auto &b : impl_->languageBackends) {
        if (!b) continue;
        if (const BuiltinClass *c = b->findClass(name))
            return c;
    }
    return nullptr;
}

void Engine::registerBuiltinMSource(keel::StringRef src)
{
    impl_->session->bufferBuiltinModuleSource(src);
    for (auto &b : impl_->languageBackends) {
        if (b) b->adoptBuiltinSource(src);
    }
}

void Engine::registerBuiltinClassSource(keel::StringRef src)
{
    impl_->session->bufferBuiltinClassSource(src);
    for (auto &b : impl_->languageBackends) {
        if (b) b->adoptBuiltinClassSource(src);
    }
}

Value Engine::isValidHandleObject(const Value &obj) const
{
    if (const auto *b = defaultLanguageBackend())
        return b->isValidHandleObject(obj);
    return Value::logicalScalar(false);
}

keel::usize Engine::collectHandleCycles()
{
    keel::usize total = 0u;
    for (auto &b : impl_->languageBackends) {
        if (b) total += b->collectHandleCycles();
    }
    return total;
}

Value Engine::applyBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs)
{
    Value out;
    for (auto &b : impl_->languageBackends) {
        if (b && b->tryApplyBinaryOp(op, lhs, rhs, out))
            return out;
    }
    throw Error("No language backend registered to apply binary operator", 0, 0, "", "",
                "numkit:noLanguageBackend");
}

Value Engine::applyUnaryOp(keel::StringRef op, const Value &operand)
{
    Value out;
    for (auto &b : impl_->languageBackends) {
        if (b && b->tryApplyUnaryOp(op, operand, out))
            return out;
    }
    throw Error("No language backend registered to apply unary operator", 0, 0, "", "",
                "numkit:noLanguageBackend");
}

bool Engine::tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                              Value &out, Environment *env)
{
    for (auto &b : impl_->languageBackends) {
        if (b && b->tryObjectSubsref(self, args, nargout, out, env))
            return true;
    }
    return false;
}

void Engine::registerVarDeclCommand(keel::StringRef cmdName, PluginContext::VarDeclExtractor fn)
{
    impl_->session->registerVarDeclCommand(cmdName, keel::move(fn));
}

void Engine::setNamespaceMode(NamespaceMode mode) noexcept { impl_->funcs->setNamespaceMode(mode); }
NamespaceMode Engine::namespaceMode() const noexcept { return impl_->funcs->namespaceMode(); }
bool Engine::isIsolatedPluginNamespace(keel::StringRef topNs) const { return impl_->funcs->isIsolatedPluginNamespace(topNs); }
const keel::HashMap<keel::String, keel::SmallArray<keel::String, 2>> &Engine::shortNameIndex() const
{
    return impl_->funcs->shortNameIndex();
}

const ExternalFunc *Engine::findExternal(keel::StringRef name, const Environment *env) const
{
    if (const auto *arc = impl_->funcs->state().externalFuncs.get(name); arc && *arc)
        return arc->get();
    for (const auto &b : impl_->languageBackends) {
        if (!b) continue;
        if (const ExternalFunc *f = b->findExternal(name, env))
            return f;
    }
    return nullptr;
}

void Engine::setVariable(keel::StringRef name, Value val) { impl_->session->setVariable(name, keel::move(val)); }
Value *Engine::getVariable(keel::StringRef name) { return impl_->session->getVariable(name); }
bool Engine::removeVariable(keel::StringRef name) { return impl_->session->removeVariable(name); }
keel::Array<keel::String> Engine::workspaceVarNames(bool includeGlobals) const
{
    return impl_->session->workspaceVarNames(includeGlobals);
}

Value Engine::eval(keel::StringRef code, bool suppressTopLevelDisplay)
{
    return eval(code, nullptr, suppressTopLevelDisplay);
}

Value Engine::eval(keel::StringRef code, Environment *scope, bool suppressTopLevelDisplay)
{
    if (auto *b = defaultLanguageBackend())
        return b->eval(code, scope, suppressTopLevelDisplay);
    throw Error("No language backend registered for eval()", 0, 0, "", "", "numkit:noLanguageBackend");
}

Engine::EvalResult Engine::evalSafe(keel::StringRef code)
{
    if (auto *b = defaultLanguageBackend())
        return toEngineEvalResult(b->evalSafe(code));
    EvalResult r;
    r.ok = false;
    r.errorMessage = keel::String::from("No language backend registered for evalSafe()");
    r.errorId = keel::String::from("numkit:noLanguageBackend");
    return r;
}

Engine::EvalResult Engine::evalFileSourceSafe(keel::StringRef code, bool suppressEntryDisplay)
{
    if (auto *b = defaultLanguageBackend())
        return toEngineEvalResult(b->evalFileSourceSafe(code, suppressEntryDisplay));
    EvalResult r;
    r.ok = false;
    r.errorMessage = keel::String::from("No language backend registered");
    r.errorId = keel::String::from("numkit:noLanguageBackend");
    return r;
}

Engine::EvalResult Engine::evalSectionSafe(keel::StringRef code, keel::u32 firstLine,
                                           keel::StringRef fullFileContext)
{
    if (auto *b = defaultLanguageBackend())
        return toEngineEvalResult(b->evalSectionSafe(code, firstLine, fullFileContext));
    EvalResult r;
    r.ok = false;
    r.errorMessage = keel::String::from("No language backend registered");
    r.errorId = keel::String::from("numkit:noLanguageBackend");
    return r;
}

Value Engine::lastError() const { return impl_->session->lastError(); }

void Engine::setFusion(bool on) { impl_->session->setFusion(on); }
keel::usize Engine::fusionHits() const { return impl_->session->fusionHits(); }
void Engine::resetFusionHits() { impl_->session->resetFusionHits(); }

void Engine::setTieredJitHook(TieredJitHook hook) { impl_->session->setTieredJitHook(keel::move(hook)); }
void Engine::setTieredJitFastHook(TieredJitFastHook hook) { impl_->session->setTieredJitFastHook(keel::move(hook)); }

DisplayFormat Engine::displayFormat() const noexcept { return impl_->session->displayFormat(); }
void Engine::setDisplayFormat(DisplayFormat fmt) noexcept { impl_->session->setDisplayFormat(fmt); }
void Engine::setClearScreenFunc(ClearScreenFunc f) { impl_->session->setClearScreenFunc(keel::move(f)); }
Engine::ClearScreenFunc Engine::swapClearScreenFunc(ClearScreenFunc f)
{
    return impl_->session->swapClearScreenFunc(keel::move(f));
}
void Engine::clearScreen() { impl_->session->clearScreen(); }
void Engine::setDrawnowHook(sys::DrawnowHookFn f) { impl_->session->setDrawnowHook(keel::move(f)); }
sys::DrawnowHookFn Engine::swapDrawnowHook(sys::DrawnowHookFn f)
{
    return impl_->session->swapDrawnowHook(keel::move(f));
}
void Engine::notifyDrawnow(sys::DrawnowMode mode, bool allowCallbacks)
{
    impl_->session->notifyDrawnow(mode, allowCallbacks);
}
void Engine::setIdleSliceHook(sys::IdleSliceHookFn f) { impl_->session->setIdleSliceHook(keel::move(f)); }
sys::IdleSliceHookFn Engine::swapIdleSliceHook(sys::IdleSliceHookFn f)
{
    return impl_->session->swapIdleSliceHook(keel::move(f));
}
void Engine::notifyIdleSlice() { impl_->session->notifyIdleSlice(); }
void Engine::setCancelPollHook(sys::CancelPollHookFn f) { impl_->session->setCancelPollHook(keel::move(f)); }
sys::CancelPollHookFn Engine::swapCancelPollHook(sys::CancelPollHookFn f)
{
    return impl_->session->swapCancelPollHook(keel::move(f));
}
void Engine::setOutputFunc(OutputFunc f) { impl_->session->setOutputFunc(keel::move(f)); }
Engine::OutputFunc Engine::swapOutputFunc(OutputFunc f) { return impl_->session->swapOutputFunc(keel::move(f)); }
void Engine::setInputProvider(InputProvider p) { impl_->session->setInputProvider(keel::move(p)); }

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

void Engine::outputText(keel::StringRef s) { impl_->session->outputText(s); }
PluginLoader &Engine::pluginLoader() { return impl_->session->pluginLoader(); }
const PluginLoader &Engine::pluginLoader() const { return impl_->session->pluginLoader(); }

Environment &Engine::workspaceEnv() { return impl_->session->workspaceEnv(); }

bool Engine::hasFunction(keel::StringRef name) const { return impl_->funcs->hasFunction(name); }

Value Engine::callFunctionHandle(const Value &handle, keel::ArrayRef<Value> args, Environment *env)
{
    if (auto *b = defaultLanguageBackend())
        return b->callFunctionHandle(handle, args, env);
    throw Error("No language backend registered for callFunctionHandle()", 0, 0, "", "",
                "numkit:noLanguageBackend");
}

keel::Array<Value> Engine::callFunctionHandleMulti(const Value &handle, keel::ArrayRef<Value> args,
                                                   keel::usize nout, Environment *env)
{
    if (auto *b = defaultLanguageBackend())
        return b->callFunctionHandleMulti(handle, args, nout, env);
    throw Error("No language backend registered for callFunctionHandleMulti()", 0, 0, "", "",
                "numkit:noLanguageBackend");
}

void Engine::addPath(keel::StringRef dir)
{
    impl_->session->addPath(dir);
    for (auto &b : impl_->languageBackends) {
        if (b) keel::discard(b->tryAddPath(dir));
    }
}
void Engine::rmPath(keel::StringRef dir)
{
    impl_->session->rmPath(dir);
    for (auto &b : impl_->languageBackends) {
        if (b) keel::discard(b->tryRmPath(dir));
    }
}
const keel::Array<keel::String> &Engine::path() const
{
    for (const auto &b : impl_->languageBackends) {
        if (!b) continue;
        if (const auto *custom = b->customSearchPath())
            return *custom;
    }
    return impl_->session->path();
}
void Engine::rehashFiles()
{
    for (auto &b : impl_->languageBackends) {
        if (b) b->rehashFiles();
    }
}
void Engine::refreshStaleFiles()
{
    for (auto &b : impl_->languageBackends) {
        if (b) b->refreshStaleFiles();
    }
}

void Engine::registerConstant(keel::StringRef name, Value val)
{
    impl_->session->registerConstant(name, keel::move(val));
}

Environment *Engine::callerEnv(keel::usize depth) const noexcept
{
    if (const auto *b = defaultLanguageBackend())
        return b->callerEnv(depth);
    return nullptr;
}
keel::i32 Engine::callerDepth() const
{
    if (const auto *b = defaultLanguageBackend())
        return b->callerDepth();
    return 0;
}
void Engine::assignToCaller(keel::i32 n, keel::StringRef name, Value val)
{
    if (auto *b = defaultLanguageBackend())
        b->assignToCaller(n, name, keel::move(val));
}

void Engine::setEnvVar(keel::StringRef name, keel::StringRef val) { impl_->session->setEnvVar(name, val); }
keel::String Engine::getEnvVar(keel::StringRef name) const { return impl_->session->getEnvVar(name); }

FsContext *Engine::fsContextMutPtr() noexcept { return &impl_->session->fsContext(); }
void Engine::syncEnv(Environment *env)
{
    if (auto *b = defaultLanguageBackend())
        b->syncEnv(env);
}
void Engine::forEachEnvVar(Environment *env, keel::FunctionRef<void(keel::StringRef, const Value &)> fn) const
{
    if (const auto *b = defaultLanguageBackend())
        b->forEachEnvVar(env, keel::move(fn));
}
const Value *Engine::getEnvVar(Environment *env, keel::StringRef name) const
{
    if (const auto *b = defaultLanguageBackend())
        return b->getEnvVar(env, name);
    return nullptr;
}
void Engine::setEnvVar(Environment *env, keel::StringRef name, Value val)
{
    if (auto *b = defaultLanguageBackend())
        b->setEnvVar(env, name, keel::move(val));
}
void Engine::registerHelpTopic(keel::StringRef category, keel::StringRef title,
                               bool isToolbox, keel::ArrayRef<HelpItem> items)
{
    impl_->session->registerHelpTopic(category, title, isToolbox, items);
}
void Engine::setLazyHelpResolver(keel::Function<bool(Engine &, keel::StringRef)> fn)
{
    impl_->session->setLazyHelpResolver(keel::move(fn));
}

void Engine::registerVirtualFS(keel::UniquePtr<VirtualFS> fs) { impl_->session->registerVirtualFS(keel::move(fs)); }
VirtualFS *Engine::findVirtualFS(keel::StringRef name) const { return impl_->session->findVirtualFS(name); }
void Engine::setSystemProvider(keel::UniquePtr<sys::SystemProvider> p) noexcept
{
    impl_->session->setSystemProvider(keel::move(p));
}
sys::SystemProvider *Engine::systemProviderPtr() const noexcept
{
    return impl_->session->systemProviderPtr();
}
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
