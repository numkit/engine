// src/vm/frame_call.cpp
// Non-recursive call-frame push/pop and for-loop variable assignment.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/string.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/internal.hpp"
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>

namespace numkit {

void VmImpl::pushCallFrame(const BytecodeChunk &inChunk, const Value *args, keel::usize nargs,
                           keel::u16 destReg, keel::usize nargout,
                           bool isMulti, keel::u16 outBase, keel::u16 nout,
                           keel::StringRef ownerClass, bool isCtor,
                           const Value *ctorSeed, bool allowTieredJit,
                           bool packCsl,
                           const keel::Arc<BytecodeChunk> *knownOwner)
{
    keel::Arc<BytecodeChunk> debugRecompiledOwner;
    const BytecodeChunk *targetChunk = &inChunk;
    if (debugCtl() != nullptr && inChunk.hasBlockFusion) {
        debugRecompiledOwner = host.ensureUnfusedChunkForDebug(inChunk);
        if (debugRecompiledOwner) {
            targetChunk = debugRecompiledOwner.get();
            knownOwner = &debugRecompiledOwner;
        }
    }
    const BytecodeChunk &funcChunk = *targetChunk;

    host.checkCancelled();
    const keel::i32 maxRec = host.maxRecursionDepth();
    if (callDepth() >= maxRec)
        throw numkit::Error(
            keel::format("Maximum recursion depth ({}) exceeded", maxRec).c_str(),
            0, 0, "", "", "numkit:recursionLimit");

    const keel::usize nUpvals = funcChunk.upvalueParamRegs.size();
    const keel::usize userNargs = (nargs >= nUpvals) ? (nargs - nUpvals) : nargs;

    // varargin: the LAST declared parameter absorbs extras (1xN cell,
    // empty 0x0 when none) — same semantics as the reference engine.
    const bool va = !funcChunk.paramNames.empty()
                    && funcChunk.paramNames.back() == "varargin";
    const bool hasArgExtra = funcChunk.hasArgumentsExtra;
    if (!va && !hasArgExtra && userNargs > keel::as<keel::usize>(funcChunk.numParams))
        throw numkit::Error(
            keel::format("Too many input arguments for function '{}'", funcChunk.name).c_str());

    const keel::usize maxPos = hasArgExtra
        ? keel::as<keel::usize>(funcChunk.argumentsFixedParams)
        : keel::as<keel::usize>(funcChunk.numParams);
    keel::u32 nregs = funcChunk.numRegisters;
    keel::usize pc = keel::min(userNargs, maxPos);

    // Copy args, upvalue boxes, varargin, and ctorSeed BEFORE ensureRegStackCapacity,
    // since `args` or `ctorSeed` may point into caller registers inside regStack_.
    // Use stack buffers for common arities to avoid heap allocation per call.
    Value smallArgs[16];
    keel::Array<Value> bigArgs;
    Value *argsPtr = (pc <= 16) ? smallArgs : (bigArgs.resize(pc), bigArgs.data());
    for (keel::usize i = 0; i < pc; ++i)
        argsPtr[i] = args[i];

    // Tiered Native JIT fast-path: intercept pure user functions & file-private
    // subfunctions when a TieredJitHook is attached and no debugger is active.
    VmFiber &fib = activeFiber();
    if (allowTieredJit && !funcChunk.isAnonymous && host.hasTieredJitHook()
        && !fib.frames.empty() && debugCtl() == nullptr
        && funcChunk.sourceCode && !funcChunk.sourceCode->empty()
        && ownerClass.empty() && !isCtor && ctorSeed == nullptr
        && !va && nUpvals == 0 && userNargs == keel::as<keel::usize>(funcChunk.numParams)
        && !funcChunk.hasArgumentsBlock
        && funcChunk.globalNames.empty() && funcChunk.persistentNames.empty()
        && !funcChunk.mayUseInputname
        && (!isMulti || funcChunk.returnNames.size() >= keel::as<keel::usize>(nout))) {
        const keel::usize reqOuts = isMulti ? keel::as<keel::usize>(nout) : keel::usize{1};
        Value             smallOuts[8];
        keel::Array<Value> bigOuts;
        Value *outsPtr = (reqOuts <= 8) ? smallOuts : (bigOuts.resize(reqOuts), bigOuts.data());
        const keel::usize effNargout = isMulti ? keel::as<keel::usize>(nout) : nargout;
        const bool jitHit = host.invokeTieredJit(
            funcChunk.name, funcChunk.sourceCode->as_ref(),
            funcChunk.sourceFingerprint(),
            keel::ArrayRef<Value>(argsPtr, pc),
            effNargout,
            keel::MutArrayRef<Value>(outsPtr, reqOuts));
        if (jitHit) {
            CallFrame &caller = fib.frames.back();
            if (isMulti) {
                if (packCsl) {
                    Value csl = cells::createCsl(reqOuts, host.allocator());
                    for (keel::usize i = 0; i < reqOuts; ++i)
                        cells::cslAtMut(csl, i) = keel::move(outsPtr[i]);
                    caller.R[outBase] = keel::move(csl);
                } else {
                    for (keel::usize i = 0; i < reqOuts; ++i)
                        caller.R[outBase + i] = keel::move(outsPtr[i]);
                }
            } else {
                caller.R[destReg] = keel::move(outsPtr[0]);
            }
            fib.returnBuf.clear();
            return;
        }
    }

    Value smallUpvals[8];
    keel::Array<Value> bigUpvals;
    Value *upvalsPtr = (nUpvals <= 8) ? smallUpvals : (bigUpvals.resize(nUpvals), bigUpvals.data());
    if (nUpvals > 0 && nargs >= nUpvals) {
        for (keel::usize i = 0; i < nUpvals; ++i)
            upvalsPtr[i] = args[userNargs + i];
    }

    Value vaCell;
    if (va) {
        const keel::usize required = funcChunk.numParams - 1;
        vaCell = userNargs > required
                     ? cells::create(1, userNargs - required, host.allocator())
                     : cells::create(0, 0, host.allocator());
        for (keel::usize i = required; i < userNargs; ++i)
            cells::atMut(vaCell, i - required) = args[i];
    }

    Value extraArgsCell;
    if (hasArgExtra) {
        const keel::usize fixed = keel::as<keel::usize>(funcChunk.argumentsFixedParams);
        extraArgsCell = userNargs > fixed
                            ? cells::create(1, userNargs - fixed, host.allocator())
                            : cells::create(0, 0, host.allocator());
        for (keel::usize i = fixed; i < userNargs; ++i)
            cells::atMut(extraArgsCell, i - fixed) = args[i];
    }

    Value seedCopy;
    const bool hasSeed = (ctorSeed != nullptr && !funcChunk.returnNames.empty());
    if (hasSeed)
        seedCopy = *ctorSeed;

    fib.ensureRegCapacity(fib.regStackTop + nregs, debugCtl());

    // Allocate registers
    Value *newR = fib.regStack.data() + fib.regStackTop;
    for (keel::u32 i = 0; i < nregs; ++i)
        newR[i] = Value();

    for (keel::usize i = 0; i < nUpvals; ++i) {
        keel::u16 uvReg = funcChunk.upvalueParamRegs[i];
        if (uvReg < nregs)
            newR[uvReg] = keel::move(upvalsPtr[i]);
    }

    for (keel::usize i = 0; i < pc; ++i)
        newR[i] = keel::move(argsPtr[i]);

    if (va) {
        if (funcChunk.vararginReg < nregs) {
            newR[funcChunk.vararginReg] = keel::move(vaCell);
        } else {
            for (const auto &[vname, reg] : funcChunk.varMap)
                if (vname == "varargin" && reg < nregs) {
                    newR[reg] = keel::move(vaCell);
                    break;
                }
        }
    }

    if (hasArgExtra && funcChunk.argumentsExtraReg < nregs)
        newR[funcChunk.argumentsExtraReg] = keel::move(extraArgsCell);

    // Inject nargin/nargout into function scope in O(1)
    if (funcChunk.narginReg < nregs)
        newR[funcChunk.narginReg] = Value::scalar(keel::as<keel::f64>(userNargs), nullptr);
    if (funcChunk.nargoutReg < nregs)
        newR[funcChunk.nargoutReg] = Value::scalar(keel::as<keel::f64>(nargout), nullptr);
    if (funcChunk.narginReg == kInvalidReg && funcChunk.nargoutReg == kInvalidReg) {
        for (const auto &[vname, reg] : funcChunk.varMap) {
            if (vname == "nargin" && reg < nregs)
                newR[reg] = Value::scalar(keel::as<keel::f64>(userNargs), nullptr);
            else if (vname == "nargout" && reg < nregs)
                newR[reg] = Value::scalar(keel::as<keel::f64>(nargout), nullptr);
        }
    }

    if (hasSeed) {
        if (funcChunk.firstReturnReg < nregs) {
            newR[funcChunk.firstReturnReg] = keel::move(seedCopy);
        } else {
            const keel::String &rn = funcChunk.returnNames[0];
            for (const auto &[vname, reg] : funcChunk.varMap)
                if (vname == rn && reg < nregs) {
                    newR[reg] = keel::move(seedCopy);
                    break;
                }
        }
    }

    // Sync caller's live global/persistent registers before importing into callee
    if (!fib.frames.empty()) {
        const auto &cf0 = fib.frames.back();
        if (cf0.chunk && (!cf0.chunk->globalNames.empty() || !cf0.chunk->persistentNames.empty())) {
            vm_env::exportChunkGlobalsAndPersistents(host, host.globalsEnv(), *cf0.chunk, cf0.R,
                                                     cf0.nregs, cf0.isScriptFrame);
        }
    }

    // Import global and persistent variables (seed [] if uninitialized)
    if (!funcChunk.globalNames.empty() || !funcChunk.persistentNames.empty()) {
        vm_env::importChunkGlobalsAndPersistents(host, host.globalsEnv(), funcChunk, newR, nregs,
                                                 /*isTopLevel=*/false, /*seedMissing=*/true);
    }

    // Pre-compute caller's CALL-site arg names only when callee may inspect inputname(k).
    keel::Array<keel::String> callerArgNames;
    if (funcChunk.mayUseInputname && !fib.frames.empty()) {
        const auto &callerFrame = fib.frames.back();
        if (callerFrame.chunk && callerFrame.ip
            && callerFrame.ip > callerFrame.chunk->code.data()) {
            keel::usize callIdx = keel::as<keel::usize>(
                (callerFrame.ip - 1) - callerFrame.chunk->code.data());
            if (const auto *argNames = callerFrame.chunk->callSiteArgNames.get(
                    keel::as<keel::u32>(callIdx)))
                callerArgNames = argNames->clone();
        }
    }

    const keel::usize originDepth = host.scriptOriginDepth();
    if (funcChunk.originKnown) {
        const keel::String *curOrigin = host.currentScriptOrigin();
        const keel::String *curDir = host.currentScriptDir();
        const keel::String *curFile = host.currentScriptFile();
        const bool sameOrigin = originDepth > 0u
            && ((curOrigin ? curOrigin->as_ref() : keel::StringRef{}) == funcChunk.originFs.as_ref())
            && ((curDir ? curDir->as_ref() : keel::StringRef{}) == funcChunk.originDir.as_ref())
            && ((curFile ? curFile->as_ref() : keel::StringRef{}) == funcChunk.originFile.as_ref());
        if (!sameOrigin)
            host.pushScriptOrigin(funcChunk.originFs, funcChunk.originDir,
                                  funcChunk.originFile);
    }

    // Push call frame
    CallFrame cf;
    if (knownOwner != nullptr && knownOwner->get() == &funcChunk) {
        cf.chunkOwner = *knownOwner;
    } else if (!funcChunk.name.empty()) {
        cf.chunkOwner = host.code().findArc(funcChunk.name);
        if (cf.chunkOwner.get() != &funcChunk)
            cf.chunkOwner = {};
    }
    cf.chunk = &funcChunk;
    cf.ip = funcChunk.code.data();
    cf.R = newR;
    cf.regBase = fib.regStackTop;
    cf.nregs = nregs;
    cf.forStackBase = fib.forStack.size();
    cf.tryStackBase = fib.tryStack.size();
    cf.destReg = destReg;
    cf.nargin = userNargs;
    cf.nargout = nargout;
    cf.isMultiReturn = isMulti;
    cf.outBase = outBase;
    cf.nout = nout;
    if (!ownerClass.empty())
        cf.ownerClass = keel::String::from(ownerClass);
    cf.isCtor = isCtor;
    cf.packCsl = packCsl;
    cf.originDepth = originDepth;
    if (!funcChunk.originKnown) {
        if (const keel::String *sf = host.currentScriptFile())
            cf.scriptFile = sf->clone();
    }
    cf.callerArgNames = keel::move(callerArgNames);
    fib.frames.push_back(keel::move(cf));

    fib.regStackTop += nregs;

    // Push debug frame
    if (auto *ctl = debugCtl()) {
        DebugCallFrame sf;
        sf.file = funcChunk.originKnown
            ? funcChunk.originFile.clone()
            : fib.frames.back().scriptFile.clone();
        sf.functionName = funcChunk.name.clone();
        sf.chunk = &funcChunk;
        sf.registers = newR;
        ctl->pushFrame(keel::move(sf));
    }
}

void VmImpl::popCallFrame(Value retVal)
{
    VmFiber &fib = activeFiber();
    CallFrame &frame = fib.frames.back();

    keel::Arc<VmContinuation> cont = keel::move(frame.cont);
    const keel::usize originDepth = frame.originDepth;

    if (auto *ctl = debugCtl()) {
        auto &stack = ctl->callStack();
        if (stack.size() >= 2 && fib.frames.size() >= 2)
            stack[stack.size() - 2].registers = fib.frames[fib.frames.size() - 2].R;
        ctl->popFrame();
    }

    bool isScriptFrame = frame.isScriptFrame;
    const bool hadLocalScriptScope = frame.hasLocalScriptScope;
    const bool isMultiReturn = frame.isMultiReturn;
    const bool packCsl = frame.packCsl;
    const keel::u16 outBase = frame.outBase;
    const keel::u16 nout = frame.nout;
    const keel::u16 destReg = frame.destReg;

    if (frame.chunk && (!frame.chunk->globalNames.empty() || !frame.chunk->persistentNames.empty())) {
        vm_env::exportChunkGlobalsAndPersistents(host, host.globalsEnv(), *frame.chunk, frame.R,
                                                 frame.nregs, isScriptFrame);
    }

    if (isScriptFrame && frame.chunk) {
        if (!fib.frames.empty() && fib.frames.size() >= 2u) {
            Environment *targetEnv = frame.scriptScope ? frame.scriptScope : &host.workspaceEnv();
            vm_env::syncNestedScriptFrameToCaller(*this, frame, fib.frames[fib.frames.size() - 2u]);
            if (frame.returnScriptAns) {
                if (const Value *ansVal = targetEnv->getLocal("ans");
                    ansVal && !ansVal->isUnset() && !ansVal->isDeleted()) {
                    retVal = *ansVal;
                } else {
                    retVal = Value();
                }
            } else {
                retVal = Value();
            }
        } else {
            vm_env::rebuildLocalVarMap(lastVarMap, *frame.chunk, frame.R, frame.nregs, frame.dynVars);
        }
    }

    for (keel::u32 i = 0; i < frame.nregs; ++i) {
        if (!vm::isDoubleScalar(frame.R[i]) && !frame.R[i].isEmpty())
            frame.R[i] = Value();
    }

    if (frame.env && !isScriptFrame && envPool.size() < 32) {
        frame.env->reset(nullptr, nullptr);
        envPool.push_back(keel::move(frame.env));
    }

    fib.regStackTop = frame.regBase;
    fib.forStack.resize(keel::min(fib.forStack.size(), frame.forStackBase));
    fib.tryStack.resize(keel::min(fib.tryStack.size(), frame.tryStackBase));

    fib.frames.pop_back();
    if (hadLocalScriptScope)
        host.endScriptScope();
    host.truncateScriptOrigins(originDepth);

    if (cont) {
        cont->step(facade, &retVal, cont);
        return;
    }

    if (!fib.frames.empty()) {
        CallFrame &caller = fib.frames.back();
        if (caller.chunk && (!caller.chunk->globalNames.empty() || !caller.chunk->persistentNames.empty())) {
            vm_env::importChunkGlobalsAndPersistents(host, host.globalsEnv(), *caller.chunk, caller.R,
                                                     caller.nregs, caller.isScriptFrame,
                                                     /*seedMissing=*/false);
        }

        if (isMultiReturn) {
            keel::usize produced = !fib.returnBuf.empty()
                                   ? fib.returnBuf.size()
                                   : (retVal.isUnset() ? 0u : 1u);
            if (produced < nout) {
                fib.returnBuf.clear();
                throw numkit::Error("Too many output arguments.");
            }
            if (packCsl) {
                Value csl = cells::createCsl(nout, host.allocator());
                if (!fib.returnBuf.empty()) {
                    for (keel::usize i = 0; i < nout && i < fib.returnBuf.size(); ++i)
                        cells::cslAtMut(csl, i) = keel::move(fib.returnBuf[i]);
                    fib.returnBuf.clear();
                } else if (nout >= 1u) {
                    cells::cslAtMut(csl, 0u) = keel::move(retVal);
                }
                caller.R[outBase] = keel::move(csl);
            } else if (!fib.returnBuf.empty()) {
                for (keel::usize i = 0; i < nout && i < fib.returnBuf.size(); ++i)
                    caller.R[outBase + i] = keel::move(fib.returnBuf[i]);
                fib.returnBuf.clear();
            } else {
                caller.R[outBase] = keel::move(retVal);
                for (keel::usize i = 1; i < nout; ++i)
                    caller.R[outBase + i] = Value();
            }
        } else {
            caller.R[destReg] = keel::move(retVal);
            fib.returnBuf.clear();
        }
    } else {
        fib.lastResult = keel::move(retVal);
    }
    if (!isScriptFrame && host.hasPendingFinalizers()) {
        if (fib.frames.empty()) {
            Value savedLast = keel::move(fib.lastResult);
            keel::Array<Value> savedBuf = keel::move(fib.returnBuf);
            host.drainUnreferencedFinalizers();
            fib.lastResult = keel::move(savedLast);
            fib.returnBuf = keel::move(savedBuf);
        } else {
            host.drainUnreferencedFinalizers();
        }
    }
}

void VmImpl::requestCallerFrameReturn() noexcept
{
    if (VmFiber *fib = fibers.current())
        fib->pendingInlineEvalReturn = true;
}

bool VmImpl::consumePendingInlineEvalReturn()
{
    VmFiber *fibPtr = fibers.current();
    if (!fibPtr || !fibPtr->pendingInlineEvalReturn)
        return false;
    VmFiber &fib = *fibPtr;
    fib.pendingInlineEvalReturn = false;
    if (fib.frames.empty())
        return false;

    CallFrame &frame = fib.frames.back();
    if (frame.isScriptFrame || !frame.chunk) {
        fib.explicitScriptReturn = true;
        fib.returnBuf.clear();
        popCallFrame(Value());
        return true;
    }

    const BytecodeChunk &chunk = *frame.chunk;
    const auto &rnames = chunk.returnNames;
    if (rnames.empty()) {
        fib.returnBuf.clear();
        popCallFrame(Value());
        return true;
    }

    auto readRetVar = [&](keel::StringRef rname) -> Value {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (vn == rname && reg < frame.nregs) {
                Value v = readChunkVar(chunk, frame.R, frame.nregs, vn, reg);
                if (!v.isUnset() && !v.isDeleted())
                    return v;
                break;
            }
        }
        if (frame.env) {
            if (const Value *lv = frame.env->getLocal(rname);
                lv && !lv->isUnset() && !lv->isDeleted()) {
                return *lv;
            }
        }
        return Value();
    };

