// src/vm/vm_frame.cpp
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
#include <numkit/core/engine.hpp>
#include "vm/vm.hpp"
#include "debug/debugger.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include "vm/vm_internal.hpp"

namespace numkit {

struct VM::PausedState
{
    keel::UniquePtr<VmFiber> fiber;
};

VM::VM(Engine &engine, const CodeRegistry &codeReg)
    : host_(engine, codeReg)
{}

VM::~VM() = default;

Environment &VM::frameScriptEnv(const CallFrame &f) const
{
    return f.scriptScope ? *f.scriptScope : host_.workspaceEnv();
}

keel::i32 VM::callDepth() const
{
    keel::i32 d = 0;
    fibers_.forEachFiberTopDown([&](const VmFiber &fib, bool) {
        for (const auto &f : fib.frames) {
            if (!f.isScriptFrame)
                ++d;
        }
    });
    return d;
}

bool VM::hasActiveFrameNamed(keel::StringRef funcName) const
{
    bool found = false;
    fibers_.forEachFiberTopDown([&](const VmFiber &fib, bool) {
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
// Public execution & re-entrancy API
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
    VmFiber *outer = fibers_.current();
    const bool reentrant = (outer != nullptr) || fibers_.hasParked();
    if (outer)
        exportFiberGlobals(host_, *outer);

    VmFiber &fib = fibers_.pushFiber(reentrant);

    struct FiberGuard
    {
        VM &vm;
        VmFiber *outerFiber;
        bool reentrant = false;
        bool committed = false;

        FiberGuard(VM &v, VmFiber *o, bool r) noexcept
            : vm(v), outerFiber(o), reentrant(r)
        {}

        void finish(bool exportVars)
        {
            if (committed)
                return;
            committed = true;
            if (VmFiber *cur = vm.fibers_.current()) {
                if (!cur->frames.empty()) {
                    if (exportVars)
                        vm.exportTopLevelVariables();
                }
            }
            vm.fibers_.popFiber(vm.host_);
            if (outerFiber && vm.fibers_.current() == outerFiber)
                importFiberGlobals(vm.host_, *outerFiber);
        }

        ~FiberGuard() { finish(/*exportVars=*/!reentrant); }
        FiberGuard(const FiberGuard &) = delete;
        FiberGuard &operator=(const FiberGuard &) = delete;
    } guard(*this, outer, reentrant);

    ExecStatus status = startExecutionOn(fib, chunk, args, nargs, DebugAction::StepInto,
                                         scriptScope, callerDynVars);

    if (status == ExecStatus::Paused) {
        guard.finish(/*exportVars=*/!reentrant);
        throw DebugStopException();
    }

    Value result = keel::move(fib.lastResult);
    lastCompletedResult_ = result;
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
    if (!chunk.isAnonymous && host_.hasTieredJitHook() && debugCtl() == nullptr
        && chunk.sourceCode && !chunk.sourceCode->empty()
        && ownerClass.empty() && !isCtor && ctorSeed == nullptr
        && !va && nUpvals == 0u && args.size() == keel::as<keel::usize>(chunk.numParams)
        && !chunk.hasArgumentsBlock
        && chunk.globalNames.empty() && chunk.persistentNames.empty()
        && !chunk.mayUseInputname
        && (reqOuts <= 1u || chunk.returnNames.size() >= reqOuts)) {
        keel::Array<Value> jitOuts;
        jitOuts.resize(reqOuts);
        const bool jitHit = host_.tieredJitFastHook()
            ? host_.tieredJitFastHook()(host_.engineForCallback(), chunk.name, chunk.sourceCode->as_ref(),
                                        chunk.sourceFingerprint(), args, nargout,
                                        keel::MutArrayRef<Value>(jitOuts.data(), reqOuts))
            : host_.tieredJitHook()(host_.engineForCallback(), chunk.name, chunk.sourceCode->as_ref(),
                                    args, nargout,
                                    keel::MutArrayRef<Value>(jitOuts.data(), reqOuts));
        if (jitHit) {
            if (reqOuts == 1u && jitOuts[0].isUnset())
                jitOuts.clear();
            return jitOuts;
        }
    }

    VmFiber *outer = fibers_.current();
    const bool reentrant = (outer != nullptr) || fibers_.hasParked();
    if (outer)
        exportFiberGlobals(host_, *outer);

    // Preserve lastVarMap_ so top-level exports of the outer run aren't clobbered.
    keel::Array<keel::Pair<keel::String, Value>> savedVarMap = keel::move(lastVarMap_);
    VmFiber &fib = fibers_.pushFiber(reentrant);

    struct Restorer
    {
        VM &vm;
        VmFiber *outerFiber;
        keel::Array<keel::Pair<keel::String, Value>> savedVarMap;
        bool done = false;

        Restorer(VM &v, VmFiber *o, keel::Array<keel::Pair<keel::String, Value>> svm)
            : vm(v), outerFiber(o), savedVarMap(keel::move(svm))
        {}

        void run()
        {
            if (done)
                return;
            done = true;
            vm.fibers_.popFiber(vm.host_);
            vm.lastVarMap_ = keel::move(savedVarMap);
            if (outerFiber && vm.fibers_.current() == outerFiber)
                importFiberGlobals(vm.host_, *outerFiber);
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

keel::UniquePtr<VM::PausedState> VM::savePausedState()
{
    if (VmFiber *cur = fibers_.current())
        exportFiberGlobals(host_, *cur);
    auto s = keel::make_unique<PausedState>();
    s->fiber = fibers_.parkCurrent();
    return s;
}

void VM::restorePausedState(keel::UniquePtr<PausedState> s)
{
    if (!s || !s->fiber)
        return;
    fibers_.unpark(keel::move(s->fiber), host_);
    if (VmFiber *cur = fibers_.current())
        importFiberGlobals(host_, *cur);
}

// ── Debug-aware execution API ───────────────────────────────

void VM::abortPausedExecution()
{
    debug_.clearPause();
    while (!fibers_.empty() && !fibers_.current()->onCppStack) {
        if (!fibers_.current()->frames.empty())
            exportTopLevelVariables();
        fibers_.popFiber(host_);
    }
}

ExecStatus VM::startExecution(const BytecodeChunk &chunk, const Value *args, keel::usize nargs,
                              DebugAction initialAction)
{
    abortPausedExecution();

    VmFiber *outer = fibers_.current();
    const bool reentrant = (outer != nullptr) || fibers_.hasParked();
    if (outer)
        exportFiberGlobals(host_, *outer);

    VmFiber &fib = fibers_.pushFiber(reentrant);
    ExecStatus status = ExecStatus::Completed;
    try {
        status = startExecutionOn(fib, chunk, args, nargs, initialAction, nullptr, nullptr);
    } catch (...) {
        fibers_.popFiber(host_);
        if (outer && fibers_.current() == outer)
            importFiberGlobals(host_, *outer);
        throw;
    }
    if (status == ExecStatus::Completed) {
        lastCompletedResult_ = keel::move(fib.lastResult);
        fibers_.popFiber(host_);
        if (outer && fibers_.current() == outer)
            importFiberGlobals(host_, *outer);
    }
    return status;
}

ExecStatus VM::startExecutionOn(VmFiber &fib, const BytecodeChunk &chunk,
                                const Value *args, keel::usize nargs,
                                DebugAction initialAction, Environment *scriptScope,
                                keel::HashMap<keel::String, Value> *callerDynVars)
{
    const keel::u32 nregs = chunk.numRegisters;
    const keel::usize pc = args ? keel::min(nargs, keel::as<keel::usize>(chunk.numParams)) : 0;
    keel::Array<Value> argsCopy(pc);
    for (keel::usize i = 0; i < pc; ++i)
        argsCopy[i] = args[i];

    fib.ensureRegCapacity(nregs, host_.debugController());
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
    cf.originDepth = host_.scriptOriginDepth();
    if (chunk.originKnown) {
        cf.scriptFile = chunk.originFile.clone();
    } else if (const keel::String *sf = host_.currentScriptFile()) {
        cf.scriptFile = sf->clone();
    }
    if (callerDynVars)
        cf.dynVars = callerDynVars;
    fib.frames.push_back(keel::move(cf));

    if (auto *ctl = debugCtl()) {
        ctl->reset(initialAction);
        StackFrame sf;
        sf.file = fib.frames.back().scriptFile.clone();
        sf.functionName = chunk.name.clone();
        sf.chunk = &chunk;
        sf.registers = baseR;
        ctl->pushFrame(keel::move(sf));
    }

    return dispatchLoop();
}

ExecStatus VM::resumeExecution()
{
    if (!fibers_.hasActiveFrames())
        return ExecStatus::Completed;

    if (debug_.atErrorPause) {
        keel::UniquePtr<Error> ep = debug_.takePausedError();
        fibers_.popFiber(host_);
        if (ep)
            throw keel::move(*ep);
        return ExecStatus::Completed;
    }

    ExecStatus status = ExecStatus::Completed;
    try {
        status = dispatchLoop();
    } catch (...) {
        fibers_.popFiber(host_);
        if (VmFiber *below = fibers_.current())
            importFiberGlobals(host_, *below);
        throw;
    }
    if (status == ExecStatus::Completed) {
        if (VmFiber *fib = fibers_.current())
            lastCompletedResult_ = keel::move(fib->lastResult);
        fibers_.popFiber(host_);
        if (VmFiber *below = fibers_.current())
            importFiberGlobals(host_, *below);
    }
    return status;
}

DebugController *VM::debugCtl()
{
    return host_.debugController();
}

} // namespace numkit
