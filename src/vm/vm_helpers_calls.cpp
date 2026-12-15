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
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/shape_ops.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/struct_ops.hpp>
#include "engine/engine_internal.hpp"
#include "vm/vm_internal.hpp"


namespace numkit {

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

} // namespace


void VM::execCallBuiltin(const Instruction &I, Value *R)
{
    keel::u16 argBase = I.b, na = I.c;
    const FastBuiltinId bid = static_cast<FastBuiltinId>(I.d);

    // 1-arg scalar fast path
    if (na == 1 && vm::isDoubleScalar(R[argBase])) {
        keel::f64 v = vm::scalarVal(R[argBase]);
        keel::f64 result;
        bool handled = true;
        switch (bid) {
        case FastBuiltinId::Abs:   result = keel::abs(v); break;
        case FastBuiltinId::Floor: result = keel::floor(v); break;
        case FastBuiltinId::Ceil:  result = keel::ceil(v); break;
        case FastBuiltinId::Round: result = keel::round(v); break;
        case FastBuiltinId::Fix:   result = keel::trunc(v); break;
        // sqrt / log / log2 / log10 of a negative scalar promote to a
        // complex result. The scalar fast path can only hold a real double,
        // so for v < 0 we bail and let the full builtin produce complex.
        case FastBuiltinId::Sqrt:  if (v < 0.0) { handled = false; break; } result = keel::sqrt(v);  break;
        case FastBuiltinId::Exp:   result = keel::exp(v); break;
        case FastBuiltinId::Log:   if (v < 0.0) { handled = false; break; } result = keel::log(v);   break;
        case FastBuiltinId::Log2:  if (v < 0.0) { handled = false; break; } result = keel::log2(v);  break;
        case FastBuiltinId::Log10: if (v < 0.0) { handled = false; break; } result = keel::log10(v); break;
        case FastBuiltinId::Sin:   result = keel::sin(v); break;
        case FastBuiltinId::Cos:   result = keel::cos(v); break;
        case FastBuiltinId::Tan:   result = keel::tan(v); break;
        case FastBuiltinId::Sign:
            result = keel::is_nan(v) ? keel::Limits<keel::f64>::quiet_nan()
                     : (v > 0)     ? 1.0
                     : (v < 0)     ? -1.0
                                   : 0.0;
            break;
        case FastBuiltinId::IsNan: vm::setLogicalFast(R[I.a], keel::is_nan(v)); return;
        case FastBuiltinId::IsInf: vm::setLogicalFast(R[I.a], keel::is_inf(v)); return;
        default: handled = false; break;
        }
        if (handled) {
            vm::setScalarFast(R[I.a], result);
            return;
        }
    }

    // 2-arg scalar fast path
    if (na == 2 && vm::isDoubleScalar(R[argBase]) && vm::isDoubleScalar(R[argBase + 1])) {
        keel::f64 a = vm::scalarVal(R[argBase]), b = vm::scalarVal(R[argBase + 1]);
        keel::f64 result;
        bool handled = true;
        switch (bid) {
        case FastBuiltinId::Mod:
            if (b == 0.0) { result = a; break; }
            result = keel::fmod(a, b);
            if (result != 0.0 && ((result > 0) != (b > 0)))
                result += b;
            break;
        case FastBuiltinId::Rem:   result = keel::fmod(a, b); break;
        case FastBuiltinId::Max:   result = keel::fmax(a, b); break;
        case FastBuiltinId::Min:   result = keel::fmin(a, b); break;
        case FastBuiltinId::Pow:   result = keel::pow(a, b); break;
        case FastBuiltinId::Atan2: result = keel::atan2(a, b); break;
        default: handled = false; break;
        }
        if (handled) {
            vm::setScalarFast(R[I.a], result);
            return;
        }
    }

    // Generic fallback via externalFuncs_
    const char *fname = fastBuiltinName(bid);
    if (fname) {
        if (na >= 1 && R[argBase].isObject()) {
            const BuiltinClass *cls = engine_.findClass(objects::classNameRef(R[argBase]));
            if (cls) {
                if (const auto *mfn = cls->methods.get(fname)) {
                    Value self = R[argBase];
                    keel::ArrayRef<Value> rest((na > 1) ? &R[argBase + 1] : nullptr, na - 1);
                    Value out[1];
                    CallContext ctx{&engine_, currentCallEnv()};
                    (*mfn)(self, rest, 1, keel::MutArrayRef<Value>(out, 1), ctx);
                    R[I.a] = keel::move(out[0]);
                    return;
                }
            }
        }
        const ExternalFunc *fnPtr = engine_.findExternal(
            fname, currentCallEnv());
        if (fnPtr) {
            keel::ArrayRef<Value> as(&R[argBase], na);
            Value ob[1];
            // Output-reuse hint — same logic as the generic CALL path.
            // Hand the destination's current value to the adapter via
            // outs[0] when no arg register aliases R[I.a]; opt-in
            // adapters (NUMKIT_UNARY_ADAPTER_HINT) reuse its buffer
            // instead of allocating fresh.
            bool canHint = vm::hasHeap(R[I.a]);
            for (keel::u16 i = 0; i < na && canHint; ++i)
                if (&R[argBase + i] == &R[I.a])
                    canHint = false;
            if (canHint)
                ob[0] = keel::move(R[I.a]);
            keel::MutArrayRef<Value> os(ob, 1);
            CallContext ctx{&engine_, currentCallEnv()};
            (*fnPtr)(as, 1, os, ctx);
            R[I.a] = keel::move(ob[0]);
            return;
        }
    }
    throw numkit::Error("VM: unsupported builtin");
}

