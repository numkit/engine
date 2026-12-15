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
#include <numkit/core/types.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class Engine;
struct UserFunction;

class VM
{
public:
    explicit VM(Engine &engine);

    // Legacy API: runs to completion, throws DebugStopException on pause
    Value execute(const BytecodeChunk &chunk, const Value *args = nullptr, keel::usize nargs = 0);

    // Debug-aware API: can return Paused (state preserved for resume)
    // initialAction controls the debugger's step mode at entry:
    //   StepInto (default) — pause on the first source line
    //   Continue           — run until a breakpoint is hit
    ExecStatus startExecution(const BytecodeChunk &chunk,
                              const Value *args = nullptr,
                              keel::usize nargs = 0,
                              DebugAction initialAction = DebugAction::StepInto);
    ExecStatus resumeExecution();
    bool isPaused() const { return !frames_.empty(); }
    Value takeResult() { return keel::move(lastResult_); }

    // Re-entrant call from C++ INTO a compiled chunk, returning all outputs.
    keel::Array<Value> callReentrant(const BytecodeChunk &chunk, keel::ArrayRef<Value> args,
                                     keel::usize nargout,
                                     keel::StringRef ownerClass = {},
                                     bool isCtor = false, const Value *ctorSeed = nullptr);

    // Schedule a user-code function-handle callback as a pausable VM frame on
    // behalf of a native continuation.
    bool pushCallbackFrame(const Value &handle, keel::ArrayRef<Value> args, keel::usize nargout,
                           keel::Arc<VmContinuation> cont);

    // Write a Value into regStack_ at an absolute offset (used by heap-boxed
    // continuation adapters so regStack_ growth never dangles a raw Value*).
    void writeRegAtOffset(keel::usize regOffset, Value val)
    {
        ensureRegStackCapacity(regOffset + 1);
        regStack_[regOffset] = keel::move(val);
    }

    struct PausedState;
    keel::UniquePtr<PausedState> savePausedState();
    void restorePausedState(keel::UniquePtr<PausedState> state);

    using CompiledFuncMap = keel::HashMap<keel::String, keel::Arc<BytecodeChunk>>;

    void setCompiledFuncs(const CompiledFuncMap *funcs) { compiledFuncs_ = funcs; scriptLocalFuncs_ = nullptr; }
    void setCompiledFuncs(const CompiledFuncMap *funcs, const CompiledFuncMap *scriptLocal) {
        compiledFuncs_ = funcs;
        scriptLocalFuncs_ = scriptLocal;
    }

    keel::Arc<BytecodeChunk> findCompiledFuncArc(keel::StringRef name) const
    {
        if (scriptLocalFuncs_)
            if (const auto *c = scriptLocalFuncs_->get(name)) return *c;
        if (compiledFuncs_)
            if (const auto *c = compiledFuncs_->get(name)) return *c;
        return {};
    }

