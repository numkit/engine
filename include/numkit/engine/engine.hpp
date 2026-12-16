// include/numkit/engine/engine.hpp
#pragma once

#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/core.h>
#include <keel/function.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/small_array.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/ast.hpp>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/fusion_rule.hpp>
#include <numkit/engine/types.hpp>
#include <numkit/sys/env.hpp>
#include <numkit/sys/host_hooks.hpp>
#include <numkit/sys/plugin.hpp>
#include <numkit/sys/rng_context.hpp>
#include <numkit/sys/vfs.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/text_format.hpp>
#include <numkit/value/value.hpp>

namespace keel { class QuotaAllocator; }

namespace numkit {

class Environment;
class EngineAttachment;
class PluginLoader;
struct BytecodeChunk;
struct EngineImpl;
struct SessionState;
struct EngineAccess;

enum class NamespaceMode { Standard, Isolated };

class Engine : public PluginContext
{
public:
    Engine();
    explicit Engine(keel::Allocator *mr);
    ~Engine() override;

    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;
    Engine(Engine &&) = delete;
    Engine &operator=(Engine &&) = delete;

    keel::Allocator *allocator() const noexcept override { return mr_; }

    void registerBinaryOpFn(keel::StringRef op, BinaryOpFn fn) override;
    void registerUnaryOpFn(keel::StringRef op, UnaryOpFn fn) override;
    void registerGemmFastPaths(MtimesTransposedFn transFn, MtimesAccumulateFn accFn) override;
    void registerPausableLoop(keel::StringRef name, sys::PausableLoopPlanner planner) override;
    void registerMatFileInspector(sys::MatFileInspectFn fn) override;
    sys::MatFileInspectFn matFileInspector() const noexcept override;

    void registerFunction(keel::StringRef name, BuiltinFn fn) override;
    void registerFunction(keel::StringRef ns, keel::StringRef name, BuiltinFn fn) override;
    void registerFunctionArity(keel::StringRef ns, keel::StringRef name, keel::i32 maxOut) override;
    void registerFunctionArity(keel::StringRef name, keel::i32 maxOut) override;
    using PluginContext::registerFunctions;
    bool registerFunctionIfAbsent(keel::StringRef name, BuiltinFn fn);
    bool registerFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, BuiltinFn fn);
    void registerHostCallback(keel::StringRef ns, keel::StringRef name, HostCallbackFn fn, OpaqueFnPtr targetFn, void *userData) override;

