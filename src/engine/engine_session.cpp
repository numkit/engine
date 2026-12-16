// src/engine/engine_session.cpp
//
// SessionContext domain methods (environments, attachments, fusion, JIT, timers,
// IO, VFS, errors, cancellation) and temporary Wave-E3 EngineAccess bridge.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_set.h>
#include <keel/io.h>
#include <keel/string.h>
#include <keel/time.h>

#include "compiler/compiler.hpp"
#include "debug/debugger.hpp"
#include "engine/callback_builtin.hpp"
#include "engine/code_registry.hpp"
#include "engine/engine_impl.hpp"
#include "engine/engine_internal.hpp"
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
        const bool isUser = engineImpl(eng).eval->isUserCodeHandle(args[0]);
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

SessionContext::SessionContext(EngineImpl &eng)
    : eng_(eng)
    , debug_(keel::make_unique<DebugRuntimeState>())
{
    globalsEnv_ = keel::make_arc<Environment>();
    constantsEnv_ = keel::make_unique<Environment>(nullptr, globalsEnv_.get());
    workspaceEnv_ = keel::make_unique<Environment>(constantsEnv_.get(), globalsEnv_.get());
}

SessionContext::~SessionContext() = default;

void SessionContext::setVariable(keel::StringRef name, Value val)
{
    workspaceEnv_->set(name, keel::move(val));
}

Value *SessionContext::getVariable(keel::StringRef name)
{
    return workspaceEnv_->get(name);
}

bool SessionContext::removeVariable(keel::StringRef name)
{
    const bool hadLocal = workspaceEnv_->getLocal(name) != nullptr;
    const bool isGlob = workspaceEnv_->isGlobal(name);
    const bool hadGlob = isGlob && globalsEnv_ && globalsEnv_->getLocal(name) != nullptr;
    if (!hadLocal && !hadGlob)
        return false;
    workspaceEnv_->remove(name);
    if (isGlob && globalsEnv_)
        globalsEnv_->remove(name);
    eng_.eval->syncEnvRemovalsToFrame(workspaceEnv_.get());
    return true;
}

keel::Array<keel::String> SessionContext::workspaceVarNames(bool includeGlobals) const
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

void SessionContext::reinstallConstants()
{
    constantsEnv_->set("pi", Value::scalar(keel::kPi, eng_.mr));
    constantsEnv_->set("i", Value::complexScalar(0.0, 1.0, eng_.mr));
    constantsEnv_->set("j", Value::complexScalar(0.0, 1.0, eng_.mr));
    for (auto [name, val] : state_.userConstants)
        constantsEnv_->set(name, val);
}

void SessionContext::registerConstant(keel::StringRef name, Value val)
{
    state_.userConstants.put(keel::String::from(name), val);
    constantsEnv_->set(name, keel::move(val));
}

bool SessionContext::isReservedName(keel::StringRef name) const
{
    return isBuiltinName(name) || state_.userConstants.contains(name);
}

void SessionContext::registerBinaryOpFn(keel::StringRef op, sys::BinaryOpFn fn)
{
    if (!fn)
        return;
    state_.binaryOpFns.put(keel::String::from(op), fn);
}

void SessionContext::registerUnaryOpFn(keel::StringRef op, sys::UnaryOpFn fn)
{
    if (!fn)
        return;
    state_.unaryOpFns.put(keel::String::from(op), fn);
}

void SessionContext::registerGemmFastPaths(sys::MtimesTransposedFn transFn,
                                           sys::MtimesAccumulateFn accFn)
{
    mtimesTransposedFn_ = transFn;
    mtimesAccumulateFn_ = accFn;
}

Value SessionContext::callMtimesTransposed(const Value &a, keel::u8 trA,
                                           const Value &b, keel::u8 trB,
                                           keel::Allocator *mr) const
{
    if (!mtimesTransposedFn_)
        throw numkit::Error("Matrix multiplication fast path unavailable: linalg module is not installed",
                            0, 0, "mtimes", "", "numkit:mtimes:notInstalled");
    return mtimesTransposedFn_(a, trA, b, trB, mr);
}

