// src/vm/vm_host.hpp
//
// Hermetic Engine <-> VM host bridge.
// Hot-path queries forwarding to Engine public methods or CodeRegistry remain
// zero-overhead inline; private Engine internals delegate through src/engine/vm_host.cpp.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "engine/code_registry.hpp"
#include <numkit/core/engine.hpp>
#include <numkit/core/types.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class DebugController;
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
    VmHost(Engine &engine, const CodeRegistry &codeReg) noexcept
        : eng_(engine)
        , code_(codeReg)
    {}

    // ── Allocator, cancellation, and compiled-code registry ─────────────
    keel::Allocator *allocator() const noexcept { return eng_.allocator(); }
    void checkCancelled() const { eng_.checkCancelled(); }
    keel::i32 maxRecursionDepth() const noexcept { return eng_.maxRecursionDepth(); }
    const CodeRegistry &code() const noexcept { return code_; }
    keel::u64 callCacheEpoch() const noexcept { return eng_.callCacheEpoch(); }

    // ── Execution environments & reserved names ─────────────────────────
    Environment &workspaceEnv() const { return eng_.workspaceEnv(); }
    Environment &constantsEnv() const { return eng_.constantsEnv(); }
    bool isReservedName(keel::StringRef name) const { return eng_.isReservedName(name); }
    Environment &globalsEnv() const;
    const keel::Arc<Environment> &globalsEnvPtr() const;
    keel::HashMap<keel::String, Value> &persistentBucket(keel::StringRef funcName);
    const keel::Arc<keel::HashMap<keel::String, Value>> &persistentBucketPtr(keel::StringRef funcName);

    // ── Handle lifecycle / finalizers ───────────────────────────────────
    bool hasPendingFinalizers() const noexcept { return eng_.hasPendingFinalizers(); }
    void drainUnreferencedFinalizers() { eng_.drainUnreferencedFinalizers(); }

    // ── Fusion, JIT, and debugger hooks ─────────────────────────────────
    bool fusionEnabled() const { return eng_.fusionEnabled(); }
    const keel::Array<FusionRule> &fusionRules() const { return eng_.fusionRules(); }
    bool execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                        Value &out, keel::Allocator *mr) const
    {
        return eng_.execTreeFusion(planId, operands, nOperands, out, mr);
    }
    void noteFusionHit() { eng_.noteFusionHit(); }

    bool hasTieredJitHook() const noexcept { return eng_.hasTieredJitHook(); }
    const Engine::TieredJitFastHook &tieredJitFastHook() const noexcept { return eng_.tieredJitFastHook(); }
    const Engine::TieredJitHook &tieredJitHook() const noexcept { return eng_.tieredJitHook(); }
    DebugController *debugController() const noexcept;

    // ── Callable, external, and function-handle resolution ──────────────
    const BuiltinClass *findClass(keel::StringRef name) const { return eng_.findClass(name); }
    const ExternalFunc *findExternal(keel::StringRef name, const Environment *env = nullptr) const
    {
        return eng_.findExternal(name, env);
    }
    bool hasExternalFunction(keel::StringRef name) const { return eng_.hasExternalFunction(name); }
    bool hasFunction(keel::StringRef name) const { return eng_.hasFunction(name); }
    keel::String formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const
    {
        return eng_.formatUndefinedFunctionError(funcName, baseMsg);
    }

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
                          Value &out, Environment *env) const
    {
        return eng_.tryObjectSubsref(self, args, nargout, out, env);
    }
    const UserFunction *classCtor(keel::StringRef className) const;
    const UserFunction *classGetter(keel::StringRef className, keel::StringRef prop) const;
    const UserFunction *classSetter(keel::StringRef className, keel::StringRef prop) const;
    void enforceCtorAccess(keel::StringRef className) const;
    void enforceMethodAccess(keel::StringRef className, keel::StringRef method) const;
    void enforcePropGetAccess(keel::StringRef className, keel::StringRef prop) const;
    void enforcePropSetAccess(keel::StringRef className, keel::StringRef prop) const;
    const BytecodeChunk *ensureClassMethodChunk(const UserFunction &uf) const;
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
    keel::usize scriptOriginDepth() const { return eng_.scriptOriginDepth(); }
    const keel::String *currentScriptOrigin() const { return eng_.currentScriptOrigin(); }
    const keel::String *currentScriptDir() const { return eng_.currentScriptDir(); }
    const keel::String *currentScriptFile() const { return eng_.currentScriptFile(); }
    void pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile)
    {
        eng_.pushScriptOrigin(fsName, scriptDir, scriptFile);
    }
    void truncateScriptOrigins(keel::usize depth) { eng_.truncateScriptOrigins(depth); }

    DisplayFormat displayFormat() const noexcept { return eng_.displayFormat(); }
    void outputText(keel::StringRef s) { eng_.outputText(s); }

    Value lastError() const { return eng_.lastError(); }
    void setLastError(const Value &errStruct) { eng_.setLastError(errStruct); }
    const keel::Array<CallStackFrame> &lastErrorStack() const;
    void setLastErrorStack(keel::Array<CallStackFrame> stack) const;
    keel::Array<CallStackFrame> takeLastErrorStack() const;
    void recordLastError(keel::StringRef msg, keel::StringRef id, keel::ArrayRef<CallStackFrame> stack) const;
    Value takePendingThrowCause() const;

    // Callback-adapter escape hatch (CallContext & TieredJitHook signatures expose Engine&).
    Engine &engineForCallback() const noexcept { return eng_; }

private:
    Engine &eng_;
    const CodeRegistry &code_;
};

} // namespace numkit
