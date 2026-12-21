// src/vm/workspace_ops.cpp
// Tier 2 VM workspace & dynamic variable operations (`who`, `whos`, `clear`, `exist`, `assert_def`).
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/optional.h>
#include <keel/string.h>
#include "common/runtime_utils.hpp"
#include "vm/env_bridge.hpp"
#include "vm/internal.hpp"
#include "vm/vm_impl.hpp"
#include <numkit/engine/types.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/error.hpp>

namespace numkit::vm_env {

keel::Optional<Value> lookupDynamicVar(const VmImpl &vm, const BytecodeChunk &chunk,
                                       const CallFrame &frame, const Value *R,
                                       keel::StringRef name, bool checkParentFunc)
{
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
        Environment &scopeEnv = vm.frameScriptEnv(frame);
        if (const Value *wv = scopeEnv.get(name); wv && !wv->isUnset() && !wv->isDeleted())
            return *wv;
    } else if (frame.env) {
        if (const Value *lv = frame.env->getLocal(name); lv && !lv->isUnset() && !lv->isDeleted())
            return *lv;
        if (frame.env->isGlobal(name)) {
            if (const Value *gv = vm.host.globalsEnv().get(name); gv && !gv->isUnset() && !gv->isDeleted())
                return *gv;
        }
    }
    if (checkParentFunc && !chunk.parentFuncName.empty()) {
        keel::Optional<Value> foundVal;
        bool isCurrentFib = true;
        vm.fibers.forEachFiberTopDown([&](const VmFiber &fib, bool) {
            if (foundVal.has_value()) {
                isCurrentFib = false;
                return;
            }
            const keel::usize start = isCurrentFib
                ? (fib.frames.size() >= 2u ? fib.frames.size() - 1u : 0u)
                : fib.frames.size();
            isCurrentFib = false;
            for (keel::usize fi = start; fi-- > 0;) {
                const CallFrame &pf = fib.frames[fi];
                if (!pf.chunk || pf.chunk->name != chunk.parentFuncName)
                    continue;
                for (const auto &[vname, reg] : pf.chunk->varMap) {
                    if (vname == name && reg < pf.nregs) {
                        Value v = readChunkVar(*pf.chunk, pf.R, pf.nregs, vname, reg);
                        if (!v.isUnset() && !v.isDeleted()) {
                            foundVal = keel::move(v);
                            return;
                        }
                        break;
                    }
                }
            }
        });
        if (foundVal.has_value())
            return foundVal;
    }
    return keel::kNullOpt;
}

const Value *findDynLocalVar(const VmImpl &vm, const BytecodeChunk &chunk,
                             const CallFrame &frame, const Value *R,
                             const keel::String &name)
{
    if (!frame.dynVars
        && !(frame.env && (frame.env->hasLocals() || !frame.env->globalNames().empty()))
        && !frame.isScriptFrame) {
        return nullptr;
    }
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
        Environment &scopeEnv = vm.frameScriptEnv(frame);
        dynLocal = scopeEnv.getLocal(name);
        if (!dynLocal && scopeEnv.isGlobal(name))
            dynLocal = vm.host.globalsEnv().get(name);
    } else if (frame.env) {
        dynLocal = frame.env->getLocal(name);
        if (!dynLocal && frame.env->isGlobal(name))
            dynLocal = vm.host.globalsEnv().get(name);
    }
    if (dynLocal && (dynLocal->isUnset() || dynLocal->isDeleted()))
        return nullptr;
    return dynLocal;
}

void execWho(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    keel::HashSet<keel::String> seen;
    keel::Array<keel::String> names;
    auto addName = [&](keel::StringRef nm) {
        if (seen.insert(keel::String::from(nm)))
            names.push_back(keel::String::from(nm));
    };
    const CallFrame *curFrame = vm.fibers.hasActiveFrames() ? &vm.activeFiber().frames.back() : nullptr;
    if (I.b == 0) {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (reg < chunk.numRegisters && whoVisible(vm.host, vn, chunk)) {
                Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                if (!rv.isUnset() && !rv.isDeleted())
                    addName(vn);
            }
        }
        if (curFrame && curFrame->dynVars) {
            for (auto [dn, dv] : *curFrame->dynVars)
                if (!dv.isUnset() && !dv.isDeleted() && dn != "nargin" && dn != "nargout")
                    addName(dn);
        }
        if (curFrame && curFrame->env) {
            for (const auto &dn : curFrame->env->localNames())
                if (dn != "nargin" && dn != "nargout")
                    addName(dn);
        }
    } else {
        for (keel::u16 i = 0; i < I.b; ++i) {
            const keel::StringRef reqName = R[I.a + i].asStringRef();
            bool found = false;
            for (const auto &[vn, reg] : chunk.varMap) {
                if (vn == reqName && reg < chunk.numRegisters) {
                    Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                    if (!rv.isUnset() && !rv.isDeleted()) {
                        addName(vn);
                        found = true;
                    }
                    break;
                }
            }
            if (!found && curFrame) {
                if (curFrame->dynVars) {
                    if (const Value *dv = curFrame->dynVars->get(reqName);
                        dv && !dv->isUnset() && !dv->isDeleted()) {
                        addName(reqName);
                        found = true;
                    }
                }
                if (!found && curFrame->env && curFrame->env->getLocal(reqName))
                    addName(reqName);
            }
        }
    }
    keel::sort(names.begin(), names.end());
    if (!names.empty()) {
        keel::String os;
        os.append("\nYour variables are:\n\n");
        for (const auto &n : names) {
            os.append(n);
            os.append("  ");
        }
        os.append("\n\n");
        vm.host.outputText(os);
    }
}

