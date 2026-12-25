// src/vm/call_named.cpp
// Tier 3 VM named-call single-output & multi-output dispatch executors.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/exec_ops.hpp"
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/struct_ops.hpp>
#include "vm/internal.hpp"

namespace numkit::vm_exec {

namespace {

struct RegDestContinuation : VmContinuation
{
    keel::Arc<VmContinuation> inner;
    keel::Arc<Value> outBox;
    keel::usize targetRegOffset = 0;

    RegDestContinuation(keel::Arc<VmContinuation> in,
                        keel::Arc<Value> box,
                        keel::usize offset)
        : inner(keel::move(in))
        , outBox(keel::move(box))
        , targetRegOffset(offset)
    {}

    bool step(VM &vm, Value *prevResult,
              const keel::Arc<VmContinuation> &self) override
    {
        if (inner->step(vm, prevResult, self))
            return true;
        vm.writeRegAtOffset(targetRegOffset, keel::move(*outBox));
        return false;
    }
};

bool isCallableSubsrefObject(VmImpl &vm, const Value &v)
{
    if (!v.isObject() || vm.host.shouldBypassCustomSubs(objects::classNameRef(v)))
        return false;
    const BuiltinClass *cls = vm.host.findClass(objects::classNameRef(v));
    return cls != nullptr && static_cast<bool>(cls->subsref);
}

} // namespace

bool execCallNamedResolvedSingle(VmImpl &vm, keel::u16 dstReg, keel::i32 funcIdx,
                                 keel::u16 nargoutVal, const Value *AB, keel::usize NF,
                                 Value *&R, CallFrame &frame, const Instruction *ip,
                                 keel::Array<CallCacheEntry> *resolvedFuncs)
{
    const BytecodeChunk &chunk = *frame.chunk;
    const keel::String &funcName = chunk.strings[funcIdx];

    const keel::u64 curEpoch = vm.host.callCacheEpoch();
    const Environment *scopeForImports = frame.isScriptFrame
        ? &vm.frameScriptEnv(frame)
        : frame.env.get();
    const bool hasImports = scopeForImports && scopeForImports->hasAnyActiveImports();
    const bool originStable = chunk.originKnown
        || !vm.host.currentScriptDir()
        || vm.host.currentScriptDir()->empty();

    const bool firstArgIsObj = (NF >= 1 && AB[0].isObject());
    if (resolvedFuncs != nullptr
        && !firstArgIsObj
        && funcIdx < keel::as<keel::i32>(resolvedFuncs->size())
        && (*resolvedFuncs)[funcIdx].epoch == curEpoch) {
        const auto &ce = (*resolvedFuncs)[funcIdx];
        if (ce.userChunk) {
            frame.ip = ip + 1;
            vm.pushCallFrame(*ce.userChunk, AB, NF, dstReg, nargoutVal,
                             false, 0, 0, {}, false, nullptr, true, false, &ce.ownerArc);
            return true;
        } else if (ce.isFeval && !hasImports && originStable && NF >= 1u && AB[0].isFuncHandle()) {
            return dispatchFuncHandle(vm, AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                      dstReg, nargoutVal, /*isMulti=*/false, R, frame, ip);
        } else if (ce.extFunc && !hasImports && originStable) {
            keel::ArrayRef<Value> as(AB, NF);
            Value ob[1];
            bool canHint = nargoutVal > 0 && vm::hasHeap(R[dstReg]);
            for (keel::usize i = 0; i < NF && canHint; ++i)
                if (&AB[i] == &R[dstReg])
                    canHint = false;
            if (canHint)
                ob[0] = keel::move(R[dstReg]);
            keel::MutArrayRef<Value> os(ob, 1);
            CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
            (*ce.extFunc)(as, nargoutVal, os, ctx);
            if (vm.consumePendingInlineEvalReturn())
                return true;
            R = vm.activeFiber().frames.back().R;
            R[dstReg] = keel::move(ob[0]);
            return false;
        }
    }

    if (firstArgIsObj) {
        const BuiltinClass *cls = vm.host.findClass(objects::classNameRef(AB[0]));
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(funcName)) {
                const BytecodeChunk *mc = vm.host.ensureClassMethodChunk(**mfp);
                if (mc) {
                    vm.host.enforceMethodAccess(objects::classNameRef(AB[0]), funcName);
                    frame.ip = ip + 1;
                    vm.pushCallFrame(*mc, AB, NF, dstReg, nargoutVal, false, 0, 0,
                                     (*mfp)->ownerClass, false);
                    return true;
                }
            }
            if (const auto *mfn = cls->methods.get(funcName)) {
                Value self = AB[0];
                keel::ArrayRef<Value> rest((NF > 1) ? &AB[1] : nullptr, NF - 1);
                Value out[1];
                CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
                (*mfn)(self, rest, nargoutVal, keel::MutArrayRef<Value>(out, 1), ctx);
                R[dstReg] = keel::move(out[0]);
                return false;
            }
        }
    }

    if (!firstArgIsObj && chunk.fileSubfuncs) {
        if (const keel::String *subQ = chunk.fileSubfuncs->get(funcName)) {
            if (keel::Arc<BytecodeChunk> subArc = vm.host.code().findArc(*subQ)) {
                frame.ip = ip + 1;
                vm.pushCallFrame(*subArc, AB, NF, dstReg, nargoutVal,
                                 false, 0, 0, {}, false, nullptr, true, false, &subArc);
                return true;
            }
            if (const UserFunction *sf = vm.host.lookupUserFunctionLocal(*subQ)) {
                keel::Arc<BytecodeChunk> foundArc = vm.host.code().findArc(sf->name);
                const BytecodeChunk *found = foundArc.get();
                if (!found)
                    found = vm.host.ensureClassMethodChunk(*sf);
                if (found) {
                    frame.ip = ip + 1;
                    vm.pushCallFrame(*found, AB, NF, dstReg, nargoutVal,
                                     false, 0, 0, {}, false, nullptr, true, false,
                                     foundArc ? &foundArc : nullptr);
                    return true;
                }
            }
        }
    }

    if (keel::Arc<BytecodeChunk> foundArc = vm.host.code().findArc(funcName)) {
        const BytecodeChunk *found = foundArc.get();
        if (resolvedFuncs != nullptr) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs->size()))
                resolvedFuncs->resize(funcIdx + 1);
            (*resolvedFuncs)[funcIdx] = {found, nullptr, curEpoch, foundArc};
        }
        frame.ip = ip + 1;
        vm.pushCallFrame(*found, AB, NF, dstReg, nargoutVal,
                         false, 0, 0, {}, false, nullptr, true, false, &foundArc);
        return true;
    }

    if (const BuiltinClass *cls = vm.host.findClass(funcName); cls && cls->construct) {
        vm.host.enforceCtorAccess(funcName);
        if (const UserFunction *cuf = vm.host.classCtor(funcName)) {
            if (const BytecodeChunk *cc = vm.host.ensureClassMethodChunk(*cuf)) {
                Value seed = vm.host.makeDefaultInstance(funcName);
                frame.ip = ip + 1;
                vm.pushCallFrame(*cc, AB, NF, dstReg, nargoutVal,
                                 false, 0, 0, funcName, /*isCtor=*/true, &seed);
                return true;
            }
        }
        keel::ArrayRef<Value> as(AB, NF);
        CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
        R[dstReg] = cls->construct(as, ctx);
        return false;
    }

    if (auto *uf = vm.host.lookupUserFunction(funcName, vm_env::currentCallEnv(vm))) {
        keel::Arc<BytecodeChunk> foundArc = vm.host.code().findArc(uf->name);
        const BytecodeChunk *found = foundArc.get();
        if (!found)
            found = vm.host.ensureClassMethodChunk(*uf);
        if (resolvedFuncs != nullptr && !hasImports && originStable && uf->name == funcName) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs->size()))
                resolvedFuncs->resize(funcIdx + 1);
            (*resolvedFuncs)[funcIdx] = {found, nullptr, curEpoch, foundArc};
        }
        frame.ip = ip + 1;
        vm.pushCallFrame(*found, AB, NF, dstReg, nargoutVal,
                         false, 0, 0, {}, false, nullptr, true, false,
                         foundArc ? &foundArc : nullptr);
        return true;
    }

    if (!firstArgIsObj && vm.pushNestedScriptFrame(funcName, NF, nargoutVal, false, dstReg, ip + 1, R))
        return true;

    if (!firstArgIsObj && !hasImports && funcName == "run" && NF == 1u && AB[0].isText()
        && vm.pushRunScriptFrame(AB[0].toString(), nargoutVal, false, dstReg, ip + 1, R)) {
        return true;
    }

    CallbackBuiltin *cb = vm.host.callbackBuiltin(funcName);
    if (cb) {
        if (NF >= 1u && !hasImports && funcName == "feval" && AB[0].isFuncHandle()) {
            if (resolvedFuncs != nullptr && originStable && !firstArgIsObj && !vm.host.findClass(funcName)) {
                if (funcIdx >= keel::as<keel::i32>(resolvedFuncs->size()))
                    resolvedFuncs->resize(funcIdx + 1);
                (*resolvedFuncs)[funcIdx] = {nullptr, nullptr, curEpoch, {}, true};
            }
            return dispatchFuncHandle(vm, AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                      dstReg, nargoutVal, /*isMulti=*/false, R, frame, ip);
        }
        keel::ArrayRef<Value> as(AB, NF);
        auto outBox = keel::make_arc<Value>();
        if (auto inner = cb->tryStart(as, nargoutVal, outBox.get(), vm.host.engineForCallback())) {
            auto cont = keel::make_arc<RegDestContinuation>(
                keel::move(inner), keel::move(outBox), frame.regBase + dstReg);
            frame.ip = ip + 1;
            if (vm.startContinuation(keel::move(cont)))
                return true;
            R = vm.activeFiber().frames.back().R;
            return false;
        }
    }

    if (const ExternalFunc *fnPtr = vm.host.findExternal(funcName, vm_env::currentCallEnv(vm))) {
        if (resolvedFuncs != nullptr && !cb && !hasImports && originStable && !firstArgIsObj
            && !vm.host.findClass(funcName) && funcName != "run") {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs->size()))
                resolvedFuncs->resize(funcIdx + 1);
            (*resolvedFuncs)[funcIdx] = {nullptr, fnPtr, curEpoch, {}, false};
        }
        keel::ArrayRef<Value> as(AB, NF);
        Value ob[1];
        bool canHint = nargoutVal > 0 && vm::hasHeap(R[dstReg]);
        for (keel::usize i = 0; i < NF && canHint; ++i)
            if (&AB[i] == &R[dstReg])
                canHint = false;
        if (canHint)
            ob[0] = keel::move(R[dstReg]);
        keel::MutArrayRef<Value> os(ob, 1);
        CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
        (*fnPtr)(as, nargoutVal, os, ctx);
        if (vm.consumePendingInlineEvalReturn())
            return true;
        R = vm.activeFiber().frames.back().R;
        R[dstReg] = keel::move(ob[0]);
        return false;
    }

    const keel::usize dot = funcName.find('.');
    if (dot != keel::kInvalidIndex) {
        keel::StringRef root = funcName.substr(0, dot);
        if (auto rootOpt = vm_env::lookupDynamicVar(vm, chunk, frame, R, root, /*checkParentFunc=*/true)) {
            Value cur = keel::move(*rootOpt);
            keel::usize pos = dot + 1;
            while (pos < funcName.size()) {
                keel::usize nextDot = funcName.find('.', pos);
                keel::StringRef seg = (nextDot == keel::kInvalidIndex)
                                          ? funcName.substr(pos)
                                          : funcName.substr(pos, nextDot - pos);
                if (!cur.isStruct())
                    throw numkit::Error("Dot indexing requires a struct");
                if (!structs::hasField(cur, seg))
                    throw numkit::Error(
                        keel::format("Reference to non-existent field '{}'", seg).c_str());
                Value nextVal = structs::field(cur, seg);
                cur = keel::move(nextVal);
                if (nextDot == keel::kInvalidIndex)
                    break;
                pos = nextDot + 1;
            }
            if (NF == 0) {
                R[dstReg] = keel::move(cur);
                return false;
            }
            return execCallIndirectSpan(vm, cur, dstReg, AB, NF, R, frame, ip);
        }
    }
    if (dot == keel::kInvalidIndex) {
        if (auto varOpt = vm_env::lookupDynamicVar(vm, chunk, frame, R, funcName, /*checkParentFunc=*/true)) {
            if (NF > 0 || varOpt->isFuncHandle() || isCallableSubsrefObject(vm, *varOpt)) {
                Value target = keel::move(*varOpt);
                return execCallIndirectSpan(vm, target, dstReg, AB, NF, R, frame, ip);
            }
        }
    }

    throw numkit::Error(
        vm.host.formatUndefinedFunctionError(
            funcName, keel::format("Undefined function or variable '{}'.", funcName)),
        0, 0, "", "", "numkit:UndefinedFunction");
}