    if (rnames.back() == "varargout") {
        fib.returnBuf.clear();
        const keel::usize numFixed = rnames.size() - 1u;
        const Value va = readRetVar("varargout");
        const keel::usize nVa = va.isCell() ? va.numel() : 0u;
        fib.returnBuf.reserve(numFixed + nVa);
        for (keel::usize i = 0u; i < numFixed; ++i)
            fib.returnBuf.push_back(readRetVar(rnames[i].as_ref()));
        if (va.isCell()) {
            for (keel::usize i = 0u; i < nVa; ++i)
                fib.returnBuf.push_back(cells::at(va, i));
        }
        popCallFrame(!fib.returnBuf.empty() ? Value(fib.returnBuf[0]) : Value());
        return true;
    }

    if (rnames.size() == 1u) {
        fib.returnBuf.clear();
        popCallFrame(readRetVar(rnames[0].as_ref()));
        return true;
    }

    fib.returnBuf.clear();
    fib.returnBuf.reserve(rnames.size());
    for (const auto &rn : rnames)
        fib.returnBuf.push_back(readRetVar(rn.as_ref()));
    popCallFrame(!fib.returnBuf.empty() ? Value(fib.returnBuf[0]) : Value());
    return true;
}

bool VmImpl::startContinuation(keel::Arc<VmContinuation> cont)
{
    return cont->step(facade, nullptr, cont);
}

