// src/engine/session_context.hpp
//
// Pure language-agnostic Engine session state and coordinator: workspaces,
// search path, diagnostics/warnings/errors, I/O callbacks, VFS/FsContext, RNG,
// fusion/JIT hooks, attachments, buffered builtin sources, and cancellation.
#pragma once

#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/core.h>
#include <keel/function.h>
#include <keel/function_ref.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/types.hpp>
#include <numkit/sys/fs_context.hpp>
#include <numkit/sys/host_hooks.hpp>
#include <numkit/sys/plugin.hpp>
#include <numkit/sys/rng_context.hpp>
#include <numkit/sys/system_provider.hpp>
#include <numkit/value/text_format.hpp>
#include <numkit/value/value.hpp>
#include <numkit/engine/spi/debug_hook.hpp>

namespace numkit {

class Engine;
class EngineAttachment;
class Environment;
class PluginLoader;
struct EngineImpl;

struct DynamicHelpItem
{
    keel::String name;
    keel::String signature;
    keel::String summary;
};

struct DynamicHelpTopic
{
    keel::String category;
    keel::String title;
    bool isToolbox = false;
    keel::Array<DynamicHelpItem> items;
};

struct SessionState
{
    keel::String lastWarnMsg;
    keel::String lastWarnId;
    bool warnAllOff = false;
    keel::HashMap<keel::String, bool> warnStates;
    keel::HashMap<keel::String, keel::String> envOverlay;
    keel::HashMap<keel::String, Value> userConstants;
    keel::HashMap<keel::String, PluginContext::VarDeclExtractor> varDeclCommands;
    keel::Array<DynamicHelpTopic> dynamicHelpTopics;
    keel::Function<bool(Engine &, keel::StringRef)> lazyHelpResolver;
    bool resolvingLazyHelp = false;
    keel::Array<keel::String> searchPath;
    keel::Array<keel::String> builtinModuleSources;
    keel::Array<keel::String> builtinClassSources;
    keel::HashMap<keel::String, keel::Arc<sys::PausableLoopPlanner>> pausableLoops;
    TimePoint ticBase{};
    bool ticCalled = false;
    bool clearAllCalled = false;
    bool pauseEnabled = true;
    keel::Array<CallStackFrame> lastErrorStack;
    Value lastErrorStruct;
    Value pendingThrowCause;
    bool fusionEnabled = true;
    keel::usize fusionHits = 0;
    DisplayFormat displayFormat{};
    keel::Function<void()> clearScreenFunc;
    sys::MatFileInspectFn matFileInspector = nullptr;
    keel::HashMap<keel::String, sys::BinaryOpFn> binaryOpFns;
    keel::HashMap<keel::String, sys::UnaryOpFn> unaryOpFns;
};

class SessionContext
{
public:
    using OutputFunc = keel::Function<void(keel::StringRef)>;
    using ClearScreenFunc = keel::Function<void()>;
    using InputProvider = keel::Function<keel::String()>;
    using TieredJitHook = keel::Function<bool(Engine &, keel::StringRef, keel::StringRef,
                                              keel::ArrayRef<Value>, keel::usize,
                                              keel::MutArrayRef<Value>)>;
    using TieredJitFastHook = keel::Function<bool(Engine &, keel::StringRef, keel::StringRef,
                                                  keel::u64, keel::ArrayRef<Value>,
                                                  keel::usize, keel::MutArrayRef<Value>)>;

    explicit SessionContext(EngineImpl &eng);
    ~SessionContext();

    Environment &workspaceEnv() noexcept { return *workspaceEnv_; }
    const Environment &workspaceEnv() const noexcept { return *workspaceEnv_; }
    Environment &constantsEnv() noexcept { return *constantsEnv_; }
    const Environment &constantsEnv() const noexcept { return *constantsEnv_; }
    Environment &globalsEnv() noexcept { return *globalsEnv_; }
    const keel::Arc<Environment> &globalsEnvArc() const noexcept { return globalsEnv_; }

    SessionState &state() noexcept { return state_; }
    const SessionState &state() const noexcept { return state_; }

    void setVariable(keel::StringRef name, Value val);
    Value *getVariable(keel::StringRef name);
    bool removeVariable(keel::StringRef name);
    keel::Array<keel::String> workspaceVarNames(bool includeGlobals = false) const;

    void reinstallConstants();
    void registerConstant(keel::StringRef name, Value val);
    bool isReservedName(keel::StringRef name) const;

    void addPath(keel::StringRef dir);
    void rmPath(keel::StringRef dir);
    const keel::Array<keel::String> &path() const noexcept { return state_.searchPath; }

    void bufferBuiltinModuleSource(keel::StringRef src);
    void bufferBuiltinClassSource(keel::StringRef src);

