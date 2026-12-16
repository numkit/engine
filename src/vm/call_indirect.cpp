// src/vm/call_indirect.cpp
// Tier 3 VM indirect/function-handle calls and OOP method dispatch.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/string.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/exec_ops.hpp"
#include "vm/kernels.hpp"
#include "engine/runtime_utils.hpp"
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/subscripts.hpp>
#include "vm/internal.hpp"

namespace numkit::vm_exec {

namespace {
Environment *resolveCallEnv(void *ctx)
{
    return vm_env::currentCallEnv(*static_cast<VmImpl *>(ctx));
}
} // namespace

bool execCallIndirect(VmImpl &vm, const Instruction &I, Value *R,
                      CallFrame &frame, const Instruction *ip)
{
    const keel::u16 nout = (I.d == 1) ? keel::u16{0} : keel::u16{1};
    return execCallIndirectTarget(vm, R[I.b], I.a, I.c, I.e, R, frame, ip, nout);
}

bool execCallIndirectTarget(VmImpl &vm, const Value &target, keel::u16 dstReg,
                            keel::u16 argBase, keel::u16 na, Value *R,
                            CallFrame &frame, const Instruction *ip, keel::u16 nout)
{
    return execCallIndirectSpan(vm, target, dstReg, na ? &R[argBase] : nullptr, na,
                                R, frame, ip, nout);
}

bool execCallIndirectSpan(VmImpl &vm, const Value &target, keel::u16 dstReg,
                          const Value *AB, keel::usize na, Value *R,
                          CallFrame &frame, const Instruction *ip, keel::u16 nout)
{
    if (target.isFuncHandle())
        return dispatchFuncHandle(vm, target, AB, na, dstReg, nout, /*isMulti=*/false, R, frame, ip);
    if (target.isObject()) {
        {
            keel::Array<Value> idx;
            idx.resize(na);
            for (keel::usize i = 0; i < na; ++i)
                idx[i] = AB[i];
            if (tryObjectSubsrefFrameObj(vm, target, dstReg, keel::ArrayRef<Value>(idx.data(), na), frame, ip))
                return true;
            Value out;
            Value selfCopy = target;
            if (vm.host.tryObjectSubsref(selfCopy, keel::ArrayRef<Value>(idx.data(), na), 1,
                                         out, vm_env::currentCallEnv(vm))) {
                R[dstReg] = keel::move(out);
                return false;
            }
        }
        const Value &mv = target;
        if (na == 1) {
            auto idxs = resolveIndices(AB[0], objects::count(mv));
            R[dstReg] = objects::subArray(mv, idxs, vm.host.allocator());
        } else if (na == 2) {
            auto rids = resolveIndices(AB[0], mv.dims().rows());
            auto cids = resolveIndices(AB[1], mv.dims().cols());
            R[dstReg] = indexGet2D(mv, rids.data(), rids.size(), cids.data(), cids.size(),
                                   vm.host.allocator());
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
            R[dstReg] = indexGetND(mv, ptrs.data(), counts.data(), nd, vm.host.allocator());
        }
        return false;
    }
    const vm_kernels::CallEnvRef callEnv{resolveCallEnv, &vm};
    vm_kernels::indirectIndexSpan(vm.host, callEnv, target, dstReg, AB, na, R);
    return false;
}

bool execCallIndirectFlatten(VmImpl &vm, const Instruction &I, Value *R,
                             CallFrame &frame, const Instruction *ip)
{
    const keel::u16 fhReg = I.b, fargBase = I.c, fna = I.d;
    const keel::u16 fnout = I.e;
    bool anyCsl = false;
    for (keel::u16 i = 0; i < fna; ++i)
        if (R[fargBase + i].isCsl()) { anyCsl = true; break; }
    if (!anyCsl && fnout <= 1) {
        return execCallIndirectSpan(vm, R[fhReg], I.a,
                                    fna ? &R[fargBase] : nullptr, fna,
                                    R, frame, ip);
    }
    if (!anyCsl) {
        return execCallIndirectMulti(vm, I, R, frame, ip);
    }
    SplatArgs splat = splatCallArgs(R, fargBase, fna);
    const Value *ABf = splat.data();
    keel::usize nflat = splat.size();
    if (fnout <= 1) {
        return execCallIndirectSpan(vm, R[fhReg], I.a, ABf, nflat, R, frame, ip);
    }
    if (!R[fhReg].isFuncHandle()) {
        throw numkit::Error(
            "VM: multi-output call of a value that is not a "
            "function handle");
    }
    return dispatchFuncHandle(vm, R[fhReg], ABf, nflat, I.a, fnout,
                              /*isMulti=*/true, R, frame, ip);
}

bool dispatchFuncHandle(VmImpl &vm, const Value &fh, const Value *userArgs,
                        keel::usize na, keel::u16 outBase, keel::u16 nout,
                        bool isMulti, Value *R, CallFrame &frame, const Instruction *ip)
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
            vm.activeFiber().returnBuf.clear();
            vm.pushCallFrame(fc, argsPtr, totalArgs, 0, nout, true, outBase, nout,
                             {}, false, nullptr, true, false, ownerArc);
        } else {
            vm.pushCallFrame(fc, argsPtr, totalArgs, outBase, nout,
                             false, 0, 0, {}, false, nullptr, true, false, ownerArc);
        }
        return true;
    };

    const keel::u64 curEpoch = vm.host.callCacheEpoch();
    const auto *subfuncs = (frame.chunk && frame.chunk->fileSubfuncs)
                               ? frame.chunk->fileSubfuncs.get()
                               : nullptr;
    const auto *compiledMap = vm.host.code().workspaceMapPtr();
    const auto *scriptLocalMap = vm.host.code().scriptLocalMapPtr();
    if (const FuncHandleCacheSlot *slot =
            vm.callCache.findFuncHandle(curEpoch, compiledMap, scriptLocalMap, subfuncs, funcName)) {
        return pushChunk(*slot->chunk, slot->ownerArc ? &slot->ownerArc : nullptr);
    }

    auto recordFhCache = [&](const BytecodeChunk *fc, keel::Arc<BytecodeChunk> ownerArc) {
        vm.callCache.recordFuncHandle(curEpoch, compiledMap, scriptLocalMap, subfuncs, funcName,
                                      fc, keel::move(ownerArc));
    };

    if (keel::Arc<BytecodeChunk> foundArc = vm.host.code().findArc(funcName)) {
        const BytecodeChunk *fc = foundArc.get();
        recordFhCache(fc, foundArc);
        return pushChunk(*fc, &foundArc);
    }

    const auto res = vm.host.resolveFuncHandle(funcName, vm_env::currentCallEnv(vm), subfuncs,
                                               /*includeCompiled=*/true);
    switch (res.kind) {
    case VmResolvedHandle::Kind::CompiledChunk: {
        keel::Arc<BytecodeChunk> arc = vm.host.code().findArc(res.chunk->name);
        recordFhCache(res.chunk, arc);
        return pushChunk(*res.chunk, arc ? &arc : nullptr);
    }
    case VmResolvedHandle::Kind::UserFunc: {
        keel::Arc<BytecodeChunk> foundArc = vm.host.code().findArc(res.userFunc->name);
        const BytecodeChunk *found = foundArc.get();
        if (!found)
            found = vm.host.ensureClassMethodChunk(*res.userFunc);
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
        CallContext ctx{&vm.host.engineForCallback(), vm_env::currentCallEnv(vm)};
        (*res.extFunc)(keel::ArrayRef<Value>(argsPtr, totalArgs), nout,
                       keel::MutArrayRef<Value>(outPtr, bufN), ctx);
        if (isMulti) {
            for (keel::u16 i = 0; i < nout; ++i)
                if (outPtr[i].isUnset())
                    throw numkit::Error("Too many output arguments.");
            for (keel::u16 i = 0; i < nout; ++i)
                R[outBase + i] = keel::move(outPtr[i]);
        } else if (bufN > 0u && !outPtr[0].isUnset()) {
            vm.activeFiber().frames.back().R[outBase] = keel::move(outPtr[0]);
        }
        return false;
    }
    case VmResolvedHandle::Kind::ClassCtor: {
        if (isMulti && nout > 1)
            throw numkit::Error("Too many output arguments.");
        CallContext ctx{&vm.host.engineForCallback(), vm_env::currentCallEnv(vm)};
        Value obj = res.builtinClass->construct(
            keel::ArrayRef<Value>(argsPtr, totalArgs), ctx);
        if (!isMulti || nout > 0)
            vm.activeFiber().frames.back().R[outBase] = keel::move(obj);
        return false;
    }
    case VmResolvedHandle::Kind::None:
        break;
    }
    throw numkit::Error(
        keel::format("Undefined function in handle '@{}'.", funcName),
        0, 0, "", "", "numkit:UndefinedFunction");
}