bool VmImpl::pushCallbackFrame(const Value &handle, keel::ArrayRef<Value> args,
                               keel::usize nargout, keel::Arc<VmContinuation> cont)
{
    if (!handle.isFuncHandle())
        return false;
    keel::Array<Value> withCaptures;
    if (fn_handle::captureCount(handle) > 0) {
        const keel::usize ncaps = fn_handle::captureCount(handle);
        withCaptures.reserve(args.size() + ncaps);
        for (const auto &a : args)
            withCaptures.push_back(a);
        for (keel::usize i = 0; i < ncaps; ++i)
            withCaptures.push_back(fn_handle::capture(handle, i));
        args = keel::ArrayRef<Value>(withCaptures.data(), withCaptures.size());
    }
    const keel::StringRef fhName = fn_handle::nameRef(handle);
    const UserFunction *uf = nullptr;
    VmFiber &fib = activeFiber();
    if (!fib.frames.empty() && fib.frames.back().chunk && fib.frames.back().chunk->fileSubfuncs) {
        if (const keel::String *q = fib.frames.back().chunk->fileSubfuncs->get(fhName))
            uf = host.lookupUserFunctionLocal(*q);
    }
    if (!uf)
        uf = host.lookupUserFunctionLocal(fhName);
    if (!uf)
        uf = host.lookupUserFunction(fhName, vm_env::currentCallEnv(*this));
    if (!uf) {
        if (const BytecodeChunk *fc = host.code().find(fhName)) {
            pushCallFrame(*fc, args.data(), args.size(), /*destReg=*/0, nargout,
                          /*isMulti=*/false, 0, 0, keel::StringRef{}, /*isCtor=*/false,
                          /*ctorSeed=*/nullptr, /*allowTieredJit=*/false);
            fib.frames.back().cont = keel::move(cont);
            return true;
        }
        return false;
    }
    const BytecodeChunk *cc = host.ensureClassMethodChunk(*uf);
    if (!cc)
        return false;
    pushCallFrame(*cc, args.data(), args.size(), /*destReg=*/0, nargout,
                  /*isMulti=*/false, 0, 0, keel::StringRef{}, /*isCtor=*/false,
                  /*ctorSeed=*/nullptr, /*allowTieredJit=*/false);
    fib.frames.back().cont = keel::move(cont);
    return true;
}

