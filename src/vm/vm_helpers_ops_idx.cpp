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
#include "vm/vm.hpp"
#include "engine/runtime_utils.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/shape_ops.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include "engine/runtime_utils.hpp"
#include "vm/vm_internal.hpp"


namespace numkit {

// ============================================================
// Extracted dispatch helpers
// ============================================================

// Opcode → reference-engine operator token (the form Engine's operator tables key on).
// Shared by the slow paths and the object-operator frame-push helpers so the
// mapping has a single source of truth.
static const char *binaryOpString(OpCode op)
{
    switch (op) {
    case OpCode::ADD:   return "+";
    case OpCode::SUB:   return "-";
    case OpCode::MUL:   return "*";
    case OpCode::RDIV:  return "/";
    case OpCode::LDIV:  return "\\";
    case OpCode::POW:   return "^";
    case OpCode::EMUL:  return ".*";
    case OpCode::ERDIV: return "./";
    case OpCode::ELDIV: return ".\\";
    case OpCode::EPOW:  return ".^";
    case OpCode::EQ:    return "==";
    case OpCode::NE:    return "~=";
    case OpCode::LT:    return "<";
    case OpCode::GT:    return ">";
    case OpCode::LE:    return "<=";
    case OpCode::GE:    return ">=";
    case OpCode::AND:   return "&";
    case OpCode::OR:    return "|";
    default:            return nullptr;
    }
}

static const char *unaryOpString(OpCode op)
{
    switch (op) {
    case OpCode::NEG:        return "-";
    case OpCode::NOT:        return "~";
    case OpCode::CTRANSPOSE: return "'";
    case OpCode::TRANSPOSE:  return ".'";
    default:                 return nullptr;
    }
}

Value VM::binarySlowPath(OpCode op, const Value &lhs, const Value &rhs)
{
    const char *opStr = binaryOpString(op);
    // OBJECT operator overloading: dispatch to the dominant object's class
    // `ops` before the numeric builtin path (throws if no overload).
    if (opStr && (lhs.isObject() || rhs.isObject())) {
        Value out;
        if (host_.tryObjectBinaryOp(opStr, lhs, rhs, currentCallEnv(), out))
            return out;
    }
    if (opStr) {
        if (const auto fn = host_.findBinaryOpFn(opStr))
            return fn(lhs, rhs, host_.allocator());
    }
    throw numkit::Error("VM: unsupported binary op");
}

Value VM::unarySlowPath(OpCode op, const Value &operand)
{
    const char *opStr = unaryOpString(op);
    // OBJECT unary operator overloading — before the numeric builtin path.
    if (opStr && operand.isObject()) {
        Value out;
        if (host_.tryObjectUnaryOp(opStr, operand, currentCallEnv(), out))
            return out;
    }
    if (opStr) {
        if (const auto fn = host_.findUnaryOpFn(opStr))
            return fn(operand, host_.allocator());
    }
    throw numkit::Error("VM: unsupported unary op");
}

bool VM::tryBinaryOpFrame(keel::u16 dst, OpCode op, keel::u16 lhsReg, keel::u16 rhsReg,
                          CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[lhsReg].isObject() && !R[rhsReg].isObject())
        return false; // numeric fast path — no object operand
    const char *opStr = binaryOpString(op);
    if (!opStr)
        return false;
    keel::String ownerClass;
    const BytecodeChunk *cc =
        host_.resolveBinaryOpChunk(opStr, R[lhsReg], R[rhsReg], ownerClass);
    if (!cc)
        return false; // no user overload / uncompilable → caller's slow path
    Value argbuf[2] = {R[lhsReg], R[rhsReg]}; // operator params ARE the operands
    frame.ip = ip + 1;
    pushCallFrame(*cc, argbuf, 2, dst, 1, false, 0, 0, ownerClass, /*isCtor=*/false);
    return true;
}

bool VM::tryUnaryOpFrame(keel::u16 dst, OpCode op, keel::u16 operandReg,
                         CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[operandReg].isObject())
        return false;
    const char *opStr = unaryOpString(op);
    if (!opStr)
        return false;
    keel::String ownerClass;
    const BytecodeChunk *cc = host_.resolveUnaryOpChunk(opStr, R[operandReg], ownerClass);
    if (!cc)
        return false;
    Value argbuf[1] = {R[operandReg]};
    frame.ip = ip + 1;
    pushCallFrame(*cc, argbuf, 1, dst, 1, false, 0, 0, ownerClass, /*isCtor=*/false);
    return true;
}