bool execCallIndirectMulti(VmImpl &vm, const Instruction &I, Value *R,
                           CallFrame &frame, const Instruction *ip)
{
    keel::u16 outBase = I.a, fhReg = I.b, argBase = I.c;
    keel::u16 na = keel::as<keel::u16>(I.d);
    keel::u16 nout = I.e;

    if (R[fhReg].isFuncHandle()) {
        return dispatchFuncHandle(vm, R[fhReg], na ? &R[argBase] : nullptr, na,
                                  outBase, nout, /*isMulti=*/true, R, frame, ip);
    }
    if (R[fhReg].isObject()) {
        const BuiltinClass *cls = vm.host.findClass(objects::classNameRef(R[fhReg]));
        if (cls && cls->subsref) {
            keel::Array<Value> argsBuf(na);
            for (keel::usize i = 0; i < na; ++i)
                argsBuf[i] = R[argBase + i];
            keel::Array<Value> outBuf(nout);
            CallContext ctx{&vm.host.engineForCallback(), vm_env::currentCallEnv(vm)};
            cls->subsref(R[fhReg], keel::ArrayRef<Value>(argsBuf.data(), na), nout,
                         keel::MutArrayRef<Value>(outBuf.data(), nout), ctx);
            for (keel::u16 i = 0; i < nout; ++i)
                R[outBase + i] = keel::move(outBuf[i]);
            return false;
        }
    }
    throw numkit::Error(
        "VM: multi-output call '[...] = f(...)' of a value that is not a "
        "function handle");
}