bool execCallNamedSingleSpan(VmImpl &vm, keel::u16 dstReg, keel::i32 funcIdx,
                             keel::u16 nargoutVal, const Value *AB, keel::usize NF,
                             Value *&R, CallFrame &frame, const Instruction *ip,
                             keel::Array<CallCacheEntry> &resolvedFuncs)
{
    const BytecodeChunk &chunk = *frame.chunk;
    const keel::String &funcName = chunk.strings[funcIdx];

    if (const Value *dynLocal = vm_env::findDynLocalVar(vm, chunk, frame, R, funcName)) {
        Value target = *dynLocal;
        if (NF == 0 && !target.isFuncHandle() && !isCallableSubsrefObject(vm, target)) {
            R[dstReg] = keel::move(target);
            return false;
        }
        return execCallIndirectSpan(vm, target, dstReg, AB, NF, R, frame, ip);
    }

    return execCallNamedResolvedSingle(vm, dstReg, funcIdx, nargoutVal, AB, NF,
                                       R, frame, ip, &resolvedFuncs);
}

bool execCallNamedZeroArg(VmImpl &vm, keel::u16 dstReg, keel::i32 funcIdx,
                          keel::u16 nargoutVal, Value *&R, CallFrame &frame,
                          const Instruction *ip)
{
    return execCallNamedResolvedSingle(vm, dstReg, funcIdx, nargoutVal, nullptr, 0u,
                                       R, frame, ip, nullptr);
}

