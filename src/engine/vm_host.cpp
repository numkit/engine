// src/engine/vm_host.cpp
#include "vm/vm_host.hpp"
#include "common/code_registry.hpp"
#include "common/debug_hook.hpp"
#include "common/environment.hpp"
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"

namespace numkit {

VmHost::VmHost(Engine &engine, const CodeRegistry &codeReg) noexcept
    : eng_(engine)
    , pluginCtx_(&engine)
    , alloc_(engine.allocator())
    , code_(codeReg)
{}

void VmHost::checkCancelled() const
{
    engineImpl(eng_).session->checkCancelled();
}

keel::i32 VmHost::maxRecursionDepth() const noexcept
{
    return engineImpl(eng_).session->maxRecursionDepth();
}

Environment &VmHost::workspaceEnv() const
{
    return engineImpl(eng_).session->workspaceEnv();
}

Environment &VmHost::constantsEnv() const
{
    return engineImpl(eng_).session->constantsEnv();
}

bool VmHost::isReservedName(keel::StringRef name) const
{
    return engineImpl(eng_).session->isReservedName(name);
}

Environment &VmHost::globalsEnv() const
{
    return engineImpl(eng_).session->globalsEnv();
}

const keel::Arc<Environment> &VmHost::globalsEnvPtr() const
{
    return engineImpl(eng_).session->globalsEnvArc();
}

keel::HashMap<keel::String, Value> &VmHost::persistentBucket(keel::StringRef funcName)
{
    return engineImpl(eng_).funcs->persistentBucket(funcName);
}

const keel::Arc<keel::HashMap<keel::String, Value>> &
VmHost::persistentBucketPtr(keel::StringRef funcName)
{
    return engineImpl(eng_).funcs->persistentBucketPtr(funcName);
}

DebugHook *VmHost::debugHook() const noexcept
{
    return engineImpl(eng_).session->debugHook();
}

bool VmHost::hasPendingFinalizers() const noexcept
{
    return engineImpl(eng_).classes->hasPendingFinalizers();
}

void VmHost::drainUnreferencedFinalizers()
{
    engineImpl(eng_).classes->drainUnreferencedFinalizers();
}

bool VmHost::fusionEnabled() const
{
    return engineImpl(eng_).session->fusionEnabled();
}

const keel::Array<FusionRule> &VmHost::fusionRules() const
{
    return engineImpl(eng_).session->fusionRules();
}

bool VmHost::execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                            Value &out, keel::Allocator *mr) const
{
    return engineImpl(eng_).session->execTreeFusion(planId, operands, nOperands, out, mr);
}

void VmHost::noteFusionHit()
{
    engineImpl(eng_).session->noteFusionHit();
}

bool VmHost::hasTieredJitHook() const noexcept
{
    return engineImpl(eng_).session->hasTieredJitHook();
}

bool VmHost::hasTieredJitSlowHook() const noexcept
{
    return static_cast<bool>(engineImpl(eng_).session->tieredJitHook());
}

bool VmHost::invokeTieredJit(keel::StringRef funcName, keel::StringRef sourceText,
                             keel::u64 sourceFp, keel::ArrayRef<Value> args,
                             keel::usize nargout, keel::MutArrayRef<Value> outs) const
{
    const auto &ses = *engineImpl(eng_).session;
    if (const auto &fast = ses.tieredJitFastHook())
        return fast(eng_, funcName, sourceText, sourceFp, args, nargout, outs);
    if (const auto &slow = ses.tieredJitHook())
        return slow(eng_, funcName, sourceText, args, nargout, outs);
    return false;
}

bool VmHost::invokeTieredJitTransposed(keel::StringRef funcName, keel::StringRef sourceText,
                                       keel::ArrayRef<Value> args, keel::usize nargout,
                                       keel::MutArrayRef<Value> outs) const
{
    const auto &slow = engineImpl(eng_).session->tieredJitHook();
    return slow ? slow(eng_, funcName, sourceText, args, nargout, outs) : false;
}

const BuiltinClass *VmHost::findClass(keel::StringRef name) const
{
    return engineImpl(eng_).classes->findClass(name);
}

const ExternalFunc *VmHost::findExternal(keel::StringRef name, const Environment *env) const
{
    return engineImpl(eng_).mfiles->findExternal(name, env);
}

bool VmHost::hasExternalFunction(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->hasExternalFunction(name);
}