    const BytecodeChunk *findCompiledFunc(keel::StringRef name) const
    {
        if (scriptLocalFuncs_)
            if (const auto *c = scriptLocalFuncs_->get(name)) return c->get();
        if (compiledFuncs_)
            if (const auto *c = compiledFuncs_->get(name)) return c->get();
        return nullptr;
    }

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
        if (frames_.empty())
            return {};
        auto &f = frames_.back();
        return { f.chunk, f.R };
    }

    keel::usize frameCount() const { return frames_.size(); }

    FrameView frameViewAt(keel::usize depthFromTop)
    {
        if (depthFromTop >= frames_.size())
            return {};
        auto &f = frames_[frames_.size() - 1 - depthFromTop];
        return { f.chunk, f.R };
    }

    keel::i32 callDepth() const;
    keel::Array<CallStackFrame> captureCallStack() const;

    keel::StringRef currentMethodClass() const
    {
        return frames_.empty() ? keel::StringRef{} : frames_.back().ownerClass.as_ref();
    }
    bool currentMethodIsCtor() const
    {
        return !frames_.empty() && frames_.back().isCtor;
    }

    keel::i64 currentFunctionNargin() const
    {
        for (keel::usize i = frames_.size(); i > 0; --i) {
            const auto &f = frames_[i - 1];
            if (!f.isScriptFrame) return keel::as<keel::i64>(f.nargin);
        }
        return -1;
    }
    keel::i64 currentFunctionNargout() const
    {
        for (keel::usize i = frames_.size(); i > 0; --i) {
            const auto &f = frames_[i - 1];
            if (!f.isScriptFrame) return keel::as<keel::i64>(f.nargout);
        }
        return -1;
    }
    keel::i32 currentFrameMaxInputArgs() const
    {
        for (keel::usize i = frames_.size(); i > 0; --i) {
            const auto &f = frames_[i - 1];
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

    Environment *inheritedScope_ = nullptr;
    bool inReentrantEval_ = false;

    void setStopOnError(bool b) { stopOnError_ = b; }
    bool atErrorPause() const { return atErrorPause_; }
    const keel::String &errorPauseMessage() const { return errorPauseMsg_; }

    bool stopOnError_ = false;
    bool atErrorPause_ = false;
    keel::UniquePtr<Error> pausedError_;
    keel::String errorPauseMsg_;

    void writeToFrameMatchingEnv(Environment *env, keel::StringRef name,
                                 const Value &val);
    void syncFrameToEnv(Environment *env);
    void syncEnvRemovalsToFrame(Environment *env);
    bool hasActiveFrameNamed(keel::StringRef funcName) const;
    void flushWorkspaceFrame();

    keel::ArrayRef<keel::String> currentFrameCallerArgNames() const
    {
        if (frames_.size() < 2) return {};
        return frames_.back().callerArgNames.as_ref();
    }

    keel::String currentBuiltinCallArgName(keel::usize argIndex1Based) const
    {
        if (frames_.empty() || argIndex1Based == 0u) return {};
        const auto &f = frames_.back();
        if (!f.chunk || !f.ip || f.ip < f.chunk->code.data()) return {};
        const keel::usize callIdx = keel::as<keel::usize>(f.ip - f.chunk->code.data());
        const auto *names = f.chunk->callSiteArgNames.get(keel::as<keel::u32>(callIdx));
        if (!names || argIndex1Based > names->size()) return {};
        return (*names)[argIndex1Based - 1u].clone();
    }

    keel::HashMap<keel::String, Value>
    snapshotFrameVars(Environment *frameEnv);

    void setNextFrameDynVars(keel::HashMap<keel::String, Value> *dv)
    {
        nextFrameDynVars_ = dv;
    }
    keel::HashMap<keel::String, Value> *nextFrameDynVars() const
    {
        return nextFrameDynVars_;
    }

private:
    Engine &engine_;
    keel::HashMap<keel::String, Value> *nextFrameDynVars_ = nullptr;
    const CompiledFuncMap *compiledFuncs_ = nullptr;
    const CompiledFuncMap *scriptLocalFuncs_ = nullptr;

    // Register stack — grows dynamically via ensureRegStackCapacity
    static constexpr keel::usize kInitialRegStackSize = 256 * 50;
    keel::Array<Value> regStack_;
    keel::usize regStackTop_ = 0;
    Value *R_ = nullptr;
    void ensureRegStackCapacity(keel::usize needed);

    // ── Explicit call frame stack (non-recursive VM) ────────
    struct CallFrame
    {
        // Pins compiled function chunks on the active call stack so
        // `clear functions` or `rehash` mid-call cannot free `chunk`.
        keel::Arc<BytecodeChunk> chunkOwner;
        const BytecodeChunk *chunk = nullptr;
        const Instruction *ip = nullptr; // saved instruction pointer
        Value *R = nullptr;             // register base for this frame
        keel::usize regBase = 0;              // offset in regStack_
        keel::u32 nregs = 0;              // register count
        keel::usize forStackBase = 0;         // forStack_.size() at frame entry
        keel::usize tryStackBase = 0;         // tryStack_.size() at frame entry
        keel::u16 destReg = 0;            // caller register for return value
        bool isMultiReturn = false;      // CALL_MULTI?
        keel::u16 outBase = 0;            // multi-return: output base register
        keel::u16 nout = 0;               // multi-return: output count
        keel::usize nargin = 0;
        keel::usize nargout = 1;
        keel::String ownerClass;
        bool isCtor = false;
        bool isScriptFrame = false;
        bool packCsl = false;

        keel::HashMap<keel::String, Value> *dynVars = nullptr;
        keel::UniquePtr<Environment> env;
        keel::Array<keel::String> callerArgNames;
        keel::usize originDepth = 0;
        keel::String scriptFile;
        keel::Arc<VmContinuation> cont;
    };
    keel::Array<CallFrame> frames_;
    Value lastResult_;

    // For-loop state
    struct ForState
    {
        Value range;
        const keel::f64 *data = nullptr;
        const void *rawData = nullptr; // for char/logical
        ValueType rangeType = ValueType::DOUBLE;
        keel::usize index = 0;
        keel::usize count = 0;
        keel::usize rows = 0;
        bool   lazy = false;
        keel::f64 lazyStart = 0.0;
        keel::f64 lazyStep  = 1.0;
    };
    keel::Array<ForState> forStack_;

    // Try/catch handler stack
    struct TryHandler
    {
        const Instruction *catchIp; // where to jump on exception
        keel::u16 exReg;             // register for exception struct
        keel::usize forStackSize;        // forStack_ size at TRY_BEGIN (restore on catch)
        keel::usize frameIndex;          // index in frames_ that owns this handler
    };
    keel::Array<TryHandler> tryStack_;

    struct CallCacheEntry
    {
        const BytecodeChunk *userChunk = nullptr;
        const ExternalFunc *extFunc = nullptr;
        keel::u64 epoch = 0;
        keel::Arc<BytecodeChunk> ownerArc;
        bool isFeval = false;
    };

    struct LvalDetach
    {
        enum class Kind : keel::u8 { Field, Cell };
        keel::usize containerRegAbs = 0;
        keel::usize valRegAbs = 0;
        Kind kind = Kind::Field;
        keel::String fieldName;
        keel::usize cellLinearIdx = 0;

        LvalDetach clone(keel::Allocator *alloc = nullptr) const
        {
            return LvalDetach{
                containerRegAbs,
                valRegAbs,
                kind,
                fieldName.clone(alloc),
                cellLinearIdx,
            };
        }
    };

public:
    struct PausedState
    {
        keel::Array<CallFrame> frames;
        keel::Array<ForState> forStack;
        keel::Array<TryHandler> tryStack;
        keel::Array<LvalDetach> lvalDetaches;
        keel::Array<Value> regSnapshot;
        keel::usize regStackTop = 0;
        Value lastResult;
        keel::HashMap<const BytecodeChunk *, keel::Array<CallCacheEntry>> chunkCallCache;
        bool wasReentrantEval = false;
    };
    keel::Array<PausedState *> activePausedStates_;
private:

    // Per-chunk call target inline cache (user functions + external builtins)
    keel::HashMap<const BytecodeChunk *, keel::Array<CallCacheEntry>> chunkCallCache_;
    const BytecodeChunk *lastCallCacheChunk_ = nullptr;
    keel::usize lastCallCacheMapSize_ = 0u;
    keel::Array<CallCacheEntry> *lastCallCacheVec_ = nullptr;

    struct FuncHandleCacheSlot {
        keel::u64 epoch = 0u;
        const keel::HashMap<keel::String, keel::String> *subfuncs = nullptr;
        const CompiledFuncMap *compiledMap = nullptr;
        const CompiledFuncMap *scriptLocalMap = nullptr;
        keel::String name;
        const BytecodeChunk *chunk = nullptr;
        keel::Arc<BytecodeChunk> ownerArc;
    };
    FuncHandleCacheSlot fhCache_[4];
    keel::u32 fhCacheCursor_ = 0u;

    struct MethodCacheSlot {
        keel::u64 epoch = 0u;
        keel::String className;
        keel::String methodName;
        keel::String ownerClass;
        const BytecodeChunk *chunk = nullptr;
        bool allowDeletedHandle = false;
    };
    MethodCacheSlot methodCache_[4];
    keel::u32 methodCacheCursor_ = 0u;

    // Unwind-safe temporary unshare stack for compound lvalues (`s.arr(i) = x`)
    keel::Array<LvalDetach> lvalDetaches_;
    void rollbackLvalDetaches();

    // Reusable Environment pool to avoid heap allocations per function call
    keel::Array<keel::UniquePtr<Environment>> envPool_;

    // Exported variables after execution
    keel::Array<keel::Pair<keel::String, Value>> lastVarMap_;

    // Multi-return buffer (unbounded; cleared after distribution)
    keel::Array<Value> returnBuf_;

    // ── Core dispatch loop (non-recursive) ──────────────────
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