void VmImpl::writeRegAtOffset(keel::usize regOffset, Value val)
{
    if (VmFiber *f = fibers.current())
        f->writeRegAtOffset(regOffset, keel::move(val), debugCtl());
}

namespace {

void pushCompiledScriptFrameOnFiber(VmImpl &vm,
                                    const keel::Arc<BytecodeChunk> &scriptChunk,
                                    Environment *targetEnv,
                                    keel::UniquePtr<keel::HashMap<keel::String, Value>> seedVars,
                                    keel::u16 dstReg,
                                    bool returnScriptAns,
                                    bool hasLocalScriptScope,
                                    const Instruction *nextIp,
                                    Value *&R)
{
    VmFiber &fib = vm.activeFiber();
    CallFrame &caller = fib.frames.back();
    caller.ip = nextIp;

    const keel::u32 nregs = scriptChunk->numRegisters;
    fib.ensureRegCapacity(fib.regStackTop + nregs, vm.debugCtl());
    Value *newR = fib.regStack.data() + fib.regStackTop;
    for (keel::u32 i = 0; i < nregs; ++i)
        newR[i] = Value();

    for (const auto &g : scriptChunk->ownGlobalDecls) {
        if (targetEnv)
            targetEnv->declareGlobal(g);
        if (!vm.host.globalsEnv().get(g))
            vm.host.globalsEnv().set(g, Value::Empty);
    }

    // Seed script registers from the caller's live variable snapshot so reads work cleanly.
    if (seedVars) {
        for (const auto &entry : scriptChunk->varMap) {
            if (entry.reg >= nregs)
                continue;
            if (const Value *sv = seedVars->get(entry.name); sv && !sv->isUnset() && !sv->isDeleted())
                newR[entry.reg] = *sv;
        }
    }
    if (!scriptChunk->globalNames.empty() || !scriptChunk->persistentNames.empty()) {
        vm_env::importChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *scriptChunk,
                                                 newR, nregs, /*isTopLevel=*/true,
                                                 /*seedMissing=*/false);
    }

