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
class CodeRegistry;
class Compiler;
class VM;
class VmHost;
struct CallbackBuiltin;
struct BytecodeChunk;
struct FunctionRegistryState;
struct ClassRegistryState;
struct MFileResolverState;
struct SessionState;
struct DebugRuntimeState;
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

    struct TreeFusionMatch {
        keel::i32 planId = -1;
        keel::Array<const ASTNode *> operands;
    };
    using TreeFusionMatchFn = keel::Function<keel::Optional<TreeFusionMatch>(const ASTNode *)>;
    using TreeFusionExecFn  = keel::Function<bool(keel::usize planId, const Value *operands,
                                                  keel::usize nOperands, Value &out,
                                                  keel::Allocator *mr)>;
    void setTreeFusion(TreeFusionMatchFn matchFn, TreeFusionExecFn execFn);
    keel::Optional<TreeFusionMatch> tryMatchTreeFusion(const ASTNode *node) const;
    bool execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                        Value &out, keel::Allocator *mr) const;

    using TieredJitHook = keel::Function<bool(Engine &engine, keel::StringRef funcName, keel::StringRef sourceText, keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs)>;
    using TieredJitFastHook = keel::Function<bool(Engine &engine, keel::StringRef funcName, keel::StringRef sourceText, keel::u64 sourceFp, keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs)>;
    void setTieredJitHook(TieredJitHook hook) {
        tieredJitHook_ = keel::move(hook);
        tieredJitFastHook_ = {};
    }
    void setTieredJitFastHook(TieredJitFastHook hook) {
        tieredJitFastHook_ = keel::move(hook);
        tieredJitHook_ = {};
    }
    const TieredJitHook &tieredJitHook() const noexcept { return tieredJitHook_; }
    const TieredJitFastHook &tieredJitFastHook() const noexcept { return tieredJitFastHook_; }
    bool hasTieredJitHook() const noexcept {
        return static_cast<bool>(tieredJitFastHook_) || static_cast<bool>(tieredJitHook_);
    }

    DisplayFormat displayFormat() const noexcept;
    void setDisplayFormat(DisplayFormat fmt) noexcept;

    using ClearScreenFunc = keel::Function<void()>;
    void setClearScreenFunc(ClearScreenFunc f);
    ClearScreenFunc swapClearScreenFunc(ClearScreenFunc f);
    void clearScreen() override;

    using OutputFunc = keel::Function<void(keel::StringRef)>;
    void setOutputFunc(OutputFunc f);
    OutputFunc swapOutputFunc(OutputFunc f);
    const OutputFunc &outputFunc() const { return outputFunc_; }

    using InputProvider = keel::Function<keel::String()>;
    void setInputProvider(InputProvider p) { inputProvider_ = keel::move(p); }
    const InputProvider &inputProvider() const { return inputProvider_; }

    void setMaxRecursionDepth(keel::i32 depth);
    keel::i32 maxRecursionDepth() const noexcept { return maxRecursionDepth_; }
    void setMaxMemoryBytes(keel::usize maxBytes) noexcept;
    [[nodiscard]] keel::usize maxMemoryBytes() const noexcept; [[nodiscard]] keel::usize memoryUsageBytes() const noexcept;

    void setExecutionTimeoutMs(keel::u64 timeoutMs) noexcept { timeoutMs_.store(timeoutMs, keel::MemoryOrder::Release); }
    [[nodiscard]] keel::u64 executionTimeoutMs() const noexcept { return timeoutMs_.load(keel::MemoryOrder::Acquire); }

    bool pauseEnabled() const noexcept; void setPauseEnabled(bool on) noexcept;

    void requestCancel() noexcept { cancelRequested_.store(true, keel::MemoryOrder::Release); }
    void clearCancel() noexcept { cancelRequested_.store(false, keel::MemoryOrder::Release); }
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

    FsContext *fsContextMutPtr() noexcept override { return &fsCtx_; }
    void syncEnv(Environment *env) override;
    void forEachEnvVar(Environment *env, keel::FunctionRef<void(keel::StringRef, const Value &)> fn) const override;
    const Value *getEnvVar(Environment *env, keel::StringRef name) const override;
    void setEnvVar(Environment *env, keel::StringRef name, Value val) override;
    void registerHelpTopic(keel::StringRef category, keel::StringRef title, bool isToolbox, keel::ArrayRef<HelpItem> items) override;
    const SessionState *sessionState() const noexcept { return session_.get(); }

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

    const keel::String &cwd() const { return fsCtx_.cwd(); }
    void setCwd(keel::StringRef p);
    using ResolvedPath = FsContext::ResolvedPath;
    ResolvedPath resolvePath(keel::StringRef userPath) const override;
    FsContext &fsContext() noexcept { return fsCtx_; }
    const FsContext &fsContext() const noexcept { return fsCtx_; }
    const FsContext *fsContextPtr() const noexcept override { return &fsCtx_; }

    EngineAttachment *findAttachment(keel::StringRef key) noexcept;
    const EngineAttachment *findAttachment(keel::StringRef key) const noexcept;
    EngineAttachment &setAttachment(keel::StringRef key, keel::UniquePtr<EngineAttachment> att);
    void notifyAttachmentsClearAll();
    bool queryAttachmentHasProperty(const Value &obj, keel::StringRef propName, bool &handledOut) const;
    bool notifyAttachmentsDeleteObject(const Value &obj);

    sys::RngContext &rng() noexcept override { return rng_; }
    const sys::RngContext &rng() const noexcept { return rng_; }

    using OpenFile = FsContext::OpenFile;
    keel::i32 openFile(keel::StringRef userPath, keel::StringRef mode) { return fsCtx_.openFile(userPath, mode); }
    bool closeFile(keel::i32 fid);
    void closeAllFiles();
    OpenFile *findFile(keel::i32 fid) { return fsCtx_.findFile(fid); }
    keel::Array<keel::i32> openFileIds() const { return fsCtx_.openFileIds(); }
    const keel::String &lastFopenError() const { return fsCtx_.lastFopenError(); }