bool VmHost::hasFunction(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->hasFunction(name);
}

keel::String VmHost::formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const
{
    return engineImpl(eng_).funcs->formatUndefinedFunctionError(funcName, baseMsg);
}

CallbackBuiltin *VmHost::callbackBuiltin(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->callbackBuiltin(name);
}

const UserFunction *VmHost::lookupUserFunction(keel::StringRef name, const Environment *env) const
{
    return engineImpl(eng_).mfiles->lookupUserFunction(name, env);
}

const UserFunction *VmHost::lookupUserFunctionLocal(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->lookupUserFunctionLocal(name);
}

VmResolvedCallable VmHost::resolveCallable(
    keel::StringRef name, const Environment *env,
    const keel::HashMap<keel::String, keel::String> *fileSubfuncs) const
{
    const auto r = engineImpl(eng_).eval->resolveCallable(name, env, fileSubfuncs);
    static_assert(keel::as<keel::u8>(ResolvedCallable::Kind::None) == 0u);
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
    const auto r = engineImpl(eng_).eval->resolveFuncHandle(name, env, fileSubfuncs, includeCompiled);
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
    if (const auto *fn = engineImpl(eng_).session->state().binaryOpFns.get(op))
        return *fn;
    return nullptr;
}

sys::UnaryOpFn VmHost::findUnaryOpFn(keel::StringRef op) const noexcept
{
    if (const auto *fn = engineImpl(eng_).session->state().unaryOpFns.get(op))
        return *fn;
    return nullptr;
}

Value VmHost::callMtimesTransposed(const Value &a, keel::u8 trA, const Value &b, keel::u8 trB,
                                   keel::Allocator *mr) const
{
    return engineImpl(eng_).session->callMtimesTransposed(a, trA, b, trB, mr);
}

Value VmHost::callMtimesAccumulate(Value &acc, bool isAdd, const Value &a, keel::u8 trA,
                                   const Value &b, keel::u8 trB, keel::Allocator *mr) const
{
    return engineImpl(eng_).session->callMtimesAccumulate(acc, isAdd, a, trA, b, trB, mr);
}

bool VmHost::tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                              Value &out, Environment *env) const
{
    return engineImpl(eng_).classes->tryObjectSubsref(self, args, nargout, out, env);
}

const UserFunction *VmHost::classCtor(keel::StringRef className) const
{
    return engineImpl(eng_).classes->classCtor(className);
}

const UserFunction *VmHost::classGetter(keel::StringRef className, keel::StringRef prop) const
{
    return engineImpl(eng_).classes->classGetter(className, prop);
}

const UserFunction *VmHost::classSetter(keel::StringRef className, keel::StringRef prop) const
{
    return engineImpl(eng_).classes->classSetter(className, prop);
}

void VmHost::enforceCtorAccess(keel::StringRef className) const
{
    engineImpl(eng_).classes->enforceCtorAccess(className);
}

void VmHost::enforceMethodAccess(keel::StringRef className, keel::StringRef method) const
{
    engineImpl(eng_).classes->enforceMethodAccess(className, method);
}

void VmHost::enforcePropGetAccess(keel::StringRef className, keel::StringRef prop) const
{
    engineImpl(eng_).classes->enforcePropGetAccess(className, prop);
}

void VmHost::enforcePropSetAccess(keel::StringRef className, keel::StringRef prop) const
{
    engineImpl(eng_).classes->enforcePropSetAccess(className, prop);
}

const BytecodeChunk *VmHost::ensureClassMethodChunk(const UserFunction &uf) const
{
    return engineImpl(eng_).classes->ensureClassMethodChunk(uf);
}

keel::Arc<BytecodeChunk> VmHost::ensureUnfusedChunkForDebug(const BytecodeChunk &chunk) const
{
    return engineImpl(eng_).eval->ensureUnfusedChunkForDebug(chunk);
}

bool VmHost::isScriptMFile(keel::StringRef name, const Environment *env,
                           keel::String *outLeafName) const
{
    auto &ei = engineImpl(eng_);
    if (env && env->hasAnyActiveImports())
        return false;
    if (const auto *ce = ei.mfiles->state().mFileCache.get(name); ce && ce->isScript) {
        if (outLeafName)
            *outLeafName = ce->scriptLeafName.clone();
        return true;
    }
    return false;
}