    const keel::usize originDepth = vm.host.scriptOriginDepth();
    vm.host.pushScriptOrigin(scriptChunk->originFs, scriptChunk->originDir,
                             scriptChunk->originFile);

    CallFrame cf;
    cf.chunkOwner = scriptChunk;
    cf.chunk = scriptChunk.get();
    cf.ip = scriptChunk->code.data();
    cf.R = newR;
    cf.regBase = fib.regStackTop;
    cf.nregs = nregs;
    cf.forStackBase = fib.forStack.size();
    cf.tryStackBase = fib.tryStack.size();
    cf.destReg = dstReg;
    cf.isScriptFrame = true;
    cf.returnScriptAns = returnScriptAns;
    cf.hasLocalScriptScope = hasLocalScriptScope;
    cf.scriptScope = targetEnv;
    cf.ownedDynVars = nullptr;
    cf.dynVars = nullptr;
    cf.originDepth = originDepth;
    cf.scriptFile = scriptChunk->originFile.clone();
    fib.frames.push_back(keel::move(cf));

    fib.regStackTop += nregs;
    R = newR;

    if (auto *ctl = vm.debugCtl()) {
        DebugCallFrame sf;
        sf.file = scriptChunk->originFile.clone();
        sf.functionName = scriptChunk->name.clone();
        sf.chunk = scriptChunk.get();
        sf.registers = newR;
        ctl->pushFrame(keel::move(sf));
    }
}