keel::Optional<Value> VM::lookupDynamicVar(const BytecodeChunk &chunk, const CallFrame &frame,
                                           const Value *R, keel::StringRef name,
                                           bool checkParentFunc) const
{
    // If this chunk explicitly cleared a locally assigned variable, do not
    // resurrect it from dynVars or workspaceEnv.
    if (R && chunk.assignedVars.contains(name)) {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (vn == name && reg < chunk.numRegisters) {
                Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                if (rv.isDeleted())
                    return keel::kNullOpt;
                break;
            }
        }
    }
    if (frame.dynVars) {
        if (const Value *dvp = frame.dynVars->get(name);
            dvp && !dvp->isUnset() && !dvp->isDeleted())
            return *dvp;
    }
    if (frame.isScriptFrame) {
        Environment &scopeEnv = inheritedScope_ ? *inheritedScope_ : engine_.workspaceEnv();
        if (const Value *wv = scopeEnv.get(name); wv && !wv->isUnset() && !wv->isDeleted())
            return *wv;
    } else if (frame.env) {
        if (const Value *lv = frame.env->getLocal(name); lv && !lv->isUnset() && !lv->isDeleted())
            return *lv;
    }
    if (checkParentFunc && !chunk.parentFuncName.empty()) {
        for (keel::i32 fi = keel::as<keel::i32>(frames_.size()) - 2; fi >= 0; --fi) {
            const CallFrame &pf = frames_[fi];
            if (!pf.chunk || pf.chunk->name != chunk.parentFuncName)
                continue;
            for (const auto &[vname, reg] : pf.chunk->varMap) {
                if (vname == name && reg < pf.nregs) {
                    Value v = readChunkVar(*pf.chunk, pf.R, pf.nregs, vname, reg);
                    if (!v.isUnset() && !v.isDeleted())
                        return v;
                    break;
                }
            }
        }
        for (keel::i32 psi = keel::as<keel::i32>(activePausedStates_.size()) - 1; psi >= 0; --psi) {
            const VM::PausedState *ps = activePausedStates_[psi];
            if (!ps) continue;
            for (keel::i32 fi = keel::as<keel::i32>(ps->frames.size()) - 1; fi >= 0; --fi) {
                const CallFrame &pf = ps->frames[fi];
                if (!pf.chunk || pf.chunk->name != chunk.parentFuncName)
                    continue;
                if (pf.regBase + pf.nregs > ps->regSnapshot.size())
                    continue;
                const Value *psR = &ps->regSnapshot[pf.regBase];
                for (const auto &[vname, reg] : pf.chunk->varMap) {
                    if (vname == name && reg < pf.nregs) {
                        Value v = readChunkVar(*pf.chunk, psR, pf.nregs, vname, reg);
                        if (!v.isUnset() && !v.isDeleted())
                            return v;
                        break;
                    }
                }
            }
        }
    }
    return keel::kNullOpt;
}

