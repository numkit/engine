// src/core/vm_frame.cpp
// VM execution lifecycle, re-entrancy, call-frame management, variable sync, and introspection.
#include <keel/array.h>
#include <keel/algo.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/optional.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/core/engine.hpp>
#include "vm/vm.hpp"
#include "debug/debugger.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include "vm/vm_internal.hpp"


namespace numkit {

VM::VM(Engine &engine, const CodeRegistry &codeReg)
    : engine_(engine)
    , codeReg_(codeReg)
{
    regStack_.resize(kInitialRegStackSize);
}

Environment &VM::frameScriptEnv(const CallFrame &f) const
{
    return f.scriptScope ? *f.scriptScope : engine_.workspaceEnv();
}

void VM::ensureRegStackCapacity(keel::usize needed)
{
    if (needed <= regStack_.size())
        return;
    keel::usize newCap = keel::max(regStack_.size(), kInitialRegStackSize);
    while (newCap < needed)
        newCap *= 2;
    regStack_.resize(newCap);
    for (auto &f : frames_)
        f.R = regStack_.data() + f.regBase;
    R_ = frames_.empty() ? regStack_.data() : frames_.back().R;
    if (auto *ctl = debugCtl()) {
        auto &stack = ctl->callStack();
        const keel::usize n = keel::min(stack.size(), frames_.size());
        for (keel::usize i = 0; i < n; ++i)
            stack[i].registers = frames_[i].R;
    }
}

keel::i32 VM::callDepth() const
{
    keel::i32 d = 0;
    for (const auto &f : frames_) {
        if (!f.isScriptFrame)
            ++d;
    }
    for (const PausedState *ps : activePausedStates_) {
        if (!ps) continue;
        for (const auto &f : ps->frames) {
            if (!f.isScriptFrame)
                ++d;
        }
    }
    return d;
}

bool VM::hasActiveFrameNamed(keel::StringRef funcName) const
{
    for (const auto &f : frames_) {
        if (f.chunk && f.chunk->name == funcName)
            return true;
    }
    for (const PausedState *ps : activePausedStates_) {
        if (!ps) continue;
        for (const auto &f : ps->frames) {
            if (f.chunk && f.chunk->name == funcName)
                return true;
        }
    }
    return false;
}

// ============================================================
// Public API
// ============================================================

Value VM::execute(const BytecodeChunk &chunk, const Value *args, keel::usize nargs)
{
    return executeImpl(chunk, args, nargs, nullptr, nullptr);
}

Value VM::executeInScope(const BytecodeChunk &chunk, Environment *scope,
                         keel::HashMap<keel::String, Value> *callerDynVars)
{
    return executeImpl(chunk, nullptr, 0, scope, callerDynVars);
}

Value VM::executeImpl(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                      Environment *scriptScope, keel::HashMap<keel::String, Value> *callerDynVars)
{
    // Re-entrancy: a builtin invoked during dispatch (e.g. the `run`
    // builtin or any future eval-from-handler) may call back into
    // engine.eval(), which lands here while the outer chunk is mid-
    // execution. Snapshot the running VM state, run the inner chunk
    // through the normal startExecution / dispatch path, then restore
    // so the outer dispatch loop resumes seamlessly.
    const bool reentrant = !frames_.empty();
    keel::UniquePtr<PausedState> outerState;
    if (reentrant)
        outerState = savePausedState();

    // RAII: cleanup abandoned inner frames (including truncating leaked
    // scriptOriginStack_ entries) and restore any outer PausedState on EVERY
    // exit path (success, exception, interrupt, or debug stop).
    struct ExecuteGuard
    {
        VM &vm;
        bool reentrant = false;
        keel::UniquePtr<PausedState> outerState;
        bool committed = false;

        ExecuteGuard(VM &v, bool r, keel::UniquePtr<PausedState> st)
            : vm(v), reentrant(r), outerState(keel::move(st))
        {}

        void cleanupCurrentFrames(bool exportVars)
        {
            if (!vm.frames_.empty()) {
                if (exportVars)
                    vm.exportTopLevelVariables();
                vm.engine_.truncateScriptOrigins(vm.frames_.front().originDepth);
            }
            vm.frames_.clear();
            vm.forStack_.clear();
            vm.tryStack_.clear();
            vm.regStackTop_ = 0;
            vm.R_ = nullptr;
        }

        void finish(bool exportVars)
        {
            if (committed)
                return;
            committed = true;
            cleanupCurrentFrames(exportVars);
            if (reentrant && outerState)
                vm.restorePausedState(keel::move(outerState));
        }

        ~ExecuteGuard()
        {
            finish(/*exportVars=*/!reentrant);
        }
        ExecuteGuard(const ExecuteGuard &) = delete;
        ExecuteGuard &operator=(const ExecuteGuard &) = delete;
    } guard(*this, reentrant, keel::move(outerState));

    ExecStatus status = startExecutionImpl(chunk, args, nargs, DebugAction::StepInto,
                                           scriptScope, callerDynVars);

    if (status == ExecStatus::Paused) {
        // Legacy API: convert pause to exception. Clean inner frames and
        // restore outer state before unwinding.
        guard.finish(/*exportVars=*/!reentrant);
        throw DebugStopException();
    }

    Value result = keel::move(lastResult_);
    guard.finish(/*exportVars=*/true);
    return result;
}

keel::Array<Value> VM::callReentrant(const BytecodeChunk &chunk, keel::ArrayRef<Value> args,
                                     keel::usize nargout, keel::StringRef ownerClass,
                                     bool isCtor, const Value *ctorSeed)
{
    const keel::usize nUpvals = chunk.upvalueParamRegs.size();
    const bool va = !chunk.paramNames.empty() && chunk.paramNames.back() == "varargin";
    const keel::usize reqOuts = keel::max<keel::usize>(nargout, 1u);
    if (!chunk.isAnonymous && engine_.hasTieredJitHook() && debugCtl() == nullptr
        && chunk.sourceCode && !chunk.sourceCode->empty()
        && ownerClass.empty() && !isCtor && ctorSeed == nullptr
        && !va && nUpvals == 0u && args.size() == keel::as<keel::usize>(chunk.numParams)
        && !chunk.hasArgumentsBlock
        && chunk.globalNames.empty() && chunk.persistentNames.empty()
        && !chunk.mayUseInputname
        && (reqOuts <= 1u || chunk.returnNames.size() >= reqOuts)) {
        keel::Array<Value> jitOuts;
        jitOuts.resize(reqOuts);
        const bool jitHit = engine_.tieredJitFastHook()
            ? engine_.tieredJitFastHook()(engine_, chunk.name, chunk.sourceCode->as_ref(),
                                          chunk.sourceFingerprint(), args, nargout,
                                          keel::MutArrayRef<Value>(jitOuts.data(), reqOuts))
            : engine_.tieredJitHook()(engine_, chunk.name, chunk.sourceCode->as_ref(),
                                      args, nargout,
                                      keel::MutArrayRef<Value>(jitOuts.data(), reqOuts));
        if (jitHit) {
            if (reqOuts == 1u && jitOuts[0].isUnset())
                jitOuts.clear();
            return jitOuts;
        }
    }

    // Save the outer VM state and run `chunk` as a fresh top-level frame, then
    // restore. Mirrors execute()'s re-entrancy (which is why it is safe: the
    // outer dispatch loop's frame/register references survive — savePausedState
    // parks the frames_ buffer and restorePausedState move-assigns it back, so
    // the buffer address is preserved). Unlike execute() we do NOT reset the
    // debug controller, so the callee's frames nest on the live debug stack.
    const bool reentrant = !frames_.empty();
    keel::UniquePtr<PausedState> outerState;
    if (reentrant)
        outerState = savePausedState(); // frames_ now empty; outer buffer parked

    // popCallFrame's top-level (frames_.size()==1) branch repopulates
    // lastVarMap_ from the callee's locals; snapshot+restore so the outer's
    // pending workspace export is not clobbered by this nested run.
    keel::Array<keel::Pair<keel::String, Value>> savedVarMap = keel::move(lastVarMap_);

    struct Restorer
    {
        VM &vm;
        bool reentrant = false;
        keel::UniquePtr<PausedState> st;
        keel::Array<keel::Pair<keel::String, Value>> vm_savedVarMap;
        bool done = false;

        Restorer(VM &v, bool r, keel::UniquePtr<PausedState> s,
                 keel::Array<keel::Pair<keel::String, Value>> svm)
            : vm(v), reentrant(r), st(keel::move(s)), vm_savedVarMap(keel::move(svm))
        {}

        void run()
        {
            if (done)
                return;
            done = true;
            // Clean up any abandoned inner frames (exception / interrupt /
            // debug-stop unwind) so scriptOriginStack_ and frames_ never leak.
            if (!vm.frames_.empty()) {
                vm.engine_.truncateScriptOrigins(vm.frames_.front().originDepth);
                vm.frames_.clear();
                vm.forStack_.clear();
                vm.tryStack_.clear();
                vm.regStackTop_ = 0;
                vm.R_ = nullptr;
            }
            vm.lastVarMap_ = keel::move(vm_savedVarMap);
            if (reentrant && st)
                vm.restorePausedState(keel::move(st));
        }
        ~Restorer() { run(); }
        Restorer(const Restorer &) = delete;
        Restorer &operator=(const Restorer &) = delete;
    } restorer(*this, reentrant, keel::move(outerState), keel::move(savedVarMap));

    const keel::usize nout = keel::max<keel::usize>(nargout, 1);
    const bool multi = nout > 1;
    keel::Array<Value> argbuf(args);

    returnBuf_.clear();
    lastResult_ = Value();
    pushCallFrame(chunk, argbuf.empty() ? nullptr : argbuf.data(),
                  argbuf.size(), /*destReg=*/0, nout,
                  /*isMulti=*/multi, /*outBase=*/0, /*nout=*/keel::as<keel::u16>(nout),
                  ownerClass, isCtor, ctorSeed, /*allowTieredJit=*/false);

    ExecStatus status = dispatchLoop();
    if (status == ExecStatus::Paused) {
        // A debugger pause cannot suspend across the C++ re-entry boundary.
        restorer.run(); // restore the outer before unwinding
        throw DebugStopException();
    }

    keel::Array<Value> results;
    if (!returnBuf_.empty()) {
        results = keel::move(returnBuf_);
        returnBuf_.clear();
    } else if (!lastResult_.isUnset()) {
        results.push_back(keel::move(lastResult_));
    }
    lastResult_ = Value();
    return results; // restorer dtor restores the outer state
}

// ── Paused state save/restore (for debug eval) ────────────

keel::UniquePtr<VM::PausedState> VM::savePausedState()
{
    for (keel::usize fi = 0; fi < frames_.size(); ++fi) {
        const auto &f = frames_[fi];
        if (!f.chunk) continue;
        exportChunkGlobalsAndPersistents(engine_, *engine_.globalsEnv_, *f.chunk, f.R, f.nregs,
                                         f.isScriptFrame);
    }
    auto s = keel::make_unique<PausedState>();
    // Move (not copy) — CallFrame holds a UniquePtr<Environment>. The
    // inner re-entrant execution will clear frames_ in startExecution()
    // anyway, so move semantics drop nothing we need.
    s->frames = keel::move(frames_);
    s->forStack = keel::move(forStack_);
    s->tryStack = keel::move(tryStack_);
    s->lvalDetaches = keel::move(lvalDetaches_);
    s->regStackTop = regStackTop_;
    s->lastResult = keel::move(lastResult_);
    // BUG #3: rescue chunkCallCache_ before startExecution clears it.
    // The outer dispatch loop holds a reference into one of the map's
    // value arrays; HashMap move preserves table buffer addresses, so
    // taking custody here keeps the outer's reference valid.
    s->chunkCallCache = keel::move(chunkCallCache_);
    lastCallCacheChunk_ = nullptr;
    lastCallCacheMapSize_ = 0u;
    lastCallCacheVec_ = nullptr;
    // Snapshot only the used portion of the register stack
    s->regSnapshot.assign(keel::ArrayRef<Value>(regStack_.data(), regStackTop_));
    s->wasReentrantEval = inReentrantEval_;
    inReentrantEval_ = true;
    activePausedStates_.push_back(s.get());
    return s;
}

void VM::restorePausedState(keel::UniquePtr<PausedState> s)
{
    if (!s) return;
    for (keel::usize i = activePausedStates_.size(); i-- > 0;) {
        if (activePausedStates_[i] == s.get()) {
            activePausedStates_.remove_at(i);
            break;
        }
    }
    // The frames being replaced belong to an inner, abandoned run — drop
    // their origin pushes before the outer's frames (whose pushes are still
    // on the stack) become current again.
    if (!frames_.empty())
        engine_.truncateScriptOrigins(frames_.front().originDepth);
    inReentrantEval_ = s->wasReentrantEval;
    frames_ = keel::move(s->frames);
    forStack_ = keel::move(s->forStack);
    tryStack_ = keel::move(s->tryStack);
    lvalDetaches_ = keel::move(s->lvalDetaches);
    regStackTop_ = s->regStackTop;
    lastResult_ = keel::move(s->lastResult);
    // BUG #3: restore the outer's call-target cache. The inner's
    // cache (built up during re-entry) is destroyed by this move-assign;
    // outer's table buffers reclaim their original addresses, so the dispatch
    // loop's captured `resolvedFuncs` reference becomes live again.
    chunkCallCache_ = keel::move(s->chunkCallCache);
    lastCallCacheChunk_ = nullptr;
    lastCallCacheMapSize_ = 0u;
    lastCallCacheVec_ = nullptr;
    // Restore registers (grow regStack_ first if needed)
    ensureRegStackCapacity(keel::max(s->regSnapshot.size(), s->regStackTop));
    keel::copy(s->regSnapshot.begin(), s->regSnapshot.end(), regStack_.begin());
    // Fix R pointers in frames (they pointed into regStack_)
    R_ = regStack_.data();
    for (keel::usize fi = 0; fi < frames_.size(); ++fi) {
        auto &f = frames_[fi];
        f.R = &regStack_[f.regBase];
        if (f.chunk) {
            importChunkGlobalsAndPersistents(engine_, *engine_.globalsEnv_, *f.chunk, f.R, f.nregs,
                                             f.isScriptFrame, /*seedMissing=*/false);
        }
    }
    // Fix ForState data pointers (they point into ForState::range).
    // Lazy ranges (FOR_INIT_RANGE) don't have a backing range Value —
    // the iteration value is recomputed from lazyStart/lazyStep each
    // step — so skip the pointer fixup. Calling doubleData() on a
    // default-constructed empty Value would throw because empty
    // MValues hold the emptyTag() sentinel rather than nullptr.
    for (auto &fs : forStack_) {
        if (fs.lazy)
            continue;
        if (fs.rangeType == ValueType::DOUBLE && fs.range.data<keel::f64>())
            fs.data = fs.range.data<keel::f64>();
        else
            fs.rawData = fs.range.rawData();
    }
}

// ── Debug-aware execution API ───────────────────────────────

ExecStatus VM::startExecution(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                              DebugAction initialAction)
{
    return startExecutionImpl(chunk, args, nargs, initialAction, nullptr, nullptr);
}

ExecStatus VM::startExecutionImpl(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                                  DebugAction initialAction, Environment *scriptScope,
                                  keel::HashMap<keel::String, Value> *callerDynVars)
{
    chunkCallCache_.clear();
    lastCallCacheChunk_ = nullptr;
    lastCallCacheMapSize_ = 0u;
    lastCallCacheVec_ = nullptr;
    if (!frames_.empty()) {
        engine_.truncateScriptOrigins(frames_.front().originDepth);
    }
    frames_.clear();
    forStack_.clear();
    tryStack_.clear();
    lvalDetaches_.clear();
    regStackTop_ = 0;
    returnBuf_.clear();
    lastResult_ = Value();
    atErrorPause_ = false;
    pausedError_ = nullptr;

    keel::u32 nregs = chunk.numRegisters;
    keel::usize pc = args ? keel::min(nargs, keel::as<keel::usize>(chunk.numParams)) : 0;
    keel::Array<Value> argsCopy(pc);
    for (keel::usize i = 0; i < pc; ++i)
        argsCopy[i] = args[i];

    ensureRegStackCapacity(nregs);
    R_ = regStack_.data();

    for (keel::u32 i = 0; i < nregs; ++i)
        R_[i] = Value();

    for (keel::usize i = 0; i < pc; ++i)
        R_[i] = keel::move(argsCopy[i]);

    regStackTop_ = nregs;

    // Push initial call frame
    CallFrame cf;
    cf.chunk = &chunk;
    cf.ip = chunk.code.data();
    cf.R = R_;
    cf.regBase = 0;
    cf.nregs = nregs;
    cf.forStackBase = 0;
    cf.tryStackBase = 0;
    cf.isScriptFrame = true;
    cf.scriptScope = scriptScope;
    cf.originDepth = engine_.scriptOriginDepth();
    if (chunk.originKnown) {
        cf.scriptFile = chunk.originFile.clone();
    } else if (const keel::String *sf = engine_.currentScriptFile()) {
        cf.scriptFile = sf->clone();
    }
    if (callerDynVars)
        cf.dynVars = callerDynVars;
    frames_.push_back(keel::move(cf));

    // Debug: push top-level debug frame
    if (auto *ctl = debugCtl()) {
        ctl->reset(initialAction);
        StackFrame sf;
        sf.file = frames_.back().scriptFile.clone();
        sf.functionName = chunk.name.clone();
        sf.chunk = &chunk;
        sf.registers = R_;
        ctl->pushFrame(keel::move(sf));
    }

    return dispatchLoop();
}

ExecStatus VM::resumeExecution()
{
    if (frames_.empty())
        return ExecStatus::Completed;

    // Resuming from a dbstop-if-error pause: the error was deferred, not
    // handled — let it propagate now (the debug session ends with the error).
    // Clean up the parked frames first, mirroring execute()'s guard.
    if (atErrorPause_) {
        atErrorPause_ = false;
        keel::UniquePtr<Error> ep = keel::move(pausedError_);
        pausedError_ = nullptr;
        if (!frames_.empty())
            engine_.truncateScriptOrigins(frames_.front().originDepth);
        frames_.clear();
        forStack_.clear();
        tryStack_.clear();
        regStackTop_ = 0;
        R_ = nullptr;
        if (ep)
            throw keel::move(*ep);
    }

    return dispatchLoop();
}


// Exception helpers (dispatchTryCatch, describeInstruction, enrichError,
// enrichAndThrow, captureCallStack) live in src/vm/vm_error.cpp.
// Variable sync, frame env materialization, and continuations live in src/vm/vm_closure_oop.cpp.

// ============================================================
// Debugger helpers
// ============================================================

DebugController *VM::debugCtl()
{
    return engine_.debug_ ? engine_.debug_->controller.get() : nullptr;
}

} // namespace numkit