    void registerBinaryOpFn(keel::StringRef op, sys::BinaryOpFn fn);
    void registerUnaryOpFn(keel::StringRef op, sys::UnaryOpFn fn);
    void registerGemmFastPaths(sys::MtimesTransposedFn transFn, sys::MtimesAccumulateFn accFn);
    Value callMtimesTransposed(const Value &a, keel::u8 trA, const Value &b, keel::u8 trB,
                               keel::Allocator *mr) const;
    Value callMtimesAccumulate(Value &acc, bool isAdd, const Value &a, keel::u8 trA,
                               const Value &b, keel::u8 trB, keel::Allocator *mr) const;
    void registerPausableLoop(keel::StringRef name, sys::PausableLoopPlanner planner);
    void registerMatFileInspector(sys::MatFileInspectFn fn);
    sys::MatFileInspectFn matFileInspector() const noexcept;

    void registerVarDeclCommand(keel::StringRef cmdName, PluginContext::VarDeclExtractor fn);
    bool isVarDeclCommand(keel::StringRef cmdName) const;
    void extractVarDeclCommandNames(keel::StringRef cmdName,
                                    keel::ArrayRef<keel::StringRef> args,
                                    keel::Array<keel::String> &outNames) const;

    void registerHelpTopic(keel::StringRef category, keel::StringRef title,
                           bool isToolbox, keel::ArrayRef<PluginContext::HelpItem> items);
    void setLazyHelpResolver(keel::Function<bool(Engine &, keel::StringRef)> fn);
    bool tryResolveLazyHelp(Engine &eng, keel::StringRef query);

    void setEnvVar(keel::StringRef name, keel::StringRef val);
    keel::String getEnvVar(keel::StringRef name) const;

    void setLastWarn(keel::StringRef msg, keel::StringRef id = {});
    const keel::String &lastWarnMsg() const noexcept { return state_.lastWarnMsg; }
    const keel::String &lastWarnId() const noexcept { return state_.lastWarnId; }

    void setTicTimer(TimePoint tp);
    TimePoint ticTimer() const noexcept { return state_.ticBase; }
    bool ticWasCalled() const noexcept { return state_.ticCalled; }

    void markClearAll() noexcept { state_.clearAllCalled = true; }
    void resetClearAllFlag() noexcept { state_.clearAllCalled = false; }

    const keel::Array<CallStackFrame> &lastErrorStack() const noexcept { return state_.lastErrorStack; }
    void setLastErrorStack(keel::Array<CallStackFrame> stack);
    keel::Array<CallStackFrame> takeLastErrorStack();
    void clearLastErrorStack() { state_.lastErrorStack.clear(); }
    void setLastError(const Value &errStruct);
    void resetLastError() { state_.lastErrorStruct = Value(); }
    Value lastError() const;
    void recordLastError(keel::StringRef msg, keel::StringRef id, keel::ArrayRef<CallStackFrame> stack);

    void setFusion(bool on) noexcept { state_.fusionEnabled = on; }
    bool fusionEnabled() const noexcept;
    void noteFusionHit() noexcept { ++state_.fusionHits; }
    keel::usize fusionHits() const noexcept;
    void resetFusionHits() noexcept;

    void setTieredJitHook(TieredJitHook hook);
    void setTieredJitFastHook(TieredJitFastHook hook);
    const TieredJitHook &tieredJitHook() const noexcept { return tieredJitHook_; }
    const TieredJitFastHook &tieredJitFastHook() const noexcept { return tieredJitFastHook_; }
    bool hasTieredJitHook() const noexcept;

    DisplayFormat displayFormat() const noexcept { return state_.displayFormat; }
    void setDisplayFormat(DisplayFormat fmt) noexcept { state_.displayFormat = fmt; }
    void setClearScreenFunc(ClearScreenFunc f);
    ClearScreenFunc swapClearScreenFunc(ClearScreenFunc f);
    void clearScreen();
    void setDrawnowHook(sys::DrawnowHookFn f);
    sys::DrawnowHookFn swapDrawnowHook(sys::DrawnowHookFn f);
    void notifyDrawnow(sys::DrawnowMode mode, bool allowCallbacks = true);
    void setIdleSliceHook(sys::IdleSliceHookFn f);
    sys::IdleSliceHookFn swapIdleSliceHook(sys::IdleSliceHookFn f);
    void notifyIdleSlice();
    void setCancelPollHook(sys::CancelPollHookFn f);
    sys::CancelPollHookFn swapCancelPollHook(sys::CancelPollHookFn f);
    void setOutputFunc(OutputFunc f);
    OutputFunc swapOutputFunc(OutputFunc f);
    const OutputFunc &outputFunc() const noexcept { return outputFunc_; }
    void outputText(keel::StringRef s);
    void setInputProvider(InputProvider p) { inputProvider_ = keel::move(p); }
    const InputProvider &inputProvider() const noexcept { return inputProvider_; }

