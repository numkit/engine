// src/core/vm_helpers.cpp
// Extracted cold-path VM dispatch helpers: slow-path operators, object
// subsref/subsasgn frame pushers, named & indirect call dispatch, indirect
// indexing, and display/who/whos formatting.
#include <keel/array.h>
#include <keel/algo.h>
#include <keel/memory.h>
#include <keel/math.h>
#include <keel/complex.h>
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
#include "vm/exec_ops.hpp"
#include "vm/kernels.hpp"
#include "engine/runtime_utils.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/shape_ops.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include "vm/internal.hpp"

namespace numkit::vm_exec {

bool tryBinaryOpFrame(VmImpl &vm, keel::u16 dst, OpCode op, keel::u16 lhsReg, keel::u16 rhsReg,
                      CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[lhsReg].isObject() && !R[rhsReg].isObject())
        return false;
    const char *opStr = vm_kernels::binaryOpString(op);
    if (!opStr)
        return false;
    keel::String ownerClass;
    const BytecodeChunk *cc =
        vm.host.resolveBinaryOpChunk(opStr, R[lhsReg], R[rhsReg], ownerClass);
    if (!cc)
        return false;
    Value argbuf[2] = {R[lhsReg], R[rhsReg]};
    frame.ip = ip + 1;
    vm.pushCallFrame(*cc, argbuf, 2, dst, 1, false, 0, 0, ownerClass, /*isCtor=*/false);
    return true;
}

bool tryUnaryOpFrame(VmImpl &vm, keel::u16 dst, OpCode op, keel::u16 operandReg,
                     CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[operandReg].isObject())
        return false;
    const char *opStr = vm_kernels::unaryOpString(op);
    if (!opStr)
        return false;
    keel::String ownerClass;
    const BytecodeChunk *cc = vm.host.resolveUnaryOpChunk(opStr, R[operandReg], ownerClass);
    if (!cc)
        return false;
    Value argbuf[1] = {R[operandReg]};
    frame.ip = ip + 1;
    vm.pushCallFrame(*cc, argbuf, 1, dst, 1, false, 0, 0, ownerClass, /*isCtor=*/false);
    return true;
}

bool tryObjectSubsrefFrame(VmImpl &vm, keel::u16 dst, keel::u16 selfReg, keel::ArrayRef<Value> idx,
                           CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[selfReg].isObject())
        return false;
    return tryObjectSubsrefFrameObj(vm, R[selfReg], dst, idx, frame, ip);
}

bool tryObjectSubsrefFrameObj(VmImpl &vm, const Value &self, keel::u16 dst, keel::ArrayRef<Value> idx,
                              CallFrame &frame, const Instruction *ip)
{
    if (!self.isObject())
        return false;
    keel::String ownerClass;
    keel::Array<Value> args;
    const BytecodeChunk *cc = vm.host.resolveSubsrefChunk(self, idx, ownerClass, args);
    if (!cc)
        return false;
    frame.ip = ip + 1;
    vm.pushCallFrame(*cc, args.data(), args.size(), dst, 1, false, 0, 0,
                     ownerClass, /*isCtor=*/false);
    return true;
}

bool tryObjectSubsasgnFrame(VmImpl &vm, keel::u16 objReg, keel::ArrayRef<Value> idxAndVal,
                            CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[objReg].isObject())
        return false;
    keel::String ownerClass;
    keel::Array<Value> args;
    const BytecodeChunk *cc = vm.host.resolveSubsasgnChunk(R[objReg], idxAndVal, ownerClass, args);
    if (!cc)
        return false;
    frame.ip = ip + 1;
    vm.pushCallFrame(*cc, args.data(), args.size(), objReg, 1, false, 0, 0,
                     ownerClass, /*isCtor=*/false);
    return true;
}

bool tryObjectSubsStructFrame(VmImpl &vm, const Value &self, keel::u16 dstOrRootReg, const Value &S,
                              bool isAssign, const Value &rhsVal, keel::u16 nout,
                              CallFrame &frame, const Instruction *ip)
{
    if (!self.isObject())
        return false;
    keel::String ownerClass;
    keel::Array<Value> args;
    const BytecodeChunk *cc = vm.host.resolveSubsStructChunk(
        self, S, isAssign, rhsVal, ownerClass, args);
    if (!cc)
        return false;
    frame.ip = ip + 1;
    vm.pushCallFrame(*cc, args.data(), args.size(), dstOrRootReg, nout, false, 0, 0,
                     ownerClass, /*isCtor=*/false);
    return true;
}