keel::Arc<BytecodeChunk> VmHost::compileNestedScriptMFile(
    keel::StringRef name,
    Environment *callerScope,
    const keel::HashMap<keel::String, Value> *callerVars,
    keel::String &outLeafName,
    bool &outOpenedScriptScope) const
{
    return engineImpl(eng_).eval->compileNestedScriptMFile(
        name, callerScope, callerVars, outLeafName, outOpenedScriptScope);
}

keel::Arc<BytecodeChunk> VmHost::compileRunScriptFile(
    keel::StringRef userPath,
    Environment *callerScope,
    const keel::HashMap<keel::String, Value> *callerVars,
    bool &outNotScript,
    bool &outOpenedScriptScope) const
{
    return engineImpl(eng_).eval->compileRunScriptFile(
        userPath, callerScope, callerVars, outNotScript, outOpenedScriptScope);
}

Value VmHost::constructChecked(const BuiltinClass *cls, keel::ArrayRef<Value> args, CallContext &ctx) const
{
    return engineImpl(eng_).classes->constructChecked(cls, args, ctx);
}

Value VmHost::makeDefaultInstance(keel::StringRef className) const
{
    return engineImpl(eng_).classes->makeDefaultInstance(className);
}

Value VmHost::superConstruct(keel::StringRef base, const Value &seed, keel::ArrayRef<Value> args) const
{
    return engineImpl(eng_).classes->superConstruct(base, seed, args);
}

keel::Array<Value> VmHost::superMethod(keel::StringRef base, keel::StringRef method,
                                       keel::ArrayRef<Value> args, keel::usize nout) const
{
    return engineImpl(eng_).classes->superMethod(base, method, args, nout);
}

bool VmHost::shouldBypassCustomSubs(keel::StringRef className) const
{
    return engineImpl(eng_).classes->shouldBypassCustomSubs(className);
}

bool VmHost::tryObjectSubsasgn(Value &self, keel::ArrayRef<Value> idxAndVal, Environment *env) const
{
    return engineImpl(eng_).classes->tryObjectSubsasgn(self, idxAndVal, env);
}

bool VmHost::tryObjectSubscriptAssign(keel::ArrayRef<Value> idxArgs, const Value &rhs,
                                      Environment *env, Value &out) const
{
    return engineImpl(eng_).classes->tryObjectSubscriptAssign(idxArgs, rhs, env, out);
}

bool VmHost::tryObjectBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs,
                               Environment *env, Value &out) const
{
    return engineImpl(eng_).classes->tryObjectBinaryOp(op, lhs, rhs, env, out);
}

bool VmHost::tryObjectUnaryOp(keel::StringRef op, const Value &operand,
                              Environment *env, Value &out) const
{
    return engineImpl(eng_).classes->tryObjectUnaryOp(op, operand, env, out);
}

const BytecodeChunk *VmHost::resolveBinaryOpChunk(keel::StringRef op, const Value &lhs,
                                                  const Value &rhs, keel::String &ownerClassOut) const
{
    return engineImpl(eng_).classes->resolveBinaryOpChunk(op, lhs, rhs, ownerClassOut);
}

const BytecodeChunk *VmHost::resolveUnaryOpChunk(keel::StringRef op, const Value &operand,
                                                 keel::String &ownerClassOut) const
{
    return engineImpl(eng_).classes->resolveUnaryOpChunk(op, operand, ownerClassOut);
}

const BytecodeChunk *VmHost::resolveSubsrefChunk(const Value &self, keel::ArrayRef<Value> idx,
                                                 keel::String &ownerClassOut,
                                                 keel::Array<Value> &argsOut) const
{
    return engineImpl(eng_).classes->resolveSubsrefChunk(self, idx, ownerClassOut, argsOut);
}

const BytecodeChunk *VmHost::resolveSubsasgnChunk(const Value &self, keel::ArrayRef<Value> idxAndVal,
                                                  keel::String &ownerClassOut,
                                                  keel::Array<Value> &argsOut) const
{
    return engineImpl(eng_).classes->resolveSubsasgnChunk(self, idxAndVal, ownerClassOut, argsOut);
}

const BytecodeChunk *VmHost::resolveSubsStructChunk(const Value &self, const Value &S, bool isAssign,
                                                    const Value &rhsVal, keel::String &ownerClassOut,
                                                    keel::Array<Value> &argsOut) const
{
    return engineImpl(eng_).classes->resolveSubsStructChunk(self, S, isAssign, rhsVal, ownerClassOut, argsOut);
}

