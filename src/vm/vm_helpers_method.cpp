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
#include "engine/engine_internal.hpp"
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
            Value csl = Value::csl(nout, engine_.mr_);
            for (keel::usize i = 0; i < nout; ++i)
                csl.cslAt(i) = keel::move(outPtr[i]);
            R[outBase] = keel::move(csl);
            return;
        }
        for (keel::usize i = 0; i < nout; ++i)
            R[outBase + i] = keel::move(outPtr[i]);
    };

    if (const Value *dynLocal = findDynLocalVar(chunk, frame, R, funcName);
        dynLocal && dynLocal->isFuncHandle()) {
        const Value fh = *dynLocal;
        const keel::usize ncaps = fh.funcHandleCaptureCount();
        const keel::StringRef hName = fh.funcHandleNameRef();
        keel::Array<Value> cargs(NF + ncaps);
        for (keel::usize i = 0; i < NF; ++i) cargs[i] = AB[i];
        for (keel::usize i = 0; i < ncaps; ++i) cargs[NF + i] = fh.funcHandleCapture(i);
        if (const BytecodeChunk *fc = findCompiledFunc(hName)) {
            frame.ip = ip + 1;
            returnBuf_.clear();
            pushCallFrame(*fc, cargs.data(), cargs.size(), 0, nout, true, outBase, nout,
                          {}, false, nullptr, true, packCsl);
            return true;
        }
        if (const ExternalFunc *fp = engine_.findExternal(hName, currentCallEnv())) {
            Value smallOb[8];
            keel::Array<Value> bigOb;
            Value *obPtr = (nout <= 8) ? smallOb : (bigOb.resize(nout), bigOb.data());
            CallContext ctx{&engine_, currentCallEnv()};
            (*fp)(keel::ArrayRef<Value>(cargs.data(), NF), nout,
                  keel::MutArrayRef<Value>(obPtr, nout), ctx);
            writeMultiOutputs(obPtr);
            return false;
        }
    }

    const keel::u64 curEpoch = engine_.callCacheEpoch();
    const Environment *scopeForImports = frame.isScriptFrame
        ? (inheritedScope_ ? inheritedScope_ : &engine_.workspaceEnv())
        : frame.env.get();
    const bool hasImports = scopeForImports && scopeForImports->hasAnyActiveImports();
    const bool originStable = chunk.originKnown
        || !engine_.currentScriptDir()
        || engine_.currentScriptDir()->empty();

    const bool firstArgIsObj = (NF >= 1 && AB[0].isObject());
    if (!firstArgIsObj
        && funcIdx < keel::as<keel::i32>(resolvedFuncs.size())
        && resolvedFuncs[funcIdx].epoch == curEpoch) {
        const auto &ce = resolvedFuncs[funcIdx];
        if (ce.userChunk) {
            frame.ip = ip + 1;
            returnBuf_.clear();
            pushCallFrame(*ce.userChunk, AB, NF, 0, nout, true, outBase, nout,
                          {}, false, nullptr, true, packCsl);
            return true;
        }
        if (ce.extFunc && !hasImports && originStable) {
            Value smallOut[8];
            keel::Array<Value> bigOut;
            Value *outPtr = (nout <= 8) ? smallOut : (bigOut.resize(nout), bigOut.data());
            CallContext ctx{&engine_, currentCallEnv()};
            (*ce.extFunc)(keel::ArrayRef<Value>(AB, NF), nout,
                          keel::MutArrayRef<Value>(outPtr, nout), ctx);
            writeMultiOutputs(outPtr);
            return false;
        }
    }

    // OBJECT function-form multi-output: [a,b] = m(obj, ...).
    // A class method on the dominant (first) object beats global/path functions.
    if (firstArgIsObj) {
        const BuiltinClass *cls = engine_.findClass(AB[0].objectClassNameRef());
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(funcName)) {
                const BytecodeChunk *mc = engine_.ensureClassMethodChunk(**mfp);
                if (mc) {
                    engine_.enforceMethodAccess(AB[0].objectClassNameRef(), funcName);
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
                CallContext ctx{&engine_, currentCallEnv()};
                (*mfn)(self, rest, nout, keel::MutArrayRef<Value>(outPtr, nout), ctx);
                writeMultiOutputs(outPtr);
                return false;
            }
        }
    }

    if (const BytecodeChunk *found = findCompiledFunc(funcName)) {
        if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
            resolvedFuncs.resize(funcIdx + 1);
        resolvedFuncs[funcIdx] = {found, nullptr, curEpoch};
        frame.ip = ip + 1;
        returnBuf_.clear();
        pushCallFrame(*found, AB, NF, 0, nout, true, outBase, nout,
                      {}, false, nullptr, true, packCsl);
        return true;
    }

    if (auto *uf = engine_.lookupUserFunction(funcName, currentCallEnv())) {
        const BytecodeChunk *found = findCompiledFunc(uf->name);
        if (!found)
            found = engine_.ensureClassMethodChunk(*uf);
        if (!hasImports && originStable && uf->name == funcName) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {found, nullptr, curEpoch};
        }
        frame.ip = ip + 1;
        returnBuf_.clear();
        pushCallFrame(*found, AB, NF, 0, nout, true, outBase, nout,
                      {}, false, nullptr, true, packCsl);
        return true;
    }

    if (const ExternalFunc *fnPtr = engine_.findExternal(funcName, currentCallEnv())) {
        if (!hasImports && originStable && !firstArgIsObj
            && !engine_.callbackBuiltin(funcName)
            && !engine_.findClass(funcName)) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {nullptr, fnPtr, curEpoch};
        }
        Value smallOut[8];
        keel::Array<Value> bigOut;
        Value *outPtr = (nout <= 8) ? smallOut : (bigOut.resize(nout), bigOut.data());
        CallContext ctx{&engine_, currentCallEnv()};
        (*fnPtr)(keel::ArrayRef<Value>(AB, NF), nout,
                 keel::MutArrayRef<Value>(outPtr, nout), ctx);
        writeMultiOutputs(outPtr);
        return false;
    }

    throw numkit::Error(
        engine_.formatUndefinedFunctionError(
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
            if (engine_.tryObjectSubsref(selfCopy, keel::ArrayRef<Value>(idx.data(), na), 1,
                                         out, currentCallEnv())) {
                R[dstReg] = keel::move(out);
                return false;
            }
        }
        // No custom subsref → builtin object-array indexing (1-D / 2-D /
        // N-D), routed through the OBJECT-aware Value index methods.
        const Value &mv = target;
        if (na == 1) {
            auto idxs = Value::resolveIndices(AB[0], mv.objectCount());
            R[dstReg] = mv.objectSubArray(idxs, engine_.mr_);
        } else if (na == 2) {
            auto rids = Value::resolveIndices(AB[0], mv.dims().rows());
            auto cids = Value::resolveIndices(AB[1], mv.dims().cols());
            R[dstReg] = mv.indexGet2D(rids.data(), rids.size(), cids.data(), cids.size(),
                                   engine_.mr_);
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
                lists[i] = Value::resolveIndices(AB[i], lim);
                ptrs[i] = lists[i].data();
                counts[i] = lists[i].size();
            }
            R[dstReg] = mv.indexGetND(ptrs.data(), counts.data(), nd, engine_.mr_);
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
    const keel::StringRef funcName = fh.funcHandleNameRef();
    const keel::usize numCaptures = fh.funcHandleCaptureCount();
    const keel::usize totalArgs = na + numCaptures;
    keel::Array<Value> argsBuf(totalArgs);
    for (keel::usize i = 0; i < na; ++i)
        argsBuf[i] = userArgs[i];
    for (keel::usize i = 0; i < numCaptures; ++i)
        argsBuf[na + i] = fh.funcHandleCapture(i);

    auto pushChunk = [&](const BytecodeChunk &fc) -> bool {
        frame.ip = ip + 1;
        if (isMulti) {
            returnBuf_.clear();
            pushCallFrame(fc, argsBuf.data(), totalArgs, 0, nout, true, outBase, nout);
        } else {
            pushCallFrame(fc, argsBuf.data(), totalArgs, outBase, nout);
        }
        return true;
    };

    if (const BytecodeChunk *found = findCompiledFunc(funcName))
        return pushChunk(*found);

    const auto *subfuncs = (frame.chunk && frame.chunk->fileSubfuncs)
                               ? frame.chunk->fileSubfuncs.get()
                               : nullptr;
    const auto res = engine_.resolveFuncHandle(funcName, currentCallEnv(), subfuncs,
                                               /*includeCompiled=*/true);
    switch (res.kind) {
    case Engine::ResolvedHandle::Kind::CompiledChunk:
        return pushChunk(*res.chunk);
    case Engine::ResolvedHandle::Kind::UserFunc: {
        const BytecodeChunk *found = findCompiledFunc(res.userFunc->name);
        if (!found)
            found = engine_.ensureClassMethodChunk(*res.userFunc);
        return pushChunk(*found);
    }
    case Engine::ResolvedHandle::Kind::External: {
        const keel::usize bufN = isMulti
            ? keel::as<keel::usize>(nout)
            : keel::max<keel::usize>(keel::as<keel::usize>(nout), keel::usize{1u});
        keel::Array<Value> outBuf(bufN);
        CallContext ctx{&engine_, currentCallEnv()};
        (*res.extFunc)(keel::ArrayRef<Value>(argsBuf.data(), totalArgs), nout,
                       keel::MutArrayRef<Value>(outBuf.data(), bufN), ctx);
        if (isMulti) {
            for (keel::u16 i = 0; i < nout; ++i)
                if (outBuf[i].isUnset())
                    throw numkit::Error("Too many output arguments.");
            for (keel::u16 i = 0; i < nout; ++i)
                R[outBase + i] = keel::move(outBuf[i]);
        } else if (!outBuf.empty() && !outBuf[0].isUnset()) {
            frames_.back().R[outBase] = keel::move(outBuf[0]);
        }
        return false;
    }
    case Engine::ResolvedHandle::Kind::ClassCtor: {
        if (isMulti && nout > 1)
            throw numkit::Error("Too many output arguments.");
        CallContext ctx{&engine_, currentCallEnv()};
        Value obj = res.builtinClass->construct(
            keel::ArrayRef<Value>(argsBuf.data(), totalArgs), ctx);
        if (!isMulti || nout > 0)
            frames_.back().R[outBase] = keel::move(obj);
        return false;
    }
    case Engine::ResolvedHandle::Kind::None:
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
        const BuiltinClass *cls = engine_.findClass(R[fhReg].objectClassNameRef());
        if (cls && cls->subsref) {
            keel::Array<Value> argsBuf(na);
            for (keel::usize i = 0; i < na; ++i)
                argsBuf[i] = R[argBase + i];
            keel::Array<Value> outBuf(nout);
            CallContext ctx{&engine_, currentCallEnv()};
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
        if (!isDeletedHandleAllowedMethod(mname))
            ensureValidHandleObject(obj);
        const BuiltinClass *cls = engine_.findClass(obj.objectClassNameRef());
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(mname)) {
                const BytecodeChunk *mc = engine_.ensureClassMethodChunk(**mfp);
                if (mc) {
                    engine_.enforceMethodAccess(obj.objectClassNameRef(), mname);
                    keel::Array<Value> frameArgs;
                    frameArgs.reserve(argN + 1);
                    frameArgs.push_back(obj);
                    for (keel::usize k = 0; k < argN; ++k)
                        frameArgs.push_back(argPtr[k]);
                    frame.ip = ip + 1;
                    pushCallFrame(*mc, frameArgs.data(), frameArgs.size(), I.a, 1, false,
                                  0, 0, (*mfp)->ownerClass, false);
                    return true;
                }
            }
            if (const auto *mfn = cls->methods.get(mname)) {
                Value self = obj;
                keel::ArrayRef<Value> args(argPtr, argN);
                Value out[1];
                CallContext ctx{&engine_, currentCallEnv()};
                (*mfn)(self, args, 1, keel::MutArrayRef<Value>(out, 1), ctx);
                R[I.a] = keel::move(out[0]);
                return false;
            }
        }
        Value out;
        CallContext ctx{&engine_, currentCallEnv()};
        if (!cls || !cls->propGet || !cls->propGet(obj, mname, out, ctx))
            throw numkit::Error(
                keel::format("No appropriate property '{}' for class '{}'",
                             mname, obj.objectClassNameRef())
                    .c_str());
        return execCallIndirectSpan(out, I.a, argPtr, argN, R, frame, ip);
    }
    if (!obj.isStruct())
        throw numkit::Error("Dot indexing requires a struct");
    if (!obj.hasField(mname))
        throw numkit::Error(
            keel::format("Reference to non-existent field '{}'", mname).c_str());
    Value fv = obj.field(mname);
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
    if (!isDeletedHandleAllowedMethod(mname))
        ensureValidHandleObject(obj);
    SplatArgs splat = splatCallArgs(R, argBase, na);
    const Value *argPtr = splat.data();
    keel::usize argN = splat.size();
    const BuiltinClass *cls = engine_.findClass(obj.objectClassNameRef());
    if (cls) {
        if (const auto *mfp = cls->methodFns.get(mname)) {
            const BytecodeChunk *mc = engine_.ensureClassMethodChunk(**mfp);
            if (mc) {
                engine_.enforceMethodAccess(obj.objectClassNameRef(), mname);
                keel::Array<Value> frameArgs;
                frameArgs.reserve(argN + 1);
                frameArgs.push_back(obj);
                for (keel::usize k = 0; k < argN; ++k)
                    frameArgs.push_back(argPtr[k]);
                frame.ip = ip + 1;
                returnBuf_.clear();
                pushCallFrame(*mc, frameArgs.data(), frameArgs.size(), 0, nout, true,
                              outBase, nout, (*mfp)->ownerClass, false);
                return true;
            }
        }
    }
    const ObjectMethod *mfn = cls ? cls->methods.get(mname) : nullptr;
    if (!mfn)
        throw numkit::Error(
            keel::format("No appropriate method '{}' for class '{}'",
                         mname, obj.objectClassNameRef())
                .c_str());
    Value self = obj;
    keel::ArrayRef<Value> args(argPtr, argN);
    keel::Array<Value> outBuf(nout);
    CallContext ctx{&engine_, currentCallEnv()};
    (*mfn)(self, args, nout, keel::MutArrayRef<Value>(outBuf.data(), nout), ctx);
    for (keel::u16 i = 0; i < nout; ++i)
        if (outBuf[i].isUnset())
            throw numkit::Error("Too many output arguments.");
    for (keel::usize i = 0; i < nout; ++i)
        R[outBase + i] = keel::move(outBuf[i]);
    return false;
}

} // namespace numkit
