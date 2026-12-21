// src/vm/vm_impl.hpp
// Private VM runtime state and frame-lifecycle contract (behind opaque VM::impl_).
#pragma once

#include <keel/ref.h>
#include "common/debug_hook.hpp"
#include "common/environment.hpp"
#include "vm/call_cache.hpp"
#include "vm/debug_state.hpp"
#include "vm/fiber.hpp"
#include "vm/vm.hpp"
#include "vm/vm_host.hpp"

namespace numkit {

struct VM::PausedState
{
    keel::UniquePtr<VmFiber> fiber;
};

struct VmImpl
{
    VmImpl(VM &f, Engine &engine, const CodeRegistry &codeReg)
        : facade(f), host(engine, codeReg)
    {}

    VM &facade;
    VmHost host;
    FiberStack fibers;
    VmCallCache callCache;
    VmDebugState debug;
    keel::Array<keel::UniquePtr<Environment>> envPool;
    keel::Array<keel::Pair<keel::String, Value>> lastVarMap;
    Value lastCompletedResult;
    bool lastScriptReturnedEarly = false;

    VmFiber &activeFiber() noexcept { return *fibers.current(); }
    const VmFiber &activeFiber() const noexcept { return *fibers.current(); }
    DebugHook *debugCtl() noexcept { return host.debugHook(); }
    Environment &frameScriptEnv(const CallFrame &f) const
    {
        return f.scriptScope ? *f.scriptScope : host.workspaceEnv();
    }

    // Lifecycle & re-entrancy (lifecycle.cpp)
    Value executeImpl(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                      Environment *scriptScope,
                      keel::HashMap<keel::String, Value> *callerDynVars);
    ExecStatus startExecution(const BytecodeChunk &chunk, const Value *args,
                              keel::usize nargs, DebugAction initialAction);
    ExecStatus startExecutionOn(VmFiber &fib, const BytecodeChunk &chunk,
                                const Value *args, keel::usize nargs,
                                DebugAction initialAction, Environment *scriptScope,
                                keel::HashMap<keel::String, Value> *callerDynVars,
                                bool resetDebugState = true);
    ExecStatus resumeExecution();
    void abortPausedExecution();
    keel::Array<Value> callReentrant(const BytecodeChunk &chunk,
                                     keel::ArrayRef<Value> args,
                                     keel::usize nargout,
                                     keel::StringRef ownerClass,
                                     bool isCtor, const Value *ctorSeed);
    keel::UniquePtr<VM::PausedState> savePausedState();
    void restorePausedState(keel::UniquePtr<VM::PausedState> state);
    keel::i32 callDepth() const;
    bool hasActiveFrameNamed(keel::StringRef funcName) const;

    // Frame stack & continuations (frame_call.cpp)
    void pushCallFrame(const BytecodeChunk &funcChunk, const Value *args,
                       keel::usize nargs, keel::u16 destReg, keel::usize nargout,
                       bool isMulti = false, keel::u16 outBase = 0,
                       keel::u16 nout = 0, keel::StringRef ownerClass = {},
                       bool isCtor = false, const Value *ctorSeed = nullptr,
                       bool allowTieredJit = true, bool packCsl = false,
                       const keel::Arc<BytecodeChunk> *knownOwner = nullptr);
    void popCallFrame(Value retVal);
    bool tryInvokeNestedScript(keel::StringRef funcName, keel::usize nargs,
                               keel::usize nargout, bool isMulti,
                               keel::u16 dstReg, const Instruction *nextIp,
                               Value *&R);
    bool tryInvokeRunScript(keel::StringRef userPath, keel::usize nargout,
                            bool isMulti, keel::u16 dstReg,
                            const Instruction *nextIp, Value *&R);
    void requestCallerFrameReturn() noexcept;
    bool consumePendingInlineEvalReturn();
    bool startContinuation(keel::Arc<VmContinuation> cont);
    bool pushCallbackFrame(const Value &handle, keel::ArrayRef<Value> args,
                           keel::usize nargout, keel::Arc<VmContinuation> cont);
    void writeRegAtOffset(keel::usize regOffset, Value val);

    // Bytecode dispatch & exception unwinding (dispatch_loop.cpp, error.cpp)
    ExecStatus dispatchLoop();
    keel::Array<CallStackFrame> captureCallStack() const;
    bool dispatchTryCatch(keel::StringRef msg, keel::StringRef identifier);
};

} // namespace numkit