    void setMaxRecursionDepth(keel::i32 depth);
    keel::i32 maxRecursionDepth() const noexcept { return maxRecursionDepth_; }
    bool pauseEnabled() const noexcept { return state_.pauseEnabled; }
    void setPauseEnabled(bool on) noexcept { state_.pauseEnabled = on; }
    void setExecutionTimeoutMs(keel::u64 timeoutMs) noexcept { timeoutMs_.store(timeoutMs, keel::MemoryOrder::Release); }
    keel::u64 executionTimeoutMs() const noexcept { return timeoutMs_.load(keel::MemoryOrder::Acquire); }
    void requestCancel() noexcept { cancelRequested_.store(true, keel::MemoryOrder::Release); }
    void clearCancel() noexcept;
    [[nodiscard]] bool isCancelRequested() const noexcept;
    void checkCancelled() const;
    void checkCancelledNow() const;
    [[nodiscard]] bool pollCancelIfDue(bool forceTimeCheck) const noexcept;

    void registerVirtualFS(keel::UniquePtr<VirtualFS> fs);
    VirtualFS *findVirtualFS(keel::StringRef name) const;
    void pushScriptOrigin(keel::StringRef fsName);
    void pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir);
    void pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile);
    void popScriptOrigin();
    const keel::String *currentScriptOrigin() const;
    const keel::String *currentScriptDir() const;
    const keel::String *currentScriptFile() const;
    keel::usize scriptOriginDepth() const { return fsCtx_.scriptOriginDepth(); }
    void truncateScriptOrigins(keel::usize depth) { fsCtx_.truncateScriptOrigins(depth); }
    void setCwd(keel::StringRef p);
    FsContext::ResolvedPath resolvePath(keel::StringRef userPath) const;
    bool closeFile(keel::i32 fid);
    void closeAllFiles();

    FsContext &fsContext() noexcept { return fsCtx_; }
    const FsContext &fsContext() const noexcept { return fsCtx_; }
    void setSystemProvider(keel::UniquePtr<sys::SystemProvider> p) noexcept { sysProvider_ = keel::move(p); }
    sys::SystemProvider *systemProviderPtr() const noexcept { return sysProvider_.get(); }
    sys::RngContext &rng() noexcept { return rng_; }
    const sys::RngContext &rng() const noexcept { return rng_; }
    PluginLoader &pluginLoader() noexcept { return *pluginLoader_; }
    const PluginLoader &pluginLoader() const noexcept { return *pluginLoader_; }

    EngineAttachment *findAttachment(keel::StringRef key) noexcept;
    const EngineAttachment *findAttachment(keel::StringRef key) const noexcept;
    EngineAttachment &setAttachment(keel::StringRef key, keel::UniquePtr<EngineAttachment> att);
    void notifyAttachmentsClearAll();
    bool queryAttachmentHasProperty(const Value &obj, keel::StringRef propName, bool &handledOut) const;
    bool notifyAttachmentsDeleteObject(const Value &obj);

    BreakpointManager &breakpoints() noexcept { return breakpoints_; }
    const BreakpointManager &breakpoints() const noexcept { return breakpoints_; }
    bool stopOnError() const noexcept { return stopOnError_; }
    void setStopOnError(bool on) noexcept { stopOnError_ = on; }
    DebugHook *debugHook() const noexcept { return debugHook_; }
    void setDebugHook(DebugHook *hook) noexcept { debugHook_ = hook; }

    EngineImpl &eng_;
    keel::Arc<Environment> globalsEnv_;
    keel::UniquePtr<Environment> constantsEnv_;
    keel::UniquePtr<Environment> workspaceEnv_;
    sys::MtimesTransposedFn mtimesTransposedFn_ = nullptr;
    sys::MtimesAccumulateFn mtimesAccumulateFn_ = nullptr;
    SessionState state_;
    OutputFunc outputFunc_;
    InputProvider inputProvider_;
    sys::DrawnowHookFn drawnowHook_;
    sys::IdleSliceHookFn idleSliceHook_;
    sys::CancelPollHookFn cancelPollHook_;
    TieredJitHook tieredJitHook_;
    TieredJitFastHook tieredJitFastHook_;
    keel::HashMap<keel::String, keel::UniquePtr<EngineAttachment>> attachments_;
    keel::UniquePtr<PluginLoader> pluginLoader_;
    BreakpointManager breakpoints_;
    DebugHook *debugHook_ = nullptr;
    bool stopOnError_ = false;
    FsContext fsCtx_;
    keel::UniquePtr<sys::SystemProvider> sysProvider_;
    sys::RngContext rng_;
    keel::Atomic<keel::i32> anonNameCounter_{0};
    keel::i32 maxRecursionDepth_ = 500;
    mutable keel::Atomic<bool> cancelRequested_{false};
    mutable keel::u64 lastCancelPollNs_ = 0u;
    mutable keel::u32 cancelPollTick_ = 0u;
    keel::Atomic<keel::u64> timeoutMs_{0};
    mutable keel::u64 deadlineNs_ = 0;
    mutable keel::u32 timeoutCheckTick_ = 0;
    keel::u32 evalEntryDepth_ = 0;
};

} // namespace numkit