keel::Array<Value> VmHost::evalSubsrefChain(const Value &obj, const Value &S, keel::usize nout,
                                            bool bypassCustom, Environment *env) const
{
    return engineImpl(eng_).classes->evalSubsrefChain(obj, S, nout, bypassCustom, env);
}

Value VmHost::evalSubsasgnChain(Value obj, const Value &S, const Value &rhsVal,
                                bool bypassCustom, Environment *env) const
{
    return engineImpl(eng_).classes->evalSubsasgnChain(keel::move(obj), S, rhsVal, bypassCustom, env);
}

Value VmHost::objectPropGet(const Value &obj, keel::StringRef name, Environment *env) const
{
    return engineImpl(eng_).classes->objectPropGet(obj, name, env);
}

void VmHost::objectPropSet(Value &objSlot, keel::StringRef name, const Value &rhs, Environment *env) const
{
    engineImpl(eng_).classes->objectPropSet(objSlot, name, rhs, env);
}

void VmHost::objectElemPropSet(Value &objSlot, keel::usize linearIdx, keel::StringRef name,
                               const Value &rhs, Environment *env) const
{
    engineImpl(eng_).classes->objectElemPropSet(objSlot, linearIdx, name, rhs, env);
}

bool VmHost::prepareObjectArrayStore(Value &dst, const Value &rhs) const
{
    return engineImpl(eng_).classes->prepareObjectArrayStore(dst, rhs);
}

void VmHost::objectStoreSlice(Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim,
                              const Value &val, Environment *env) const
{
    engineImpl(eng_).classes->objectStoreSlice(dst, perDim, val, env);
}

void VmHost::displayObject(keel::StringRef name, const Value &obj) const
{
    engineImpl(eng_).classes->displayObject(name, obj);
}

keel::usize VmHost::scriptOriginDepth() const
{
    return engineImpl(eng_).session->scriptOriginDepth();
}

const keel::String *VmHost::currentScriptOrigin() const
{
    return engineImpl(eng_).session->currentScriptOrigin();
}

const keel::String *VmHost::currentScriptDir() const
{
    return engineImpl(eng_).session->currentScriptDir();
}

const keel::String *VmHost::currentScriptFile() const
{
    return engineImpl(eng_).session->currentScriptFile();
}

void VmHost::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile)
{
    engineImpl(eng_).session->pushScriptOrigin(fsName, scriptDir, scriptFile);
}

void VmHost::truncateScriptOrigins(keel::usize depth)
{
    engineImpl(eng_).session->truncateScriptOrigins(depth);
}

void VmHost::beginScriptScope() const
{
    engineImpl(eng_).eval->beginScript(nullptr, nullptr);
}

void VmHost::endScriptScope() const
{
    engineImpl(eng_).eval->endScript();
}

DisplayFormat VmHost::displayFormat() const noexcept
{
    return engineImpl(eng_).session->displayFormat();
}

void VmHost::outputText(keel::StringRef s)
{
    engineImpl(eng_).session->outputText(s);
}

Value VmHost::lastError() const
{
    return engineImpl(eng_).session->lastError();
}

void VmHost::setLastError(const Value &errStruct)
{
    engineImpl(eng_).session->setLastError(errStruct);
}

const keel::Array<CallStackFrame> &VmHost::lastErrorStack() const
{
    return engineImpl(eng_).session->lastErrorStack();
}

void VmHost::setLastErrorStack(keel::Array<CallStackFrame> stack) const
{
    engineImpl(eng_).session->setLastErrorStack(keel::move(stack));
}

keel::Array<CallStackFrame> VmHost::takeLastErrorStack() const
{
    return engineImpl(eng_).session->takeLastErrorStack();
}

void VmHost::recordLastError(keel::StringRef msg, keel::StringRef id,
                             keel::ArrayRef<CallStackFrame> stack) const
{
    engineImpl(eng_).session->recordLastError(msg, id, stack);
}

Value VmHost::takePendingThrowCause() const
{
    auto &ses = engineImpl(eng_).session->state();
    Value out = keel::move(ses.pendingThrowCause);
    ses.pendingThrowCause = Value();
    return out;
}

} // namespace numkit
