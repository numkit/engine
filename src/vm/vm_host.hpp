// src/vm/vm_host.hpp
//
// Hermetic Engine <-> VM host bridge.
// Allocator, code registry, epoch, and CallContext live directly on VmHost
// without exposing Engine's header to src/vm/; cold Engine forwarders live in
// src/engine/vm_host.cpp.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "common/user_function.hpp"
#include "common/code_registry.hpp"
#include <numkit/engine/fusion_rule.hpp>
#include <numkit/engine/types.hpp>
#include <numkit/sys/plugin.hpp>
#include <numkit/value/text_format.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class DebugHook;
class Engine;
class Environment;
struct CallbackBuiltin;

struct VmResolvedCallable
{
    enum class Kind : keel::u8 { None, UserFunc, External, ClassCtor };
    Kind kind = Kind::None;
    const UserFunction *userFunc = nullptr;
    const ExternalFunc *extFunc = nullptr;
    const BuiltinClass *builtinClass = nullptr;
};

struct VmResolvedHandle
{
    enum class Kind : keel::u8 { None, CompiledChunk, UserFunc, External, ClassCtor };
    Kind kind = Kind::None;
    const BytecodeChunk *chunk = nullptr;
    const UserFunction *userFunc = nullptr;
    const ExternalFunc *extFunc = nullptr;
    const BuiltinClass *builtinClass = nullptr;
};

class VmHost
{
public:
    VmHost(Engine &engine, const CodeRegistry &codeReg) noexcept;

    // ── Allocator, cancellation, and compiled-code registry ─────────────
    keel::Allocator *allocator() const noexcept { return alloc_; }
    void checkCancelled() const;
    keel::i32 maxRecursionDepth() const noexcept;
    const CodeRegistry &code() const noexcept { return code_; }
    keel::u64 callCacheEpoch() const noexcept { return code_.epoch(); }

    // ── Execution environments & reserved names ─────────────────────────
    Environment &workspaceEnv() const;
    Environment &constantsEnv() const;
    bool isReservedName(keel::StringRef name) const;
    Environment &globalsEnv() const;
    const keel::Arc<Environment> &globalsEnvPtr() const;
    keel::HashMap<keel::String, Value> &persistentBucket(keel::StringRef funcName);
    const keel::Arc<keel::HashMap<keel::String, Value>> &persistentBucketPtr(keel::StringRef funcName);

    // ── Handle lifecycle / finalizers ───────────────────────────────────
    bool hasPendingFinalizers() const noexcept;
    void drainUnreferencedFinalizers();

