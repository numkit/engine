// src/vm/vm_helpers_method.cpp
// Multi-output named calls, indirect/function-handle calls, and OOP method dispatch.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/string.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include "engine/runtime_utils.hpp"
#include "vm/vm_internal.hpp"

namespace numkit {

bool VM::execCallNamedMultiSpan(keel::u16 outBase, keel::i32 funcIdx, keel::u16 nout,
                                const Value *AB, keel::usize NF, Value *R,
                                CallFrame &frame, const Instruction *ip,
                                keel::Array<CallCacheEntry> &resolvedFuncs,
                                bool packCsl)
{
    const BytecodeChunk &chunk = *frame.chunk;
    const keel::String &funcName = chunk.strings[funcIdx];

    auto writeMultiOutputs = [&](Value *outPtr) {
        for (keel::u16 i = 0; i < nout; ++i)
            if (outPtr[i].isUnset())
                throw numkit::Error("Too many output arguments.");
        if (packCsl) {
            Value csl = cells::createCsl(nout, host_.allocator());
            for (keel::usize i = 0; i < nout; ++i)
                cells::cslAtMut(csl, i) = keel::move(outPtr[i]);
            R[outBase] = keel::move(csl);
            return;
        }
        for (keel::usize i = 0; i < nout; ++i)
            R[outBase + i] = keel::move(outPtr[i]);
    };

    if (const Value *dynLocal = findDynLocalVar(chunk, frame, R, funcName);
        dynLocal && dynLocal->isFuncHandle()) {
        const Value fh = *dynLocal;
        const keel::usize ncaps = fn_handle::captureCount(fh);
        const keel::StringRef hName = fn_handle::nameRef(fh);
        const keel::usize totalCargs = NF + ncaps;
        Value smallCargs[16];
        keel::Array<Value> bigCargs;
        Value *cargsPtr = (totalCargs <= 16u) ? smallCargs : (bigCargs.resize(totalCargs), bigCargs.data());
        for (keel::usize i = 0; i < NF; ++i) cargsPtr[i] = AB[i];
        for (keel::usize i = 0; i < ncaps; ++i) cargsPtr[NF + i] = fn_handle::capture(fh, i);
        if (keel::Arc<BytecodeChunk> fcArc = host_.code().findArc(hName)) {
            frame.ip = ip + 1;
            returnBuf_.clear();
            pushCallFrame(*fcArc, cargsPtr, totalCargs, 0, nout, true, outBase, nout,
                          {}, false, nullptr, true, packCsl, &fcArc);
            return true;
        }
        if (const ExternalFunc *fp = host_.findExternal(hName, currentCallEnv())) {
            Value smallOb[8];
            keel::Array<Value> bigOb;
            Value *obPtr = (nout <= 8) ? smallOb : (bigOb.resize(nout), bigOb.data());
            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
            (*fp)(keel::ArrayRef<Value>(cargsPtr, NF), nout,
                  keel::MutArrayRef<Value>(obPtr, nout), ctx);
            writeMultiOutputs(obPtr);
            return false;
        }
    }

    const keel::u64 curEpoch = host_.callCacheEpoch();
    const Environment *scopeForImports = frame.isScriptFrame
        ? &frameScriptEnv(frame)
        : frame.env.get();
    const bool hasImports = scopeForImports && scopeForImports->hasAnyActiveImports();
    const bool originStable = chunk.originKnown
        || !host_.currentScriptDir()
        || host_.currentScriptDir()->empty();

    const bool firstArgIsObj = (NF >= 1 && AB[0].isObject());
    if (!firstArgIsObj
        && funcIdx < keel::as<keel::i32>(resolvedFuncs.size())
        && resolvedFuncs[funcIdx].epoch == curEpoch) {
        const auto &ce = resolvedFuncs[funcIdx];
        if (ce.userChunk) {
            frame.ip = ip + 1;
            returnBuf_.clear();
            pushCallFrame(*ce.userChunk, AB, NF, 0, nout, true, outBase, nout,
                          {}, false, nullptr, true, packCsl, &ce.ownerArc);
            return true;
        }
        if (ce.isFeval && !packCsl && !hasImports && originStable && NF >= 1u && AB[0].isFuncHandle()) {
            return dispatchFuncHandle_(AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                       outBase, nout, true, R, frame, ip);
        }
        if (ce.extFunc && !hasImports && originStable) {
            Value smallOut[8];
            keel::Array<Value> bigOut;
            Value *outPtr = (nout <= 8) ? smallOut : (bigOut.resize(nout), bigOut.data());
            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
            (*ce.extFunc)(keel::ArrayRef<Value>(AB, NF), nout,
                          keel::MutArrayRef<Value>(outPtr, nout), ctx);
            writeMultiOutputs(outPtr);
            return false;
        }
    }

    // OBJECT function-form multi-output: [a,b] = m(obj, ...).
    // A class method on the dominant (first) object beats global/path functions.
    if (firstArgIsObj) {
        const BuiltinClass *cls = host_.findClass(objects::classNameRef(AB[0]));
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(funcName)) {
                const BytecodeChunk *mc = host_.ensureClassMethodChunk(**mfp);
                if (mc) {
                    host_.enforceMethodAccess(objects::classNameRef(AB[0]), funcName);
                    frame.ip = ip + 1;
                    returnBuf_.clear();
                    pushCallFrame(*mc, AB, NF, 0, nout, true, outBase, nout,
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
                CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                (*mfn)(self, rest, nout, keel::MutArrayRef<Value>(outPtr, nout), ctx);
                writeMultiOutputs(outPtr);
                return false;
            }
        }
    }

    if (keel::Arc<BytecodeChunk> foundArc = host_.code().findArc(funcName)) {
        const BytecodeChunk *found = foundArc.get();
        if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
            resolvedFuncs.resize(funcIdx + 1);
        resolvedFuncs[funcIdx] = {found, nullptr, curEpoch, foundArc};
        frame.ip = ip + 1;
        returnBuf_.clear();
        pushCallFrame(*found, AB, NF, 0, nout, true, outBase, nout,
                      {}, false, nullptr, true, packCsl, &foundArc);
        return true;
    }

    if (auto *uf = host_.lookupUserFunction(funcName, currentCallEnv())) {
        keel::Arc<BytecodeChunk> foundArc = host_.code().findArc(uf->name);
        const BytecodeChunk *found = foundArc.get();
        if (!found)
            found = host_.ensureClassMethodChunk(*uf);
        if (!hasImports && originStable && uf->name == funcName) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {found, nullptr, curEpoch, foundArc};
        }
        frame.ip = ip + 1;
        returnBuf_.clear();
        pushCallFrame(*found, AB, NF, 0, nout, true, outBase, nout,
                      {}, false, nullptr, true, packCsl,
                      foundArc ? &foundArc : nullptr);
        return true;
    }

