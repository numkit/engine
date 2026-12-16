// src/vm/dispatch_cold.cpp
// Cold bytecode opcode handlers, for-loop initialization, and transposed JIT fallback.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/string.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/exec_ops.hpp"
#include "vm/internal.hpp"
#include "vm/kernels.hpp"
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/tensor_ops.hpp>

namespace numkit::vm_exec {

namespace {

inline void validateDynFieldNameOrThrow(const Value &v)
{
    if (!v.isText())
        throw numkit::Error("Argument to dynamic structure reference must evaluate to a valid field name");
    const keel::StringRef s = v.asStringRef();
    if (s.empty() || !((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')))
        throw numkit::Error(keel::format("Invalid field name: '{}'", s).c_str());
    for (keel::usize i = 1u; i < s.size(); ++i) {
        const char ch = s[i];
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                        || (ch >= '0' && ch <= '9') || ch == '_';
        if (!ok)
            throw numkit::Error(keel::format("Invalid field name: '{}'", s).c_str());
    }
}

Environment *resolveCallEnv(void *ctx)
{
    return vm_env::currentCallEnv(*static_cast<VmImpl *>(ctx));
}

} // namespace

bool execForInit(VmImpl &vm, const Instruction &I, Value *R)
{
    ForState fs;
    fs.index = 0;
    if (vm::isDoubleScalar(R[I.b])) {
        fs.range = R[I.b];
        fs.count = 1;
        fs.rows = 0;
        fs.data = nullptr;
        fs.rangeType = ValueType::DOUBLE;
    } else if (R[I.b].isEmpty()) {
        fs.count = 0;
    } else {
        fs.range = R[I.b];
        fs.rangeType = fs.range.type();
        const auto &dims = fs.range.dims();
        fs.rows = dims.rows();
        fs.count = (fs.rows > 0) ? (dims.numel() / fs.rows) : 0;
        if (fs.rangeType == ValueType::DOUBLE)
            fs.data = fs.range.data<keel::f64>();
    }
    if (fs.count == 0) {
        R[I.a] = Value::matrix(0, 0, ValueType::DOUBLE, vm.host.allocator());
        return true;
    }
    VmFiber &fib = vm.activeFiber();
    fib.forStack.push_back(keel::move(fs));
    vm_kernels::forSetVar(vm.host, R[I.a], fib.forStack.back());
    return false;
}

bool execForInitRange(VmImpl &vm, const Instruction &I, Value *R,
                      const BytecodeChunk &chunk, const Instruction *ip,
                      DebugController *dbgCtl)
{
    const bool allDouble = (R[I.b].type() == ValueType::DOUBLE)
                           && (R[I.c].type() == ValueType::DOUBLE)
                           && (I.e == kInvalidReg || R[I.e].type() == ValueType::DOUBLE);
    if (!allDouble) {
        Value opsBuf[3] = {R[I.b], (I.e == kInvalidReg) ? R[I.c] : R[I.e], R[I.c]};
        const keel::usize nops = (I.e == kInvalidReg) ? 2u : 3u;
        Value rangeVal = vm_kernels::evalColonRangeValue(
            vm.host, vm_env::currentCallEnv(vm), opsBuf, nops);
        ForState fs;
        fs.index = 0;
        if (!rangeVal.isEmpty()) {
            fs.range = keel::move(rangeVal);
            fs.rangeType = fs.range.type();
            const auto &dims = fs.range.dims();
            fs.rows = dims.rows();
            fs.count = (fs.rows > 0) ? (dims.numel() / fs.rows) : 0;
            if (fs.rangeType == ValueType::DOUBLE)
                fs.data = fs.range.data<keel::f64>();
        }
        if (fs.count == 0) {
            R[I.a] = Value::matrix(0, 0, ValueType::DOUBLE, vm.host.allocator());
            return true;
        }
        VmFiber &fib = vm.activeFiber();
        fib.forStack.push_back(keel::move(fs));
        vm_kernels::forSetVar(vm.host, R[I.a], fib.forStack.back());
        return false;
    }
    if (R[I.b].isEmpty() || R[I.c].isEmpty()
        || (I.e != kInvalidReg && R[I.e].isEmpty())) {
        R[I.a] = Value::matrix(0, 0, ValueType::DOUBLE, vm.host.allocator());
        return true;
    }
    const keel::f64 start = vm_kernels::colonScalar(R[I.b], vm.host.allocator());
    const keel::f64 stop  = vm_kernels::colonScalar(R[I.c], vm.host.allocator());
    const keel::f64 step  = (I.e == kInvalidReg) ? 1.0
                                                 : vm_kernels::colonScalar(R[I.e], vm.host.allocator());
    const keel::usize count = colonCount(start, step, stop);
    if (count == 0) {
        R[I.a] = Value::matrix(0, 0, ValueType::DOUBLE, vm.host.allocator());
        return true;
    }
    if (!dbgCtl && count >= 8 && vm.host.fusionEnabled()
        && vm_kernels::tryTiledSliceLoop(vm.host, chunk, ip, I, start, step, count, R)) {
        vm.host.noteFusionHit();
        return true;
    }
    ForState fs;
    fs.index = 0;
    fs.count = count;
    fs.rows  = 1;
    fs.rangeType = ValueType::DOUBLE;
    fs.lazy = true;
    fs.lazyStart = start;
    fs.lazyStep  = step;
    VmFiber &fib = vm.activeFiber();
    fib.forStack.push_back(keel::move(fs));
    vm_kernels::forSetVar(vm.host, R[I.a], fib.forStack.back());
    return false;
}

void execRetMulti(VmImpl &vm, const Instruction &I, Value *R)
{
    VmFiber &fib = vm.activeFiber();
    keel::u16 base = I.a, count = I.b;
    fib.returnBuf.clear();
    fib.returnBuf.reserve(count);
    for (keel::u16 i = 0; i < count; ++i)
        fib.returnBuf.push_back(R[base + i]);
    vm.popCallFrame(count > 0 ? Value(fib.returnBuf[0]) : Value());
}

void execRetVarargout(VmImpl &vm, const Instruction &I, Value *R)
{
    VmFiber &fib = vm.activeFiber();
    keel::u16 fixedBase = I.a, numFixed = I.b, vaReg = I.c;
    fib.returnBuf.clear();
    const Value &va = R[vaReg];
    const keel::usize n = va.isCell() ? va.numel() : 0;
    fib.returnBuf.reserve(numFixed + n);
    for (keel::u16 i = 0; i < numFixed; ++i)
        fib.returnBuf.push_back(R[fixedBase + i]);
    if (va.isCell()) {
        for (keel::usize i = 0; i < n; ++i)
            fib.returnBuf.push_back(cells::at(va, i));
    }
    vm.popCallFrame(!fib.returnBuf.empty() ? Value(fib.returnBuf[0]) : Value());
}

bool execCallTransposedTry(VmImpl &vm, const Instruction &I, Value *&R, CallFrame &frame,
                           keel::Array<CallCacheEntry> &resolvedFuncs)
{
    if (!vm.host.tieredJitHook() || !vm.fibers.hasActiveFrames() || vm.debugCtl() != nullptr
        || I.c < 1 || I.c > 15) {
        return false;
    }
    const BytecodeChunk &curChunk  = *frame.chunk;
    const keel::String  &rawSymbol = curChunk.strings[I.d];
    const keel::usize    hashPos   = rawSymbol.rfind('#');
    const keel::StringRef baseRef =
        (hashPos != keel::kInvalidIndex) ? rawSymbol.substr(0, hashPos) : rawSymbol.as_ref();
    const keel::StringRef viewTag =
        (hashPos != keel::kInvalidIndex) ? rawSymbol.substr(hashPos) : keel::StringRef("#T");
    keel::i32 expectedRank = 0;
    if (viewTag == "#T") {
        expectedRank = 2;
    } else if (viewTag.size() >= 4u && viewTag.size() <= 10u && viewTag[1] == 'P') {
        expectedRank = keel::as<keel::i32>(viewTag.size() - 2u);
    }

    bool      argsOk   = (expectedRank >= 2 && !baseRef.empty());
    bool      anyArr   = false;
    ValueType arrDtype = ValueType::EMPTY;
    for (keel::u16 k = 0; k < I.c && argsOk; ++k) {
        const Value &av = R[I.b + k];
        const bool wasPermuted = (I.e & keel::as<keel::u16>(1u << k)) != 0;
        if (!wasPermuted) {
            if (vm::isDoubleScalar(av)
                || (av.isScalar() && !av.isComplex()
                    && (av.isNumeric() || av.isLogical()))) {
                continue;
            }
            return false;
        }
        const bool isFloatHeap =
            vm::isHeapDouble(av) || vm::isHeapType(av, ValueType::SINGLE);
        if (!isFloatHeap || vm::heapDims(av).ndim() != expectedRank || av.numel() <= 1u)
            return false;
        if (expectedRank == 2 && (vm::heapDims(av).rows() <= 1u || vm::heapDims(av).cols() <= 1u))
            return false;
        if (arrDtype == ValueType::EMPTY)
            arrDtype = av.type();
        else if (av.type() != arrDtype)
            return false;
        anyArr = true;
    }
    if (!argsOk || !anyArr)
        return false;

    const keel::String funcName = keel::String::from(baseRef);
    if (vm_env::findDynLocalVar(vm, curChunk, frame, R, funcName))
        return false;

    const keel::u64    curEpoch = vm.host.callCacheEpoch();
    const Environment *scopeForImports = frame.isScriptFrame
        ? &vm.frameScriptEnv(frame)
        : frame.env.get();
    const bool hasImports = scopeForImports && scopeForImports->hasAnyActiveImports();
    const bool originStable =
        curChunk.originKnown || !vm.host.currentScriptDir()
        || vm.host.currentScriptDir()->empty();

    const BytecodeChunk *tc = nullptr;
    if (I.d < keel::as<keel::i32>(resolvedFuncs.size())
        && resolvedFuncs[I.d].epoch == curEpoch
        && resolvedFuncs[I.d].userChunk != nullptr) {
        tc = resolvedFuncs[I.d].userChunk;
    }
    if (!tc) {
        if (const BytecodeChunk *found = vm.host.code().find(funcName)) {
            if (I.d >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(I.d + 1);
            resolvedFuncs[I.d] = {found, nullptr, curEpoch};
            tc = found;
        } else if (!vm.host.findClass(funcName)) {
            if (auto *uf = vm.host.lookupUserFunction(funcName, vm_env::currentCallEnv(vm))) {
                const BytecodeChunk *mc = vm.host.code().find(uf->name);
                if (!mc)
                    mc = vm.host.ensureClassMethodChunk(*uf);
                if (mc && !hasImports && originStable) {
                    if (I.d >= keel::as<keel::i32>(resolvedFuncs.size()))
                        resolvedFuncs.resize(I.d + 1);
                    resolvedFuncs[I.d] = {mc, nullptr, curEpoch};
                }
                tc = mc;
            }
        }
    }
    if (tc && tc->sourceCode && !tc->sourceCode->empty()
        && tc->returnNames.size() == 1
        && tc->returnNames[0] != "varargout"
        && tc->upvalueParamRegs.empty()
        && (tc->paramNames.empty() || tc->paramNames.back() != "varargin")
        && I.c == tc->numParams
        && tc->globalNames.empty()
        && tc->persistentNames.empty()
        && !tc->mayUseInputname) {
        Value smallArgs[16];
        for (keel::u16 k = 0; k < I.c; ++k)
            smallArgs[k] = R[I.b + k];
        Value        outVal;
        keel::String tName = keel::format("{}{}", tc->name, viewTag);
        if (vm.host.tieredJitHook()(
                vm.host.engineForCallback(), tName.as_ref(), tc->sourceCode->as_ref(),
                keel::ArrayRef<Value>(smallArgs, I.c), 1,
                keel::MutArrayRef<Value>(&outVal, 1))) {
            R      = vm.activeFiber().frames.back().R;
            R[I.a] = keel::move(outVal);
            return true;
        }
        R = vm.activeFiber().frames.back().R;
    }
    return false;
}

FrameStep execColdOpcode(VmImpl &vm, const Instruction &I, const Instruction *&ip,
                         Value *&R, CallFrame &frame, const BytecodeChunk &chunk,
                         keel::Array<CallCacheEntry> &resolvedFuncs)
{
    const vm_kernels::CallEnvRef callEnv{resolveCallEnv, &vm};
    switch (I.op) {
    case OpCode::COLON:
    case OpCode::COLON3:
        vm_kernels::colonOp(vm.host, callEnv, I, R);
        return FrameStep::Next;

    case OpCode::HORZCAT:
    case OpCode::HORZCAT_APPEND:
    case OpCode::VERTCAT:
    case OpCode::VERTCAT_APPEND:
    case OpCode::HORZCAT_APPEND_CSL:
    case OpCode::HORZCAT_APPEND_FLATTEN:
        vm_kernels::catOp(vm.host, callEnv, I, R, chunk);
        return FrameStep::Next;

    case OpCode::SLICE2D_BINOP_SET:
        if (vm_kernels::slice2DBinOpSet(vm.host, I, R)) {
            ip += keel::as<keel::i32>(I.e) + 1;
            return FrameStep::Jump;
        }
        return FrameStep::Next;

    case OpCode::INDEX_GET_ND:
        return execIndexGetND(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;
    case OpCode::INDEX_SET_ND:
        return execIndexSetND(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;

    case OpCode::INDEX_DELETE:
    case OpCode::INDEX_DELETE_2D:
    case OpCode::INDEX_DELETE_ND:
        vm_kernels::indexDeleteOp(vm.host, I, R);
        return FrameStep::Next;

    case OpCode::FIELD_GET:
        return execFieldGet(vm, I.a, I.b, chunk.strings[I.d], R, frame, ip)
                   ? FrameStep::EnterFrame
                   : FrameStep::Next;
    case OpCode::FIELD_GET_OR_CREATE:
        execFieldGetOrCreate(vm, I.a, I.b, chunk.strings[I.d], R);
        return FrameStep::Next;
    case OpCode::FIELD_SET:
        return execFieldSet(vm, I.a, I.b, chunk.strings[I.d], R, frame, ip)
                   ? FrameStep::EnterFrame
                   : FrameStep::Next;
    case OpCode::FIELD_GET_DYN:
        validateDynFieldNameOrThrow(R[I.c]);
        return execFieldGet(vm, I.a, I.b, R[I.c].asStringRef(), R, frame, ip)
                   ? FrameStep::EnterFrame
                   : FrameStep::Next;
    case OpCode::FIELD_GET_OR_CREATE_DYN:
        validateDynFieldNameOrThrow(R[I.c]);
        execFieldGetOrCreate(vm, I.a, I.b, R[I.c].asStringRef(), R);
        return FrameStep::Next;
    case OpCode::FIELD_SET_DYN:
        validateDynFieldNameOrThrow(R[I.b]);
        return execFieldSet(vm, I.a, I.c, R[I.b].asStringRef(), R, frame, ip)
                   ? FrameStep::EnterFrame
                   : FrameStep::Next;

    case OpCode::STRUCT_ELEM_FIELD_SET:
    case OpCode::STRUCT_ELEM_GET_OR_CREATE:
    case OpCode::STRUCT_ELEM_SET:
    case OpCode::LVAL_UNSHARE_FIELD:
    case OpCode::LVAL_UNSHARE_CELL:
    case OpCode::CLOSURE_MAKE:
    case OpCode::UPVAL_NEW:
    case OpCode::UPVAL_LOAD:
    case OpCode::UPVAL_STORE:
        execStructAndUpvalOp(vm, I, R, frame, chunk);
        return FrameStep::Next;
    case OpCode::CELL_LITERAL:
    case OpCode::CELL_APPEND_FLATTEN:
    case OpCode::CELL_GET:
    case OpCode::CELL_GET_OR_CREATE:
    case OpCode::CELL_GET_2D:
    case OpCode::CELL_GET_MULTI:
    case OpCode::CELL_GET_MULTI_2D:
    case OpCode::CELL_SET:
    case OpCode::CELL_SET_2D:
    case OpCode::CELL_GET_ND:
    case OpCode::CELL_SET_ND:
        frame.ip = ip;
        return execCellOp(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;
    case OpCode::JMP_IF_NOT_CUSTOM_SUBS: {
        bool match = false;
        if (R[I.a].isObject()) {
            const keel::StringRef cn = objects::classNameRef(R[I.a]);
            if (!vm.host.shouldBypassCustomSubs(cn)) {
                const BuiltinClass *cls = vm.host.findClass(cn);
                if (cls && ((I.b != 0u) ? (cls->subsasgn ? true : false) : (cls->subsref ? true : false)))
                    match = true;
            }
        }
        if (!match) {
            ip += I.d;
            return FrameStep::Jump;
        }
        return FrameStep::Next;
    }
    case OpCode::OBJ_CHAIN_SUBS:
        frame.ip = ip;
        return execObjChainSubs(vm, I, R, frame, ip);

    case OpCode::CALL_TRANSPOSED_TRY:
        if (execCallTransposedTry(vm, I, R, frame, resolvedFuncs)) {
            ip += keel::as<keel::i32>(I.f) + 1;
            return FrameStep::Jump;
        }
        return FrameStep::Next;
    case OpCode::CALL_FLATTEN: {
        frame.ip = ip;
        SplatArgs splat = splatCallArgs(R, I.b, I.c);
        return execCallNamedSingleSpan(vm, I.a, I.d, I.e, splat.data(), splat.size(),
                                       R, frame, ip, resolvedFuncs)
                   ? FrameStep::EnterFrame
                   : FrameStep::Next;
    }
    case OpCode::CALL_MULTI:
    case OpCode::CALL_FLATTEN_MULTI: {
        frame.ip = ip;
        SplatArgs splat = splatCallArgs(R, I.b, I.c);
        return execCallNamedMultiSpan(vm, I.a, I.d, I.e, splat.data(), splat.size(),
                                      R, frame, ip, resolvedFuncs)
                   ? FrameStep::EnterFrame
                   : FrameStep::Next;
    }
    case OpCode::CALL_MULTI_CSL: {
        frame.ip = ip;
        const keel::u16 rtNout = keel::as<keel::u16>(keel::max<keel::i64>(0, keel::round_i64(R[I.e].toScalar())));
        SplatArgs splat = splatCallArgs(R, I.b, I.c);
        return execCallNamedMultiSpan(vm, I.a, I.d, rtNout, splat.data(), splat.size(),
                                      R, frame, ip, resolvedFuncs, /*packCsl=*/true)
                   ? FrameStep::EnterFrame
                   : FrameStep::Next;
    }
    case OpCode::CSL_CELL_COUNT: {
        const Value &cell = R[I.b];
        const Value &sub = R[I.c];
        keel::usize cnt = 0u;
        if (sub.isChar() && sub.asStringRef() == ":") {
            cnt = cell.isCell() ? cell.numel() : 0u;
        } else if (sub.isLogical()) {
            const keel::u8 *ld = sub.logicalSpan().data();
            for (keel::usize k = 0u; k < sub.numel(); ++k)
                if (ld[k] != 0u) ++cnt;
        } else {
            cnt = sub.numel();
        }
        R[I.a] = Value::scalar(keel::as<keel::f64>(cnt), vm.host.allocator());
        return FrameStep::Next;
    }
    case OpCode::CSL_FIELD_COUNT: {
        const Value &obj = R[I.b];
        const keel::usize cnt = obj.isStruct() ? obj.numel()
                                               : (obj.isObject() ? objects::count(obj) : 1u);
        R[I.a] = Value::scalar(keel::as<keel::f64>(cnt), vm.host.allocator());
        return FrameStep::Next;
    }
    case OpCode::CALL_METHOD:
        frame.ip = ip;
        return execCallMethod(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;
    case OpCode::CALL_METHOD_MULTI:
        frame.ip = ip;
        return execCallMethodMulti(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;
    case OpCode::CALL_SUPER_CTOR:
        frame.ip = ip;
        execCallSuperCtor(vm, I, R, chunk);
        return FrameStep::Next;
    case OpCode::CALL_SUPER_METHOD:
        frame.ip = ip;
        execCallSuperMethod(vm, I, R, chunk);
        return FrameStep::Next;
    case OpCode::CALL_INDIRECT:
        frame.ip = ip;
        return execCallIndirect(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;
    case OpCode::CALL_INDIRECT_MULTI:
        frame.ip = ip;
        return execCallIndirectMulti(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;
    case OpCode::CALL_INDIRECT_FLATTEN:
        frame.ip = ip;
        return execCallIndirectFlatten(vm, I, R, frame, ip) ? FrameStep::EnterFrame : FrameStep::Next;

    case OpCode::DISPLAY:
        vm_kernels::displayValue(vm.host, I, R, chunk);
        return FrameStep::Next;
    case OpCode::ASSERT_DEF:
        if (I.c == 0 && !R[I.a].isUnset() && !R[I.a].isDeleted())
            return FrameStep::Next;
        return vm_env::execAssertDef(vm, I, R, frame, ip, chunk) ? FrameStep::EnterFrame : FrameStep::Next;
    case OpCode::CLEAR_VAR: {
        const bool wasHandle = R[I.a].isObject() && objects::isHandle(R[I.a]);
        R[I.a] = Value::deleted();
        if (wasHandle && vm.host.hasPendingFinalizers()) {
            frame.ip = ip + 1;
            vm.host.drainUnreferencedFinalizers();
            return FrameStep::EnterFrame;
        }
        return FrameStep::Next;
    }
    case OpCode::CLEAR_DYN:
        vm_env::execClearDyn(vm, I, R, frame, chunk);
        return FrameStep::Next;
    case OpCode::EXIST_VAR:
        vm_env::execExistVar(vm, I, R, frame, chunk);
        return FrameStep::Next;
    case OpCode::WHO:
        vm_env::execWho(vm, I, R, chunk);
        return FrameStep::Next;
    case OpCode::WHOS:
        vm_env::execWhos(vm, I, R, chunk);
        return FrameStep::Next;

    case OpCode::TRY_BEGIN: {
        VmFiber &fib = vm.activeFiber();
        TryHandler th;
        th.catchIp = ip + I.d;
        th.exReg = I.a;
        th.forStackSize = fib.forStack.size();
        th.frameIndex = fib.frames.size() - 1;
        fib.tryStack.push_back(th);
        return FrameStep::Next;
    }
    case OpCode::TRY_END: {
        VmFiber &fib = vm.activeFiber();
        if (!fib.tryStack.empty())
            fib.tryStack.pop_back();
        return FrameStep::Next;
    }
    case OpCode::THROW:
        execThrowOp(vm, I, R);

    default:
        throw numkit::Error(
            keel::format("VM: unimplemented opcode {}", (keel::i32) I.op).c_str());
    }
}

} // namespace numkit::vm_exec