bool VM::tryObjectSubsrefFrame(keel::u16 dst, keel::u16 selfReg, keel::ArrayRef<Value> idx,
                               CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[selfReg].isObject())
        return false;
    return tryObjectSubsrefFrameObj(R[selfReg], dst, idx, frame, ip);
}

bool VM::tryObjectSubsrefFrameObj(const Value &self, keel::u16 dst, keel::ArrayRef<Value> idx,
                                  CallFrame &frame, const Instruction *ip)
{
    if (!self.isObject())
        return false;
    keel::String ownerClass;
    keel::Array<Value> args;
    const BytecodeChunk *cc = host_.resolveSubsrefChunk(self, idx, ownerClass, args);
    if (!cc)
        return false;
    frame.ip = ip + 1;
    pushCallFrame(*cc, args.data(), args.size(), dst, 1, false, 0, 0,
                  ownerClass, /*isCtor=*/false);
    return true;
}

bool VM::tryObjectSubsasgnFrame(keel::u16 objReg, keel::ArrayRef<Value> idxAndVal,
                                CallFrame &frame, const Instruction *ip)
{
    Value *R = frame.R;
    if (!R[objReg].isObject())
        return false;
    keel::String ownerClass;
    keel::Array<Value> args;
    const BytecodeChunk *cc = host_.resolveSubsasgnChunk(R[objReg], idxAndVal, ownerClass, args);
    if (!cc)
        return false;
    // subsasgn returns the modified object → write back into the object register
    // (value class); a handle mutates shared state and returns itself.
    frame.ip = ip + 1;
    pushCallFrame(*cc, args.data(), args.size(), objReg, 1, false, 0, 0,
                  ownerClass, /*isCtor=*/false);
    return true;
}

bool VM::tryObjectSubsStructFrame(const Value &self, keel::u16 dstOrRootReg, const Value &S,
                                  bool isAssign, const Value &rhsVal, keel::u16 nout,
                                  CallFrame &frame, const Instruction *ip)
{
    if (!self.isObject())
        return false;
    keel::String ownerClass;
    keel::Array<Value> args;
    const BytecodeChunk *cc = host_.resolveSubsStructChunk(
        self, S, isAssign, rhsVal, ownerClass, args);
    if (!cc)
        return false;
    frame.ip = ip + 1;
    pushCallFrame(*cc, args.data(), args.size(), dstOrRootReg, nout, false, 0, 0,
                  ownerClass, /*isCtor=*/false);
    return true;
}

VM::DispatchStep VM::execObjChainSubs(const Instruction &I, Value *R,
                                      CallFrame &frame, const Instruction *ip)
{
    const keel::usize nlinks = keel::as<keel::usize>(I.d);
    const bool isAssign = (I.e != 0u);
    Value S = structs::createArray(1u, nlinks, host_.allocator());
    for (keel::usize k = 0; k < nlinks; ++k) {
        structs::setField(S, k, "type", R[I.c + 2u * k]);
        structs::setField(S, k, "subs", R[I.c + 2u * k + 1u]);
    }
    const Value rhsVal = isAssign ? R[I.c + 2u * nlinks] : Value();
    const keel::u16 nout = isAssign ? keel::u16{1} : keel::max<keel::u16>(I.f, keel::u16{1});
    if (tryObjectSubsStructFrame(R[I.b], I.a, S, isAssign, rhsVal, nout, frame, ip))
        return DispatchStep::EnterFrame;
    if (isAssign) {
        R[I.a] = host_.evalSubsasgnChain(R[I.b], S, rhsVal, /*bypassCustom=*/false, currentCallEnv());
    } else {
        auto res = host_.evalSubsrefChain(R[I.b], S, nout, /*bypassCustom=*/false, currentCallEnv());
        R[I.a] = res.empty() ? Value() : keel::move(res[0]);
    }
    return DispatchStep::Next;
}