FrameStep execObjChainSubs(VmImpl &vm, const Instruction &I, Value *R,
                           CallFrame &frame, const Instruction *ip)
{
    const keel::usize nlinks = keel::as<keel::usize>(I.d);
    const bool isAssign = (I.e != 0u);
    Value S = structs::createArray(1u, nlinks, vm.host.allocator());
    for (keel::usize k = 0; k < nlinks; ++k) {
        structs::setField(S, k, "type", R[I.c + 2u * k]);
        structs::setField(S, k, "subs", R[I.c + 2u * k + 1u]);
    }
    const Value rhsVal = isAssign ? R[I.c + 2u * nlinks] : Value();
    const keel::u16 nout = isAssign ? keel::u16{1} : keel::max<keel::u16>(I.f, keel::u16{1});
    if (tryObjectSubsStructFrame(vm, R[I.b], I.a, S, isAssign, rhsVal, nout, frame, ip))
        return FrameStep::EnterFrame;
    if (isAssign) {
        R[I.a] = vm.host.evalSubsasgnChain(R[I.b], S, rhsVal, /*bypassCustom=*/false, vm_env::currentCallEnv(vm));
    } else {
        auto res = vm.host.evalSubsrefChain(R[I.b], S, nout, /*bypassCustom=*/false, vm_env::currentCallEnv(vm));
        R[I.a] = res.empty() ? Value() : keel::move(res[0]);
    }
    return FrameStep::Next;
}

bool execFieldGet(VmImpl &vm, keel::u16 dstReg, keel::u16 objReg, keel::StringRef fname,
                  Value *R, CallFrame &frame, const Instruction *ip)
{
    if (R[objReg].isObject()) {
        if (!isDeletedHandleAllowedMethod(fname))
            ensureValidHandleObject(R[objReg]);
        const keel::StringRef cn = objects::classNameRef(R[objReg]);
        if (!vm.host.shouldBypassCustomSubs(cn)) {
            if (const BuiltinClass *cls = vm.host.findClass(cn); cls && cls->subsref) {
                Value s = buildSubsStruct(".", {Value::fromString(fname, vm.host.allocator())}, vm.host.allocator());
                if (tryObjectSubsStructFrame(vm, R[objReg], dstReg, s, false, Value(), 1, frame, ip))
                    return true;
                auto res = vm.host.evalSubsrefChain(R[objReg], s, 1u, false, vm_env::currentCallEnv(vm));
                R[dstReg] = res.empty() ? Value() : keel::move(res[0]);
                return false;
            }
        }
        const keel::usize n = objects::count(R[objReg]);
        if (n != 1) {
            if (n == 0) {
                R[dstReg] = cells::createCsl(0, vm.host.allocator());
                return false;
            }
            Value csl = cells::createCsl(n, vm.host.allocator());
            for (keel::usize i = 0; i < n; ++i) {
                Value elem = objects::subArray(R[objReg], keel::ArrayRef<keel::usize>(&i, 1), vm.host.allocator());
                cells::cslAtMut(csl, i) = vm.host.objectPropGet(elem, fname, vm_env::currentCallEnv(vm));
            }
            R[dstReg] = keel::move(csl);
            return false;
        }
        if (const UserFunction *g = vm.host.classGetter(cn, fname)) {
            if (const BytecodeChunk *gc = vm.host.ensureClassMethodChunk(*g)) {
                vm.host.enforcePropGetAccess(cn, fname);
                Value selfBuf = R[objReg];
                frame.ip = ip + 1;
                vm.pushCallFrame(*gc, &selfBuf, 1, dstReg, 1, false, 0, 0, cn, /*isCtor=*/false);
                return true;
            }
        }
        R[dstReg] = vm.host.objectPropGet(R[objReg], fname, vm_env::currentCallEnv(vm));
        return false;
    }
    if (!R[objReg].isStruct())
        throw numkit::Error("Dot indexing requires a struct");
    if (structs::isArray(R[objReg]) || R[objReg].numel() == 0) {
        keel::usize n = R[objReg].numel();
        if (n == 0 && !structs::hasField(R[objReg], fname))
            throw numkit::Error(
                keel::format("Reference to non-existent field '{}'", fname).c_str());
        Value csl = cells::createCsl(n, vm.host.allocator());
        for (keel::usize i = 0; i < n; ++i) {
            const auto &m = structs::arrayElem(R[objReg], i);
            const Value *vp = m.get(fname);
            if (!vp)
                throw numkit::Error(
                    keel::format("Reference to non-existent field '{}'", fname).c_str());
            cells::cslAtMut(csl, i) = *vp;
        }
        R[dstReg] = keel::move(csl);
        return false;
    }
    if (!structs::hasField(R[objReg], fname))
        throw numkit::Error(
            keel::format("Reference to non-existent field '{}'", fname).c_str());
    R[dstReg] = structs::field(R[objReg], fname);
    return false;
}