Environment *prepareCallerScopeAndSnapshot(
    VmImpl &vm,
    keel::UniquePtr<keel::HashMap<keel::String, Value>> &outSnap)
{
    VmFiber &fib = vm.activeFiber();
    CallFrame &caller = fib.frames.back();
    if (caller.chunk && (!caller.chunk->globalNames.empty() || !caller.chunk->persistentNames.empty())) {
        vm_env::exportChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *caller.chunk,
                                                 caller.R, caller.nregs, caller.isScriptFrame);
    }
    Environment *targetEnv = nullptr;
    outSnap = keel::make_unique<keel::HashMap<keel::String, Value>>();
    if (caller.isScriptFrame) {
        targetEnv = &vm.frameScriptEnv(caller);
        if (caller.chunk) {
            for (const auto &[vn, reg] : caller.chunk->varMap) {
                if (reg >= caller.nregs)
                    continue;
                const Value v = readChunkVar(*caller.chunk, caller.R, caller.nregs, vn, reg);
                if (!v.isUnset() && !v.isDeleted()) {
                    targetEnv->setLocal(vn, v);
                    outSnap->put(vn.clone(), v);
                } else if (v.isDeleted()) {
                    targetEnv->remove(vn);
                }
            }
        }
        if (caller.dynVars) {
            for (auto [dk, dv] : *caller.dynVars) {
                if (!dv.isUnset() && !dv.isDeleted()) {
                    targetEnv->setLocal(dk, dv);
                    outSnap->put(dk.clone(), dv);
                }
            }
        }
    } else {
        targetEnv = vm_env::materializeFrameEnv(vm, caller, caller.R);
    }
    if (targetEnv) {
        targetEnv->forEachLocal([&](const keel::String &n, const Value &v) {
            if (!v.isUnset() && !v.isDeleted())
                outSnap->put(n.clone(), v);
        });
    }
    return targetEnv;
}

} // namespace