    if (!packCsl && !hasImports && NF >= 1u && funcName == "feval" && AB[0].isFuncHandle()) {
        if (originStable && !firstArgIsObj && !host_.findClass(funcName)) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {nullptr, nullptr, curEpoch, {}, true};
        }
        return dispatchFuncHandle_(AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                   outBase, nout, true, R, frame, ip);
    }

    if (const ExternalFunc *fnPtr = host_.findExternal(funcName, currentCallEnv())) {
        if (!hasImports && originStable && !firstArgIsObj
            && !host_.callbackBuiltin(funcName)
            && !host_.findClass(funcName)) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {nullptr, fnPtr, curEpoch};
        }
        Value smallOut[8];
        keel::Array<Value> bigOut;
        Value *outPtr = (nout <= 8) ? smallOut : (bigOut.resize(nout), bigOut.data());
        CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
        (*fnPtr)(keel::ArrayRef<Value>(AB, NF), nout,
                 keel::MutArrayRef<Value>(outPtr, nout), ctx);
        writeMultiOutputs(outPtr);
        return false;
    }

    throw numkit::Error(
        host_.formatUndefinedFunctionError(
            funcName, keel::format("Undefined function or variable '{}'.", funcName)),
        0, 0, "", "", "numkit:UndefinedFunction");
}