Value SessionContext::callMtimesAccumulate(Value &acc, bool isAdd,
                                           const Value &a, keel::u8 trA,
                                           const Value &b, keel::u8 trB,
                                           keel::Allocator *mr) const
{
    if (!mtimesAccumulateFn_)
        throw numkit::Error("Matrix multiply-accumulate fast path unavailable: linalg module is not installed",
                            0, 0, "mtimes", "", "numkit:mtimes:notInstalled");
    return mtimesAccumulateFn_(acc, isAdd, a, trA, b, trB, mr);
}

void SessionContext::registerPausableLoop(keel::StringRef name, sys::PausableLoopPlanner planner)
{
    if (!planner)
        return;
    eng_.funcs->registerCallbackBuiltin(name, keel::make_arc<PlannedLoopCallbackBuiltin>(keel::move(planner)));
}

void SessionContext::registerMatFileInspector(sys::MatFileInspectFn fn)
{
    state_.matFileInspector = fn;
}

sys::MatFileInspectFn SessionContext::matFileInspector() const noexcept
{
    return state_.matFileInspector;
}

void SessionContext::registerVarDeclCommand(keel::StringRef cmdName, PluginContext::VarDeclExtractor fn)
{
    state_.varDeclCommands.put(keel::String::from(cmdName), keel::move(fn));
}

bool SessionContext::isVarDeclCommand(keel::StringRef cmdName) const
{
    if (state_.varDeclCommands.contains(cmdName))
        return true;
    return pluginLoader_->isVarDeclCommand(cmdName);
}

void SessionContext::extractVarDeclCommandNames(keel::StringRef cmdName,
                                                keel::ArrayRef<keel::StringRef> args,
                                                keel::Array<keel::String> &outNames) const
{
    const auto *fn = state_.varDeclCommands.get(cmdName);
    if (!fn) {
        if (pluginLoader_->isVarDeclCommand(cmdName))
            keel::discard(pluginLoader_->tryAutoLoadForFunction(cmdName));
        fn = state_.varDeclCommands.get(cmdName);
    }
    if (fn && *fn)
        (*fn)(args, outNames);
}

