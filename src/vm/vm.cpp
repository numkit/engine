// src/vm/vm.cpp
// Opaque VM facade constructor, destructor, and delegation to VmImpl.
#include <keel/core.h>
#include "vm/vm.hpp"
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"

namespace numkit {

VM::VM(Engine &engine, const CodeRegistry &codeReg)
    : impl_(keel::make_unique<VmImpl>(*this, engine, codeReg))
{}

VM::~VM() = default;

Value VM::execute(const BytecodeChunk &chunk, const Value *args, keel::usize nargs)
{
    return impl_->executeImpl(chunk, args, nargs, nullptr, nullptr);
}

Value VM::executeInScope(const BytecodeChunk &chunk, Environment *scope,
                         keel::HashMap<keel::String, Value> *callerDynVars)
{
    return impl_->executeImpl(chunk, nullptr, 0, scope, callerDynVars);
}

ExecStatus VM::startExecution(const BytecodeChunk &chunk, const Value *args,
                              keel::usize nargs, DebugAction initialAction)
{
    return impl_->startExecution(chunk, args, nargs, initialAction);
}

ExecStatus VM::resumeExecution()
{
    return impl_->resumeExecution();
}

void VM::abortPausedExecution()
{
    impl_->abortPausedExecution();
}

bool VM::isPaused() const
{
    return impl_->fibers.hasActiveFrames();
}

Value VM::takeResult()
{
    return keel::move(impl_->lastCompletedResult);
}

bool VM::lastChunkReturnedEarly() const noexcept
{
    return impl_->lastScriptReturnedEarly;
}

void VM::requestCallerFrameReturn() noexcept
{
    impl_->requestCallerFrameReturn();
}

keel::Array<Value> VM::callReentrant(const BytecodeChunk &chunk,
                                     keel::ArrayRef<Value> args,
                                     keel::usize nargout,
                                     keel::StringRef ownerClass,
                                     bool isCtor, const Value *ctorSeed)
{
    return impl_->callReentrant(chunk, args, nargout, ownerClass, isCtor, ctorSeed);
}

bool VM::pushCallbackFrame(const Value &handle, keel::ArrayRef<Value> args,
                           keel::usize nargout, keel::Arc<VmContinuation> cont)
{
    return impl_->pushCallbackFrame(handle, args, nargout, keel::move(cont));
}

void VM::writeRegAtOffset(keel::usize regOffset, Value val)
{
    impl_->writeRegAtOffset(regOffset, keel::move(val));
}

keel::UniquePtr<VM::PausedState> VM::savePausedState()
{
    return impl_->savePausedState();
}

void VM::restorePausedState(keel::UniquePtr<PausedState> state)
{
    impl_->restorePausedState(keel::move(state));
}

const keel::Array<keel::Pair<keel::String, Value>> &VM::lastVarMap() const
{
    return impl_->lastVarMap;
}

void VM::clearLastVarMap()
{
    impl_->lastVarMap.clear();
}

void VM::applyFrameOverlay(keel::usize depthFromTop,
                           const keel::HashMap<keel::String, Value> &overlay)
{
    vm_env::applyFrameOverlay(*impl_, depthFromTop, overlay);
}

VM::FrameView VM::currentFrameView()
{
    VmFiber *fib = impl_->fibers.current();
    if (!fib || fib->frames.empty())
        return {};
    auto &f = fib->frames.back();
    return { f.chunk, f.R, f.dynVars };
}

keel::usize VM::frameCount() const
{
    const VmFiber *fib = impl_->fibers.current();
    return fib ? fib->frames.size() : 0u;
}

VM::FrameView VM::frameViewAt(keel::usize depthFromTop)
{
    VmFiber *fib = impl_->fibers.current();
    if (!fib || depthFromTop >= fib->frames.size())
        return {};
    auto &f = fib->frames[fib->frames.size() - 1u - depthFromTop];
    return { f.chunk, f.R, f.dynVars };
}

keel::i32 VM::callDepth() const
{
    return impl_->callDepth();
}

keel::Array<CallStackFrame> VM::captureCallStack() const
{
    return impl_->captureCallStack();
}

keel::StringRef VM::currentMethodClass() const
{
    const VmFiber *fib = impl_->fibers.current();
    return (!fib || fib->frames.empty()) ? keel::StringRef{} : fib->frames.back().ownerClass.as_ref();
}

bool VM::currentMethodIsCtor() const
{
    const VmFiber *fib = impl_->fibers.current();
    return fib && !fib->frames.empty() && fib->frames.back().isCtor;
}

keel::i64 VM::currentFunctionNargin() const
{
    const VmFiber *fib = impl_->fibers.current();
    if (!fib)
        return -1;
    for (keel::usize i = fib->frames.size(); i > 0; --i) {
        const auto &f = fib->frames[i - 1];
        if (!f.isScriptFrame)
            return keel::as<keel::i64>(f.nargin);
    }
    return -1;
}

keel::i64 VM::currentFunctionNargout() const
{
    const VmFiber *fib = impl_->fibers.current();
    if (!fib)
        return -1;
    for (keel::usize i = fib->frames.size(); i > 0; --i) {
        const auto &f = fib->frames[i - 1];
        if (!f.isScriptFrame)
            return keel::as<keel::i64>(f.nargout);
    }
    return -1;
}

keel::i32 VM::currentFrameMaxInputArgs() const
{
    const VmFiber *fib = impl_->fibers.current();
    if (!fib)
        return -1;
    for (keel::usize i = fib->frames.size(); i > 0; --i) {
        const auto &f = fib->frames[i - 1];
        if (f.isScriptFrame || !f.chunk)
            continue;
        const auto &params = f.chunk->paramNames;
        if (!params.empty() && params.back() == "varargin") {
            const keel::i32 fixed = keel::as<keel::i32>(params.size() - 1);
            const keel::i32 passed = keel::as<keel::i32>(f.nargin);
            return passed > fixed ? passed : fixed;
        }
        return keel::as<keel::i32>(params.size());
    }
    return -1;
}

Environment *VM::callerEnvAtDepth(keel::i32 n)
{
    return vm_env::callerEnvAtDepth(*impl_, n);
}

void VM::assignInCallerFrame(keel::i32 n, keel::StringRef name, const Value &val)
{
    vm_env::assignInCallerFrame(*impl_, n, name, val);
}

void VM::setStopOnError(bool b)
{
    impl_->debug.stopOnError = b;
}

bool VM::atErrorPause() const noexcept
{
    return impl_->debug.atErrorPause;
}

const keel::String &VM::errorPauseMessage() const noexcept
{
    return impl_->debug.errorPauseMsg;
}

void VM::writeToFrameMatchingEnv(Environment *env, keel::StringRef name, const Value &val)
{
    vm_env::writeToFrameMatchingEnv(*impl_, env, name, val);
}

void VM::syncFrameToEnv(Environment *env)
{
    vm_env::syncFrameToEnv(*impl_, env);
}

void VM::syncEnvRemovalsToFrame(Environment *env)
{
    vm_env::syncEnvRemovalsToFrame(*impl_, env);
}

bool VM::hasActiveFrameNamed(keel::StringRef funcName) const
{
    return impl_->hasActiveFrameNamed(funcName);
}

void VM::flushWorkspaceFrame()
{
    vm_env::flushWorkspaceFrame(*impl_);
}

keel::ArrayRef<keel::String> VM::currentFrameCallerArgNames() const
{
    const VmFiber *fib = impl_->fibers.current();
    if (!fib || fib->frames.size() < 2u)
        return {};
    return fib->frames.back().callerArgNames.as_ref();
}

keel::String VM::currentBuiltinCallArgName(keel::usize argIndex1Based) const
{
    const VmFiber *fib = impl_->fibers.current();
    if (!fib || fib->frames.empty() || argIndex1Based == 0u)
        return {};
    const auto &f = fib->frames.back();
    if (!f.chunk || !f.ip || f.ip < f.chunk->code.data())
        return {};
    const keel::usize callIdx = keel::as<keel::usize>(f.ip - f.chunk->code.data());
    const auto *names = f.chunk->callSiteArgNames.get(keel::as<keel::u32>(callIdx));
    if (!names || argIndex1Based > names->size())
        return {};
    return (*names)[argIndex1Based - 1u].clone();
}

keel::HashMap<keel::String, Value> VM::snapshotFrameVars(Environment *frameEnv)
{
    return vm_env::snapshotFrameVars(*impl_, frameEnv);
}

} // namespace numkit