bool execCallMethod(VmImpl &vm, const Instruction &I, Value *R,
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
        const keel::u64 curEpoch = vm.host.callCacheEpoch();
        if (frame.ownerClass.empty()) {
            if (const MethodCacheSlot *ms = vm.callCache.findMethod(curEpoch, clsName, mname)) {
                if (!ms->allowDeletedHandle)
                    ensureValidHandleObject(obj);
                const keel::usize totalArgs = argN + 1u;
                Value smallFrameArgs[16];
                keel::Array<Value> bigFrameArgs;
                Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
                faPtr[0] = obj;
                for (keel::usize k = 0; k < argN; ++k)
                    faPtr[1u + k] = argPtr[k];
                frame.ip = ip + 1;
                vm.pushCallFrame(*ms->chunk, faPtr, totalArgs, I.a, 1, false,
                                 0, 0, ms->ownerClass.as_ref(), false);
                return true;
            }
        }
        const bool allowDeleted = isDeletedHandleAllowedMethod(mname);
        if (!allowDeleted)
            ensureValidHandleObject(obj);
        const BuiltinClass *cls = vm.host.findClass(clsName);
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(mname)) {
                const BytecodeChunk *mc = vm.host.ensureClassMethodChunk(**mfp);
                if (mc) {
                    vm.host.enforceMethodAccess(clsName, mname);
                    if (frame.ownerClass.empty())
                        vm.callCache.recordMethod(curEpoch, clsName, mname, (*mfp)->ownerClass, mc, allowDeleted);
                    const keel::usize totalArgs = argN + 1u;
                    Value smallFrameArgs[16];
                    keel::Array<Value> bigFrameArgs;
                    Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
                    faPtr[0] = obj;
                    for (keel::usize k = 0; k < argN; ++k)
                        faPtr[1u + k] = argPtr[k];
                    frame.ip = ip + 1;
                    vm.pushCallFrame(*mc, faPtr, totalArgs, I.a, 1, false,
                                     0, 0, (*mfp)->ownerClass, false);
                    return true;
                }
            }
            if (const auto *mfn = cls->methods.get(mname)) {
                Value self = obj;
                keel::ArrayRef<Value> args(argPtr, argN);
                Value out[1];
                CallContext ctx{&vm.host.engineForCallback(), vm_env::currentCallEnv(vm)};
                (*mfn)(self, args, 1, keel::MutArrayRef<Value>(out, 1), ctx);
                R[I.a] = keel::move(out[0]);
                return false;
            }
        }
        Value out;
        CallContext ctx{&vm.host.engineForCallback(), vm_env::currentCallEnv(vm)};
        if (!cls || !cls->propGet || !cls->propGet(obj, mname, out, ctx))
            throw numkit::Error(
                keel::format("No appropriate property '{}' for class '{}'",
                             mname, objects::classNameRef(obj))
                    .c_str());
        return execCallIndirectSpan(vm, out, I.a, argPtr, argN, R, frame, ip);
    }
    if (!obj.isStruct())
        throw numkit::Error("Dot indexing requires a struct");
    if (!structs::hasField(obj, mname))
        throw numkit::Error(
            keel::format("Reference to non-existent field '{}'", mname).c_str());
    Value fv = structs::field(obj, mname);
    return execCallIndirectSpan(vm, fv, I.a, argPtr, argN, R, frame, ip);
}