void SessionContext::registerHelpTopic(keel::StringRef category, keel::StringRef title,
                                       bool isToolbox, keel::ArrayRef<PluginContext::HelpItem> items)
{
    keel::String lowerCat = keel::String::from(category);
    lowerCat.to_ascii_lower_in_place();
    for (auto &existing : state_.dynamicHelpTopics) {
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
    state_.dynamicHelpTopics.push_back(keel::move(topic));
}

void SessionContext::setEnvVar(keel::StringRef name, keel::StringRef val)
{
    state_.envOverlay.put(keel::String::from(name), keel::String::from(val));
}

keel::String SessionContext::getEnvVar(keel::StringRef name) const
{
    if (const auto *v = state_.envOverlay.get(name))
        return v->clone();
    return numkit::envGet(name);
}

void SessionContext::setLastWarn(keel::StringRef msg, keel::StringRef id)
{
    state_.lastWarnMsg.assign(msg);
    state_.lastWarnId.assign(id);
}

void SessionContext::setTicTimer(TimePoint tp)
{
    state_.ticBase = tp;
    state_.ticCalled = true;
}

void SessionContext::setLastErrorStack(keel::Array<CallStackFrame> stack)
{
    state_.lastErrorStack = keel::move(stack);
}

keel::Array<CallStackFrame> SessionContext::takeLastErrorStack()
{
    return keel::exchange(state_.lastErrorStack, {});
}

void SessionContext::setLastError(const Value &errStruct)
{
    state_.lastErrorStruct = errStruct;
}

Value SessionContext::lastError() const
{
    if (state_.lastErrorStruct.isStruct())
        return state_.lastErrorStruct;
    return makeExceptionStruct("", "", {}, keel::default_allocator());
}

void SessionContext::recordLastError(keel::StringRef msg, keel::StringRef id,
                                     keel::ArrayRef<CallStackFrame> stack)
{
    keel::String formatted;
    keel::StringRef useMsg = msg;
    if (!stack.empty()) {
        const CallStackFrame &top = stack[0];
        if (!top.name.empty() && top.name != "<script>" && top.name != "<eval>"
            && top.line > 0 && !msg.starts_with("Error ")) {
            keel::StringRef stem;
            if (!top.file.empty()) {
                keel::usize slash = keel::kInvalidIndex;
                for (keel::usize i = top.file.size(); i > 0u; --i) {
                    if (top.file[i - 1u] == '/' || top.file[i - 1u] == '\\') { slash = i - 1u; break; }
                }
                stem = (slash == keel::kInvalidIndex) ? top.file.as_ref() : top.file.as_ref().substr(slash + 1u);
                const keel::usize dot = stem.rfind('.');
                if (dot != keel::kInvalidIndex && dot > 0u) stem = stem.substr(0, dot);
            }
            const bool addStem = !stem.empty() && stem != top.name.as_ref()
                                 && top.name.find('>') == keel::kInvalidIndex;
            formatted = addStem
                ? keel::format("Error using {}>{} (line {})\n{}", stem, top.name, top.line, msg)
                : keel::format("Error using {} (line {})\n{}", top.name, top.line, msg);
            useMsg = formatted.as_ref();
        }
    }
    state_.lastErrorStruct = makeExceptionStruct(useMsg, id, stack, keel::default_allocator());
}

void SessionContext::addFusionRule(FusionRule rule)
{
    state_.fusionRules.push_back(keel::move(rule));
}

bool SessionContext::fusionEnabled() const noexcept
{
    return state_.fusionEnabled
        && (!state_.fusionRules.empty() || static_cast<bool>(treeFusionMatchFn_));
}

void SessionContext::setTreeFusion(TreeFusionMatchFn matchFn, TreeFusionExecFn execFn)
{
    treeFusionMatchFn_ = keel::move(matchFn);
    treeFusionExecFn_ = keel::move(execFn);
}

keel::Optional<TreeFusionMatch> SessionContext::tryMatchTreeFusion(const ASTNode *node) const
{
    return treeFusionMatchFn_ ? treeFusionMatchFn_(node) : keel::kNullOpt;
}

bool SessionContext::execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                                    Value &out, keel::Allocator *mr) const
{
    return treeFusionExecFn_ ? treeFusionExecFn_(planId, operands, nOperands, out, mr) : false;
}

void SessionContext::setTieredJitHook(TieredJitHook hook)
{
    tieredJitHook_ = keel::move(hook);
    tieredJitFastHook_ = {};
}

void SessionContext::setTieredJitFastHook(TieredJitFastHook hook)
{
    tieredJitFastHook_ = keel::move(hook);
    tieredJitHook_ = {};
}

bool SessionContext::hasTieredJitHook() const noexcept
{
    return static_cast<bool>(tieredJitFastHook_) || static_cast<bool>(tieredJitHook_);
}

void SessionContext::setClearScreenFunc(ClearScreenFunc f) { state_.clearScreenFunc = keel::move(f); }

SessionContext::ClearScreenFunc SessionContext::swapClearScreenFunc(ClearScreenFunc f)
{
    ClearScreenFunc prev = keel::move(state_.clearScreenFunc);
    state_.clearScreenFunc = keel::move(f);
    return prev;
}

void SessionContext::clearScreen()
{
    if (state_.clearScreenFunc)
        state_.clearScreenFunc();
}