    // ── Fusion, JIT, and debugger hooks ─────────────────────────────────
    bool fusionEnabled() const;
    const keel::Array<FusionRule> &fusionRules() const;
    bool execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                        Value &out, keel::Allocator *mr) const;
    void noteFusionHit();

    bool hasTieredJitHook() const noexcept;
    bool hasTieredJitSlowHook() const noexcept;
    bool invokeTieredJit(keel::StringRef funcName, keel::StringRef sourceText,
                         keel::u64 sourceFp, keel::ArrayRef<Value> args,
                         keel::usize nargout, keel::MutArrayRef<Value> outs) const;
    bool invokeTieredJitTransposed(keel::StringRef funcName, keel::StringRef sourceText,
                                   keel::ArrayRef<Value> args, keel::usize nargout,
                                   keel::MutArrayRef<Value> outs) const;
    DebugHook *debugHook() const noexcept;

    // ── Callable, external, and function-handle resolution ──────────────
    const BuiltinClass *findClass(keel::StringRef name) const;
    const ExternalFunc *findExternal(keel::StringRef name, const Environment *env = nullptr) const;
    bool hasExternalFunction(keel::StringRef name) const;
    bool hasFunction(keel::StringRef name) const;
    keel::String formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const;

    CallbackBuiltin *callbackBuiltin(keel::StringRef name) const;
    const UserFunction *lookupUserFunction(keel::StringRef name, const Environment *env) const;
    const UserFunction *lookupUserFunctionLocal(keel::StringRef name) const;
    VmResolvedCallable resolveCallable(keel::StringRef name, const Environment *env,
                                       const keel::HashMap<keel::String, keel::String> *fileSubfuncs = nullptr) const;
    VmResolvedHandle resolveFuncHandle(keel::StringRef name, const Environment *env,
                                       const keel::HashMap<keel::String, keel::String> *fileSubfuncs = nullptr,
                                       bool includeCompiled = true) const;

    // ── Operator / GEMM dispatch ────────────────────────────────────────
    sys::BinaryOpFn findBinaryOpFn(keel::StringRef op) const noexcept;
    sys::UnaryOpFn findUnaryOpFn(keel::StringRef op) const noexcept;
    Value callMtimesTransposed(const Value &a, keel::u8 trA, const Value &b, keel::u8 trB,
                               keel::Allocator *mr) const;
    Value callMtimesAccumulate(Value &acc, bool isAdd, const Value &a, keel::u8 trA,
                               const Value &b, keel::u8 trB, keel::Allocator *mr) const;

    // ── Class / Object / Overload bridge ────────────────────────────────
    bool tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                          Value &out, Environment *env) const;
    const UserFunction *classCtor(keel::StringRef className) const;
    const UserFunction *classGetter(keel::StringRef className, keel::StringRef prop) const;
    const UserFunction *classSetter(keel::StringRef className, keel::StringRef prop) const;
    void enforceCtorAccess(keel::StringRef className) const;
    void enforceMethodAccess(keel::StringRef className, keel::StringRef method) const;
    void enforcePropGetAccess(keel::StringRef className, keel::StringRef prop) const;
    void enforcePropSetAccess(keel::StringRef className, keel::StringRef prop) const;
    const BytecodeChunk *ensureClassMethodChunk(const UserFunction &uf) const;
    keel::Arc<BytecodeChunk> ensureUnfusedChunkForDebug(const BytecodeChunk &chunk) const;
    bool isScriptMFile(keel::StringRef name, const Environment *env, keel::String *outLeafName = nullptr) const;
    keel::Arc<BytecodeChunk> compileNestedScriptMFile(keel::StringRef name,
                                                      Environment *callerScope,
                                                      const keel::HashMap<keel::String, Value> *callerVars,
                                                      keel::String &outLeafName,
                                                      bool &outOpenedScriptScope) const;
    keel::Arc<BytecodeChunk> compileRunScriptFile(keel::StringRef userPath,
                                                  Environment *callerScope,
                                                  const keel::HashMap<keel::String, Value> *callerVars,
                                                  bool &outNotScript,
                                                  bool &outOpenedScriptScope) const;
    Value constructChecked(const BuiltinClass *cls, keel::ArrayRef<Value> args, CallContext &ctx) const;
    Value makeDefaultInstance(keel::StringRef className) const;
    Value superConstruct(keel::StringRef base, const Value &seed, keel::ArrayRef<Value> args) const;
    keel::Array<Value> superMethod(keel::StringRef base, keel::StringRef method,
                                   keel::ArrayRef<Value> args, keel::usize nout) const;
    bool shouldBypassCustomSubs(keel::StringRef className) const;
    bool tryObjectSubsasgn(Value &self, keel::ArrayRef<Value> idxAndVal, Environment *env) const;
    bool tryObjectSubscriptAssign(keel::ArrayRef<Value> idxArgs, const Value &rhs,
                                  Environment *env, Value &out) const;
    bool tryObjectBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs,
                           Environment *env, Value &out) const;
    bool tryObjectUnaryOp(keel::StringRef op, const Value &operand,
                          Environment *env, Value &out) const;
    const BytecodeChunk *resolveBinaryOpChunk(keel::StringRef op, const Value &lhs, const Value &rhs,
                                              keel::String &ownerClassOut) const;
    const BytecodeChunk *resolveUnaryOpChunk(keel::StringRef op, const Value &operand,
                                             keel::String &ownerClassOut) const;
    const BytecodeChunk *resolveSubsrefChunk(const Value &self, keel::ArrayRef<Value> idx,
                                             keel::String &ownerClassOut, keel::Array<Value> &argsOut) const;
    const BytecodeChunk *resolveSubsasgnChunk(const Value &self, keel::ArrayRef<Value> idxAndVal,
                                              keel::String &ownerClassOut, keel::Array<Value> &argsOut) const;
    const BytecodeChunk *resolveSubsStructChunk(const Value &self, const Value &S, bool isAssign,
                                                const Value &rhsVal, keel::String &ownerClassOut,
                                                keel::Array<Value> &argsOut) const;
    keel::Array<Value> evalSubsrefChain(const Value &obj, const Value &S, keel::usize nout,
                                        bool bypassCustom, Environment *env) const;
    Value evalSubsasgnChain(Value obj, const Value &S, const Value &rhsVal,
                            bool bypassCustom, Environment *env) const;
    Value objectPropGet(const Value &obj, keel::StringRef name, Environment *env) const;
    void objectPropSet(Value &objSlot, keel::StringRef name, const Value &rhs, Environment *env) const;
    void objectElemPropSet(Value &objSlot, keel::usize linearIdx, keel::StringRef name,
                           const Value &rhs, Environment *env) const;
    bool prepareObjectArrayStore(Value &dst, const Value &rhs) const;
    void objectStoreSlice(Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim,
                          const Value &val, Environment *env) const;
    void displayObject(keel::StringRef name, const Value &obj) const;

    // ── Script origin, display/output, and error state ──────────────────
    keel::usize scriptOriginDepth() const;
    const keel::String *currentScriptOrigin() const;
    const keel::String *currentScriptDir() const;
    const keel::String *currentScriptFile() const;
    void pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile);
    void truncateScriptOrigins(keel::usize depth);
    void beginScriptScope() const;
    void endScriptScope() const;

    DisplayFormat displayFormat() const noexcept;
    void outputText(keel::StringRef s);

    Value lastError() const;
    void setLastError(const Value &errStruct);
    const keel::Array<CallStackFrame> &lastErrorStack() const;
    void setLastErrorStack(keel::Array<CallStackFrame> stack) const;
    keel::Array<CallStackFrame> takeLastErrorStack() const;
    void recordLastError(keel::StringRef msg, keel::StringRef id, keel::ArrayRef<CallStackFrame> stack) const;
    Value takePendingThrowCause() const;

    // Zero-overhead CallContext & callback-adapter helpers (no Engine header required).
    PluginContext *pluginContext() const noexcept { return pluginCtx_; }
    CallContext makeCallContext(Environment *env) const noexcept { return CallContext{pluginCtx_, env}; }
    Engine &engineForCallback() const noexcept { return eng_; }

private:
    Engine &eng_;
    PluginContext *pluginCtx_;
    keel::Allocator *alloc_;
    const CodeRegistry &code_;
};

} // namespace numkit