void execFieldGetOrCreate(VmImpl &vm, keel::u16 dstReg, keel::u16 objReg, keel::StringRef fname,
                          Value *R)
{
    if (R[objReg].isObject()) {
        const BuiltinClass *cls = vm.host.findClass(objects::classNameRef(R[objReg]));
        if (cls && cls->propGet) {
            CallContext ctx{&vm.host.engineForCallback(), vm_env::currentCallEnv(vm)};
            Value out;
            if (cls->propGet(R[objReg], fname, out, ctx)) {
                R[dstReg] = keel::move(out);
                return;
            }
        }
        throw numkit::Error(
            keel::format("No appropriate property '{}' for class '{}'",
                         fname, objects::classNameRef(R[objReg]))
                .c_str());
    }
    if (R[objReg].isEmpty())
        R[objReg] = structs::create();
    if (!R[objReg].isStruct())
        throw numkit::Error("Dot indexing requires a struct");
    R[dstReg] = structs::fieldMut(R[objReg], fname);
}

bool execFieldSet(VmImpl &vm, keel::u16 objReg, keel::u16 valReg, keel::StringRef fname,
                  Value *R, CallFrame &frame, const Instruction *ip)
{
    if (R[objReg].isObject()) {
        ensureValidHandleObject(R[objReg]);
        const keel::StringRef cn = objects::classNameRef(R[objReg]);
        if (!vm.host.shouldBypassCustomSubs(cn)) {
            if (const BuiltinClass *cls = vm.host.findClass(cn); cls && cls->subsasgn) {
                Value s = buildSubsStruct(".", {Value::fromString(fname, vm.host.allocator())}, vm.host.allocator());
                if (tryObjectSubsStructFrame(vm, R[objReg], objReg, s, true, R[valReg], 1, frame, ip))
                    return true;
                R[objReg] = vm.host.evalSubsasgnChain(R[objReg], s, R[valReg], false, vm_env::currentCallEnv(vm));
                return false;
            }
        }
        if (const UserFunction *s = vm.host.classSetter(cn, fname)) {
            if (const BytecodeChunk *sc = vm.host.ensureClassMethodChunk(*s)) {
                vm.host.enforcePropSetAccess(cn, fname);
                Value argbuf[2] = {R[objReg], R[valReg]};
                if (!s->returns.empty()) {
                    frame.ip = ip + 1;
                    vm.pushCallFrame(*sc, argbuf, 2, objReg, 1, false, 0, 0, cn, /*isCtor=*/false);
                    return true;
                }
                vm.callReentrant(*sc, keel::ArrayRef<Value>(argbuf, 2), 1, cn, /*isCtor=*/false, nullptr);
                return false;
            }
        }
        vm.host.objectPropSet(R[objReg], fname, R[valReg], vm_env::currentCallEnv(vm));
        return false;
    }
    if (R[objReg].isEmpty())
        R[objReg] = structs::create();
    if (!R[objReg].isStruct())
        throw numkit::Error("Dot indexing requires a struct");
    if (structs::isArray(R[objReg])) {
        if (R[valReg].isCsl()) {
            const keel::usize n = R[objReg].numel();
            if (cells::cslCount(R[valReg]) != n)
                throw numkit::Error("Unable to perform assignment because the number of items on the left and right sides differ");
            for (keel::usize k = 0; k < n; ++k)
                structs::setField(R[objReg], k, fname, cells::cslAt(R[valReg], k));
        } else {
            structs::setFieldAll(R[objReg], fname, R[valReg]);
        }
    } else if (R[valReg].isCsl()) {
        if (cells::cslCount(R[valReg]) != 1u)
            throw numkit::Error("Unable to perform assignment because the number of items on the left and right sides differ");
        structs::fieldMut(R[objReg], fname) = cells::cslAt(R[valReg], 0u);
    } else if (!vm.activeFiber().lvalDetaches.empty()
               && vm.activeFiber().lvalDetaches.back().kind == LvalDetach::Kind::Field
               && vm.activeFiber().lvalDetaches.back().containerRegAbs == frame.regBase + objReg
               && vm.activeFiber().lvalDetaches.back().valRegAbs == frame.regBase + valReg
               && vm.activeFiber().lvalDetaches.back().fieldName == fname) {
        vm.activeFiber().lvalDetaches.pop_back();
        structs::fieldMut(R[objReg], fname) = keel::move(R[valReg]);
    } else {
        structs::fieldMut(R[objReg], fname) = R[valReg];
    }
    return false;
}

} // namespace numkit::vm_exec