bool VmImpl::tryInvokeNestedScript(keel::StringRef funcName, keel::usize nargs,
                                   keel::usize nargout, bool isMulti,
                                   keel::u16 dstReg, const Instruction *nextIp,
                                   Value *&R)
{
    if (fibers.empty() || fibers.current()->frames.empty())
        return false;
    keel::String leafName;
    if (!host.isScriptMFile(funcName, vm_env::currentCallEnv(*this), &leafName))
        return false;
    if (nargs > 0u || nargout > 0u || isMulti) {
        throw numkit::Error(
            keel::format("Attempt to execute SCRIPT {} as a function.", leafName),
            0, 0, leafName, "", "numkit:script:CalledAsFunction");
    }
    keel::UniquePtr<keel::HashMap<keel::String, Value>> snap;
    Environment *targetEnv = prepareCallerScopeAndSnapshot(*this, snap);
    bool openedScriptScope = false;
    keel::Arc<BytecodeChunk> scriptChunk = host.compileNestedScriptMFile(
        funcName, targetEnv, snap.get(), leafName, openedScriptScope);
    if (!scriptChunk) {
        if (openedScriptScope)
            host.endScriptScope();
        return false;
    }
    try {
        pushCompiledScriptFrameOnFiber(*this, scriptChunk, targetEnv, keel::move(snap),
                                       dstReg, /*returnScriptAns=*/false, openedScriptScope,
                                       nextIp, R);
    } catch (...) {
        if (openedScriptScope)
            host.endScriptScope();
        throw;
    }
    return true;
}

