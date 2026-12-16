// src/engine/vm_host.cpp
#include "vm/vm_host.hpp"
#include "debug/debugger.hpp"
#include "engine/engine_internal.hpp"

namespace numkit {

VmHost::VmHost(Engine &engine, const CodeRegistry &codeReg) noexcept
    : eng_(engine)
    , pluginCtx_(&engine)
    , alloc_(engine.allocator())
    , code_(codeReg)
{}

void VmHost::checkCancelled() const
{
    eng_.checkCancelled();
}

keel::i32 VmHost::maxRecursionDepth() const noexcept
{
    return eng_.maxRecursionDepth();
}

Environment &VmHost::workspaceEnv() const
{
    return eng_.workspaceEnv();
}

Environment &VmHost::constantsEnv() const
{
    return eng_.constantsEnv();
}

bool VmHost::isReservedName(keel::StringRef name) const
{
    return eng_.isReservedName(name);
}

Environment &VmHost::globalsEnv() const
{
    return *eng_.globalsEnv_;
}

const keel::Arc<Environment> &VmHost::globalsEnvPtr() const
{
    return eng_.globalsEnv_;
}

keel::HashMap<keel::String, Value> &VmHost::persistentBucket(keel::StringRef funcName)
{
    return eng_.persistentBucket(funcName);
}

const keel::Arc<keel::HashMap<keel::String, Value>> &
VmHost::persistentBucketPtr(keel::StringRef funcName)
{
    return eng_.persistentBucketPtr(funcName);
}

DebugController *VmHost::debugController() const noexcept
{
    return eng_.debug_ ? eng_.debug_->controller.get() : nullptr;
}

bool VmHost::hasPendingFinalizers() const noexcept
{
    return eng_.hasPendingFinalizers();
}

void VmHost::drainUnreferencedFinalizers()
{
    eng_.drainUnreferencedFinalizers();
}

bool VmHost::fusionEnabled() const
{
    return eng_.fusionEnabled();
}

const keel::Array<FusionRule> &VmHost::fusionRules() const
{
    return eng_.fusionRules();
}

bool VmHost::execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                            Value &out, keel::Allocator *mr) const
{
    return eng_.execTreeFusion(planId, operands, nOperands, out, mr);
}

void VmHost::noteFusionHit()
{
    eng_.noteFusionHit();
}

bool VmHost::hasTieredJitHook() const noexcept
{
    return eng_.hasTieredJitHook();
}

bool VmHost::hasTieredJitSlowHook() const noexcept
{
    return static_cast<bool>(eng_.tieredJitHook());
}

bool VmHost::invokeTieredJit(keel::StringRef funcName, keel::StringRef sourceText,
                             keel::u64 sourceFp, keel::ArrayRef<Value> args,
                             keel::usize nargout, keel::MutArrayRef<Value> outs) const
{
    if (const auto &fast = eng_.tieredJitFastHook())
        return fast(eng_, funcName, sourceText, sourceFp, args, nargout, outs);
    if (const auto &slow = eng_.tieredJitHook())
        return slow(eng_, funcName, sourceText, args, nargout, outs);
    return false;
}

bool VmHost::invokeTieredJitTransposed(keel::StringRef funcName, keel::StringRef sourceText,
                                       keel::ArrayRef<Value> args, keel::usize nargout,
                                       keel::MutArrayRef<Value> outs) const
{
    const auto &slow = eng_.tieredJitHook();
    return slow ? slow(eng_, funcName, sourceText, args, nargout, outs) : false;
}

const BuiltinClass *VmHost::findClass(keel::StringRef name) const
{
    return eng_.findClass(name);
}

const ExternalFunc *VmHost::findExternal(keel::StringRef name, const Environment *env) const
{
    return eng_.findExternal(name, env);
}

bool VmHost::hasExternalFunction(keel::StringRef name) const
{
    return eng_.hasExternalFunction(name);
}

bool VmHost::hasFunction(keel::StringRef name) const
{
    return eng_.hasFunction(name);
}

keel::String VmHost::formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const
{
    return eng_.formatUndefinedFunctionError(funcName, baseMsg);
}

CallbackBuiltin *VmHost::callbackBuiltin(keel::StringRef name) const
{
    return eng_.callbackBuiltin(name);
}

const UserFunction *VmHost::lookupUserFunction(keel::StringRef name, const Environment *env) const
{
    return eng_.lookupUserFunction(name, env);
}

const UserFunction *VmHost::lookupUserFunctionLocal(keel::StringRef name) const
{
    return eng_.lookupUserFunctionLocal(name);
}

VmResolvedCallable VmHost::resolveCallable(
    keel::StringRef name, const Environment *env,
    const keel::HashMap<keel::String, keel::String> *fileSubfuncs) const
{
    const auto r = eng_.resolveCallable(name, env, fileSubfuncs);
    static_assert(keel::as<keel::u8>(Engine::ResolvedCallable::Kind::None) == 0u);
    return {
        static_cast<VmResolvedCallable::Kind>(r.kind),
        r.userFunc,
        r.extFunc,
        r.builtinClass,
    };
}