void SessionContext::setOutputFunc(OutputFunc f) { outputFunc_ = keel::move(f); }

SessionContext::OutputFunc SessionContext::swapOutputFunc(OutputFunc f)
{
    OutputFunc old = keel::move(outputFunc_);
    outputFunc_ = keel::move(f);
    return old;
}

void SessionContext::outputText(keel::StringRef s)
{
    if (outputFunc_) {
        outputFunc_(s);
    } else {
        keel::stdout_write(s);
        keel::stdout_flush();
    }
}

void SessionContext::setMaxRecursionDepth(keel::i32 d) { maxRecursionDepth_ = (d > 0) ? d : 1; }

bool SessionContext::isCancelRequested() const noexcept
{
    if (cancelRequested_.load(keel::MemoryOrder::Acquire))
        return true;
    if (deadlineNs_ != 0 && ((++timeoutCheckTick_ & 63u) == 0u))
        return keel::monotonic_ns() >= deadlineNs_;
    return false;
}

void SessionContext::checkCancelled() const
{
    if (cancelRequested_.load(keel::MemoryOrder::Acquire)) [[unlikely]]
        throw Error("Execution interrupted", 0, 0, "", "", "numkit:interrupted");
    if (deadlineNs_ != 0 && ((++timeoutCheckTick_ & 63u) == 0u)) [[unlikely]] {
        if (keel::monotonic_ns() >= deadlineNs_) {
            throw Error("Execution timed out.", 0, 0, "", "",
                        "numkit:ExecutionTimeout", keel::ErrorCode::TimedOut);
        }
    }
}

void SessionContext::checkCancelledNow() const
{
    if (cancelRequested_.load(keel::MemoryOrder::Acquire)) [[unlikely]]
        throw Error("Execution interrupted", 0, 0, "", "", "numkit:interrupted");
    if (deadlineNs_ != 0 && keel::monotonic_ns() >= deadlineNs_) [[unlikely]] {
        throw Error("Execution timed out.", 0, 0, "", "",
                    "numkit:ExecutionTimeout", keel::ErrorCode::TimedOut);
    }
}

void SessionContext::registerVirtualFS(keel::UniquePtr<VirtualFS> fs)
{
    fsCtx_.registerVirtualFS(keel::move(fs));
    eng_.bumpCallCacheEpoch();
}

VirtualFS *SessionContext::findVirtualFS(keel::StringRef name) const
{
    return fsCtx_.findVirtualFS(name);
}

void SessionContext::pushScriptOrigin(keel::StringRef fsName) { fsCtx_.pushScriptOrigin(fsName); }
void SessionContext::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir) { fsCtx_.pushScriptOrigin(fsName, scriptDir); }
void SessionContext::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile)
{
    fsCtx_.pushScriptOrigin(fsName, scriptDir, scriptFile);
}
void SessionContext::popScriptOrigin() { fsCtx_.popScriptOrigin(); }
const keel::String *SessionContext::currentScriptOrigin() const { return fsCtx_.currentScriptOrigin(); }
const keel::String *SessionContext::currentScriptDir() const { return fsCtx_.currentScriptDir(); }
const keel::String *SessionContext::currentScriptFile() const { return fsCtx_.currentScriptFile(); }

void SessionContext::captureScriptOrigin(UserFunction &uf) const
{
    uf.originKnown = true;
    if (const keel::String *f = fsCtx_.currentScriptFile())
        uf.sourceFile.assign(f->as_ref());
    if (const keel::String *d = fsCtx_.currentScriptDir())
        uf.sourceDir.assign(d->as_ref());
    if (const keel::String *o = fsCtx_.currentScriptOrigin())
        uf.sourceFs.assign(o->as_ref());
}

void SessionContext::setCwd(keel::StringRef p)
{
    const bool changed = (fsCtx_.cwd() != p);
    fsCtx_.setCwd(p);
    if (changed) {
        eng_.mfiles->rehashMFiles();
    } else {
        eng_.mfiles->state().mFileMissCache.clear();
        eng_.bumpCallCacheEpoch();
    }
}