bool VmImpl::tryInvokeRunScript(keel::StringRef userPath, keel::usize nargout,
                                bool isMulti, keel::u16 dstReg,
                                const Instruction *nextIp, Value *&R)
{
    if (isMulti || fibers.empty() || fibers.current()->frames.empty())
        return false;
    keel::UniquePtr<keel::HashMap<keel::String, Value>> snap;
    Environment *targetEnv = prepareCallerScopeAndSnapshot(*this, snap);
    bool notScript = false;
    bool openedScriptScope = false;
    keel::Arc<BytecodeChunk> scriptChunk = host.compileRunScriptFile(
        userPath, targetEnv, snap.get(), notScript, openedScriptScope);
    if (notScript || !scriptChunk) {
        if (openedScriptScope)
            host.endScriptScope();
        return false;
    }
    try {
        pushCompiledScriptFrameOnFiber(*this, scriptChunk, targetEnv, keel::move(snap),
                                       dstReg, /*returnScriptAns=*/(nargout > 0u),
                                       openedScriptScope, nextIp, R);
    } catch (...) {
        if (openedScriptScope)
            host.endScriptScope();
        throw;
    }
    return true;
}

bool LoopContinuation::step(VM &vm, Value *prevResult,
                            const keel::Arc<VmContinuation> &self)
{
    if (prevResult) {
        results.push_back(keel::move(*prevResult));
        ++i;
    }
    if (i >= n) {
        *dest = pack ? pack(results) : Value();
        return false;
    }
    keel::Array<Value> a = makeArgs(i);
    return vm.pushCallbackFrame(handle, keel::ArrayRef<Value>(a.data(), a.size()), 1, self);
}

} // namespace numkit
