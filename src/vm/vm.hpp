// include/vm.hpp
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "compiler/bytecode.hpp"
#include "engine/callback_builtin.hpp"
#include "debug/debugger.hpp"
#include "engine/environment.hpp"
#include "vm/call_cache.hpp"
#include "vm/debug_state.hpp"
#include "vm/fiber.hpp"
#include "vm/vm_host.hpp"
#include <numkit/core/types.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class Engine;
struct UserFunction;

class VM
{
public:
    VM(Engine &engine, const CodeRegistry &codeReg);
    ~VM();

    // Legacy API: runs to completion, throws DebugStopException on pause
    Value execute(const BytecodeChunk &chunk, const Value *args = nullptr, keel::usize nargs = 0);
    Value executeInScope(const BytecodeChunk &chunk, Environment *scope,
                         keel::HashMap<keel::String, Value> *callerDynVars);

    // Debug-aware API: can return Paused (state preserved for resume)
    // initialAction controls the debugger's step mode at entry:
    //   StepInto (default) — pause on the first source line
    //   Continue           — run until a breakpoint is hit
    ExecStatus startExecution(const BytecodeChunk &chunk,
                              const Value *args = nullptr,
                              keel::usize nargs = 0,
                              DebugAction initialAction = DebugAction::StepInto);
    ExecStatus resumeExecution();
    void abortPausedExecution();
    bool isPaused() const { return fibers_.hasActiveFrames(); }
    Value takeResult() { return keel::move(lastCompletedResult_); }

    // Re-entrant call from C++ INTO a compiled chunk, returning all outputs.
    keel::Array<Value> callReentrant(const BytecodeChunk &chunk, keel::ArrayRef<Value> args,
                                     keel::usize nargout,
                                     keel::StringRef ownerClass = {},
                                     bool isCtor = false, const Value *ctorSeed = nullptr);

    // Schedule a user-code function-handle callback as a pausable VM frame on
    // behalf of a native continuation.
    bool pushCallbackFrame(const Value &handle, keel::ArrayRef<Value> args, keel::usize nargout,
                           keel::Arc<VmContinuation> cont);

    // Write a Value into regStack at an absolute offset (used by heap-boxed
    // continuation adapters so regStack growth never dangles a raw Value*).
    void writeRegAtOffset(keel::usize regOffset, Value val)
    {
        if (VmFiber *f = fibers_.current())
            f->writeRegAtOffset(regOffset, keel::move(val), host_.debugController());
    }

    struct PausedState;
    keel::UniquePtr<PausedState> savePausedState();
    void restorePausedState(keel::UniquePtr<PausedState> state);

    // After execute(), get exported variables for environment sync
    const keel::Array<keel::Pair<keel::String, Value>> &lastVarMap() const { return lastVarMap_; }
    void clearLastVarMap() { lastVarMap_.clear(); }

    void setFrameDynVars(keel::HashMap<keel::String, Value> *dv);

    struct FrameView
    {
        const BytecodeChunk *chunk = nullptr;
        Value *registers = nullptr;
        bool wasReentrantEval = false;
    };
    FrameView currentFrameView()
    {
        VmFiber *fib = fibers_.current();
        if (!fib || fib->frames.empty())
            return {};
        auto &f = fib->frames.back();
        return { f.chunk, f.R };
    }

    keel::usize frameCount() const
    {
        const VmFiber *fib = fibers_.current();
        return fib ? fib->frames.size() : 0u;
    }

    FrameView frameViewAt(keel::usize depthFromTop)
    {
        VmFiber *fib = fibers_.current();
        if (!fib || depthFromTop >= fib->frames.size())
            return {};
        auto &f = fib->frames[fib->frames.size() - 1u - depthFromTop];
        return { f.chunk, f.R };
    }

    keel::i32 callDepth() const;
    keel::Array<CallStackFrame> captureCallStack() const;

    keel::StringRef currentMethodClass() const
    {
        const VmFiber *fib = fibers_.current();
        return (!fib || fib->frames.empty()) ? keel::StringRef{} : fib->frames.back().ownerClass.as_ref();
    }
    bool currentMethodIsCtor() const
    {
        const VmFiber *fib = fibers_.current();
        return fib && !fib->frames.empty() && fib->frames.back().isCtor;
    }

