// src/engine/engine.cpp
#include <keel/algo.h>
#include <keel/allocators.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/env.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/number.h>
#include <keel/ref.h>
#include <keel/small_array.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/time.h>
#include <keel/utf8.h>

#include "compiler/compiler.hpp"
#include "debug/debugger.hpp"
#include "engine/code_registry.hpp"
#include "engine/compile_host.hpp"
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/engine_attachment.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/sys/env.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

Engine::QuotaOwner::~QuotaOwner() noexcept
{
    if (ptr) {
        ptr->release_owner();
        ptr = nullptr;
    }
}

Engine::Engine() : Engine(keel::default_caching_allocator()) {}

Engine::Engine(keel::Allocator *mr)
    : quotaOwner_{keel::QuotaAllocator::create(mr ? mr : keel::default_caching_allocator())}
    , mr_(quotaOwner_.ptr->allocator())
    , funcReg_(keel::make_unique<FunctionRegistryState>())
    , classReg_(keel::make_unique<ClassRegistryState>())
    , mFileReg_(keel::make_unique<MFileResolverState>())
    , session_(keel::make_unique<SessionState>())
    , debug_(keel::make_unique<DebugRuntimeState>())
{
    numkit::installOomHandler();
    globalsEnv_ = keel::make_arc<Environment>();
    constantsEnv_ = keel::make_unique<Environment>(nullptr, globalsEnv_.get());
    workspaceEnv_ = keel::make_unique<Environment>(constantsEnv_.get(), globalsEnv_.get());
    codeReg_ = keel::make_unique<CodeRegistry>();
    compileHost_ = keel::make_unique<EngineCompileHost>(*this, *codeReg_);
    compiler_ = keel::make_unique<Compiler>(*compileHost_);
    vm_ = keel::make_unique<VM>(*this, *codeReg_);
    pluginLoader_ = keel::make_unique<PluginLoader>(*this);

    reinstallConstants();
    registerVirtualFS(keel::make_unique<NativeFS>());

    if (auto fe = keel::env_get("NUMKIT_FUSE"))
        session_->fusionEnabled = (fe->as_ref() != "0");

    keel::String nm = numkit::envGet("NUMKIT_MODE");
    if (nm.empty())
        nm = numkit::envGet("NUMKIT_NAMESPACE_MODE");
    if (nm.as_ref() == "isolated" || nm.as_ref() == "namespaced" || nm.as_ref() == "strict")
        funcReg_->namespaceMode = NamespaceMode::Isolated;
}

Engine::~Engine()
{
    closeAllFiles();
    if (workspaceEnv_)
        workspaceEnv_->clearAll();
    if (funcReg_)
        clearAllPersistent();
    teardownAllHandleStates_();

    vm_.reset();
    compiler_.reset();
    compileHost_.reset();
    codeReg_.reset();
    debug_.reset();
    workspaceEnv_.reset();
    constantsEnv_.reset();
    globalsEnv_.reset();
    if (session_) {
        session_->userConstants.clear();
        session_->fusionRules.clear();
        session_->binaryOpFns.clear();
        session_->unaryOpFns.clear();
    }
    if (funcReg_) {
        funcReg_->scriptLocalUserFuncs.clear();
        funcReg_->savedScriptLocalUserFuncs.clear();
        funcReg_->userFuncs.clear();
        funcReg_->callbackBuiltins.clear();
        funcReg_->externalFuncs.clear();
        funcReg_->shortNameIndex.clear();
    }
    if (classReg_) {
        classReg_->classDefAst.clear();
        classReg_->classDefs.clear();
        classReg_->classes.clear();
    }
    session_.reset();
    mFileReg_.reset();
    classReg_.reset();
    funcReg_.reset();
    pluginLoader_.reset();
    attachments_.clear();
}

Environment &Engine::workspaceEnv()
{
    return *workspaceEnv_;
}

Environment &Engine::constantsEnv()
{
    return *constantsEnv_;
}

Environment &Engine::globalsEnv()
{
    return *globalsEnv_;
}

EngineAttachment *Engine::findAttachment(keel::StringRef key) noexcept
{
    if (auto *p = attachments_.get(key))
        return p->get();
    return nullptr;
}

const EngineAttachment *Engine::findAttachment(keel::StringRef key) const noexcept
{
    if (const auto *p = attachments_.get(key))
        return p->get();
    return nullptr;
}

EngineAttachment &Engine::setAttachment(keel::StringRef key, keel::UniquePtr<EngineAttachment> att)
{
    EngineAttachment *raw = att.get();
    attachments_.get_or_insert(keel::String::from(key)) = keel::move(att);
    return *raw;
}