bool VM::execFieldGet(keel::u16 dstReg, keel::u16 objReg, keel::StringRef fname,
                      Value *R, CallFrame &frame, const Instruction *ip)
{
    if (R[objReg].isObject()) {
        if (!isDeletedHandleAllowedMethod(fname))
            ensureValidHandleObject(R[objReg]);
        const keel::StringRef cn = objects::classNameRef(R[objReg]);
        if (!host_.shouldBypassCustomSubs(cn)) {
            if (const BuiltinClass *cls = host_.findClass(cn); cls && cls->subsref) {
                Value s = buildSubsStruct(".", {Value::fromString(fname, host_.allocator())}, host_.allocator());
                if (tryObjectSubsStructFrame(R[objReg], dstReg, s, false, Value(), 1, frame, ip))
                    return true;
                auto res = host_.evalSubsrefChain(R[objReg], s, 1u, false, currentCallEnv());
                R[dstReg] = res.empty() ? Value() : keel::move(res[0]);
                return false;
            }
        }
        const keel::usize n = objects::count(R[objReg]);
        if (n != 1) {
            if (n == 0) {
                R[dstReg] = cells::createCsl(0, host_.allocator());
                return false;
            }
            Value csl = cells::createCsl(n, host_.allocator());
            for (keel::usize i = 0; i < n; ++i) {
                Value elem = objects::subArray(R[objReg], keel::ArrayRef<keel::usize>(&i, 1), host_.allocator());
                cells::cslAtMut(csl, i) = host_.objectPropGet(elem, fname, currentCallEnv());
            }
            R[dstReg] = keel::move(csl);
            return false;
        }
        if (const UserFunction *g = host_.classGetter(cn, fname)) {
            if (const BytecodeChunk *gc = host_.ensureClassMethodChunk(*g)) {
                host_.enforcePropGetAccess(cn, fname);
                Value selfBuf = R[objReg];
                frame.ip = ip + 1;
                pushCallFrame(*gc, &selfBuf, 1, dstReg, 1, false, 0, 0, cn, /*isCtor=*/false);
                return true;
            }
        }
        R[dstReg] = host_.objectPropGet(R[objReg], fname, currentCallEnv());
        return false;
    }
    if (!R[objReg].isStruct())
        throw numkit::Error("Dot indexing requires a struct");
    if (structs::isArray(R[objReg]) || R[objReg].numel() == 0) {
        keel::usize n = R[objReg].numel();
        if (n == 0 && !structs::hasField(R[objReg], fname))
            throw numkit::Error(
                keel::format("Reference to non-existent field '{}'", fname).c_str());
        Value csl = cells::createCsl(n, host_.allocator());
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

void VM::execFieldGetOrCreate(keel::u16 dstReg, keel::u16 objReg, keel::StringRef fname,
                              Value *R)
{
    if (R[objReg].isObject()) {
        const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[objReg]));
        if (cls && cls->propGet) {
            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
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

bool VM::execFieldSet(keel::u16 objReg, keel::u16 valReg, keel::StringRef fname,
                      Value *R, CallFrame &frame, const Instruction *ip)
{
    if (R[objReg].isObject()) {
        ensureValidHandleObject(R[objReg]);
        const keel::StringRef cn = objects::classNameRef(R[objReg]);
        if (!host_.shouldBypassCustomSubs(cn)) {
            if (const BuiltinClass *cls = host_.findClass(cn); cls && cls->subsasgn) {
                Value s = buildSubsStruct(".", {Value::fromString(fname, host_.allocator())}, host_.allocator());
                if (tryObjectSubsStructFrame(R[objReg], objReg, s, true, R[valReg], 1, frame, ip))
                    return true;
                R[objReg] = host_.evalSubsasgnChain(R[objReg], s, R[valReg], false, currentCallEnv());
                return false;
            }
        }
        if (const UserFunction *s = host_.classSetter(cn, fname)) {
            if (const BytecodeChunk *sc = host_.ensureClassMethodChunk(*s)) {
                host_.enforcePropSetAccess(cn, fname);
                Value argbuf[2] = {R[objReg], R[valReg]};
                if (!s->returns.empty()) {
                    frame.ip = ip + 1;
                    pushCallFrame(*sc, argbuf, 2, objReg, 1, false, 0, 0, cn, /*isCtor=*/false);
                    return true;
                }
                callReentrant(*sc, keel::ArrayRef<Value>(argbuf, 2), 1, cn, /*isCtor=*/false);
                return false;
            }
        }
        host_.objectPropSet(R[objReg], fname, R[valReg], currentCallEnv());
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
    } else if (!activeFiber().lvalDetaches.empty()
               && activeFiber().lvalDetaches.back().kind == LvalDetach::Kind::Field
               && activeFiber().lvalDetaches.back().containerRegAbs == frame.regBase + objReg
               && activeFiber().lvalDetaches.back().valRegAbs == frame.regBase + valReg
               && activeFiber().lvalDetaches.back().fieldName == fname) {
        activeFiber().lvalDetaches.pop_back();
        structs::fieldMut(R[objReg], fname) = keel::move(R[valReg]);
    } else {
        structs::fieldMut(R[objReg], fname) = R[valReg];
    }
    return false;
}

} // namespace numkit