bool execCallNamedMultiSpan(VmImpl &vm, keel::u16 outBase, keel::i32 funcIdx,
                            keel::u16 nout, const Value *AB, keel::usize NF,
                            Value *R, CallFrame &frame, const Instruction *ip,
                            keel::Array<CallCacheEntry> &resolvedFuncs, bool packCsl)
{
    const BytecodeChunk &chunk = *frame.chunk;
    const keel::String &funcName = chunk.strings[funcIdx];

    auto writeMultiOutputs = [&](Value *outPtr) {
        for (keel::u16 i = 0; i < nout; ++i)
            if (outPtr[i].isUnset())
                throw numkit::Error("Too many output arguments.");
        if (packCsl) {
            Value csl = cells::createCsl(nout, vm.host.allocator());
            for (keel::usize i = 0; i < nout; ++i)
                cells::cslAtMut(csl, i) = keel::move(outPtr[i]);
            R[outBase] = keel::move(csl);
            return;
        }
        for (keel::usize i = 0; i < nout; ++i)
            R[outBase + i] = keel::move(outPtr[i]);
    };

    if (const Value *dynLocal = vm_env::findDynLocalVar(vm, chunk, frame, R, funcName)) {
        if (dynLocal->isFuncHandle()) {
            const Value fh = *dynLocal;
            const keel::usize ncaps = fn_handle::captureCount(fh);
            const keel::StringRef hName = fn_handle::nameRef(fh);
            const keel::usize totalCargs = NF + ncaps;
            Value smallCargs[16];
            keel::Array<Value> bigCargs;
            Value *cargsPtr = (totalCargs <= 16u) ? smallCargs : (bigCargs.resize(totalCargs), bigCargs.data());
            for (keel::usize i = 0; i < NF; ++i) cargsPtr[i] = AB[i];
            for (keel::usize i = 0; i < ncaps; ++i) cargsPtr[NF + i] = fn_handle::capture(fh, i);
            if (keel::Arc<BytecodeChunk> fcArc = vm.host.code().findArc(hName)) {
                frame.ip = ip + 1;
                vm.activeFiber().returnBuf.clear();
                vm.pushCallFrame(*fcArc, cargsPtr, totalCargs, 0, nout, true, outBase, nout,
                                 {}, false, nullptr, true, packCsl, &fcArc);
                return true;
            }
            if (const ExternalFunc *fp = vm.host.findExternal(hName, vm_env::currentCallEnv(vm))) {
                Value smallOb[8];
                keel::Array<Value> bigOb;
                Value *obPtr = (nout <= 8) ? smallOb : (bigOb.resize(nout), bigOb.data());
                CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
                (*fp)(keel::ArrayRef<Value>(cargsPtr, NF), nout,
                      keel::MutArrayRef<Value>(obPtr, nout), ctx);
                writeMultiOutputs(obPtr);
                return false;
            }
        } else if (isCallableSubsrefObject(vm, *dynLocal)) {
            Value selfCopy = *dynLocal;
            const BuiltinClass *cls = vm.host.findClass(objects::classNameRef(selfCopy));
            Value smallOb[8];
            keel::Array<Value> bigOb;
            Value *obPtr = (nout <= 8) ? smallOb : (bigOb.resize(nout), bigOb.data());
            CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
            cls->subsref(selfCopy, keel::ArrayRef<Value>(AB, NF), nout,
                         keel::MutArrayRef<Value>(obPtr, nout), ctx);
            writeMultiOutputs(obPtr);
            return false;
        }
    }

    const keel::u64 curEpoch = vm.host.callCacheEpoch();
    const Environment *scopeForImports = frame.isScriptFrame
        ? &vm.frameScriptEnv(frame)
        : frame.env.get();
    const bool hasImports = scopeForImports && scopeForImports->hasAnyActiveImports();
    const bool originStable = chunk.originKnown
        || !vm.host.currentScriptDir()
        || vm.host.currentScriptDir()->empty();

    const bool firstArgIsObj = (NF >= 1 && AB[0].isObject());
    if (!firstArgIsObj
        && funcIdx < keel::as<keel::i32>(resolvedFuncs.size())
        && resolvedFuncs[funcIdx].epoch == curEpoch) {
        const auto &ce = resolvedFuncs[funcIdx];
        if (ce.userChunk) {
            frame.ip = ip + 1;
            vm.activeFiber().returnBuf.clear();
            vm.pushCallFrame(*ce.userChunk, AB, NF, 0, nout, true, outBase, nout,
                             {}, false, nullptr, true, packCsl, &ce.ownerArc);
            return true;
        }
        if (ce.isFeval && !packCsl && !hasImports && originStable && NF >= 1u && AB[0].isFuncHandle()) {
            return dispatchFuncHandle(vm, AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                      outBase, nout, true, R, frame, ip);
        }
        if (ce.extFunc && !hasImports && originStable) {
            Value smallOut[8];
            keel::Array<Value> bigOut;
            Value *outPtr = (nout <= 8) ? smallOut : (bigOut.resize(nout), bigOut.data());
            CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
            (*ce.extFunc)(keel::ArrayRef<Value>(AB, NF), nout,
                          keel::MutArrayRef<Value>(outPtr, nout), ctx);
            writeMultiOutputs(outPtr);
            return false;
        }
    }

    if (firstArgIsObj) {
        const BuiltinClass *cls = vm.host.findClass(objects::classNameRef(AB[0]));
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(funcName)) {
                const BytecodeChunk *mc = vm.host.ensureClassMethodChunk(**mfp);
                if (mc) {
                    vm.host.enforceMethodAccess(objects::classNameRef(AB[0]), funcName);
                    frame.ip = ip + 1;
                    vm.activeFiber().returnBuf.clear();
                    vm.pushCallFrame(*mc, AB, NF, 0, nout, true, outBase, nout,
                                     (*mfp)->ownerClass, false, nullptr, true, packCsl);
                    return true;
                }
            }
            if (const auto *mfn = cls->methods.get(funcName)) {
                Value self = AB[0];
                keel::ArrayRef<Value> rest((NF > 1) ? &AB[1] : nullptr, NF - 1);
                Value smallOut[8];
                keel::Array<Value> bigOut;
                Value *outPtr = (nout <= 8) ? smallOut : (bigOut.resize(nout), bigOut.data());
                CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
                (*mfn)(self, rest, nout, keel::MutArrayRef<Value>(outPtr, nout), ctx);
                writeMultiOutputs(outPtr);
                return false;
            }
        }
    }

    if (keel::Arc<BytecodeChunk> foundArc = vm.host.code().findArc(funcName)) {
        const BytecodeChunk *found = foundArc.get();
        if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
            resolvedFuncs.resize(funcIdx + 1);
        resolvedFuncs[funcIdx] = {found, nullptr, curEpoch, foundArc};
        frame.ip = ip + 1;
        vm.activeFiber().returnBuf.clear();
        vm.pushCallFrame(*found, AB, NF, 0, nout, true, outBase, nout,
                         {}, false, nullptr, true, packCsl, &foundArc);
        return true;
    }

    if (auto *uf = vm.host.lookupUserFunction(funcName, vm_env::currentCallEnv(vm))) {
        keel::Arc<BytecodeChunk> foundArc = vm.host.code().findArc(uf->name);
        const BytecodeChunk *found = foundArc.get();
        if (!found)
            found = vm.host.ensureClassMethodChunk(*uf);
        if (!hasImports && originStable && uf->name == funcName) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {found, nullptr, curEpoch, foundArc};
        }
        frame.ip = ip + 1;
        vm.activeFiber().returnBuf.clear();
        vm.pushCallFrame(*found, AB, NF, 0, nout, true, outBase, nout,
                         {}, false, nullptr, true, packCsl,
                         foundArc ? &foundArc : nullptr);
        return true;
    }

    if (!firstArgIsObj && vm.pushNestedScriptFrame(funcName, NF, nout, true, outBase, ip + 1, R))
        return true;

    if (!packCsl && !hasImports && NF >= 1u && funcName == "feval" && AB[0].isFuncHandle()) {
        if (originStable && !firstArgIsObj && !vm.host.findClass(funcName)) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {nullptr, nullptr, curEpoch, {}, true};
        }
        return dispatchFuncHandle(vm, AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                  outBase, nout, true, R, frame, ip);
    }

    if (const ExternalFunc *fnPtr = vm.host.findExternal(funcName, vm_env::currentCallEnv(vm))) {
        if (!hasImports && originStable && !firstArgIsObj
            && !vm.host.callbackBuiltin(funcName)
            && !vm.host.findClass(funcName)) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {nullptr, fnPtr, curEpoch, {}, false};
        }
        Value smallOut[8];
        keel::Array<Value> bigOut;
        Value *outPtr = (nout <= 8) ? smallOut : (bigOut.resize(nout), bigOut.data());
        CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
        (*fnPtr)(keel::ArrayRef<Value>(AB, NF), nout,
                 keel::MutArrayRef<Value>(outPtr, nout), ctx);
        writeMultiOutputs(outPtr);
        return false;
    }

    if (const auto dynOpt = vm_env::lookupDynamicVar(vm, chunk, frame, R, funcName, /*checkParentFunc=*/true);
        dynOpt && isCallableSubsrefObject(vm, *dynOpt)) {
        Value selfCopy = *dynOpt;
        const BuiltinClass *cls = vm.host.findClass(objects::classNameRef(selfCopy));
        Value smallOb[8];
        keel::Array<Value> bigOb;
        Value *obPtr = (nout <= 8) ? smallOb : (bigOb.resize(nout), bigOb.data());
        CallContext ctx = vm.host.makeCallContext(vm_env::currentCallEnv(vm));
        cls->subsref(selfCopy, keel::ArrayRef<Value>(AB, NF), nout,
                     keel::MutArrayRef<Value>(obPtr, nout), ctx);
        writeMultiOutputs(obPtr);
        return false;
    }

    throw numkit::Error(
        vm.host.formatUndefinedFunctionError(
            funcName, keel::format("Undefined function or variable '{}'.", funcName)),
        0, 0, "", "", "numkit:UndefinedFunction");
}

} // namespace numkit::vm_exec