bool VM::execCallIndirect(const Instruction &I, Value *R,
                           CallFrame &frame, const Instruction *ip)
{
    const keel::u16 nout = (I.d == 1) ? keel::u16{0} : keel::u16{1};
    return execCallIndirectTarget(R[I.b], I.a, I.c, I.e, R, frame, ip, nout);
}

bool VM::execCallIndirectTarget(const Value &target, keel::u16 dstReg, keel::u16 argBase, keel::u16 na,
                                Value *R, CallFrame &frame, const Instruction *ip, keel::u16 nout)
{
    return execCallIndirectSpan(target, dstReg, na ? &R[argBase] : nullptr, na,
                                R, frame, ip, nout);
}

// Span form of execCallIndirectTarget: the argument list arrives as an
// explicit AB[0..na) span rather than a register window — the
// CALL_INDIRECT_FLATTEN path materializes its flattened CSL args in a
// vector and reuses this dispatch verbatim
// (bugs/closed/lang/handle-call-csl-splat).
bool VM::execCallIndirectSpan(const Value &target, keel::u16 dstReg, const Value *AB, keel::usize na,
                              Value *R, CallFrame &frame, const Instruction *ip, keel::u16 nout)
{
    if (target.isFuncHandle())
        return dispatchFuncHandle_(target, AB, na, dstReg, nout, /*isMulti=*/false, R, frame, ip);
    if (target.isObject()) {
        // OBJECT: obj(i…) dispatches to the class subsref overload.
        // (A known variable `obj(i)` compiles to CALL_INDIRECT, so the
        // object subsref hook is needed here too, not just in INDEX_GET.)
        {
            keel::Array<Value> idx;
            idx.resize(na);
            for (keel::usize i = 0; i < na; ++i)
                idx[i] = AB[i];
            // classdef subsref → same-stack VM frame (pausable, P4e). Returns
            // true on push; the caller then `goto enter_frame`. Without this
            // the body runs through the engine call below — outside any VM
            // frame, so breakpoints inside subsref never fire.
            if (tryObjectSubsrefFrameObj(target, dstReg, keel::ArrayRef<Value>(idx.data(), na), frame, ip))
                return true;
            Value out;
            Value selfCopy = target;
            if (host_.tryObjectSubsref(selfCopy, keel::ArrayRef<Value>(idx.data(), na), 1,
                                         out, currentCallEnv())) {
                R[dstReg] = keel::move(out);
                return false;
            }
        }
        // No custom subsref → builtin object-array indexing (1-D / 2-D /
        // N-D), routed through the OBJECT-aware Value index methods.
        const Value &mv = target;
        if (na == 1) {
            auto idxs = resolveIndices(AB[0], objects::count(mv));
            R[dstReg] = objects::subArray(mv, idxs, host_.allocator());
        } else if (na == 2) {
            auto rids = resolveIndices(AB[0], mv.dims().rows());
            auto cids = resolveIndices(AB[1], mv.dims().cols());
            R[dstReg] = indexGet2D(mv, rids.data(), rids.size(), cids.data(), cids.size(),
                                   host_.allocator());
        } else {
            const keel::i32 nd = keel::as<keel::i32>(na);
            keel::Array<keel::Array<keel::usize>> lists;
            lists.resize(nd);
            keel::Array<const keel::usize *> ptrs;
            ptrs.resize(nd);
            keel::Array<keel::usize> counts;
            counts.resize(nd);
            for (keel::i32 i = 0; i < nd; ++i) {
                const keel::usize lim = (i < mv.dims().ndim()) ? mv.dims().dim(i) : 1;
                lists[i] = resolveIndices(AB[i], lim);
                ptrs[i] = lists[i].data();
                counts[i] = lists[i].size();
            }
            R[dstReg] = indexGetND(mv, ptrs.data(), counts.data(), nd, host_.allocator());
        }
        return false;
    } else {
        // Array indexing fallback
        execIndirectIndexSpan(target, dstReg, AB, na, R);
        return false;
    }
}