bool execCallMethodMulti(VmImpl &vm, const Instruction &I, Value *R,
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
    const keel::u64 curEpoch = vm.host.callCacheEpoch();
    if (frame.ownerClass.empty()) {
        if (const MethodCacheSlot *ms = vm.callCache.findMethod(curEpoch, clsName, mname)) {
            if (!ms->allowDeletedHandle)
                ensureValidHandleObject(obj);
            const keel::usize totalArgs = argN + 1u;
            Value smallFrameArgs[16];
            keel::Array<Value> bigFrameArgs;
            Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
            faPtr[0] = obj;
            for (keel::usize k = 0; k < argN; ++k)
                faPtr[1u + k] = argPtr[k];
            frame.ip = ip + 1;
            vm.activeFiber().returnBuf.clear();
            vm.pushCallFrame(*ms->chunk, faPtr, totalArgs, 0, nout, true,
                             outBase, nout, ms->ownerClass.as_ref(), false);
            return true;
        }
    }
    const bool allowDeleted = isDeletedHandleAllowedMethod(mname);
    if (!allowDeleted)
        ensureValidHandleObject(obj);
    const BuiltinClass *cls = vm.host.findClass(clsName);
    if (cls) {
        if (const auto *mfp = cls->methodFns.get(mname)) {
            const BytecodeChunk *mc = vm.host.ensureClassMethodChunk(**mfp);
            if (mc) {
                vm.host.enforceMethodAccess(clsName, mname);
                if (frame.ownerClass.empty())
                    vm.callCache.recordMethod(curEpoch, clsName, mname, (*mfp)->ownerClass, mc, allowDeleted);
                const keel::usize totalArgs = argN + 1u;
                Value smallFrameArgs[16];
                keel::Array<Value> bigFrameArgs;
                Value *faPtr = (totalArgs <= 16u) ? smallFrameArgs : (bigFrameArgs.resize(totalArgs), bigFrameArgs.data());
                faPtr[0] = obj;
                for (keel::usize k = 0; k < argN; ++k)
                    faPtr[1u + k] = argPtr[k];
                frame.ip = ip + 1;
                vm.activeFiber().returnBuf.clear();
                vm.pushCallFrame(*mc, faPtr, totalArgs, 0, nout, true,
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
    CallContext ctx{&vm.host.engineForCallback(), vm_env::currentCallEnv(vm)};
    (*mfn)(self, args, nout, keel::MutArrayRef<Value>(outBuf.data(), nout), ctx);
    for (keel::u16 i = 0; i < nout; ++i)
        if (outBuf[i].isUnset())
            throw numkit::Error("Too many output arguments.");
    for (keel::usize i = 0; i < nout; ++i)
        R[outBase + i] = keel::move(outBuf[i]);
    return false;
}

} // namespace numkit::vm_exec