private:
    friend class Compiler;
    friend class VmHost;
    friend class DebugSession;
    friend class ReactiveSession;
    friend struct EngineAccess;

    struct ResolvedCallable {
        enum class Kind : keel::u8 { None, UserFunc, External, ClassCtor };
        Kind kind = Kind::None;
        const UserFunction *userFunc = nullptr;
        const ExternalFunc *extFunc = nullptr;
        const BuiltinClass *builtinClass = nullptr;
    };
    struct ResolvedHandle {
        enum class Kind : keel::u8 { None, CompiledChunk, UserFunc, External, ClassCtor };
        Kind kind = Kind::None;
        const BytecodeChunk *chunk = nullptr;
        const UserFunction *userFunc = nullptr;
        const ExternalFunc *extFunc = nullptr;
        const BuiltinClass *builtinClass = nullptr;
    };

    Value callMtimesTransposed(const Value &a, keel::u8 trA, const Value &b, keel::u8 trB, keel::Allocator *mr) const;
    Value callMtimesAccumulate(Value &acc, bool isAdd, const Value &a, keel::u8 trA, const Value &b, keel::u8 trB, keel::Allocator *mr) const;
    void registerCallbackBuiltin(keel::StringRef name, keel::Arc<CallbackBuiltin> cb);
    CallbackBuiltin *callbackBuiltin(keel::StringRef name) const;
    void registerClassDef(const ASTNode *classdef, keel::StringRef qualifiedName = "");
    void registerClassDefFrom(const ASTNode *classdef, keel::StringRef qualifiedName, keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile);
    void clearClassDefs();
    keel::Array<Value> invokeClassMethod(const UserFunction &uf, keel::ArrayRef<Value> args, keel::usize nout);
    Value invokeClassCtor(const UserFunction &ctor, const Value &seed, keel::ArrayRef<Value> args);
    const BytecodeChunk *ensureClassMethodChunk(const UserFunction &uf);
    void enforceMethodAccess(keel::StringRef className, keel::StringRef method);
    const UserFunction *classGetter(keel::StringRef className, keel::StringRef prop) const;
    const UserFunction *classSetter(keel::StringRef className, keel::StringRef prop) const;
    void enforcePropGetAccess(keel::StringRef className, keel::StringRef prop);
    void enforcePropSetAccess(keel::StringRef className, keel::StringRef prop);
    const BytecodeChunk *resolveBinaryOpChunk(keel::StringRef op, const Value &lhs, const Value &rhs, keel::String &ownerClassOut);
    const BytecodeChunk *resolveUnaryOpChunk(keel::StringRef op, const Value &operand, keel::String &ownerClassOut);
    const BytecodeChunk *resolveSubsrefChunk(const Value &self, keel::ArrayRef<Value> idx, keel::String &ownerClassOut, keel::Array<Value> &argsOut);
    const BytecodeChunk *resolveSubsasgnChunk(const Value &self, keel::ArrayRef<Value> idxAndVal, keel::String &ownerClassOut, keel::Array<Value> &argsOut);
    Value superConstruct(keel::StringRef base, const Value &seed, keel::ArrayRef<Value> args);
    keel::Array<Value> superMethod(keel::StringRef base, keel::StringRef method, keel::ArrayRef<Value> args, keel::usize nout);
    bool classCtxAllows(keel::StringRef declClass, bool privateOnly) const;
    bool classCtxInCtorOf(keel::StringRef declClass) const;
    Value constructChecked(const BuiltinClass *cls, keel::ArrayRef<Value> args, CallContext &ctx);
    Value makeDefaultInstance(keel::StringRef className);
    const UserFunction *classCtor(keel::StringRef className) const;
    void enforceCtorAccess(keel::StringRef className);
    void displayObject(keel::StringRef name, const Value &obj);
    bool tryObjectBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs, Environment *env, Value &out);
    bool tryObjectUnaryOp(keel::StringRef op, const Value &operand, Environment *env, Value &out);
    bool prepareObjectArrayStore(Value &dst, const Value &rhs) const;
    void objectStoreSlice(Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim, const Value &val, Environment *env);
    bool tryObjectSubsasgn(Value &self, keel::ArrayRef<Value> idxAndVal, Environment *env);
    bool shouldBypassCustomSubs(keel::StringRef className) const;
    void pushBuiltinBypass() noexcept;
    void popBuiltinBypass() noexcept;
    const BytecodeChunk *resolveSubsStructChunk(const Value &self, const Value &S, bool isAssign,
                                                const Value &rhsVal, keel::String &ownerClassOut,
                                                keel::Array<Value> &argsOut);
    keel::Array<Value> evalSubsrefChain(const Value &obj, const Value &S, keel::usize nout,
                                        bool bypassCustom, Environment *env);
    Value evalSubsasgnChain(Value obj, const Value &S, const Value &rhsVal,
                            bool bypassCustom, Environment *env);
    keel::usize evalNumArgsFromSubscript(const Value &obj, const Value &S, const Value &ctxArg,
                                         bool bypassCustom, Environment *env);
    Value objectPropGet(const Value &obj, keel::StringRef name, Environment *env);
    void objectPropSet(Value &objSlot, keel::StringRef name, const Value &rhs, Environment *env);
    void objectElemPropSet(Value &objSlot, keel::usize linearIdx, keel::StringRef name, const Value &rhs, Environment *env);
    bool tryObjectSubscriptAssign(keel::ArrayRef<Value> idxArgs, const Value &rhs, Environment *env, Value &out);
    bool isVarDeclCommand(keel::StringRef cmdName) const;
    void extractVarDeclCommandNames(keel::StringRef cmdName, keel::ArrayRef<keel::StringRef> args, keel::Array<keel::String> &outNames) const;
    Value evalStatement(ASTNode *stmt, keel::Arc<const keel::String> src); Value runAstInScope_(ASTNode *ast, const keel::Arc<const keel::String> &src, Environment *scope);
    void rewriteVarHeadedCommands(ASTNode *root);
    const keel::Array<CallStackFrame> &lastErrorStack() const;
    void setLastErrorStack(keel::Array<CallStackFrame> stack);
    keel::Array<CallStackFrame> takeLastErrorStack();
    void clearLastErrorStack();
    void recordLastError(keel::StringRef msg, keel::StringRef id, keel::ArrayRef<CallStackFrame> stack);
    void reinstallBuiltinSources();
    const UserFunction *lookupUserFunction(keel::StringRef name, const Environment *env);
    keel::Arc<UserFunction> lookupUserFunctionArc(keel::StringRef name, const Environment *env);
    const UserFunction *lookupUserFunctionLocal(keel::StringRef name) const;
    keel::Arc<UserFunction> lookupUserFunctionLocalArc(keel::StringRef name) const;
    ResolvedCallable resolveCallable(keel::StringRef name, const Environment *env, const keel::HashMap<keel::String, keel::String> *fileSubfuncs = nullptr);
    ResolvedHandle resolveFuncHandle(keel::StringRef name, const Environment *env, const keel::HashMap<keel::String, keel::String> *fileSubfuncs = nullptr, bool includeCompiled = true);
    void clearUserFunctions();
    void adoptUserFunction(keel::StringRef name, UserFunction uf, bool scriptScope = false);
    void reloadEvictedClassBases_(keel::ArrayRef<keel::String> bases);
    void beginScript(const ASTNode *ast, keel::Arc<const keel::String> sourceCode = nullptr);
    void endScript();
    void promoteScriptLocalsToWorkspace();
    ExecStatus debugResume(DebugAction action);
    void syncFrameToEnv(Environment *env);
    void syncEnvRemovalsToFrame(Environment *env);
    const keel::Arc<keel::HashMap<keel::String, Value>> &persistentBucketPtr(keel::StringRef funcName);
    keel::HashMap<keel::String, Value> &persistentBucket(keel::StringRef funcName);
    void clearPersistentForFunc(keel::StringRef funcName);
    void clearAllPersistent();
    bool isPropAccessorActive(keel::StringRef accessorName) const;
    void pushPropAccessor(keel::StringRef accessorName);
    void popPropAccessor();
    void captureScriptOrigin(UserFunction &uf) const;
    void markClearAll();
    void resetClearAllFlag();
    keel::u64 callCacheEpoch() const noexcept;
    void bumpCallCacheEpoch() noexcept;
    bool inScriptScope() const;

    void adoptBuiltinMSource_(keel::StringRef src);
    void adoptBuiltinClassSource_(keel::StringRef src);
    keel::StringRef currentClassCtx_() const;
    bool registerFunctionImpl_(keel::StringRef fullName, keel::StringRef leafName, ExternalFunc func, bool ignoreDuplicate = false);
    bool hasDirectExternalFunction(keel::StringRef name) const;
    void putUserFunction(keel::String key, keel::Arc<UserFunction> uf);
    void putScriptLocalUserFunction(keel::String key, keel::Arc<UserFunction> uf);
    void registerClassDefImpl_(const ASTNode *cd, keel::StringRef qualifiedName, bool originKnown, keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile);
    void unregisterClassDef(keel::StringRef name);
    void dropFileClassCtorExternal_(keel::StringRef name);
    void reregisterDerivedClasses(keel::StringRef base);
    void evictUserFunction_(keel::StringRef name);
    keel::UniquePtr<ASTNode> parseCode_(keel::StringRef code);
    const UserFunction *resolveMFile_(keel::StringRef name);
    const UserFunction *resolvePrivateMFile_(keel::StringRef name);
    const UserFunction *resolveAtFolderClass_(keel::StringRef name);
    Value constructLegacyObject_(const Value &s, keel::StringRef className);
    Value evalConstExpr(const ASTNode *expr);
    void deleteSingleHandleState_(const keel::Arc<ObjectState> &st);
    void teardownAllHandleStates_();
    void writeThroughScopeVar_(Environment *env, keel::StringRef name, const Value &val);
    void syncScopeClearAll_(Environment *env);
    keel::Array<Value> invokeUserFunction_(const UserFunction &uf, keel::ArrayRef<Value> args, keel::usize nout, bool isCtor = false, const Value *ctorSeed = nullptr);
    void syncVMToWorkspace();
    void syncVMToScope(Environment *scope);
    Value runOneChunk(const ASTNode *ast, keel::Arc<const keel::String> src);
    Value evalBaseImpl_(keel::StringRef code, bool suppressTopLevelDisplay, keel::String *outFileEntry);
    Value evalScopeImpl_(keel::StringRef code, Environment *scope, bool suppressTopLevelDisplay, keel::String *outFileEntry);
    EvalResult evalSafeImpl_(keel::StringRef code, bool asFile, bool suppressEntryDisplay);

    struct QuotaOwner { keel::QuotaAllocator *ptr = nullptr; ~QuotaOwner() noexcept; } quotaOwner_;
    keel::Allocator *mr_;
    keel::Arc<Environment> globalsEnv_;
    keel::UniquePtr<Environment> constantsEnv_;
    keel::UniquePtr<Environment> workspaceEnv_;
    MtimesTransposedFn mtimesTransposedFn_ = nullptr;
    MtimesAccumulateFn mtimesAccumulateFn_ = nullptr;
    keel::UniquePtr<FunctionRegistryState> funcReg_;
    keel::UniquePtr<ClassRegistryState> classReg_;
    keel::UniquePtr<MFileResolverState> mFileReg_;
    keel::UniquePtr<SessionState> session_;
    OutputFunc outputFunc_;
    InputProvider inputProvider_;
    TieredJitHook tieredJitHook_;
    TieredJitFastHook tieredJitFastHook_;
    TreeFusionMatchFn treeFusionMatchFn_;
    TreeFusionExecFn treeFusionExecFn_;
    keel::HashMap<keel::String, keel::UniquePtr<EngineAttachment>> attachments_;
    keel::UniquePtr<PluginLoader> pluginLoader_;
    keel::UniquePtr<DebugRuntimeState> debug_;
    FsContext fsCtx_;
    sys::RngContext rng_;
    keel::Atomic<keel::i32> anonNameCounter_{0};
    keel::UniquePtr<CodeRegistry> codeReg_;
    keel::UniquePtr<Compiler> compiler_;
    keel::UniquePtr<VM> vm_;
    keel::i32 maxRecursionDepth_ = 500;
    keel::Atomic<bool> cancelRequested_{false};
    keel::Atomic<keel::u64> timeoutMs_{0};
    mutable keel::u64 deadlineNs_ = 0;
    mutable keel::u32 timeoutCheckTick_ = 0;
    keel::u32 evalEntryDepth_ = 0;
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