bool VM::dispatchFuncHandle_(const Value &fh, const Value *userArgs, keel::usize na,
                             keel::u16 outBase, keel::u16 nout, bool isMulti,
                             Value *R, CallFrame &frame, const Instruction *ip)
{
    const keel::StringRef funcName = fn_handle::nameRef(fh);
    const keel::usize numCaptures = fn_handle::captureCount(fh);
    const keel::usize totalArgs = na + numCaptures;
    Value smallArgs[16];
    keel::Array<Value> bigArgs;
    Value *argsPtr = (totalArgs <= 16u) ? smallArgs : (bigArgs.resize(totalArgs), bigArgs.data());
    for (keel::usize i = 0; i < na; ++i)
        argsPtr[i] = userArgs[i];
    for (keel::usize i = 0; i < numCaptures; ++i)
        argsPtr[na + i] = fn_handle::capture(fh, i);

    auto pushChunk = [&](const BytecodeChunk &fc, const keel::Arc<BytecodeChunk> *ownerArc) -> bool {
        frame.ip = ip + 1;
        if (isMulti) {
            returnBuf_.clear();
            pushCallFrame(fc, argsPtr, totalArgs, 0, nout, true, outBase, nout,
                          {}, false, nullptr, true, false, ownerArc);
        } else {
            pushCallFrame(fc, argsPtr, totalArgs, outBase, nout,
                          false, 0, 0, {}, false, nullptr, true, false, ownerArc);
        }
        return true;
    };

    const keel::u64 curEpoch = host_.callCacheEpoch();
    const auto *subfuncs = (frame.chunk && frame.chunk->fileSubfuncs)
                               ? frame.chunk->fileSubfuncs.get()
                               : nullptr;
    for (const FuncHandleCacheSlot &slot : fhCache_) {
        if (slot.chunk != nullptr
            && slot.epoch == curEpoch
            && slot.compiledMap == host_.code().workspaceMapPtr()
            && slot.scriptLocalMap == host_.code().scriptLocalMapPtr()
            && slot.subfuncs == subfuncs
            && slot.name.as_ref() == funcName) {
            return pushChunk(*slot.chunk, slot.ownerArc ? &slot.ownerArc : nullptr);
        }
    }

    auto recordFhCache = [&](const BytecodeChunk *fc, keel::Arc<BytecodeChunk> ownerArc) {
        FuncHandleCacheSlot &slot = fhCache_[fhCacheCursor_++ & 3u];
        slot.epoch = curEpoch;
        slot.subfuncs = subfuncs;
        slot.compiledMap = host_.code().workspaceMapPtr();
        slot.scriptLocalMap = host_.code().scriptLocalMapPtr();
        slot.name = keel::String::from(funcName);
        slot.chunk = fc;
        slot.ownerArc = keel::move(ownerArc);
    };

    if (keel::Arc<BytecodeChunk> foundArc = host_.code().findArc(funcName)) {
        const BytecodeChunk *fc = foundArc.get();
        recordFhCache(fc, foundArc);
        return pushChunk(*fc, &foundArc);
    }

    const auto res = host_.resolveFuncHandle(funcName, currentCallEnv(), subfuncs,
                                               /*includeCompiled=*/true);
    switch (res.kind) {
    case VmResolvedHandle::Kind::CompiledChunk: {
        keel::Arc<BytecodeChunk> arc = host_.code().findArc(res.chunk->name);
        recordFhCache(res.chunk, arc);
        return pushChunk(*res.chunk, arc ? &arc : nullptr);
    }
    case VmResolvedHandle::Kind::UserFunc: {
        keel::Arc<BytecodeChunk> foundArc = host_.code().findArc(res.userFunc->name);
        const BytecodeChunk *found = foundArc.get();
        if (!found)
            found = host_.ensureClassMethodChunk(*res.userFunc);
        recordFhCache(found, foundArc);
        return pushChunk(*found, foundArc ? &foundArc : nullptr);
    }
    case VmResolvedHandle::Kind::External: {
        const keel::usize bufN = isMulti
            ? keel::as<keel::usize>(nout)
            : keel::max<keel::usize>(keel::as<keel::usize>(nout), keel::usize{1u});
        Value smallOut[8];
        keel::Array<Value> bigOut;
        Value *outPtr = (bufN <= 8u) ? smallOut : (bigOut.resize(bufN), bigOut.data());
        CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
        (*res.extFunc)(keel::ArrayRef<Value>(argsPtr, totalArgs), nout,
                       keel::MutArrayRef<Value>(outPtr, bufN), ctx);
        if (isMulti) {
            for (keel::u16 i = 0; i < nout; ++i)
                if (outPtr[i].isUnset())
                    throw numkit::Error("Too many output arguments.");
            for (keel::u16 i = 0; i < nout; ++i)
                R[outBase + i] = keel::move(outPtr[i]);
        } else if (bufN > 0u && !outPtr[0].isUnset()) {
            frames_.back().R[outBase] = keel::move(outPtr[0]);
        }
        return false;
    }
    case VmResolvedHandle::Kind::ClassCtor: {
        if (isMulti && nout > 1)
            throw numkit::Error("Too many output arguments.");
        CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
        Value obj = res.builtinClass->construct(
            keel::ArrayRef<Value>(argsPtr, totalArgs), ctx);
        if (!isMulti || nout > 0)
            frames_.back().R[outBase] = keel::move(obj);
        return false;
    }
    case VmResolvedHandle::Kind::None:
        break;
    }
    throw numkit::Error(
        keel::format("Undefined function in handle '@{}'.", funcName),
        0, 0, "", "", "numkit:UndefinedFunction");
}