VmResolvedHandle VmHost::resolveFuncHandle(
    keel::StringRef name, const Environment *env,
    const keel::HashMap<keel::String, keel::String> *fileSubfuncs,
    bool includeCompiled) const
{
    const auto r = eng_.resolveFuncHandle(name, env, fileSubfuncs, includeCompiled);
    return {
        static_cast<VmResolvedHandle::Kind>(r.kind),
        r.chunk,
        r.userFunc,
        r.extFunc,
        r.builtinClass,
    };
}

sys::BinaryOpFn VmHost::findBinaryOpFn(keel::StringRef op) const noexcept
{
    if (!eng_.session_)
        return nullptr;
    if (const auto *fn = eng_.session_->binaryOpFns.get(op))
        return *fn;
    return nullptr;
}

sys::UnaryOpFn VmHost::findUnaryOpFn(keel::StringRef op) const noexcept
{
    if (!eng_.session_)
        return nullptr;
    if (const auto *fn = eng_.session_->unaryOpFns.get(op))
        return *fn;
    return nullptr;
}

Value VmHost::callMtimesTransposed(const Value &a, keel::u8 trA, const Value &b, keel::u8 trB,
                                   keel::Allocator *mr) const
{
    return eng_.callMtimesTransposed(a, trA, b, trB, mr);
}

Value VmHost::callMtimesAccumulate(Value &acc, bool isAdd, const Value &a, keel::u8 trA,
                                   const Value &b, keel::u8 trB, keel::Allocator *mr) const
{
    return eng_.callMtimesAccumulate(acc, isAdd, a, trA, b, trB, mr);
}

bool VmHost::tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                              Value &out, Environment *env) const
{
    return eng_.tryObjectSubsref(self, args, nargout, out, env);
}

const UserFunction *VmHost::classCtor(keel::StringRef className) const
{
    return eng_.classCtor(className);
}

const UserFunction *VmHost::classGetter(keel::StringRef className, keel::StringRef prop) const
{
    return eng_.classGetter(className, prop);
}

const UserFunction *VmHost::classSetter(keel::StringRef className, keel::StringRef prop) const
{
    return eng_.classSetter(className, prop);
}

void VmHost::enforceCtorAccess(keel::StringRef className) const
{
    eng_.enforceCtorAccess(className);
}

void VmHost::enforceMethodAccess(keel::StringRef className, keel::StringRef method) const
{
    eng_.enforceMethodAccess(className, method);
}

void VmHost::enforcePropGetAccess(keel::StringRef className, keel::StringRef prop) const
{
    eng_.enforcePropGetAccess(className, prop);
}

void VmHost::enforcePropSetAccess(keel::StringRef className, keel::StringRef prop) const
{
    eng_.enforcePropSetAccess(className, prop);
}

const BytecodeChunk *VmHost::ensureClassMethodChunk(const UserFunction &uf) const
{
    return eng_.ensureClassMethodChunk(uf);
}

Value VmHost::constructChecked(const BuiltinClass *cls, keel::ArrayRef<Value> args, CallContext &ctx) const
{
    return eng_.constructChecked(cls, args, ctx);
}

Value VmHost::makeDefaultInstance(keel::StringRef className) const
{
    return eng_.makeDefaultInstance(className);
}

Value VmHost::superConstruct(keel::StringRef base, const Value &seed, keel::ArrayRef<Value> args) const
{
    return eng_.superConstruct(base, seed, args);
}

keel::Array<Value> VmHost::superMethod(keel::StringRef base, keel::StringRef method,
                                       keel::ArrayRef<Value> args, keel::usize nout) const
{
    return eng_.superMethod(base, method, args, nout);
}

bool VmHost::shouldBypassCustomSubs(keel::StringRef className) const
{
    return eng_.shouldBypassCustomSubs(className);
}

bool VmHost::tryObjectSubsasgn(Value &self, keel::ArrayRef<Value> idxAndVal, Environment *env) const
{
    return eng_.tryObjectSubsasgn(self, idxAndVal, env);
}

bool VmHost::tryObjectSubscriptAssign(keel::ArrayRef<Value> idxArgs, const Value &rhs,
                                      Environment *env, Value &out) const
{
    return eng_.tryObjectSubscriptAssign(idxArgs, rhs, env, out);
}

bool VmHost::tryObjectBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs,
                               Environment *env, Value &out) const
{
    return eng_.tryObjectBinaryOp(op, lhs, rhs, env, out);
}

bool VmHost::tryObjectUnaryOp(keel::StringRef op, const Value &operand,
                              Environment *env, Value &out) const
{
    return eng_.tryObjectUnaryOp(op, operand, env, out);
}