void execWhos(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk)
{
    keel::HashMap<keel::String, Value> liveVals;
    const CallFrame *curFrame = vm.fibers.hasActiveFrames() ? &vm.activeFiber().frames.back() : nullptr;
    if (I.b == 0) {
        for (const auto &[vn, reg] : chunk.varMap) {
            if (reg < chunk.numRegisters && whoVisible(vm.host, vn, chunk)) {
                Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                if (!rv.isUnset() && !rv.isDeleted())
                    liveVals.put(vn.clone(), keel::move(rv));
            }
        }
        if (curFrame && curFrame->dynVars) {
            for (auto [dn, dv] : *curFrame->dynVars)
                if (!dv.isUnset() && !dv.isDeleted() && dn != "nargin" && dn != "nargout")
                    liveVals.put(dn.clone(), dv);
        }
        if (curFrame && curFrame->env) {
            for (const auto &dn : curFrame->env->localNames()) {
                if (dn != "nargin" && dn != "nargout") {
                    if (const Value *lv = curFrame->env->getLocal(dn);
                        lv && !lv->isUnset() && !lv->isDeleted())
                        liveVals.put(dn.clone(), *lv);
                }
            }
        }
    } else {
        for (keel::u16 i = 0; i < I.b; ++i) {
            const keel::StringRef reqName = R[I.a + i].asStringRef();
            bool found = false;
            for (const auto &[vn, reg] : chunk.varMap) {
                if (vn == reqName && reg < chunk.numRegisters) {
                    Value rv = readChunkVar(chunk, R, chunk.numRegisters, vn, reg);
                    if (!rv.isUnset() && !rv.isDeleted()) {
                        liveVals.put(vn.clone(), keel::move(rv));
                        found = true;
                    }
                    break;
                }
            }
            if (!found && curFrame) {
                if (curFrame->dynVars) {
                    if (const Value *dv = curFrame->dynVars->get(reqName);
                        dv && !dv->isUnset() && !dv->isDeleted()) {
                        liveVals.put(keel::String::from(reqName), *dv);
                        found = true;
                    }
                }
                if (!found && curFrame->env) {
                    if (const Value *lv = curFrame->env->getLocal(reqName);
                        lv && !lv->isUnset() && !lv->isDeleted())
                        liveVals.put(keel::String::from(reqName), *lv);
                }
            }
        }
    }
    keel::Array<keel::String> names;
    names.reserve(liveVals.size());
    for (auto [k, _] : liveVals)
        names.push_back(k.clone());
    keel::sort(names.begin(), names.end());
    keel::HashSet<keel::StringRef> globalSet;
    for (const auto &gn : chunk.globalNames)
        globalSet.insert(gn.as_ref());
    keel::HashSet<keel::StringRef> persistentSet;
    for (const auto &pn : chunk.persistentNames)
        persistentSet.insert(pn.as_ref());
    if (!names.empty()) {
        keel::String os;
        os.append("  Name      Size             Bytes  Class     Attributes\n\n");
        for (const auto &n : names) {
            const Value *valPtr = liveVals.get(n);
            if (!valPtr)
                continue;
            const Value &val = *valPtr;
            auto &d = val.dims();
            keel::String sizeStr = d.is3D()
                                       ? keel::format("{}x{}x{}", d.rows(), d.cols(), d.pages())
                                       : keel::format("{}x{}", d.rows(), d.cols());
            keel::String bytesStr = keel::format("{}", val.deepBytes());
            keel::StringRef classStr = mtypeName(val.type());
            keel::StringRef attrStr;
            if (globalSet.contains(n.as_ref()))
                attrStr = "global";
            else if (persistentSet.contains(n.as_ref()))
                attrStr = "persistent";
            os.append("  ");
            os.append(n);
            for (keel::usize i = n.size(); i < 10; ++i)
                os.push_back(' ');
            os.append(sizeStr);
            for (keel::usize i = sizeStr.size(); i < 17; ++i)
                os.push_back(' ');
            for (keel::usize i = bytesStr.size(); i < 5; ++i)
                os.push_back(' ');
            os.append(bytesStr);
            os.append("  ");
            os.append(classStr);
            for (keel::usize i = classStr.size(); i < 10; ++i)
                os.push_back(' ');
            os.append(attrStr);
            os.push_back('\n');
        }
        os.push_back('\n');
        vm.host.outputText(os);
    }
}