bool VM::execCallIndirectMulti(const Instruction &I, Value *R,
                               CallFrame &frame, const Instruction *ip)
{
    // a=outBase, b=fhReg, c=argBase, d=nargs, e=nout
    keel::u16 outBase = I.a, fhReg = I.b, argBase = I.c;
    keel::u16 na = keel::as<keel::u16>(I.d);
    keel::u16 nout = I.e;

    if (R[fhReg].isFuncHandle()) {
        return dispatchFuncHandle_(R[fhReg], na ? &R[argBase] : nullptr, na,
                                   outBase, nout, /*isMulti=*/true, R, frame, ip);
    }
    if (R[fhReg].isObject()) {
        const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[fhReg]));
        if (cls && cls->subsref) {
            keel::Array<Value> argsBuf(na);
            for (keel::usize i = 0; i < na; ++i)
                argsBuf[i] = R[argBase + i];
            keel::Array<Value> outBuf(nout);
            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
            cls->subsref(R[fhReg], keel::ArrayRef<Value>(argsBuf.data(), na), nout,
                         keel::MutArrayRef<Value>(outBuf.data(), nout), ctx);
            for (keel::usize i = 0; i < nout; ++i)
                R[outBase + i] = keel::move(outBuf[i]);
            return false;
        }
    }
    throw numkit::Error(
        "VM: multi-output call '[...] = f(...)' of a value that is not a "
        "function handle");
}

