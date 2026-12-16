// src/vm/struct_oop_ops.cpp
// Extracted VM opcode execution helpers: struct/object element ops, closures/upvalues,
// superclass calls, indirect flatten calls, dynamic var lookup/clear/exist, throw.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/optional.h>
#include <keel/string.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/exec_ops.hpp"
#include "engine/runtime_utils.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include "vm/internal.hpp"

namespace numkit::vm_exec {

namespace {

keel::usize parseStructCoords(const Value *regs, keel::i32 nargs, keel::usize *coords)
{
    if (nargs <= 0 || nargs > Dims::kMaxRank)
        throw numkit::Error("Struct index rank exceeds maximum supported rank");
    for (keel::i32 k = 0; k < nargs; ++k)
        coords[k] = checkedScalarIndex(regs[k].toScalar());
    return 0;
}

keel::usize resolveObjectLinearIndex(const Value &obj, const keel::usize *coords, keel::i32 nargs)
{
    keel::usize linear = 0;
    if (nargs == 1) {
        linear = coords[0];
    } else {
        keel::usize stride = 1;
        for (keel::i32 k = 0; k < nargs; ++k) {
            linear += coords[k] * stride;
            stride *= obj.dims().dim(k);
        }
    }
    if (linear >= objects::count(obj))
        throw numkit::Error("Index exceeds object array bounds");
    return linear;
}

keel::usize ensureStructLinearIndex(Value &obj, const keel::usize *coords, keel::i32 nargs,
                                    keel::Allocator *alloc)
{
    if (obj.isUnset() || obj.isEmpty())
        obj = structs::createArray(0, 0, alloc);
    if (!obj.isStruct())
        throw numkit::Error("Indexed assignment on a non-struct value");
    if (nargs == 1) {
        structs::growArrayTo(obj, coords[0], alloc);
        return coords[0];
    }
    return structs::growArrayND(obj, coords, nargs, alloc);
}

} // namespace

void execStructAndUpvalOp(VmImpl &vm, const Instruction &I, Value *R,
                          CallFrame &frame, const BytecodeChunk &chunk)
{
    switch (I.op) {
    case OpCode::STRUCT_ELEM_FIELD_SET: {
        const keel::String &fname = chunk.strings[I.d];
        keel::usize idx = checkedScalarIndex(R[I.b].toScalar());
        Value &obj = R[I.a];
        if (obj.isObject()) {
            vm.host.objectElemPropSet(obj, idx, fname, R[I.c], vm_env::currentCallEnv(vm));
            break;
        }
        structs::growArrayTo(obj, idx, vm.host.allocator());
        structs::setField(obj, idx, fname, R[I.c]);
        break;
    }
    case OpCode::STRUCT_ELEM_GET_OR_CREATE: {
        Value &obj = R[I.b];
        const keel::i32 nargs = I.e;
        keel::usize coords[Dims::kMaxRank];
        parseStructCoords(&R[I.c], nargs, coords);
        if (obj.isObject()) {
            keel::usize linear = resolveObjectLinearIndex(obj, coords, nargs);
            R[I.a] = objects::subArray(obj, keel::ArrayRef<keel::usize>(&linear, 1), vm.host.allocator());
            break;
        }
        keel::usize linear = ensureStructLinearIndex(obj, coords, nargs, vm.host.allocator());
        R[I.a] = elemAt(obj, linear, vm.host.allocator());
        break;
    }
    case OpCode::STRUCT_ELEM_SET: {
        Value &obj = R[I.a];
        const keel::i32 nargs = I.c;
        keel::usize coords[Dims::kMaxRank];
        parseStructCoords(&R[I.b], nargs, coords);
        if (obj.isObject()) {
            keel::usize linear = resolveObjectLinearIndex(obj, coords, nargs);
            if (!objects::isHandle(obj))
                objects::assignLinear(obj, keel::ArrayRef<keel::usize>(&linear, 1),
                                      R[I.e], R[I.e], vm.host.allocator());
            break;
        }
        keel::usize linear = ensureStructLinearIndex(obj, coords, nargs, vm.host.allocator());
        const Value &val = R[I.e];
        if (!val.isStruct())
            throw numkit::Error("Cannot assign a non-struct to a struct-array element");
        for (const auto &name : structs::fieldNamesInOrder(val))
            structs::setField(obj, linear, name, structs::field(val, name));
        break;
    }
    case OpCode::LVAL_UNSHARE_FIELD: {
        Value &obj = R[I.b];
        if (obj.isStruct() && !structs::isArray(obj) && vm::heapRefCount(obj) == 1
            && !R[I.a].isObject()) {
            keel::String fname = (I.c == 0) ? chunk.strings[I.d].clone() : R[I.e].toString();
            if (structs::hasField(obj, fname)) {
                structs::fieldMut(obj, fname) = Value();
                vm.activeFiber().lvalDetaches.push_back({frame.regBase + I.b, frame.regBase + I.a,
                                                         LvalDetach::Kind::Field, keel::move(fname), 0});
            }
        }
        break;
    }
    case OpCode::LVAL_UNSHARE_CELL: {
        Value &cell = R[I.b];
        if (cell.isCell() && vm::heapRefCount(cell) == 1 && !R[I.a].isObject()) {
            const keel::i32 nargs = I.e;
            if (nargs > 0 && nargs <= Dims::kMaxRank) {
                keel::usize linear = 0;
                if (nargs == 1) {
                    linear = checkedScalarIndex(R[I.c].toScalar());
                } else {
                    const auto &d = cell.dims();
                    keel::usize stride = 1;
                    for (keel::i32 k = 0; k < nargs; ++k) {
                        keel::usize ck = checkedScalarIndex(R[I.c + k].toScalar());
                        linear += ck * stride;
                        stride *= d.dim(k);
                    }
                }
                if (linear < cell.numel()) {
                    cells::atMut(cell, linear) = Value();
                    vm.activeFiber().lvalDetaches.push_back({frame.regBase + I.b, frame.regBase + I.a,
                                                             LvalDetach::Kind::Cell, {}, linear});
                }
            }
        }
        break;
    }
    case OpCode::CLOSURE_MAKE: {
        keel::u16 base = I.b, count = I.c;
        Value fh = R[base];
        if (count > 1)
            fn_handle::setCaptures(fh, &R[base + 1], count - 1);
        R[I.a] = keel::move(fh);
        break;
    }
    case OpCode::UPVAL_NEW: {
        Value initVal = (I.b != kInvalidReg) ? R[I.b] : Value();
        Value boxVal = makeUpvalueBox(keel::move(initVal), vm.host.allocator());
        if (UpvaluePayload *box = asUpvalueBox(boxVal)) {
            if (I.b != kInvalidReg && I.b < chunk.numParams)
                box->isParam = true;
            if (!chunk.globalNames.empty() || !chunk.persistentNames.empty()) {
                for (const auto &gname : chunk.globalNames) {
                    const keel::u16 *uv = chunk.upvalueBoxRegs.get(gname);
                    if (uv && *uv == I.a) {
                        box->globalEnv = vm.host.globalsEnvPtr();
                        box->backingName = gname.clone();
                        if (!box->value.isUnset() && !box->value.isDeleted())
                            vm.host.globalsEnv().set(gname, box->value);
                        break;
                    }
                }
                if (!box->globalEnv) {
                    for (const auto &pname : chunk.persistentNames) {
                        const keel::u16 *uv = chunk.upvalueBoxRegs.get(pname);
                        if (uv && *uv == I.a) {
                            box->persistentBucket = vm.host.persistentBucketPtr(chunk.name);
                            box->backingName = pname.clone();
                            if (!box->value.isUnset() && !box->value.isDeleted())
                                box->persistentBucket->put(pname.clone(), box->value);
                            break;
                        }
                    }
                }
            }
        }
        R[I.a] = keel::move(boxVal);
        break;
    }
    case OpCode::UPVAL_LOAD: {
        UpvaluePayload *box = asUpvalueBox(R[I.b]);
        Value v = box ? box->read() : Value();
        if (I.c == 0 && (v.isUnset() || v.isDeleted())) {
            if (box && box->isParam && v.isUnset()) {
                throw numkit::Error("Not enough input arguments.", 0, 0, "", "", "numkit:minrhs");
            }
            throw numkit::Error(
                keel::format("Undefined function or variable '{}'", chunk.strings[I.d])
                    .c_str());
        }
        R[I.a] = keel::move(v);
        break;
    }
    case OpCode::UPVAL_STORE: {
        if (UpvaluePayload *box = asUpvalueBox(R[I.a]))
            box->write(R[I.b]);
        break;
    }
    default:
        break;
    }
}

void execCallSuperCtor(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    const keel::String &base = chunk.strings[I.d];
    SplatArgs splat = splatCallArgs(R, I.c, I.e);
    const Value *argPtr = splat.data();
    keel::usize argN = splat.size();
    R[I.a] = vm.host.superConstruct(base, R[I.b], keel::ArrayRef<Value>(argPtr, argN));
}

void execCallSuperMethod(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    const keel::String &qual = chunk.strings[I.d];
    keel::usize gt = qual.find('>');
    keel::StringRef base = qual.substr(0, gt);
    keel::StringRef method = (gt == keel::kInvalidIndex) ? keel::StringRef{} : qual.substr(gt + 1);
    keel::u16 outBase = I.a, argBase = I.b, nout = I.e;
    SplatArgs splat = splatCallArgs(R, argBase, I.c);
    const Value *argPtr = splat.data();
    keel::usize argN = splat.size();
    auto results = vm.host.superMethod(
        base, method, keel::ArrayRef<Value>(argPtr, argN),
        keel::max<keel::usize>(nout, 1));
    for (keel::u16 i = 0; i < nout; ++i)
        R[outBase + i] = (i < results.size()) ? keel::move(results[i]) : Value();
}

[[noreturn]] void execThrowOp(VmImpl &, const Instruction &I, const Value *R)
{
    if (R[I.a].isText())
        throw Error(R[I.a].asStringRef());
    if (R[I.a].isStruct()) {
        const keel::StringRef msg = structs::hasField(R[I.a], "message")
                                        ? structs::field(R[I.a], "message").asStringRef()
                                        : keel::StringRef("User error");
        const keel::StringRef id = structs::hasField(R[I.a], "identifier")
                                       ? structs::field(R[I.a], "identifier").asStringRef()
                                       : keel::StringRef{};
        throw Error(msg, 0, 0, "", "", id);
    }
    throw Error("User error");
}

} // namespace numkit::vm_exec