void Engine::notifyAttachmentsClearAll()
{
    for (auto kv : attachments_) {
        if (kv.value) kv.value->onClearAll();
    }
}

bool Engine::queryAttachmentHasProperty(const Value &obj, keel::StringRef propName, bool &handledOut) const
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

bool Engine::notifyAttachmentsDeleteObject(const Value &obj)
{
    for (auto kv : attachments_) {
        if (kv.value && kv.value->deleteObjectHandles(obj))
            return true;
    }
    return false;
}

void Engine::setNamespaceMode(NamespaceMode mode) noexcept
{
    funcReg_->namespaceMode = mode;
    bumpCallCacheEpoch();
}

NamespaceMode Engine::namespaceMode() const noexcept
{
    return funcReg_->namespaceMode;
}

const keel::Array<keel::String> &Engine::namespaces() const
{
    return funcReg_->namespaceOrder;
}

const keel::HashMap<keel::String, keel::SmallArray<keel::String, 2>> &Engine::shortNameIndex() const
{
    return funcReg_->shortNameIndex;
}

bool Engine::hasDirectExternalFunction(keel::StringRef name) const
{
    return funcReg_->externalFuncs.contains(name);
}

void Engine::putUserFunction(keel::String key, keel::Arc<UserFunction> uf)
{
    funcReg_->userFuncs.put(keel::move(key), keel::move(uf));
}

void Engine::putScriptLocalUserFunction(keel::String key, keel::Arc<UserFunction> uf)
{
    funcReg_->scriptLocalUserFuncs.put(keel::move(key), keel::move(uf));
}

bool Engine::inScriptScope() const
{
    return !funcReg_->savedScriptLocalUserFuncs.empty();
}

keel::u64 Engine::callCacheEpoch() const noexcept
{
    return codeReg_ ? codeReg_->epoch() : 1u;
}

void Engine::bumpCallCacheEpoch() noexcept
{
    if (codeReg_)
        codeReg_->bumpEpoch();
}

const keel::Arc<keel::HashMap<keel::String, Value>> &Engine::persistentBucketPtr(keel::StringRef funcName)
{
    if (auto *existing = funcReg_->persistentStore.get(funcName)) {
        if (!*existing)
            *existing = keel::make_arc<keel::HashMap<keel::String, Value>>();
        return *existing;
    }
    auto res = funcReg_->persistentStore.try_insert(
        keel::String::from(funcName),
        keel::make_arc<keel::HashMap<keel::String, Value>>());
    return *res.value;
}

keel::HashMap<keel::String, Value> &Engine::persistentBucket(keel::StringRef funcName)
{
    return *persistentBucketPtr(funcName);
}

void Engine::clearAllPersistent()
{
    for (auto [k, b] : funcReg_->persistentStore)
        if (b)
            b->clear();
}

const keel::Array<CallStackFrame> &Engine::lastErrorStack() const
{
    return session_->lastErrorStack;
}

void Engine::setLastErrorStack(keel::Array<CallStackFrame> stack)
{
    session_->lastErrorStack = keel::move(stack);
}

keel::Array<CallStackFrame> Engine::takeLastErrorStack()
{
    return keel::exchange(session_->lastErrorStack, {});
}

void Engine::clearLastErrorStack()
{
    session_->lastErrorStack.clear();
}

void Engine::resetLastError()
{
    session_->lastErrorStruct = Value();
}

void Engine::addFusionRule(FusionRule rule)
{
    session_->fusionRules.push_back(keel::move(rule));
}

const keel::Array<FusionRule> &Engine::fusionRules() const
{
    return session_->fusionRules;
}

void Engine::setFusion(bool on)
{
    session_->fusionEnabled = on;
}

bool Engine::fusionEnabled() const
{
    return session_->fusionEnabled
        && (!session_->fusionRules.empty() || static_cast<bool>(treeFusionMatchFn_));
}

void Engine::setTreeFusion(TreeFusionMatchFn matchFn, TreeFusionExecFn execFn)
{
    treeFusionMatchFn_ = keel::move(matchFn);
    treeFusionExecFn_  = keel::move(execFn);
}

keel::Optional<Engine::TreeFusionMatch> Engine::tryMatchTreeFusion(const ASTNode *node) const
{
    if (!treeFusionMatchFn_)
        return keel::kNullOpt;
    return treeFusionMatchFn_(node);
}

bool Engine::execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                            Value &out, keel::Allocator *mr) const
{
    if (!treeFusionExecFn_)
        return false;
    return treeFusionExecFn_(planId, operands, nOperands, out, mr);
}

void Engine::noteFusionHit()
{
    ++session_->fusionHits;
}