    keel::i64 currentFunctionNargin() const
    {
        const VmFiber *fib = fibers_.current();
        if (!fib) return -1;
        for (keel::usize i = fib->frames.size(); i > 0; --i) {
            const auto &f = fib->frames[i - 1];
            if (!f.isScriptFrame) return keel::as<keel::i64>(f.nargin);
        }
        return -1;
    }
    keel::i64 currentFunctionNargout() const
    {
        const VmFiber *fib = fibers_.current();
        if (!fib) return -1;
        for (keel::usize i = fib->frames.size(); i > 0; --i) {
            const auto &f = fib->frames[i - 1];
            if (!f.isScriptFrame) return keel::as<keel::i64>(f.nargout);
        }
        return -1;
    }
    keel::i32 currentFrameMaxInputArgs() const
    {
        const VmFiber *fib = fibers_.current();
        if (!fib) return -1;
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

    Environment *callerEnvAtDepth(keel::i32 n);
    void assignInCallerFrame(keel::i32 n, keel::StringRef name, const Value &val);

    void setStopOnError(bool b) { debug_.stopOnError = b; }
    bool atErrorPause() const noexcept { return debug_.atErrorPause; }
    const keel::String &errorPauseMessage() const noexcept { return debug_.errorPauseMsg; }

    void writeToFrameMatchingEnv(Environment *env, keel::StringRef name,
                                 const Value &val);
    void syncFrameToEnv(Environment *env);
    void syncEnvRemovalsToFrame(Environment *env);
    bool hasActiveFrameNamed(keel::StringRef funcName) const;
    void flushWorkspaceFrame();

    keel::ArrayRef<keel::String> currentFrameCallerArgNames() const
    {
        const VmFiber *fib = fibers_.current();
        if (!fib || fib->frames.size() < 2u) return {};
        return fib->frames.back().callerArgNames.as_ref();
    }

    keel::String currentBuiltinCallArgName(keel::usize argIndex1Based) const
    {
        const VmFiber *fib = fibers_.current();
        if (!fib || fib->frames.empty() || argIndex1Based == 0u) return {};
        const auto &f = fib->frames.back();
        if (!f.chunk || !f.ip || f.ip < f.chunk->code.data()) return {};
        const keel::usize callIdx = keel::as<keel::usize>(f.ip - f.chunk->code.data());
        const auto *names = f.chunk->callSiteArgNames.get(keel::as<keel::u32>(callIdx));
        if (!names || argIndex1Based > names->size()) return {};
        return (*names)[argIndex1Based - 1u].clone();
    }

    keel::HashMap<keel::String, Value>
    snapshotFrameVars(Environment *frameEnv);

private:
    VmHost host_;
    FiberStack fibers_;
    VmCallCache callCache_;
    VmDebugState debug_;

    keel::Array<keel::UniquePtr<Environment>> envPool_;
    keel::Array<keel::Pair<keel::String, Value>> lastVarMap_;
    Value lastCompletedResult_;

    VmFiber &activeFiber() { return *fibers_.current(); }
    const VmFiber &activeFiber() const { return *fibers_.current(); }

    // ── Core dispatch loop (non-recursive) ──────────────────
    ExecStatus startExecutionOn(VmFiber &fib, const BytecodeChunk &chunk,
                                const Value *args, keel::usize nargs,
                                DebugAction initialAction, Environment *scriptScope,
                                keel::HashMap<keel::String, Value> *callerDynVars);
    Environment &frameScriptEnv(const CallFrame &f) const;
    Value executeImpl(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                      Environment *scriptScope, keel::HashMap<keel::String, Value> *callerDynVars);
    ExecStatus dispatchLoop();

    void pushCallFrame(const BytecodeChunk &funcChunk, const Value *args, keel::usize nargs,
                       keel::u16 destReg, keel::usize nargout,
                       bool isMulti = false, keel::u16 outBase = 0, keel::u16 nout = 0,
                       keel::StringRef ownerClass = {}, bool isCtor = false,
                       const Value *ctorSeed = nullptr, bool allowTieredJit = true,
                       bool packCsl = false,
                       const keel::Arc<BytecodeChunk> *knownOwner = nullptr);
    void popCallFrame(Value retVal);
    bool startContinuation(keel::Arc<VmContinuation> cont);

    Environment *currentCallEnv();
    Environment *materializeFrameEnv(CallFrame &f, const Value *frameRegs);
    void exportTopLevelVariables();

    bool dispatchTryCatch(const char *msg, const char *identifier);
    static keel::String describeInstruction(const Instruction &instr, const BytecodeChunk &chunk);
    void enrichError(Error &mle, const Instruction *ip, const BytecodeChunk &chunk);
    Error buildEnrichedError(const keel::Exception &ex, const Instruction *ip, const BytecodeChunk &chunk);
    [[noreturn]] void enrichAndThrow(const keel::Exception &ex, const Instruction *ip, const BytecodeChunk &chunk);

    void forSetVar(Value &varReg, const ForState &fs);

    enum class DispatchStep : keel::u8 { Next, Continue, EnterFrame };
    DispatchStep execColdOpcode(const Instruction &I, const Instruction *&ip,
                                Value *&R, CallFrame &frame, const BytecodeChunk &chunk,
                                keel::Array<CallCacheEntry> &resolvedFuncs);

    void execMulTransposed(const Instruction &I, Value *R);
    void execPowScalar(keel::u16 dst, keel::f64 base, keel::f64 exp, OpCode fallbackOp,
                       keel::u16 lhsReg, keel::u16 rhsReg, Value *R);
    void execEqIdentical(const Instruction &I, Value *R);
    bool execFuseEwise(const Instruction &I, Value *R);
    bool execForInit(const Instruction &I, Value *R);
    bool execRowGet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execColGet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execIndexSet2D(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execRowSet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execColSet(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    void execRetMulti(const Instruction &I, Value *R);
    void execRetVarargout(const Instruction &I, Value *R);

    Value binarySlowPath(OpCode op, const Value &lhs, const Value &rhs);
    Value unarySlowPath(OpCode op, const Value &operand);
    bool tryBinaryOpFrame(keel::u16 dst, OpCode op, keel::u16 lhsReg, keel::u16 rhsReg, CallFrame &frame, const Instruction *ip);
    bool tryUnaryOpFrame(keel::u16 dst, OpCode op, keel::u16 operandReg, CallFrame &frame, const Instruction *ip);
    bool tryObjectSubsrefFrame(keel::u16 dst, keel::u16 selfReg, keel::ArrayRef<Value> idx, CallFrame &frame, const Instruction *ip);
    bool tryObjectSubsrefFrameObj(const Value &self, keel::u16 dst, keel::ArrayRef<Value> idx, CallFrame &frame, const Instruction *ip);
    bool tryObjectSubsasgnFrame(keel::u16 objReg, keel::ArrayRef<Value> idxAndVal, CallFrame &frame, const Instruction *ip);
    bool tryObjectSubsStructFrame(const Value &self, keel::u16 dstOrRootReg, const Value &S,
                                  bool isAssign, const Value &rhsVal, keel::u16 nout,
                                  CallFrame &frame, const Instruction *ip);
    DispatchStep execObjChainSubs(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execIndexSet1DSlow(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execIndexSet2DSlow(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execIndexSet2DValues(keel::u16 dstReg, const Value &ri, const Value &ci, const Value &val, Value *R, CallFrame &frame, const Instruction *ip);
    bool tryExecTiledSliceLoop(const BytecodeChunk &chunk, const Instruction *forInitIp, const Instruction &forInitInstr,
                               keel::f64 start, keel::f64 step, keel::usize count, Value *R);
    bool execIndexSetND(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execFieldGet(keel::u16 dstReg, keel::u16 objReg, keel::StringRef fname, Value *R, CallFrame &frame, const Instruction *ip);
    void execFieldGetOrCreate(keel::u16 dstReg, keel::u16 objReg, keel::StringRef fname, Value *R);
    bool execFieldSet(keel::u16 objReg, keel::u16 valReg, keel::StringRef fname, Value *R, CallFrame &frame, const Instruction *ip);
    bool execCallMethod(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execCallMethodMulti(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    void execCallBuiltin(const Instruction &I, Value *R);
    const Value *findDynLocalVar(const BytecodeChunk &chunk, const CallFrame &frame, const Value *R, const keel::String &name) const;
    // Unified scope-isolated dynamic variable lookup shared by ASSERT_DEF and
    // execCallNamedSingleSpan fallbacks. Never leaks workspaceEnv into function frames.
    keel::Optional<Value> lookupDynamicVar(const BytecodeChunk &chunk, const CallFrame &frame, const Value *R,
                                           keel::StringRef name, bool checkParentFunc) const;
    bool execCallNamedSingleSpan(keel::u16 dstReg, keel::i32 funcIdx, keel::u16 nargout_val, const Value *AB, keel::usize NF,
                                 Value *&R, CallFrame &frame, const Instruction *ip, keel::Array<CallCacheEntry> &resolvedFuncs);
    bool execCallNamedMultiSpan(keel::u16 outBase, keel::i32 funcIdx, keel::u16 nout, const Value *AB, keel::usize NF,
                                Value *R, CallFrame &frame, const Instruction *ip, keel::Array<CallCacheEntry> &resolvedFuncs,
                                bool packCsl = false);
    bool execCallIndirect(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execCallIndirectTarget(const Value &target, keel::u16 dstReg, keel::u16 argBase, keel::u16 na, Value *R, CallFrame &frame, const Instruction *ip, keel::u16 nout = 1);
    bool execCallIndirectSpan(const Value &target, keel::u16 dstReg, const Value *AB, keel::usize na, Value *R, CallFrame &frame, const Instruction *ip, keel::u16 nout = 1);
    bool execCallIndirectMulti(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool dispatchFuncHandle_(const Value &fh, const Value *userArgs, keel::usize na, keel::u16 outBase, keel::u16 nout,
                             bool isMulti, Value *R, CallFrame &frame, const Instruction *ip);
    void execIndirectIndex(const Instruction &I, Value *R);
    void execIndirectIndexTarget(const Value &target, keel::u16 dstReg, keel::u16 argBase, keel::u16 na, Value *R);
    void execIndirectIndexSpan(const Value &mv, keel::u16 dstReg, const Value *AB, keel::usize na, Value *R);
    void execDisplay(const Instruction &I, Value *R, const BytecodeChunk &chunk);
    void execWho(const Instruction &I, Value *R, const BytecodeChunk &chunk);
    void execWhos(const Instruction &I, Value *R, const BytecodeChunk &chunk);
    void execCatOp(const Instruction &I, Value *R, const BytecodeChunk &chunk);
    bool execSlice2DBinOpSet(const Instruction &I, Value *R);
    bool execCellOp(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execCallTransposedTry(const Instruction &I, Value *&R, CallFrame &frame, keel::Array<CallCacheEntry> &resolvedFuncs);
    void execLoadEnd(const Instruction &I, Value *R);
    void execMulAddSubSlow(const Instruction &I, Value *R);
    bool execForInitRange(const Instruction &I, Value *R, const BytecodeChunk &chunk, const Instruction *ip, DebugController *dbgCtl);
    void execColonOp(const Instruction &I, Value *R);
    bool execIndexGetSlow(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execIndexGet2DSlow(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execRowGetSlow(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execColGetSlow(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execIndexGetND(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    void execIndexDeleteOp(const Instruction &I, Value *R);
    void execStructAndUpvalOp(const Instruction &I, Value *R, CallFrame &frame, const BytecodeChunk &chunk);
    void execCallSuperCtor(const Instruction &I, Value *R, const BytecodeChunk &chunk);
    void execCallSuperMethod(const Instruction &I, Value *R, const BytecodeChunk &chunk);
    bool execCallIndirectFlatten(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
    bool execAssertDef(const Instruction &I, Value *&R, CallFrame &frame, const Instruction *ip, const BytecodeChunk &chunk);
    void execClearDyn(const Instruction &I, Value *R, CallFrame &frame, const BytecodeChunk &chunk);
    void execExistVar(const Instruction &I, Value *R, CallFrame &frame, const BytecodeChunk &chunk);
    [[noreturn]] void execThrowOp(const Instruction &I, const Value *R);

    DebugController *debugCtl();
};

} // namespace numkit