const BytecodeChunk *VmHost::resolveBinaryOpChunk(keel::StringRef op, const Value &lhs,
                                                  const Value &rhs, keel::String &ownerClassOut) const
{
    return eng_.resolveBinaryOpChunk(op, lhs, rhs, ownerClassOut);
}

const BytecodeChunk *VmHost::resolveUnaryOpChunk(keel::StringRef op, const Value &operand,
                                                 keel::String &ownerClassOut) const
{
    return eng_.resolveUnaryOpChunk(op, operand, ownerClassOut);
}

const BytecodeChunk *VmHost::resolveSubsrefChunk(const Value &self, keel::ArrayRef<Value> idx,
                                                 keel::String &ownerClassOut,
                                                 keel::Array<Value> &argsOut) const
{
    return eng_.resolveSubsrefChunk(self, idx, ownerClassOut, argsOut);
}

const BytecodeChunk *VmHost::resolveSubsasgnChunk(const Value &self, keel::ArrayRef<Value> idxAndVal,
                                                  keel::String &ownerClassOut,
                                                  keel::Array<Value> &argsOut) const
{
    return eng_.resolveSubsasgnChunk(self, idxAndVal, ownerClassOut, argsOut);
}

const BytecodeChunk *VmHost::resolveSubsStructChunk(const Value &self, const Value &S, bool isAssign,
                                                    const Value &rhsVal, keel::String &ownerClassOut,
                                                    keel::Array<Value> &argsOut) const
{
    return eng_.resolveSubsStructChunk(self, S, isAssign, rhsVal, ownerClassOut, argsOut);
}

keel::Array<Value> VmHost::evalSubsrefChain(const Value &obj, const Value &S, keel::usize nout,
                                            bool bypassCustom, Environment *env) const
{
    return eng_.evalSubsrefChain(obj, S, nout, bypassCustom, env);
}

Value VmHost::evalSubsasgnChain(Value obj, const Value &S, const Value &rhsVal,
                                bool bypassCustom, Environment *env) const
{
    return eng_.evalSubsasgnChain(keel::move(obj), S, rhsVal, bypassCustom, env);
}

Value VmHost::objectPropGet(const Value &obj, keel::StringRef name, Environment *env) const
{
    return eng_.objectPropGet(obj, name, env);
}

void VmHost::objectPropSet(Value &objSlot, keel::StringRef name, const Value &rhs, Environment *env) const
{
    eng_.objectPropSet(objSlot, name, rhs, env);
}

void VmHost::objectElemPropSet(Value &objSlot, keel::usize linearIdx, keel::StringRef name,
                               const Value &rhs, Environment *env) const
{
    eng_.objectElemPropSet(objSlot, linearIdx, name, rhs, env);
}

bool VmHost::prepareObjectArrayStore(Value &dst, const Value &rhs) const
{
    return eng_.prepareObjectArrayStore(dst, rhs);
}

void VmHost::objectStoreSlice(Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim,
                              const Value &val, Environment *env) const
{
    eng_.objectStoreSlice(dst, perDim, val, env);
}

void VmHost::displayObject(keel::StringRef name, const Value &obj) const
{
    eng_.displayObject(name, obj);
}

keel::usize VmHost::scriptOriginDepth() const
{
    return eng_.scriptOriginDepth();
}

const keel::String *VmHost::currentScriptOrigin() const
{
    return eng_.currentScriptOrigin();
}

const keel::String *VmHost::currentScriptDir() const
{
    return eng_.currentScriptDir();
}

const keel::String *VmHost::currentScriptFile() const
{
    return eng_.currentScriptFile();
}

void VmHost::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile)
{
    eng_.pushScriptOrigin(fsName, scriptDir, scriptFile);
}

void VmHost::truncateScriptOrigins(keel::usize depth)
{
    eng_.truncateScriptOrigins(depth);
}

DisplayFormat VmHost::displayFormat() const noexcept
{
    return eng_.displayFormat();
}

void VmHost::outputText(keel::StringRef s)
{
    eng_.outputText(s);
}

Value VmHost::lastError() const
{
    return eng_.lastError();
}

void VmHost::setLastError(const Value &errStruct)
{
    eng_.setLastError(errStruct);
}

const keel::Array<CallStackFrame> &VmHost::lastErrorStack() const
{
    return eng_.lastErrorStack();
}

void VmHost::setLastErrorStack(keel::Array<CallStackFrame> stack) const
{
    eng_.setLastErrorStack(keel::move(stack));
}

keel::Array<CallStackFrame> VmHost::takeLastErrorStack() const
{
    return eng_.takeLastErrorStack();
}

void VmHost::recordLastError(keel::StringRef msg, keel::StringRef id,
                             keel::ArrayRef<CallStackFrame> stack) const
{
    eng_.recordLastError(msg, id, stack);
}

Value VmHost::takePendingThrowCause() const
{
    return EngineAccess::takePendingThrowCause(eng_);
}

} // namespace numkit