keel::usize Engine::fusionHits() const
{
    return session_->fusionHits;
}

void Engine::resetFusionHits()
{
    session_->fusionHits = 0;
}

void Engine::setTicTimer(TimePoint tp)
{
    session_->ticBase = tp;
    session_->ticCalled = true;
}

TimePoint Engine::ticTimer() const
{
    return session_->ticBase;
}

bool Engine::ticWasCalled() const
{
    return session_->ticCalled;
}

void Engine::setMaxMemoryBytes(keel::usize maxBytes) noexcept
{
    if (quotaOwner_.ptr)
        quotaOwner_.ptr->set_max_bytes(maxBytes);
}

keel::usize Engine::maxMemoryBytes() const noexcept
{
    return quotaOwner_.ptr ? quotaOwner_.ptr->max_bytes() : 0;
}

keel::usize Engine::memoryUsageBytes() const noexcept
{
    return quotaOwner_.ptr ? quotaOwner_.ptr->used_bytes() : 0;
}

bool Engine::pauseEnabled() const noexcept
{
    return session_ ? session_->pauseEnabled : true;
}

void Engine::setPauseEnabled(bool on) noexcept
{
    if (session_)
        session_->pauseEnabled = on;
}

bool Engine::isCancelRequested() const noexcept
{
    if (cancelRequested_.load(keel::MemoryOrder::Acquire))
        return true;
    if (deadlineNs_ != 0 && ((++timeoutCheckTick_ & 63u) == 0u))
        return keel::monotonic_ns() >= deadlineNs_;
    return false;
}

void Engine::checkCancelled() const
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

void Engine::checkCancelledNow() const
{
    if (cancelRequested_.load(keel::MemoryOrder::Acquire)) [[unlikely]]
        throw Error("Execution interrupted", 0, 0, "", "", "numkit:interrupted");
    if (deadlineNs_ != 0 && keel::monotonic_ns() >= deadlineNs_) [[unlikely]] {
        throw Error("Execution timed out.", 0, 0, "", "",
                    "numkit:ExecutionTimeout", keel::ErrorCode::TimedOut);
    }
}

void Engine::setLastWarn(keel::StringRef msg, keel::StringRef id)
{
    session_->lastWarnMsg.assign(msg);
    session_->lastWarnId.assign(id);
}

const keel::String &Engine::lastWarnMsg() const noexcept
{
    return session_->lastWarnMsg;
}

const keel::String &Engine::lastWarnId() const noexcept
{
    return session_->lastWarnId;
}

void Engine::setEnvVar(keel::StringRef name, keel::StringRef val)
{
    session_->envOverlay.put(keel::String::from(name), keel::String::from(val));
}

void Engine::markClearAll()
{
    session_->clearAllCalled = true;
}

void Engine::resetClearAllFlag()
{
    session_->clearAllCalled = false;
}

const keel::Array<keel::String> &Engine::path() const
{
    return mFileReg_->mPath;
}

void Engine::pushPropAccessor(keel::StringRef accessorName)
{
    classReg_->activePropAccessors.push_back(keel::String::from(accessorName));
}

void Engine::popPropAccessor()
{
    if (!classReg_->activePropAccessors.empty())
        classReg_->activePropAccessors.pop_back();
}

void Engine::setCwd(keel::StringRef p)
{
    const bool changed = (fsCtx_.cwd() != p);
    fsCtx_.setCwd(p);
    if (changed) {
        rehashMFiles();
    } else {
        mFileReg_->mFileMissCache.clear();
        bumpCallCacheEpoch();
    }
}

bool Engine::closeFile(keel::i32 fid)
{
    mFileReg_->mFileMissCache.clear();
    bumpCallCacheEpoch();
    return fsCtx_.closeFile(fid);
}

void Engine::closeAllFiles()
{
    if (mFileReg_)
        mFileReg_->mFileMissCache.clear();
    bumpCallCacheEpoch();
    fsCtx_.closeAllFiles();
}

void Engine::reinstallConstants()
{
    constantsEnv_->set("pi", Value::scalar(keel::kPi, mr_));
    constantsEnv_->set("i", Value::complexScalar(0.0, 1.0, mr_));
    constantsEnv_->set("j", Value::complexScalar(0.0, 1.0, mr_));

    for (auto [name, val] : session_->userConstants)
        constantsEnv_->set(name, val);
}

void Engine::registerConstant(keel::StringRef name, Value val)
{
    session_->userConstants.put(keel::String::from(name), val);
    constantsEnv_->set(name, keel::move(val));
}

bool Engine::isReservedName(keel::StringRef name) const
{
    return isBuiltinName(name) || session_->userConstants.contains(name);
}

} // namespace numkit