bool execAssertDef(VmImpl &vm, const Instruction &I, Value *&R,
                   CallFrame &frame, const Instruction *ip, const BytecodeChunk &chunk)
{
    const keel::String &nn = chunk.strings[I.d];
    if (!vm.activeFiber().isReentrantEval && (nn == "nargin" || nn == "nargout"))
        throw numkit::Error(
            "You can only call nargin/nargout from within a function.");
    const bool isFormalParamSlot = (I.c == 0 && I.a < chunk.numParams);
    if (auto dynVal = lookupDynamicVar(vm, chunk, frame, /*R=*/nullptr, nn, /*checkParentFunc=*/!isFormalParamSlot)) {
        R[I.a] = keel::move(*dynVal);
        return false;
    }
    if (isFormalParamSlot && R[I.a].isUnset()) {
        throw numkit::Error("Not enough input arguments.", 0, 0, "", "", "numkit:minrhs");
    }
    const keel::usize nout = I.e;
    auto resolved = vm.host.resolveCallable(nn, currentCallEnv(vm), chunk.fileSubfuncs.get());
    if (resolved.kind == VmResolvedCallable::Kind::UserFunc) {
        const BytecodeChunk *found = vm.host.code().find(resolved.userFunc->name);
        if (!found)
            found = vm.host.ensureClassMethodChunk(*resolved.userFunc);
        frame.ip = ip + 1;
        vm.pushCallFrame(*found, nullptr, 0, I.a, nout);
        return true;
    }
    if (resolved.kind == VmResolvedCallable::Kind::External) {
        Value ob[1];
        keel::MutArrayRef<Value> os(ob, 1);
        CallContext ctx = vm.host.makeCallContext(currentCallEnv(vm));
        (*resolved.extFunc)(keel::ArrayRef<Value>(nullptr, 0), nout, os, ctx);
        R = vm.activeFiber().frames.back().R;
        R[I.a] = keel::move(ob[0]);
        return false;
    }
    if (resolved.kind == VmResolvedCallable::Kind::ClassCtor) {
        CallContext ctx = vm.host.makeCallContext(currentCallEnv(vm));
        R[I.a] = vm.host.constructChecked(resolved.builtinClass,
                                          keel::ArrayRef<Value>(nullptr, 0), ctx);
        R = vm.activeFiber().frames.back().R;
        return false;
    }
    throw numkit::Error(
        keel::format("Undefined function or variable '{}'", nn).c_str());
}

void execClearDyn(VmImpl &vm, const Instruction &I, Value *R,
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
            if (reg < chunk.numRegisters && vm.host.isReservedName(vn) == 0 && matchClearGlob(pat, vn))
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
                if (reg < chunk.numRegisters && vm.host.isReservedName(vn) == 0)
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

void execExistVar(VmImpl &vm, const Instruction &I, Value *R,
                  CallFrame &frame, const BytecodeChunk &chunk)
{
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
        const ExternalFunc *fn = vm.host.findExternal("exist", currentCallEnv(vm));
        if (!fn)
            return false;
        Value argv[2] = {Value::fromString(varName, vm.host.allocator()),
                         Value::fromString(filter, vm.host.allocator())};
        keel::ArrayRef<Value> as(argv, filter.empty() ? 1u : 2u);
        Value ob[1];
        CallContext ctx = vm.host.makeCallContext(currentCallEnv(vm));
        (*fn)(as, 1, keel::MutArrayRef<Value>(ob, 1), ctx);
        if (ob[0].isScalar())
            code = ob[0].toScalar();
        return true;
    };

    if (filter.empty()) {
        if (hasLocalVar())
            code = 1;
        else if (vm.host.findClass(varName) != nullptr)
            code = 8;
        else if (vm.host.hasFunction(varName))
            code = 5;
        if (code == 0)
            delegateToExternal();
    } else if (filter == "var") {
        if (hasLocalVar())
            code = 1;
    } else if (filter == "builtin") {
        if (vm.host.hasExternalFunction(varName))
            code = 5;
    } else if (filter == "class") {
        if (vm.host.findClass(varName) != nullptr)
            code = 8;
        else
            delegateToExternal();
    } else if (filter == "file" || filter == "dir") {
        delegateToExternal();
    }

    R[I.a] = Value::scalar(code, vm.host.allocator());
}

} // namespace numkit::vm_env
