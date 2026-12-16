// src/vm/vm_frame_call.cpp
// Non-recursive call-frame push/pop and for-loop variable assignment.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/string.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/cell_ops.hpp>
#include "vm/vm_internal.hpp"

namespace numkit {

void VM::pushCallFrame(const BytecodeChunk &funcChunk, const Value *args, keel::usize nargs,
                       keel::u16 destReg, keel::usize nargout,
                       bool isMulti, keel::u16 outBase, keel::u16 nout,
                       keel::StringRef ownerClass, bool isCtor,
                       const Value *ctorSeed, bool allowTieredJit,
                       bool packCsl,
                       const keel::Arc<BytecodeChunk> *knownOwner)
{
    host_.checkCancelled();
    const keel::i32 maxRec = host_.maxRecursionDepth();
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
    if (allowTieredJit && !funcChunk.isAnonymous && host_.hasTieredJitHook()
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
        const bool jitHit = host_.tieredJitFastHook()
            ? host_.tieredJitFastHook()(host_.engineForCallback(), funcChunk.name, funcChunk.sourceCode->as_ref(),
                                          funcChunk.sourceFingerprint(),
                                          keel::ArrayRef<Value>(argsPtr, pc),
                                          effNargout,
                                          keel::MutArrayRef<Value>(outsPtr, reqOuts))
            : host_.tieredJitHook()(host_.engineForCallback(), funcChunk.name, funcChunk.sourceCode->as_ref(),
                                      keel::ArrayRef<Value>(argsPtr, pc),
                                      effNargout,
                                      keel::MutArrayRef<Value>(outsPtr, reqOuts));
        if (jitHit) {
            CallFrame &caller = fib.frames.back();
            if (isMulti) {
                if (packCsl) {
                    Value csl = cells::createCsl(reqOuts, host_.allocator());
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
                     ? cells::create(1, userNargs - required, host_.allocator())
                     : cells::create(0, 0, host_.allocator());
        for (keel::usize i = required; i < userNargs; ++i)
            cells::atMut(vaCell, i - required) = args[i];
    }

    Value extraArgsCell;
    if (hasArgExtra) {
        const keel::usize fixed = keel::as<keel::usize>(funcChunk.argumentsFixedParams);
        extraArgsCell = userNargs > fixed
                            ? cells::create(1, userNargs - fixed, host_.allocator())
                            : cells::create(0, 0, host_.allocator());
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
            exportChunkGlobalsAndPersistents(host_, host_.globalsEnv(), *cf0.chunk, cf0.R,
                                             cf0.nregs, cf0.isScriptFrame);
        }
    }

    // Import global and persistent variables (seed [] if uninitialized)
    if (!funcChunk.globalNames.empty() || !funcChunk.persistentNames.empty()) {
        importChunkGlobalsAndPersistents(host_, host_.globalsEnv(), funcChunk, newR, nregs,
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

    // m-file provenance: entering the body pushes the function's own
    // origin so mfilename()/sibling lookup see ITS file. A KNOWN-but-empty
    // origin (command-window-born function) masks the caller's file.
    // originDepth is captured before the push; every removal path
    // truncates back to it.
    const keel::usize originDepth = host_.scriptOriginDepth();
    if (funcChunk.originKnown) {
        const keel::String *curOrigin = host_.currentScriptOrigin();
        const keel::String *curDir = host_.currentScriptDir();
        const keel::String *curFile = host_.currentScriptFile();
        const bool sameOrigin = originDepth > 0u
            && ((curOrigin ? curOrigin->as_ref() : keel::StringRef{}) == funcChunk.originFs.as_ref())
            && ((curDir ? curDir->as_ref() : keel::StringRef{}) == funcChunk.originDir.as_ref())
            && ((curFile ? curFile->as_ref() : keel::StringRef{}) == funcChunk.originFile.as_ref());
        if (!sameOrigin)
            host_.pushScriptOrigin(funcChunk.originFs, funcChunk.originDir,
                                     funcChunk.originFile);
    }

    // Push call frame
    CallFrame cf;
    if (knownOwner != nullptr && knownOwner->get() == &funcChunk) {
        cf.chunkOwner = *knownOwner;
    } else if (!funcChunk.name.empty()) {
        cf.chunkOwner = host_.code().findArc(funcChunk.name);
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
        if (const keel::String *sf = host_.currentScriptFile())
            cf.scriptFile = sf->clone();
    }
    cf.callerArgNames = keel::move(callerArgNames);
    fib.frames.push_back(keel::move(cf));

    fib.regStackTop += nregs;

    // Push debug frame
    if (auto *ctl = debugCtl()) {
        StackFrame sf;
        sf.file = funcChunk.originKnown
            ? funcChunk.originFile.clone()
            : fib.frames.back().scriptFile.clone();
        sf.functionName = funcChunk.name.clone();
        sf.chunk = &funcChunk;
        sf.registers = newR;
        ctl->pushFrame(keel::move(sf));
    }
}

void VM::popCallFrame(Value retVal)
{
    VmFiber &fib = activeFiber();
    CallFrame &frame = fib.frames.back();

    // State-machine callback: detach the continuation so we can route this
    // frame's result into it (instead of a caller register) after the frame's
    // bookkeeping is unwound below.
    keel::Arc<VmContinuation> cont = keel::move(frame.cont);
    // Captured before pop_back invalidates the reference.
    const keel::usize originDepth = frame.originDepth;

    // Update parent frame's registers BEFORE popFrame —
    // so onFunctionExit sees correct parent variables.
    if (auto *ctl = debugCtl()) {
        auto &stack = ctl->callStack();
        if (stack.size() >= 2 && fib.frames.size() >= 2)
            stack[stack.size() - 2].registers = fib.frames[fib.frames.size() - 2].R;
        ctl->popFrame();
    }

    bool isScriptFrame = frame.isScriptFrame;
    const bool isMultiReturn = frame.isMultiReturn;
    const bool packCsl = frame.packCsl;
    const keel::u16 outBase = frame.outBase;
    const keel::u16 nout = frame.nout;
    const keel::u16 destReg = frame.destReg;

    if (frame.chunk && (!frame.chunk->globalNames.empty() || !frame.chunk->persistentNames.empty())) {
        exportChunkGlobalsAndPersistents(host_, host_.globalsEnv(), *frame.chunk, frame.R,
                                         frame.nregs, isScriptFrame);
    }

    if (isScriptFrame && frame.chunk)
        rebuildLocalVarMap(lastVarMap_, *frame.chunk, frame.R, frame.nregs);

    // Cleanup: release heap objects in frame
    for (keel::u32 i = 0; i < frame.nregs; ++i) {
        if (!vm::isDoubleScalar(frame.R[i]) && !frame.R[i].isEmpty())
            frame.R[i] = Value();
    }

    if (frame.env && !isScriptFrame && envPool_.size() < 32) {
        frame.env->reset(nullptr, nullptr);
        envPool_.push_back(keel::move(frame.env));
    }

    // Restore stack pointers
    fib.regStackTop = frame.regBase;
    fib.forStack.resize(keel::min(fib.forStack.size(), frame.forStackBase));
    fib.tryStack.resize(keel::min(fib.tryStack.size(), frame.tryStackBase));

    fib.frames.pop_back();
    host_.truncateScriptOrigins(originDepth);

    if (cont) {
        cont->step(*this, &retVal, cont);
        return;
    }

    if (!fib.frames.empty()) {
        CallFrame &caller = fib.frames.back();
        if (caller.chunk && (!caller.chunk->globalNames.empty() || !caller.chunk->persistentNames.empty())) {
            importChunkGlobalsAndPersistents(host_, host_.globalsEnv(), *caller.chunk, caller.R,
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
                Value csl = cells::createCsl(nout, host_.allocator());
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
    if (!isScriptFrame && host_.hasPendingFinalizers()) {
        if (fib.frames.empty()) {
            Value savedLast = keel::move(fib.lastResult);
            keel::Array<Value> savedBuf = keel::move(fib.returnBuf);
            host_.drainUnreferencedFinalizers();
            fib.lastResult = keel::move(savedLast);
            fib.returnBuf = keel::move(savedBuf);
        } else {
            host_.drainUnreferencedFinalizers();
        }
    }
}

void VM::forSetVar(Value &varReg, const ForState &fs)
{
    if (fs.lazy) {
        // Lazy colon range: compute scalar from start + index*step.
        // start/stop bounds are validated at FOR_INIT_RANGE time, so
        // here we just emit the value with no allocation.
        const keel::f64 v = fs.lazyStart + keel::as<keel::f64>(fs.index) * fs.lazyStep;
        if (vm::isDoubleScalar(varReg))
            vm::setScalarFast(varReg, v);
        else
            vm::setScalarVal(varReg, v);
        return;
    }
    if (fs.rows == 0) {
        // Scalar range — only one iteration, use safe path
        if (vm::isDoubleScalar(varReg))
            vm::setScalarFast(varReg, vm::scalarVal(fs.range));
        else
            vm::setScalarVal(varReg, vm::scalarVal(fs.range));
        return;
    }

    // Fast double row-vector / matrix path
    if (fs.rangeType == ValueType::DOUBLE && fs.data != nullptr) {
        if (fs.rows == 1) {
            if (vm::isDoubleScalar(varReg))
                vm::setScalarFast(varReg, fs.data[fs.index]);
            else
                vm::setScalarVal(varReg, fs.data[fs.index]);
            return;
        }
        keel::usize rows = fs.rows;
        auto col = Value::matrix(rows, 1, ValueType::DOUBLE, host_.allocator());
        keel::f64 *dst = col.dataMut<keel::f64>();
        const keel::f64 *src = fs.data + fs.index * rows;
        for (keel::usize r = 0; r < rows; ++r)
            dst[r] = src[r];
        varReg = keel::move(col);
        return;
    }

    // Unified path for all other ValueTypes (SINGLE, INT8..UINT64, COMPLEX,
    // LOGICAL, CHAR, CELL, STRING, STRUCT, OBJECT) and N-D arrays.
    if (fs.rows == 1) {
        varReg = elemAt(fs.range, fs.index, host_.allocator());
        return;
    }
    keel::usize colIdx = fs.index;
    varReg = indexGet2D(fs.range, nullptr, fs.rows, &colIdx, 1, host_.allocator());
}

} // namespace numkit