    void registerDynamicFunction(keel::StringRef name, ExternalFunc func);
    void registerDynamicFunction(keel::StringRef ns, keel::StringRef name, ExternalFunc func);
    bool registerDynamicFunctionIfAbsent(keel::StringRef name, ExternalFunc func);
    bool registerDynamicFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, ExternalFunc func);

    void registerClass(BuiltinClass cls) override;
    bool registerClassIfAbsent(BuiltinClass cls);
    const BuiltinClass *findClass(keel::StringRef name) const override;

    void registerBuiltinMSource(keel::StringRef src) override;
    void registerBuiltinClassSource(keel::StringRef src) override;
    void registerEventAndLegacyBuiltins();

    void deleteHandleObject(const Value &obj);
    Value isValidHandleObject(const Value &obj) const;
    keel::usize collectHandleCycles();
    bool hasPendingFinalizers() const noexcept;
    void drainUnreferencedFinalizers();

    keel::String formatObjectDisplay(keel::StringRef name, const Value &obj) const;
    Value applyBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs);
    Value applyUnaryOp(keel::StringRef op, const Value &operand);
    bool tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout, Value &out, Environment *env);

    void registerVarDeclCommand(keel::StringRef cmdName, PluginContext::VarDeclExtractor fn) override;

    void setNamespaceMode(NamespaceMode mode) noexcept;
    NamespaceMode namespaceMode() const noexcept;
    void markPluginNamespace(keel::StringRef topNs, bool isolated = false);
    bool isPluginNamespace(keel::StringRef topNs) const;
    bool isIsolatedPluginNamespace(keel::StringRef topNs) const;
    keel::String formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const;
    const keel::Array<keel::String> &namespaces() const;
    const keel::HashMap<keel::String, keel::SmallArray<keel::String, 2>> &shortNameIndex() const;

    const ExternalFunc *findExternal(keel::StringRef name, const Environment *env = nullptr) const override;
    keel::String bareNameSource(keel::StringRef name) const;
    bool isKnownLeafName(keel::StringRef name) const;

    void setVariable(keel::StringRef name, Value val);
    Value *getVariable(keel::StringRef name);
    bool removeVariable(keel::StringRef name);
    keel::Array<keel::String> workspaceVarNames(bool includeGlobals = false) const;

    Value eval(keel::StringRef code, bool suppressTopLevelDisplay = false);
    Value eval(keel::StringRef code, Environment *scope, bool suppressTopLevelDisplay = false);
    Value evalFileSource(keel::StringRef code, Environment *scope = nullptr, bool suppressEntryDisplay = false);
    void evalMulti(keel::StringRef code, Environment *scope, keel::usize nargout, keel::MutArrayRef<Value> outs, bool suppressTopLevelDisplay = false);
    struct EvalResult {
        Value value; bool ok = true; bool debugStop = false;
        keel::String errorMessage; keel::String errorId;
        keel::i32 errorLine = 0; keel::i32 errorCol = 0;
        keel::String errorFunc; keel::String errorFile; keel::String errorContext;
        keel::Array<CallStackFrame> errorStack;
    };
    EvalResult evalSafe(keel::StringRef code);
    EvalResult evalFileSourceSafe(keel::StringRef code, bool suppressEntryDisplay = false);

    keel::Array<CallStackFrame> captureCallStack() const;
    void setLastError(const Value &errStruct);
    void resetLastError();
    Value lastError() const;

    void addFusionRule(FusionRule rule);
    const keel::Array<FusionRule> &fusionRules() const;
    void setFusion(bool on);
    bool fusionEnabled() const;
    void noteFusionHit();
    keel::usize fusionHits() const;
    void resetFusionHits();

    using TreeFusionMatch = numkit::TreeFusionMatch;
    using TreeFusionMatchFn = numkit::TreeFusionMatchFn;
    using TreeFusionExecFn  = numkit::TreeFusionExecFn;
    void setTreeFusion(TreeFusionMatchFn matchFn, TreeFusionExecFn execFn);
    keel::Optional<TreeFusionMatch> tryMatchTreeFusion(const ASTNode *node) const;
    bool execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                        Value &out, keel::Allocator *mr) const;

    using TieredJitHook = keel::Function<bool(Engine &engine, keel::StringRef funcName, keel::StringRef sourceText, keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs)>;
    using TieredJitFastHook = keel::Function<bool(Engine &engine, keel::StringRef funcName, keel::StringRef sourceText, keel::u64 sourceFp, keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs)>;
    void setTieredJitHook(TieredJitHook hook);
    void setTieredJitFastHook(TieredJitFastHook hook);
    const TieredJitHook &tieredJitHook() const noexcept;
    const TieredJitFastHook &tieredJitFastHook() const noexcept;
    bool hasTieredJitHook() const noexcept;

    DisplayFormat displayFormat() const noexcept;
    void setDisplayFormat(DisplayFormat fmt) noexcept;

    using ClearScreenFunc = keel::Function<void()>;
    void setClearScreenFunc(ClearScreenFunc f);
    ClearScreenFunc swapClearScreenFunc(ClearScreenFunc f);
    void clearScreen() override;

    using OutputFunc = keel::Function<void(keel::StringRef)>;
    void setOutputFunc(OutputFunc f);
    OutputFunc swapOutputFunc(OutputFunc f);
    const OutputFunc &outputFunc() const;

    using InputProvider = keel::Function<keel::String()>;
    void setInputProvider(InputProvider p);
    const InputProvider &inputProvider() const;

    void setMaxRecursionDepth(keel::i32 depth);
    keel::i32 maxRecursionDepth() const noexcept;
    void setMaxMemoryBytes(keel::usize maxBytes) noexcept;
    [[nodiscard]] keel::usize maxMemoryBytes() const noexcept; [[nodiscard]] keel::usize memoryUsageBytes() const noexcept;

    void setExecutionTimeoutMs(keel::u64 timeoutMs) noexcept;
    [[nodiscard]] keel::u64 executionTimeoutMs() const noexcept;

    bool pauseEnabled() const noexcept; void setPauseEnabled(bool on) noexcept;

    void requestCancel() noexcept;
    void clearCancel() noexcept;
    [[nodiscard]] bool isCancelRequested() const noexcept override; void checkCancelled() const override; void checkCancelledNow() const;

    void outputText(keel::StringRef s) override;
    PluginLoader &pluginLoader();
    const PluginLoader &pluginLoader() const;

    Environment &workspaceEnv();
    Environment &constantsEnv();
    Environment &globalsEnv();

    bool hasFunction(keel::StringRef name) const;
    bool hasUserFunction(keel::StringRef name) const;
    bool hasExternalFunction(keel::StringRef name) const;
    bool hasCallableName(keel::StringRef name) const;

    Value callFunctionHandle(const Value &handle, keel::ArrayRef<Value> args, Environment *env = nullptr) override;
    keel::Array<Value> callFunctionHandleMulti(const Value &handle, keel::ArrayRef<Value> args, keel::usize nout, Environment *env = nullptr) override;
    bool isUserCodeHandle(const Value &handle) const;

    void addPath(keel::StringRef dir);
    void rmPath(keel::StringRef dir);
    const keel::Array<keel::String> &path() const;
    void rehashMFiles();
    void refreshStaleMFiles();

    void reinstallConstants();
    void registerConstant(keel::StringRef name, Value val);
    bool isReservedName(keel::StringRef name) const;

    Environment *callerEnv(keel::usize depth = 0u) const noexcept override;
    keel::i32 callerDepth() const;
    bool isInsideFunctionCall() const;
    void assignToCaller(keel::i32 n, keel::StringRef name, Value val) override;
    void assignInBase(keel::StringRef name, Value val);
    keel::String inputName(keel::i32 k);
    keel::String currentBuiltinArgName(keel::usize k) const;
    keel::i64 currentFunctionNargin() const;
    keel::i64 currentFunctionNargout() const;
    keel::i64 queryFunctionArity(const Value &target, bool isNargout);
    Value makeOnCleanup(const Value &task);

    void setTicTimer(TimePoint tp);
    TimePoint ticTimer() const;
    bool ticWasCalled() const;

    void setLastWarn(keel::StringRef msg, keel::StringRef id = {});
    const keel::String &lastWarnMsg() const noexcept;
    const keel::String &lastWarnId() const noexcept;

    void setEnvVar(keel::StringRef name, keel::StringRef val);
    keel::String getEnvVar(keel::StringRef name) const;

    FsContext *fsContextMutPtr() noexcept override;
    void syncEnv(Environment *env) override;
    void forEachEnvVar(Environment *env, keel::FunctionRef<void(keel::StringRef, const Value &)> fn) const override;
    const Value *getEnvVar(Environment *env, keel::StringRef name) const override;
    void setEnvVar(Environment *env, keel::StringRef name, Value val) override;
    void registerHelpTopic(keel::StringRef category, keel::StringRef title, bool isToolbox, keel::ArrayRef<HelpItem> items) override;
    const SessionState *sessionState() const noexcept;

    void registerVirtualFS(keel::UniquePtr<VirtualFS> fs);
    VirtualFS *findVirtualFS(keel::StringRef name) const;
    void pushScriptOrigin(keel::StringRef fsName);
    void pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir);
    void pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile);
    void popScriptOrigin();
    const keel::String *currentScriptOrigin() const;
    const keel::String *currentScriptDir() const;
    const keel::String *currentScriptFile() const;
    keel::usize scriptOriginDepth() const;
    void truncateScriptOrigins(keel::usize depth);

    const keel::String &cwd() const;
    void setCwd(keel::StringRef p);
    using ResolvedPath = FsContext::ResolvedPath;
    ResolvedPath resolvePath(keel::StringRef userPath) const override;
    FsContext &fsContext() noexcept;
    const FsContext &fsContext() const noexcept;
    const FsContext *fsContextPtr() const noexcept override;

    EngineAttachment *findAttachment(keel::StringRef key) noexcept;
    const EngineAttachment *findAttachment(keel::StringRef key) const noexcept;
    EngineAttachment &setAttachment(keel::StringRef key, keel::UniquePtr<EngineAttachment> att);
    void notifyAttachmentsClearAll();
    bool queryAttachmentHasProperty(const Value &obj, keel::StringRef propName, bool &handledOut) const;
    bool notifyAttachmentsDeleteObject(const Value &obj);

    sys::RngContext &rng() noexcept override;
    const sys::RngContext &rng() const noexcept;

    using OpenFile = FsContext::OpenFile;
    keel::i32 openFile(keel::StringRef userPath, keel::StringRef mode);
    bool closeFile(keel::i32 fid);
    void closeAllFiles();
    OpenFile *findFile(keel::i32 fid);
    keel::Array<keel::i32> openFileIds() const;
    const keel::String &lastFopenError() const;

    EngineImpl &impl() noexcept { return *impl_; }
    const EngineImpl &impl() const noexcept { return *impl_; }

private:
    keel::Allocator *mr_ = nullptr;
    keel::UniquePtr<EngineImpl> impl_;
};

inline Engine &coreEngine(CallContext &ctx) noexcept
{
    return static_cast<Engine &>(*ctx.engine);
}

inline Engine *coreEnginePtr(CallContext &ctx) noexcept
{
    return static_cast<Engine *>(ctx.engine);
}

void installLanguageRuntime(Engine &engine);

} // namespace numkit
