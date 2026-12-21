// src/vm/lifecycle.cpp
// VM execution lifecycle, re-entrancy via VmFiber stack, and debug/paused-state management.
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
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/internal.hpp"
#include "common/debug_hook.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>

namespace numkit {

keel::i32 VmImpl::callDepth() const
{
    keel::i32 d = 0;
    fibers.forEachFiberTopDown([&](const VmFiber &fib, bool) {
        for (const auto &f : fib.frames) {
            if (!f.isScriptFrame)
                ++d;
        }
    });
    return d;
}

bool VmImpl::hasActiveFrameNamed(keel::StringRef funcName) const
{
    bool found = false;
    fibers.forEachFiberTopDown([&](const VmFiber &fib, bool) {
        if (found)
            return;
        for (const auto &f : fib.frames) {
            if (f.chunk && f.chunk->name == funcName) {
                found = true;
                return;
            }
        }
    });
    return found;
}

// ============================================================
// Execution & re-entrancy lifecycle
// ============================================================

Value VmImpl::executeImpl(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                          Environment *scriptScope, keel::HashMap<keel::String, Value> *callerDynVars)
{
    VmFiber *outer = fibers.current();
    const bool reentrant = (outer != nullptr) || fibers.hasParked();
    if (outer)
        vm_env::exportFiberGlobals(host, *outer);

    VmFiber &fib = fibers.pushFiber(reentrant);

    struct FiberGuard
    {
        VmImpl &vm;
        VmFiber *outerFiber;
        bool reentrant = false;
        bool committed = false;

        FiberGuard(VmImpl &v, VmFiber *o, bool r) noexcept
            : vm(v), outerFiber(o), reentrant(r)
        {}

        void finish(bool exportVars)
        {
            if (committed)
                return;
            committed = true;
            if (VmFiber *cur = vm.fibers.current()) {
                if (!cur->frames.empty()) {
                    if (exportVars)
                        vm_env::exportTopLevelVariables(vm);
                    if (reentrant) {
                        if (auto *ctl = vm.debugCtl()) {
                            for (keel::usize i = 0u; i < cur->frames.size(); ++i)
                                ctl->popFrame();
                        }
                    }
                }
            }
            vm.fibers.popFiber(vm.host);
            if (outerFiber && vm.fibers.current() == outerFiber)
                vm_env::importFiberGlobals(vm.host, *outerFiber);
        }

        ~FiberGuard() { finish(/*exportVars=*/!reentrant); }
        FiberGuard(const FiberGuard &) = delete;
        FiberGuard &operator=(const FiberGuard &) = delete;
    } guard(*this, outer, reentrant);

    const DebugAction effAction = reentrant ? DebugAction::Continue : DebugAction::StepInto;
    ExecStatus status = startExecutionOn(fib, chunk, args, nargs, effAction,
                                         scriptScope, callerDynVars, /*resetDebugState=*/!reentrant);

    if (status == ExecStatus::Paused) {
        guard.finish(/*exportVars=*/!reentrant);
        throw DebugStopException();
    }

    Value result = keel::move(fib.lastResult);
    lastCompletedResult = result;
    lastScriptReturnedEarly = fib.explicitScriptReturn;
    guard.finish(/*exportVars=*/true);
    return result;
}

keel::Array<Value> VmImpl::callReentrant(const BytecodeChunk &chunk, keel::ArrayRef<Value> args,
                                         keel::usize nargout, keel::StringRef ownerClass,
                                         bool isCtor, const Value *ctorSeed)
{
    const keel::usize nUpvals = chunk.upvalueParamRegs.size();
    const bool va = !chunk.paramNames.empty() && chunk.paramNames.back() == "varargin";
    const keel::usize reqOuts = keel::max<keel::usize>(nargout, 1u);
    if (!chunk.isAnonymous && host.hasTieredJitHook() && debugCtl() == nullptr
        && chunk.sourceCode && !chunk.sourceCode->empty()
        && ownerClass.empty() && !isCtor && ctorSeed == nullptr
        && !va && nUpvals == 0u && args.size() == keel::as<keel::usize>(chunk.numParams)
        && !chunk.hasArgumentsBlock
        && chunk.globalNames.empty() && chunk.persistentNames.empty()
        && !chunk.mayUseInputname
        && (reqOuts <= 1u || chunk.returnNames.size() >= reqOuts)) {
        keel::Array<Value> jitOuts;
        jitOuts.resize(reqOuts);
        const bool jitHit = host.invokeTieredJit(
            chunk.name, chunk.sourceCode->as_ref(),
            chunk.sourceFingerprint(), args, nargout,
            keel::MutArrayRef<Value>(jitOuts.data(), reqOuts));
        if (jitHit) {
            if (reqOuts == 1u && jitOuts[0].isUnset())
                jitOuts.clear();
            return jitOuts;
        }
    }

    VmFiber *outer = fibers.current();
    const bool reentrant = (outer != nullptr) || fibers.hasParked();
    if (outer)
        vm_env::exportFiberGlobals(host, *outer);

    // Preserve lastVarMap so top-level exports of the outer run aren't clobbered.
    keel::Array<keel::Pair<keel::String, Value>> savedVarMap = keel::move(lastVarMap);
    VmFiber &fib = fibers.pushFiber(reentrant);

    struct Restorer
    {
        VmImpl &vm;
        VmFiber *outerFiber;
        keel::Array<keel::Pair<keel::String, Value>> savedVarMap;
        bool done = false;

        Restorer(VmImpl &v, VmFiber *o, keel::Array<keel::Pair<keel::String, Value>> svm)
            : vm(v), outerFiber(o), savedVarMap(keel::move(svm))
        {}

        void run()
        {
            if (done)
                return;
            done = true;
            vm.fibers.popFiber(vm.host);
            vm.lastVarMap = keel::move(savedVarMap);
            if (outerFiber && vm.fibers.current() == outerFiber)
                vm_env::importFiberGlobals(vm.host, *outerFiber);
        }
        ~Restorer() { run(); }
        Restorer(const Restorer &) = delete;
        Restorer &operator=(const Restorer &) = delete;
    } restorer(*this, outer, keel::move(savedVarMap));

    const keel::usize nout = keel::max<keel::usize>(nargout, 1);
    const bool multi = nout > 1;
    keel::Array<Value> argbuf(args);

    pushCallFrame(chunk, argbuf.empty() ? nullptr : argbuf.data(),
                  argbuf.size(), /*destReg=*/0, nout,
                  /*isMulti=*/multi, /*outBase=*/0, /*nout=*/keel::as<keel::u16>(nout),
                  ownerClass, isCtor, ctorSeed, /*allowTieredJit=*/false);

    ExecStatus status = dispatchLoop();
    if (status == ExecStatus::Paused) {
        restorer.run();
        throw DebugStopException();
    }

    keel::Array<Value> results;
    if (!fib.returnBuf.empty()) {
        results = keel::move(fib.returnBuf);
        fib.returnBuf.clear();
    } else if (!fib.lastResult.isUnset()) {
        results.push_back(keel::move(fib.lastResult));
    }
    fib.lastResult = Value();
    return results;
}

// ── Paused fiber park/unpark (zero-copy debug eval) ──────────

keel::UniquePtr<VM::PausedState> VmImpl::savePausedState()
{
    if (VmFiber *cur = fibers.current())
        vm_env::exportFiberGlobals(host, *cur);
    auto s = keel::make_unique<VM::PausedState>();
    s->fiber = fibers.parkCurrent();
    return s;
}

void VmImpl::restorePausedState(keel::UniquePtr<VM::PausedState> s)
{
    if (!s || !s->fiber)
        return;
    fibers.unpark(keel::move(s->fiber), host);
    if (VmFiber *cur = fibers.current())
        vm_env::importFiberGlobals(host, *cur);
}

// ── Debug-aware execution API ───────────────────────────────

void VmImpl::abortPausedExecution()
{
    debug.clearPause();
    while (!fibers.empty() && !fibers.current()->onCppStack) {
        if (!fibers.current()->frames.empty())
            vm_env::exportTopLevelVariables(*this);
        fibers.popFiber(host);
    }
}

ExecStatus VmImpl::startExecution(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                                  DebugAction initialAction)
{
    abortPausedExecution();

    VmFiber *outer = fibers.current();
    const bool reentrant = (outer != nullptr) || fibers.hasParked();
    if (outer)
        vm_env::exportFiberGlobals(host, *outer);

    VmFiber &fib = fibers.pushFiber(reentrant);
    ExecStatus status = ExecStatus::Completed;
    try {
        status = startExecutionOn(fib, chunk, args, nargs, initialAction, nullptr, nullptr,
                                  /*resetDebugState=*/!reentrant);
    } catch (...) {
        if (!reentrant && !fib.frames.empty())
            vm_env::exportTopLevelVariables(*this);
        if (reentrant) {
            if (auto *ctl = debugCtl()) {
                for (keel::usize i = 0u; i < fib.frames.size(); ++i)
                    ctl->popFrame();
            }
        }
        fibers.popFiber(host);
        if (outer && fibers.current() == outer)
            vm_env::importFiberGlobals(host, *outer);
        throw;
    }
    if (status == ExecStatus::Completed) {
        lastCompletedResult = keel::move(fib.lastResult);
        lastScriptReturnedEarly = fib.explicitScriptReturn;
        fibers.popFiber(host);
        if (outer && fibers.current() == outer)
            vm_env::importFiberGlobals(host, *outer);
    }
    return status;
}

ExecStatus VmImpl::startExecutionOn(VmFiber &fib, const BytecodeChunk &chunk,
                                    const Value *args, keel::usize nargs,
                                    DebugAction initialAction, Environment *scriptScope,
                                    keel::HashMap<keel::String, Value> *callerDynVars,
                                    bool resetDebugState)
{
    const keel::u32 nregs = chunk.numRegisters;
    const keel::usize pc = args ? keel::min(nargs, keel::as<keel::usize>(chunk.numParams)) : 0;
    keel::Array<Value> argsCopy(pc);
    for (keel::usize i = 0; i < pc; ++i)
        argsCopy[i] = args[i];

    fib.ensureRegCapacity(nregs, host.debugHook());
    Value *baseR = fib.regStack.data();

    for (keel::u32 i = 0; i < nregs; ++i)
        baseR[i] = Value();
    for (keel::usize i = 0; i < pc; ++i)
        baseR[i] = keel::move(argsCopy[i]);

    fib.regStackTop = nregs;

    CallFrame cf;
    cf.chunk = &chunk;
    cf.ip = chunk.code.data();
    cf.R = baseR;
    cf.regBase = 0;
    cf.nregs = nregs;
    cf.forStackBase = 0;
    cf.tryStackBase = 0;
    cf.isScriptFrame = true;
    cf.scriptScope = scriptScope;
    cf.originDepth = host.scriptOriginDepth();
    if (chunk.originKnown) {
        cf.scriptFile = chunk.originFile.clone();
    } else if (const keel::String *sf = host.currentScriptFile()) {
        cf.scriptFile = sf->clone();
    }
    if (callerDynVars)
        cf.dynVars = callerDynVars;
    fib.frames.push_back(keel::move(cf));

    if (auto *ctl = debugCtl()) {
        if (resetDebugState)
            ctl->reset(initialAction);
        DebugCallFrame sf;
        sf.file = fib.frames.back().scriptFile.clone();
        sf.functionName = chunk.name.clone();
        sf.chunk = &chunk;
        sf.registers = baseR;
        ctl->pushFrame(keel::move(sf));
    }

    return dispatchLoop();
}

ExecStatus VmImpl::resumeExecution()
{
    if (!fibers.hasActiveFrames())
        return ExecStatus::Completed;

    if (debug.atErrorPause) {
        keel::UniquePtr<Error> ep = debug.takePausedError();
        if (VmFiber *cur = fibers.current(); cur && !cur->isReentrantEval && !cur->frames.empty())
            vm_env::exportTopLevelVariables(*this);
        fibers.popFiber(host);
        if (ep)
            throw keel::move(*ep);
        return ExecStatus::Completed;
    }

    ExecStatus status = ExecStatus::Completed;
    try {
        status = dispatchLoop();
    } catch (...) {
        if (VmFiber *cur = fibers.current(); cur && !cur->isReentrantEval && !cur->frames.empty())
            vm_env::exportTopLevelVariables(*this);
        fibers.popFiber(host);
        if (VmFiber *below = fibers.current())
            vm_env::importFiberGlobals(host, *below);
        throw;
    }
    if (status == ExecStatus::Completed) {
        if (VmFiber *fib = fibers.current()) {
            lastCompletedResult = keel::move(fib->lastResult);
            lastScriptReturnedEarly = fib->explicitScriptReturn;
        }
        fibers.popFiber(host);
        if (VmFiber *below = fibers.current())
            vm_env::importFiberGlobals(host, *below);
    }
    return status;
}

} // namespace numkit