const Value *VM::findDynLocalVar(const BytecodeChunk &chunk, const CallFrame &frame,
                                 const Value *R, const keel::String &name) const
{
    if (!frame.dynVars && !(frame.env && frame.env->hasLocals()) && !frame.isScriptFrame)
        return nullptr;
    if (chunk.assignedVars.contains(name)) {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (vn == name && reg < chunk.numRegisters) {
                Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                if (rv.isDeleted())
                    return nullptr;
                break;
            }
        }
    }
    if (frame.dynVars) {
        if (const Value *dvp = frame.dynVars->get(name);
            dvp && !dvp->isUnset() && !dvp->isDeleted())
            return dvp;
    }
    const Value *dynLocal = nullptr;
    if (frame.isScriptFrame) {
        Environment &scopeEnv = inheritedScope_ ? *inheritedScope_ : engine_.workspaceEnv();
        dynLocal = scopeEnv.getLocal(name);
    } else if (frame.env) {
        dynLocal = frame.env->getLocal(name);
    }
    if (dynLocal && (dynLocal->isUnset() || dynLocal->isDeleted()))
        return nullptr;
    return dynLocal;
}

bool VM::execCallNamedSingleSpan(keel::u16 dstReg, keel::i32 funcIdx, keel::u16 nargout_val,
                                 const Value *AB, keel::usize NF, Value *&R,
                                 CallFrame &frame, const Instruction *ip,
                                 keel::Array<CallCacheEntry> &resolvedFuncs)
{
    const BytecodeChunk &chunk = *frame.chunk;
    const keel::String &funcName = chunk.strings[funcIdx];

    // Dynamically injected local variable (via eval/load/assignin)
    // shadows functions and builtins.
    if (const Value *dynLocal = findDynLocalVar(chunk, frame, R, funcName)) {
        Value target = *dynLocal;
        if (NF == 0 && !target.isFuncHandle()) {
            R[dstReg] = keel::move(target);
            return false;
        }
        return execCallIndirectSpan(target, dstReg, AB, NF, R, frame, ip);
    }

    const keel::u64 curEpoch = engine_.callCacheEpoch();
    const Environment *scopeForImports = frame.isScriptFrame
        ? (inheritedScope_ ? inheritedScope_ : &engine_.workspaceEnv())
        : frame.env.get();
    const bool hasImports = scopeForImports && scopeForImports->hasAnyActiveImports();
    const bool originStable = chunk.originKnown
        || !engine_.currentScriptDir()
        || engine_.currentScriptDir()->empty();

    // Try resolved inline cache first (skip when first arg is an object
    // so a class method beats a same-named global function).
    const bool firstArgIsObj = (NF >= 1 && AB[0].isObject());
    if (!firstArgIsObj
        && funcIdx < keel::as<keel::i32>(resolvedFuncs.size())
        && resolvedFuncs[funcIdx].epoch == curEpoch) {
        const auto &ce = resolvedFuncs[funcIdx];
        if (ce.userChunk) {
            frame.ip = ip + 1;
            pushCallFrame(*ce.userChunk, AB, NF, dstReg, nargout_val,
                          false, 0, 0, {}, false, nullptr, true, false, &ce.ownerArc);
            return true;
        } else if (ce.isFeval && !hasImports && originStable && NF >= 1u && AB[0].isFuncHandle()) {
            return dispatchFuncHandle_(AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                       dstReg, nargout_val, /*isMulti=*/false, R, frame, ip);
        } else if (ce.extFunc && !hasImports && originStable) {
            keel::ArrayRef<Value> as(AB, NF);
            Value ob[1];
            bool canHint = nargout_val > 0 && vm::hasHeap(R[dstReg]);
            for (keel::usize i = 0; i < NF && canHint; ++i)
                if (&AB[i] == &R[dstReg])
                    canHint = false;
            if (canHint)
                ob[0] = keel::move(R[dstReg]);
            keel::MutArrayRef<Value> os(ob, 1);
            CallContext ctx{&engine_, currentCallEnv()};
            (*ce.extFunc)(as, nargout_val, os, ctx);
            R = frames_.back().R;
            R[dstReg] = keel::move(ob[0]);
            return false;
        }
    }

    // OBJECT function-form: m(obj, ...) where obj's class has method m
    // beats a same-named global/path function (matches the reference engine).
    if (firstArgIsObj) {
        const BuiltinClass *cls = engine_.findClass(objects::classNameRef(AB[0]));
        if (cls) {
            if (const auto *mfp = cls->methodFns.get(funcName)) {
                const BytecodeChunk *mc = engine_.ensureClassMethodChunk(**mfp);
                if (mc) {
                    engine_.enforceMethodAccess(objects::classNameRef(AB[0]), funcName);
                    frame.ip = ip + 1;
                    pushCallFrame(*mc, AB, NF, dstReg, nargout_val, false, 0, 0,
                                  (*mfp)->ownerClass, false);
                    return true;
                }
            }
            if (const auto *mfn = cls->methods.get(funcName)) {
                Value self = AB[0];
                keel::ArrayRef<Value> rest((NF > 1) ? &AB[1] : nullptr, NF - 1);
                Value out[1];
                CallContext ctx{&engine_, currentCallEnv()};
                (*mfn)(self, rest, nargout_val, keel::MutArrayRef<Value>(out, 1), ctx);
                R[dstReg] = keel::move(out[0]);
                return false;
            }
        }
    }

    if (keel::Arc<BytecodeChunk> foundArc = findCompiledFuncArc(funcName)) {
        const BytecodeChunk *found = foundArc.get();
        if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
            resolvedFuncs.resize(funcIdx + 1);
        resolvedFuncs[funcIdx] = {found, nullptr, curEpoch, foundArc};
        frame.ip = ip + 1;
        pushCallFrame(*found, AB, NF, dstReg, nargout_val,
                      false, 0, 0, {}, false, nullptr, true, false, &foundArc);
        return true;
    }

    // OBJECT: ClassName(args) constructs an instance when the name is a registered class.
    if (const BuiltinClass *cls = engine_.findClass(funcName); cls && cls->construct) {
        engine_.enforceCtorAccess(funcName);
        if (const UserFunction *cuf = engine_.classCtor(funcName)) {
            if (const BytecodeChunk *cc = engine_.ensureClassMethodChunk(*cuf)) {
                Value seed = engine_.makeDefaultInstance(funcName);
                frame.ip = ip + 1;
                pushCallFrame(*cc, AB, NF, dstReg, nargout_val,
                              false, 0, 0, funcName, /*isCtor=*/true, &seed);
                return true;
            }
        }
        keel::ArrayRef<Value> as(AB, NF);
        CallContext ctx{&engine_, currentCallEnv()};
        R[dstReg] = cls->construct(as, ctx);
        return false;
    }

    // M-file lookup beats builtins.
    if (auto *uf = engine_.lookupUserFunction(funcName, currentCallEnv())) {
        keel::Arc<BytecodeChunk> foundArc = findCompiledFuncArc(uf->name);
        const BytecodeChunk *found = foundArc.get();
        if (!found)
            found = engine_.ensureClassMethodChunk(*uf);
        if (!hasImports && originStable && uf->name == funcName) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {found, nullptr, curEpoch, foundArc};
        }
        frame.ip = ip + 1;
        pushCallFrame(*found, AB, NF, dstReg, nargout_val,
                      false, 0, 0, {}, false, nullptr, true, false,
                      foundArc ? &foundArc : nullptr);
        return true;
    }

    CallbackBuiltin *cb = engine_.callbackBuiltin(funcName);
    if (cb) {
        if (NF >= 1u && !hasImports && funcName == "feval" && AB[0].isFuncHandle()) {
            if (originStable && !firstArgIsObj && !engine_.findClass(funcName)) {
                if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                    resolvedFuncs.resize(funcIdx + 1);
                resolvedFuncs[funcIdx] = {nullptr, nullptr, curEpoch, {}, true};
            }
            return dispatchFuncHandle_(AB[0], (NF > 1u) ? (AB + 1u) : nullptr, NF - 1u,
                                       dstReg, nargout_val, /*isMulti=*/false, R, frame, ip);
        }
        keel::ArrayRef<Value> as(AB, NF);
        auto outBox = keel::make_arc<Value>();
        if (auto inner = cb->tryStart(as, nargout_val, outBox.get(), engine_)) {
            auto cont = keel::make_arc<RegDestContinuation>(
                keel::move(inner), keel::move(outBox), frame.regBase + dstReg);
            frame.ip = ip + 1;
            if (startContinuation(keel::move(cont)))
                return true;
            R = frames_.back().R;
            return false;
        }
    }

    if (const ExternalFunc *fnPtr = engine_.findExternal(funcName, currentCallEnv())) {
        if (!cb && !hasImports && originStable && !firstArgIsObj && !engine_.findClass(funcName)) {
            if (funcIdx >= keel::as<keel::i32>(resolvedFuncs.size()))
                resolvedFuncs.resize(funcIdx + 1);
            resolvedFuncs[funcIdx] = {nullptr, fnPtr, curEpoch};
        }
        keel::ArrayRef<Value> as(AB, NF);
        Value ob[1];
        bool canHint = nargout_val > 0 && vm::hasHeap(R[dstReg]);
        for (keel::usize i = 0; i < NF && canHint; ++i)
            if (&AB[i] == &R[dstReg])
                canHint = false;
        if (canHint)
            ob[0] = keel::move(R[dstReg]);
        keel::MutArrayRef<Value> os(ob, 1);
        CallContext ctx{&engine_, currentCallEnv()};
        (*fnPtr)(as, nargout_val, os, ctx);
        R = frames_.back().R;
        R[dstReg] = keel::move(ob[0]);
        return false;
    }

    // Fallback: nested-function parent-frame variable or scope-isolated dynamic struct/var.
    const keel::usize dot = funcName.find('.');
    if (dot != keel::kInvalidIndex) {
        keel::StringRef root = funcName.substr(0, dot);
        if (auto rootOpt = lookupDynamicVar(chunk, frame, R, root, /*checkParentFunc=*/true)) {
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
            return execCallIndirectSpan(cur, dstReg, AB, NF, R, frame, ip);
        }
    }
    if (dot == keel::kInvalidIndex && NF > 0) {
        if (auto varOpt = lookupDynamicVar(chunk, frame, R, funcName, /*checkParentFunc=*/true)) {
            Value target = keel::move(*varOpt);
            return execCallIndirectSpan(target, dstReg, AB, NF, R, frame, ip);
        }
    }

    throw numkit::Error(
        engine_.formatUndefinedFunctionError(
            funcName, keel::format("Undefined function or variable '{}'.", funcName)),
        0, 0, "", "", "numkit:UndefinedFunction");
}

} // namespace numkit