bool VM::execCallMethod(const Instruction &I, Value *R,
                        CallFrame &frame, const Instruction *ip)
{
    const BytecodeChunk &chunk = *frame.chunk;
    const keel::String &mname = chunk.strings[I.d];
    const Value &obj = R[I.b];
    SplatArgs splat = splatCallArgs(R, I.c, I.e);
    const Value *argPtr = splat.data();
    keel::usize argN = splat.size();
    if (obj.isObject()) {
        const keel::StringRef clsName = objects::classNameRef(obj);
        const keel::u64 curEpoch = host_.callCacheEpoch();
        if (frame.ownerClass.empty()) {
            for (const MethodCacheSlot &ms : methodCache_) {
                if (ms.chunk != nullptr
                    && ms.epoch == curEpoch
                    && ms.className.as_ref() == clsName
                    && ms.methodName.as_ref() == mname) {
                    if (!ms.allowDeletedHandle)
                        ensureValidHandleObject(obj);
                    const keel::usize totalArgs = argN + 1u;
                    Value smallFrameArgs[16];
                    keel::Array<Value> bigFrameArgs;
                    Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
                    faPtr[0] = obj;
                    for (keel::usize k = 0; k < argN; ++k)
                        faPtr[1u + k] = argPtr[k];
                    frame.ip = ip + 1;
                    pushCallFrame(*ms.chunk, faPtr, totalArgs, I.a, 1, false,
                                  0, 0, ms.ownerClass.as_ref(), false);
                    return true;
                }
            }
        }
        const bool allowDeleted = isDeletedHandleAllowedMethod(mname);
        if (!allowDeleted)
            ensureValidHandleObject(obj);
        const BuiltinClass *cls = host_.findClass(clsName);
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(mname)) {
                const BytecodeChunk *mc = host_.ensureClassMethodChunk(**mfp);
                if (mc) {
                    host_.enforceMethodAccess(clsName, mname);
                    if (frame.ownerClass.empty()) {
                        MethodCacheSlot &ms = methodCache_[methodCacheCursor_++ & 3u];
                        ms.epoch = curEpoch;
                        ms.className = keel::String::from(clsName);
                        ms.methodName = mname.clone();
                        ms.ownerClass = (*mfp)->ownerClass.clone();
                        ms.chunk = mc;
                        ms.allowDeletedHandle = allowDeleted;
                    }
                    const keel::usize totalArgs = argN + 1u;
                    Value smallFrameArgs[16];
                    keel::Array<Value> bigFrameArgs;
                    Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
                    faPtr[0] = obj;
                    for (keel::usize k = 0; k < argN; ++k)
                        faPtr[1u + k] = argPtr[k];
                    frame.ip = ip + 1;
                    pushCallFrame(*mc, faPtr, totalArgs, I.a, 1, false,
                                  0, 0, (*mfp)->ownerClass, false);
                    return true;
                }
            }
            if (const auto *mfn = cls->methods.get(mname)) {
                Value self = obj;
                keel::ArrayRef<Value> args(argPtr, argN);
                Value out[1];
                CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                (*mfn)(self, args, 1, keel::MutArrayRef<Value>(out, 1), ctx);
                R[I.a] = keel::move(out[0]);
                return false;
            }
        }
        Value out;
        CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
        if (!cls || !cls->propGet || !cls->propGet(obj, mname, out, ctx))
            throw numkit::Error(
                keel::format("No appropriate property '{}' for class '{}'",
                             mname, objects::classNameRef(obj))
                    .c_str());
        return execCallIndirectSpan(out, I.a, argPtr, argN, R, frame, ip);
    }
    if (!obj.isStruct())
        throw numkit::Error("Dot indexing requires a struct");
    if (!structs::hasField(obj, mname))
        throw numkit::Error(
            keel::format("Reference to non-existent field '{}'", mname).c_str());
    Value fv = structs::field(obj, mname);
    return execCallIndirectSpan(fv, I.a, argPtr, argN, R, frame, ip);
}

