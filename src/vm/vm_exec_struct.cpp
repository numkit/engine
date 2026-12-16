// src/vm/vm_exec_struct.cpp
// Extracted VM opcode execution helpers: struct/object element ops, closures/upvalues,
// superclass calls, indirect flatten calls, dynamic var lookup/clear/exist, throw.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/optional.h>
#include <keel/string.h>
#include "vm/vm.hpp"
#include "engine/runtime_utils.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include "vm/vm_internal.hpp"

namespace numkit {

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

void VM::execStructAndUpvalOp(const Instruction &I, Value *R,
                              CallFrame &frame, const BytecodeChunk &chunk)
{
    switch (I.op) {
    case OpCode::STRUCT_ELEM_FIELD_SET: {
        // a=obj (struct or object array, in/out), b=idxReg, c=valReg, d=nameIdx
        const keel::String &fname = chunk.strings[I.d];
        keel::usize idx = checkedScalarIndex(R[I.b].toScalar());
        Value &obj = R[I.a];
        if (obj.isObject()) {
            host_.objectElemPropSet(obj, idx, fname, R[I.c], currentCallEnv());
            break;
        }
        structs::growArrayTo(obj, idx, host_.allocator());
        structs::setField(obj, idx, fname, R[I.c]);  // BUG #15
        break;
    }
    case OpCode::STRUCT_ELEM_GET_OR_CREATE: {
        // a=dst, b=obj (in/out), c=base, e=nargs — d(i...) as a 1x1
        // struct or object element (compound-lvalue container).
        Value &obj = R[I.b];
        const keel::i32 nargs = I.e;
        keel::usize coords[Dims::kMaxRank];
        parseStructCoords(&R[I.c], nargs, coords);
        if (obj.isObject()) {
            keel::usize linear = resolveObjectLinearIndex(obj, coords, nargs);
            R[I.a] = objects::subArray(obj, keel::ArrayRef<keel::usize>(&linear, 1), host_.allocator());
            break;
        }
        keel::usize linear = ensureStructLinearIndex(obj, coords, nargs, host_.allocator());
        R[I.a] = elemAt(obj, linear, host_.allocator());  // 1x1 struct (empty if vacant)
        break;
    }
    case OpCode::STRUCT_ELEM_SET: {
        // a=obj (in/out), b=base, c=nargs, e=valReg — d(i...) = struct/object.
        Value &obj = R[I.a];
        const keel::i32 nargs = I.c;
        keel::usize coords[Dims::kMaxRank];
        parseStructCoords(&R[I.b], nargs, coords);
        if (obj.isObject()) {
            keel::usize linear = resolveObjectLinearIndex(obj, coords, nargs);
            if (!objects::isHandle(obj))
                objects::assignLinear(obj, keel::ArrayRef<keel::usize>(&linear, 1),
                                       R[I.e], R[I.e], host_.allocator());
            break;
        }
        keel::usize linear = ensureStructLinearIndex(obj, coords, nargs, host_.allocator());
        const Value &val = R[I.e];
        if (!val.isStruct())
            throw numkit::Error("Cannot assign a non-struct to a struct-array element");
        for (const auto &name : structs::fieldNamesInOrder(val))
            structs::setField(obj, linear, name, structs::field(val, name));  // BUG #15 order
        break;
    }
    case OpCode::LVAL_UNSHARE_FIELD: {
        // a=childReg, b=objReg, c=isDyn(0/1), d=nameIdx, e=nameReg
        Value &obj = R[I.b];
        if (obj.isStruct() && !structs::isArray(obj) && vm::heapRefCount(obj) == 1
            && !R[I.a].isObject()) {
            keel::String fname = (I.c == 0) ? chunk.strings[I.d].clone() : R[I.e].toString();
            if (structs::hasField(obj, fname)) {
                structs::fieldMut(obj, fname) = Value();
                activeFiber().lvalDetaches.push_back({frame.regBase + I.b, frame.regBase + I.a,
                                                     LvalDetach::Kind::Field, keel::move(fname), 0});
            }
        }
        break;
    }
    case OpCode::LVAL_UNSHARE_CELL: {
        // a=childReg, b=cellReg, c=idxBase, e=nargs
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
                    activeFiber().lvalDetaches.push_back({frame.regBase + I.b, frame.regBase + I.a,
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
        Value boxVal = makeUpvalueBox(keel::move(initVal), host_.allocator());
        if (UpvaluePayload *box = asUpvalueBox(boxVal)) {
            if (I.b != kInvalidReg && I.b < chunk.numParams)
                box->isParam = true;
            if (!chunk.globalNames.empty() || !chunk.persistentNames.empty()) {
                for (const auto &gname : chunk.globalNames) {
                    const keel::u16 *uv = chunk.upvalueBoxRegs.get(gname);
                    if (uv && *uv == I.a) {
                        box->globalEnv = host_.globalsEnvPtr();
                        box->backingName = gname.clone();
                        if (!box->value.isUnset() && !box->value.isDeleted())
                            host_.globalsEnv().set(gname, box->value);
                        break;
                    }
                }
                if (!box->globalEnv) {
                    for (const auto &pname : chunk.persistentNames) {
                        const keel::u16 *uv = chunk.upvalueBoxRegs.get(pname);
                        if (uv && *uv == I.a) {
                            box->persistentBucket = host_.persistentBucketPtr(chunk.name);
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

void VM::execCallSuperCtor(const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    // obj = obj@Base(args): a=dst, b=objReg(seed), c=argBase,
    // d=baseNameIdx, e=nargs.
    const keel::String &base = chunk.strings[I.d];
    SplatArgs splat = splatCallArgs(R, I.c, I.e);
    const Value *argPtr = splat.data();
    keel::usize argN = splat.size();
    R[I.a] = host_.superConstruct(base, R[I.b],
                                    keel::ArrayRef<Value>(argPtr, argN));
}

void VM::execCallSuperMethod(const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    // [outs] = method@Base(obj, args): a=outBase, b=argBase
    // (obj at [0]), c=nargs, d=idx of "Base>method", e=nout.
    // The receiver at [0] is an object (never a CSL), so the
    // splat below can only expand the trailing args
    // (bugs/closed/core/super-call-no-csl-splat).
    const keel::String &qual = chunk.strings[I.d];
    keel::usize gt = qual.find('>');
    keel::StringRef base = qual.substr(0, gt);
    keel::StringRef method = (gt == keel::kInvalidIndex) ? keel::StringRef{} : qual.substr(gt + 1);
    keel::u16 outBase = I.a, argBase = I.b, nout = I.e;
    SplatArgs splat = splatCallArgs(R, argBase, I.c);
    const Value *argPtr = splat.data();
    keel::usize argN = splat.size();
    auto results = host_.superMethod(
        base, method, keel::ArrayRef<Value>(argPtr, argN),
        keel::max<keel::usize>(nout, 1));
    for (keel::u16 i = 0; i < nout; ++i)
        R[outBase + i] = (i < results.size()) ? keel::move(results[i]) : Value();
}

bool VM::execCallIndirectFlatten(const Instruction &I, Value *R,
                                 CallFrame &frame, const Instruction *ip)
{
    // f(c{:}) with a variable callee: flatten any CSL arg,
    // then the CALL_INDIRECT(_MULTI) dispatch over the
    // flattened span (bugs/closed/lang/handle-call-csl-splat).
    const keel::u16 fhReg = I.b, fargBase = I.c, fna = I.d;
    const keel::u16 fnout = I.e;
    bool anyCsl = false;
    for (keel::u16 i = 0; i < fna; ++i)
        if (R[fargBase + i].isCsl()) { anyCsl = true; break; }
    if (!anyCsl && fnout <= 1) {
        return execCallIndirectSpan(R[fhReg], I.a,
                                    fna ? &R[fargBase] : nullptr, fna,
                                    R, frame, ip);
    }
    if (!anyCsl) {
        return execCallIndirectMulti(I, R, frame, ip);
    }
    SplatArgs splat = splatCallArgs(R, fargBase, fna);
    const Value *ABf = splat.data();
    keel::usize nflat = splat.size();
    if (fnout <= 1) {
        return execCallIndirectSpan(R[fhReg], I.a, ABf, nflat, R, frame, ip);
    }
    // Multi-output flattened handle call: resolve + push a
    // MULTI frame over the flattened args (captures appended).
    if (!R[fhReg].isFuncHandle()) {
        throw numkit::Error(
            "VM: multi-output call of a value that is not a "
            "function handle");
    }
    return dispatchFuncHandle_(R[fhReg], ABf, nflat, I.a, fnout,
                               /*isMulti=*/true, R, frame, ip);
}

bool VM::execAssertDef(const Instruction &I, Value *&R, CallFrame &frame,
                       const Instruction *ip, const BytecodeChunk &chunk)
{
    const keel::String &nn = chunk.strings[I.d];
    if (!activeFiber().isReentrantEval && (nn == "nargin" || nn == "nargout"))
        throw numkit::Error(
            "You can only call nargin/nargout from within a function.");
    // When I.c == 0, R[I.a] may be deleted (explicitly cleared in this frame):
    // ASSERT_DEF for cleared vars still falls back to functions below.
    const bool isFormalParamSlot = (I.c == 0 && I.a < chunk.numParams);
    if (auto dynVal = lookupDynamicVar(chunk, frame, /*R=*/nullptr, nn, /*checkParentFunc=*/!isFormalParamSlot)) {
        R[I.a] = keel::move(*dynVal);
        return false;
    }
    if (isFormalParamSlot && R[I.a].isUnset()) {
        throw numkit::Error("Not enough input arguments.", 0, 0, "", "", "numkit:minrhs");
    }
    const keel::usize nout = I.e;
    auto resolved = host_.resolveCallable(nn, currentCallEnv(),
                                            chunk.fileSubfuncs.get());
    if (resolved.kind == VmResolvedCallable::Kind::UserFunc) {
        const BytecodeChunk *found = host_.code().find(resolved.userFunc->name);
        if (!found)
            found = host_.ensureClassMethodChunk(*resolved.userFunc);
        frame.ip = ip + 1;
        pushCallFrame(*found, nullptr, 0, I.a, nout);
        return true;
    }
    if (resolved.kind == VmResolvedCallable::Kind::External) {
        Value ob[1];
        keel::MutArrayRef<Value> os(ob, 1);
        CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
        (*resolved.extFunc)(keel::ArrayRef<Value>(nullptr, 0), nout, os, ctx);
        R = activeFiber().frames.back().R;
        R[I.a] = keel::move(ob[0]);
        return false;
    }
    if (resolved.kind == VmResolvedCallable::Kind::ClassCtor) {
        CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
        R[I.a] = host_.constructChecked(resolved.builtinClass,
                                          keel::ArrayRef<Value>(nullptr, 0), ctx);
        R = activeFiber().frames.back().R;
        return false;
    }
    throw numkit::Error(
        keel::format("Undefined function or variable '{}'", nn).c_str());
}

void VM::execClearDyn(const Instruction &I, Value *R,
                      CallFrame &frame, const BytecodeChunk &chunk)
{
    auto clearExactVar = [&](keel::StringRef varName) {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (vn == varName && reg < chunk.numRegisters) {
                writeChunkVar(chunk, R, chunk.numRegisters, vn, reg, Value::deleted());
                break;
            }
        }
        if (frame.dynVars)
            frame.dynVars->remove(varName);
        if (frame.env)
            frame.env->remove(varName);
    };
    auto clearOneVar = [&](keel::StringRef pat) {
        const bool isGlob = (pat.find('*') != keel::kInvalidIndex || pat.find('?') != keel::kInvalidIndex);
        if (!isGlob) {
            clearExactVar(pat);
            return;
        }
        for (const auto &[vn, reg] : chunk.varMap) {
            if (reg < chunk.numRegisters && host_.isReservedName(vn) == 0 && matchClearGlob(pat, vn))
                writeChunkVar(chunk, R, chunk.numRegisters, vn, reg, Value::deleted());
        }
        if (frame.dynVars) {
            keel::Array<keel::String> rm;
            for (const auto &[k, _] : *frame.dynVars)
                if (matchClearGlob(pat, k)) rm.push_back(k.clone());
            for (const auto &k : rm) frame.dynVars->remove(k);
        }
        if (frame.env) {
            for (const auto &n : frame.env->localNames())
                if (matchClearGlob(pat, n)) frame.env->remove(n);
        }
    };
    if (R[I.a].isCsl()) {
        const keel::usize n = cells::cslCount(R[I.a]);
        if (n == 0 && I.b <= 1) {
            for (const auto &[vn, reg] : chunk.varMap) {
                if (reg < chunk.numRegisters && host_.isReservedName(vn) == 0)
                    writeChunkVar(chunk, R, chunk.numRegisters, vn, reg, Value::deleted());
            }
            if (frame.dynVars)
                frame.dynVars->clear();
            if (frame.env)
                frame.env->clearAll(/*keepImports=*/true);
        } else {
            for (keel::usize k = 0; k < n; ++k)
                clearOneVar(cells::cslAt(R[I.a], k).toString());
        }
        return;
    }
    clearOneVar(R[I.a].toString());
}

void VM::execExistVar(const Instruction &I, Value *R,
                      CallFrame &frame, const BytecodeChunk &chunk)
{
    // a=dst, b=nameReg, c=filterReg (0 = no filter)
    const keel::StringRef varName = R[I.b].asStringRef();
    keel::StringRef filter;
    if (I.c != 0 && !R[I.c].isEmpty())
        filter = R[I.c].asStringRef();

    keel::f64 code = 0;

    auto hasLocalVar = [&]() -> bool {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (vn == varName && reg < chunk.numRegisters) {
                Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                if (!rv.isUnset() && !rv.isDeleted())
                    return true;
                if (rv.isDeleted())
                    return false;
                break;
            }
        }
        if (frame.dynVars) {
            if (const Value *dv = frame.dynVars->get(varName);
                dv && !dv->isUnset() && !dv->isDeleted())
                return true;
        }
        if (frame.env) {
            if (const Value *lv = frame.env->getLocal(varName);
                lv && !lv->isUnset() && !lv->isDeleted())
                return true;
        }
        return false;
    };

    auto delegateToExternal = [&]() -> bool {
        const ExternalFunc *fn =
            host_.findExternal("exist", currentCallEnv());
        if (!fn)
            return false;
        Value argv[2] = {Value::fromString(varName, host_.allocator()),
                         Value::fromString(filter, host_.allocator())};
        keel::ArrayRef<Value> as(argv, filter.empty() ? 1u : 2u);
        Value ob[1];
        CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
        (*fn)(as, 1, keel::MutArrayRef<Value>(ob, 1), ctx);
        if (ob[0].isScalar())
            code = ob[0].toScalar();
        return true;
    };

    if (filter.empty()) {
        if (hasLocalVar())
            code = 1;
        else if (host_.findClass(varName) != nullptr)
            code = 8;
        else if (host_.hasFunction(varName))
            code = 5;
        if (code == 0)
            delegateToExternal();
    } else if (filter == "var") {
        if (hasLocalVar())
            code = 1;
    } else if (filter == "builtin") {
        if (host_.hasExternalFunction(varName))
            code = 5;
    } else if (filter == "class") {
        if (host_.findClass(varName) != nullptr)
            code = 8;
        else
            delegateToExternal();
    } else if (filter == "file" || filter == "dir") {
        delegateToExternal();
    }

    R[I.a] = Value::scalar(code, host_.allocator());
}

[[noreturn]] void VM::execThrowOp(const Instruction &I, const Value *R)
{
    // a = register containing error message (string or struct)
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

} // namespace numkit