FsContext::ResolvedPath SessionContext::resolvePath(keel::StringRef userPath) const
{
    try {
        FsContext::ResolvedPath rp = fsCtx_.resolvePath(userPath);
        if ((!rp.fs || !rp.fs->exists(rp.path))
            && !userPath.empty()
            && !hasPathSepOrColon(userPath)) {
            if (rp.fs && rp.fs->exists(userPath)) {
                rp.path = keel::String::from(userPath);
                return rp;
            }
            for (const auto &dir : eng_.mfiles->path()) {
                if (dir.empty())
                    continue;
                keel::String candPath = dir.clone();
                if (candPath.back() != '/' && candPath.back() != '\\')
                    candPath.push_back('/');
                candPath.append(userPath);
                FsContext::ResolvedPath cand = fsCtx_.resolvePath(candPath);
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

bool SessionContext::closeFile(keel::i32 fid)
{
    eng_.mfiles->state().mFileMissCache.clear();
    eng_.bumpCallCacheEpoch();
    return fsCtx_.closeFile(fid);
}

void SessionContext::closeAllFiles()
{
    if (eng_.mfiles)
        eng_.mfiles->state().mFileMissCache.clear();
    eng_.bumpCallCacheEpoch();
    fsCtx_.closeAllFiles();
}

EngineAttachment *SessionContext::findAttachment(keel::StringRef key) noexcept
{
    if (auto *p = attachments_.get(key))
        return p->get();
    return nullptr;
}

const EngineAttachment *SessionContext::findAttachment(keel::StringRef key) const noexcept
{
    if (const auto *p = attachments_.get(key))
        return p->get();
    return nullptr;
}

EngineAttachment &SessionContext::setAttachment(keel::StringRef key, keel::UniquePtr<EngineAttachment> att)
{
    EngineAttachment *raw = att.get();
    attachments_.get_or_insert(keel::String::from(key)) = keel::move(att);
    return *raw;
}

void SessionContext::notifyAttachmentsClearAll()
{
    for (auto kv : attachments_) {
        if (kv.value) kv.value->onClearAll();
    }
}

bool SessionContext::queryAttachmentHasProperty(const Value &obj, keel::StringRef propName, bool &handledOut) const
{
    handledOut = false;
    for (auto kv : attachments_) {
        if (!kv.value) continue;
        bool h = false;
        bool res = kv.value->hasObjectProperty(obj, propName, h);
        if (h) {
            handledOut = true;
            return res;
        }
    }
    return false;
}

bool SessionContext::notifyAttachmentsDeleteObject(const Value &obj)
{
    for (auto kv : attachments_) {
        if (kv.value && kv.value->deleteObjectHandles(obj))
            return true;
    }
    return false;
}

BreakpointManager &SessionContext::breakpoints() noexcept { return debug_->breakpoints; }
DebugController *SessionContext::debugController() const noexcept { return debug_->controller.get(); }
void SessionContext::setDebugObserver(keel::Arc<DebugObserver> obs)
{
    debug_->observer = keel::move(obs);
    if (debug_->observer)
        debug_->controller = keel::make_unique<DebugController>(debug_->observer.get(), &debug_->breakpoints);
    else
        debug_->controller.reset();
}

// Temporary Wave-E3 EngineAccess bridge (deleted in Wave E4).
BreakpointManager &EngineAccess::breakpoints(Engine &e) { return engineImpl(e).session->breakpoints(); }
DebugController *EngineAccess::debugController(Engine &e) noexcept { return engineImpl(e).session->debugController(); }
void EngineAccess::setDebugObserver(Engine &e, keel::Arc<DebugObserver> obs)
{
    engineImpl(e).session->setDebugObserver(keel::move(obs));
}
ExecStatus EngineAccess::debugResume(Engine &e, DebugAction action) { return engineImpl(e).eval->debugResume(action); }
void EngineAccess::abortPausedExecution(Engine &e) noexcept
{
    if (engineImpl(e).vm)
        engineImpl(e).vm->abortPausedExecution();
}
bool EngineAccess::stopOnError(const Engine &e) noexcept { return engineImpl(e).session->debugState().stopOnError; }
void EngineAccess::setStopOnError(Engine &e, bool enabled) noexcept { engineImpl(e).session->debugState().stopOnError = enabled; }
const keel::Array<DynamicHelpTopic> &EngineAccess::dynamicHelpTopics(const Engine &e) noexcept
{
    return engineImpl(e).session->state().dynamicHelpTopics;
}
keel::Array<keel::String> EngineAccess::externalFunctionNames(const Engine &e, keel::Allocator *alloc)
{
    return engineImpl(e).funcs->externalFunctionNames(alloc);
}
keel::Array<keel::String> EngineAccess::userFunctionNames(const Engine &e, keel::Allocator *alloc)
{
    return engineImpl(e).funcs->userFunctionNames(alloc);
}
bool EngineAccess::hasExternalFunction(const Engine &e, keel::StringRef name) noexcept
{
    return engineImpl(e).funcs->hasExternalFunction(name);
}
bool EngineAccess::hasUserFunction(const Engine &e, keel::StringRef name) noexcept
{
    return engineImpl(e).funcs->hasUserFunction(name);
}
void EngineAccess::syncFrameToEnv(Engine &e, Environment *env) { engineImpl(e).eval->syncFrameToEnv(env); }
void EngineAccess::syncEnvRemovalsToFrame(Engine &e, Environment *env) { engineImpl(e).eval->syncEnvRemovalsToFrame(env); }
void EngineAccess::markClearAll(Engine &e) { engineImpl(e).session->markClearAll(); }
void EngineAccess::clearClassDefs(Engine &e) { engineImpl(e).classes->clearClassDefs(); }
void EngineAccess::clearUserFunctions(Engine &e) { engineImpl(e).funcs->clearUserFunctions(); }
void EngineAccess::clearAllPersistent(Engine &e) { engineImpl(e).funcs->clearAllPersistent(); }
void EngineAccess::clearPersistentForFunc(Engine &e, keel::StringRef funcName)
{
    engineImpl(e).funcs->clearPersistentForFunc(funcName);
}
void EngineAccess::reinstallBuiltinSources(Engine &e) { engineImpl(e).reinstallBuiltinSources(); }
void EngineAccess::setLastErrorStack(Engine &e, keel::Array<CallStackFrame> stack)
{
    engineImpl(e).session->setLastErrorStack(keel::move(stack));
}
void EngineAccess::setPendingThrowCause(Engine &e, const Value &cause)
{
    engineImpl(e).session->state().pendingThrowCause = cause;
}
Value EngineAccess::takePendingThrowCause(Engine &e)
{
    auto &ses = engineImpl(e).session->state();
    Value out = keel::move(ses.pendingThrowCause);
    ses.pendingThrowCause = Value();
    return out;
}
const UserFunction *EngineAccess::lookupUserFunction(Engine &e, keel::StringRef name, const Environment *env)
{
    return engineImpl(e).mfiles->lookupUserFunction(name, env);
}
void EngineAccess::registerCallbackBuiltin(Engine &e, keel::StringRef name, keel::Arc<CallbackBuiltin> cb)
{
    engineImpl(e).funcs->registerCallbackBuiltin(name, keel::move(cb));
}
Compiler *EngineAccess::compilerPtr(Engine &e) noexcept { return engineImpl(e).compiler.get(); }
const CodeRegistry *EngineAccess::codeRegistryPtr(const Engine &e) noexcept { return engineImpl(e).codeReg.get(); }

} // namespace numkit