bool VM::execCallMethodMulti(const Instruction &I, Value *R,
                             CallFrame &frame, const Instruction *ip)
{
    const BytecodeChunk &chunk = *frame.chunk;
    keel::u16 outBase = I.a, objReg = I.b, argBase = I.c;
    keel::u16 na = I.e;
    keel::u16 nout = I.f;
    const keel::String &mname = chunk.strings[I.d];
    Value &obj = R[objReg];
    if (!obj.isObject())
        throw numkit::Error(
            keel::format("Dot-indexing multi-output requires an object; '{}' is not a method of a {}",
                         mname, mtypeName(obj.type()))
                .c_str());
    SplatArgs splat = splatCallArgs(R, argBase, na);
    const Value *argPtr = splat.data();
    keel::usize argN = splat.size();
    const keel::StringRef clsName = objects::classNameRef(obj);
    const keel::u64 curEpoch = host_.callCacheEpoch();
    if (frame.ownerClass.empty()) {
        for (const MethodCacheSlot &ms : methodCache_) {
            if (ms.chunk != nullptr
                && ms.epoch == curEpoch
                && ms.className.as_ref() == clsName
                && ms.methodName.as_ref() == mname) {
                if (!ms.allowDeletedHandle)
                    ensureValidHandleObject(obj);
                const keel::usize totalArgs = argN + 1u;
                Value smallFrameArgs[16];
                keel::Array<Value> bigFrameArgs;
                Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
                faPtr[0] = obj;
                for (keel::usize k = 0; k < argN; ++k)
                    faPtr[1u + k] = argPtr[k];
                frame.ip = ip + 1;
                returnBuf_.clear();
                pushCallFrame(*ms.chunk, faPtr, totalArgs, 0, nout, true,
                              outBase, nout, ms.ownerClass.as_ref(), false);
                return true;
            }
        }
    }
    const bool allowDeleted = isDeletedHandleAllowedMethod(mname);
    if (!allowDeleted)
        ensureValidHandleObject(obj);
    const BuiltinClass *cls = host_.findClass(clsName);
    if (cls) {
        if (const auto *mfp = cls->methodFns.get(mname)) {
            const BytecodeChunk *mc = host_.ensureClassMethodChunk(**mfp);
            if (mc) {
                host_.enforceMethodAccess(clsName, mname);
                if (frame.ownerClass.empty()) {
                    MethodCacheSlot &ms = methodCache_[methodCacheCursor_++ & 3u];
                    ms.epoch = curEpoch;
                    ms.className = keel::String::from(clsName);
                    ms.methodName = mname.clone();
                    ms.ownerClass = (*mfp)->ownerClass.clone();
                    ms.chunk = mc;
                    ms.allowDeletedHandle = allowDeleted;
                }
                const keel::usize totalArgs = argN + 1u;
                Value smallFrameArgs[16];
                keel::Array<Value> bigFrameArgs;
                Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
                faPtr[0] = obj;
                for (keel::usize k = 0; k < argN; ++k)
                    faPtr[1u + k] = argPtr[k];
                frame.ip = ip + 1;
                returnBuf_.clear();
                pushCallFrame(*mc, faPtr, totalArgs, 0, nout, true,
                              outBase, nout, (*mfp)->ownerClass, false);
                return true;
            }
        }
    }
    const ObjectMethod *mfn = cls ? cls->methods.get(mname) : nullptr;
    if (!mfn)
        throw numkit::Error(
            keel::format("No appropriate method '{}' for class '{}'",
                         mname, objects::classNameRef(obj))
                .c_str());
    Value self = obj;
    keel::ArrayRef<Value> args(argPtr, argN);
    keel::Array<Value> outBuf(nout);
    CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
    (*mfn)(self, args, nout, keel::MutArrayRef<Value>(outBuf.data(), nout), ctx);
    for (keel::u16 i = 0; i < nout; ++i)
        if (outBuf[i].isUnset())
            throw numkit::Error("Too many output arguments.");
    for (keel::usize i = 0; i < nout; ++i)
        R[outBase + i] = keel::move(outBuf[i]);
    return false;
}

} // namespace numkit
