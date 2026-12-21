// src/vm/env_sync.cpp
// Variable sync, frame environment materialization, globals/persistents,
// callback/closure continuations, and dynamic frame helpers.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "vm/vm_impl.hpp"
#include "vm/env_bridge.hpp"
#include "vm/internal.hpp"
#include <numkit/value/fn_handle.hpp>

namespace numkit::vm_env {

bool whoVisible(const VmHost &host, keel::StringRef name, const BytecodeChunk &chunk)
{
    if (!host.isReservedName(name))
        return true;
    return chunk.assignedVars.contains(name);
}

void exportChunkGlobalsAndPersistents(VmHost &host, Environment &globalsEnv,
                                      const BytecodeChunk &chunk, const Value *R,
                                      keel::u32 nregs, bool isTopLevel)
{
    for (const auto &gname : chunk.globalNames) {
        for (const auto &[vname, reg] : chunk.varMap) {
            if (vname == gname && reg < nregs) {
                Value gv = readChunkVar(chunk, R, nregs, vname, reg);
                if (isTopLevel) {
                    if (!gv.isUnset() && !gv.isDeleted())
                        globalsEnv.set(gname, keel::move(gv));
                } else {
                    if (gv.isDeleted())
                        globalsEnv.remove(gname);
                    else if (!gv.isUnset())
                        globalsEnv.set(gname, keel::move(gv));
                }
                break;
            }
        }
    }
    if (!isTopLevel && !chunk.persistentNames.empty()) {
        auto &bucket = host.persistentBucket( chunk.name);
        for (const auto &pname : chunk.persistentNames) {
            for (const auto &[vname, reg] : chunk.varMap) {
                if (vname == pname && reg < nregs) {
                    Value pv = readChunkVar(chunk, R, nregs, vname, reg);
                    if (pv.isDeleted())
                        bucket.remove(pname);
                    else if (!pv.isUnset())
                        bucket.put(pname.clone(), keel::move(pv));
                    break;
                }
            }
        }
    }
}

void importChunkGlobalsAndPersistents(VmHost &host, Environment &globalsEnv,
                                      const BytecodeChunk &chunk, Value *R,
                                      keel::u32 nregs, bool isTopLevel, bool seedMissing)
{
    for (const auto &gname : chunk.globalNames) {
        for (const auto &[vname, reg] : chunk.varMap) {
            if (vname == gname && reg < nregs) {
                Value *gval = globalsEnv.get(gname);
                if (gval && !gval->isUnset() && !gval->isDeleted()) {
                    writeChunkVar(chunk, R, nregs, vname, reg, *gval);
                } else if (seedMissing) {
                    writeChunkVar(chunk, R, nregs, vname, reg, Value::Empty);
                }
                break;
            }
        }
    }
    if (!isTopLevel && !chunk.persistentNames.empty()) {
        auto &bucket = host.persistentBucket( chunk.name);
        for (const auto &pname : chunk.persistentNames) {
            for (const auto &[vname, reg] : chunk.varMap) {
                if (vname == pname && reg < nregs) {
                    const Value *pv = bucket.get(pname);
                    if (pv && !pv->isUnset() && !pv->isDeleted()) {
                        writeChunkVar(chunk, R, nregs, vname, reg, *pv);
                    } else if (seedMissing) {
                        bucket.put(pname.clone(), Value::Empty);
                        writeChunkVar(chunk, R, nregs, vname, reg, Value::Empty);
                    } else if (!pv) {
                        writeChunkVar(chunk, R, nregs, vname, reg, Value::Empty);
                    }
                    break;
                }
            }
        }
    }
}

// ============================================================
// Variable export from top-level frame
// ============================================================

// Rebuild `out` (lastVarMap_) as a chunk's assigned LOCAL variables, for syncing
// back to the workspace. Only names the chunk actually wrote to are exported
// (assignedVars) — reading `pi` or another reserved name must not shadow it in
// the base workspace. Globals are excluded: their value round-trips through
// globalsEnv_, and a bare `global X` is "assigned" with an unset register that
// would otherwise make syncVMToWorkspace remove() it (cascading into globalsEnv_
// and clobbering the live value). Global membership is O(1) via a set built once
// — and skipped entirely when the chunk declares no globals (the common case).
void exportFiberGlobals(VmHost &host, const VmFiber &fib)
{
    for (const CallFrame &f : fib.frames) {
        if (!f.chunk || (f.chunk->globalNames.empty() && f.chunk->persistentNames.empty()))
            continue;
        exportChunkGlobalsAndPersistents(host, host.globalsEnv(), *f.chunk, f.R,
                                         f.nregs, f.isScriptFrame);
    }
}

void importFiberGlobals(VmHost &host, VmFiber &fib)
{
    for (CallFrame &f : fib.frames) {
        if (!f.chunk || (f.chunk->globalNames.empty() && f.chunk->persistentNames.empty()))
            continue;
        importChunkGlobalsAndPersistents(host, host.globalsEnv(), *f.chunk, f.R,
                                         f.nregs, f.isScriptFrame, /*seedMissing=*/false);
    }
}

void rebuildLocalVarMap(keel::Array<keel::Pair<keel::String, Value>> &out,
                        const BytecodeChunk &chunk, const Value *R, keel::u32 nregs,
                        const keel::HashMap<keel::String, Value> *dynVars)
{
    out.clear();
    const auto &assigned = chunk.assignedVars;
    keel::HashSet<keel::StringRef> excluded;
    for (const auto &gn : chunk.globalNames)
        excluded.insert(gn.as_ref());
    for (const auto &pn : chunk.persistentNames)
        excluded.insert(pn.as_ref());

    for (const auto &[name, reg] : chunk.varMap) {
        if (reg < nregs && assigned.contains(name) && !excluded.contains(name.as_ref()))
            out.push_back({name.clone(), readChunkVar(chunk, R, nregs, name, reg)});
    }
    if (dynVars != nullptr && !dynVars->empty()) {
        for (const auto &[dk, dv] : *dynVars) {
            if (excluded.contains(dk.as_ref()))
                continue;
            bool inVarMap = false;
            keel::u16 foundReg = 0;
            for (const auto &[vn, reg] : chunk.varMap) {
                if (vn == dk) {
                    inVarMap = true;
                    foundReg = reg;
                    break;
                }
            }
            if (inVarMap) {
                if (assigned.contains(dk))
                    continue;
                if (foundReg < nregs)
                    out.push_back({dk.clone(), readChunkVar(chunk, R, nregs, dk, foundReg)});
                continue;
            }
            if (!dv.isUnset())
                out.push_back({dk.clone(), dv});
        }
    }
}

void syncNestedScriptFrameToCaller(VmImpl &vm, const CallFrame &scriptFrame, CallFrame &caller)
{
    if (!scriptFrame.chunk || !scriptFrame.R)
        return;

    Environment *targetEnv = scriptFrame.scriptScope ? scriptFrame.scriptScope
                                                     : &vm.host.workspaceEnv();
    keel::HashSet<keel::StringRef> excluded;
    for (const auto &gn : scriptFrame.chunk->globalNames)
        excluded.insert(gn.as_ref());
    for (const auto &pn : scriptFrame.chunk->persistentNames)
        excluded.insert(pn.as_ref());

    auto ensureCallerOwnedDynVars = [&]() {
        if (!caller.ownedDynVars) {
            caller.ownedDynVars = keel::make_unique<keel::HashMap<keel::String, Value>>();
            if (caller.dynVars) {
                for (auto [dk, dv] : *caller.dynVars)
                    caller.ownedDynVars->put(dk.clone(), dv);
            }
            caller.dynVars = caller.ownedDynVars.get();
        }
    };

    auto applyToCaller = [&](keel::StringRef vn, const Value &v) {
        if (excluded.contains(vn))
            return;
        if (v.isDeleted()) {
            targetEnv->remove(vn);
            if (caller.chunk) {
                for (const auto &entry : caller.chunk->varMap) {
                    if (entry.name == vn && entry.reg < caller.nregs) {
                        writeChunkVar(*caller.chunk, caller.R, caller.nregs,
                                      entry.name, entry.reg, Value::deleted());
                        break;
                    }
                }
            }
            if (caller.dynVars)
                caller.dynVars->remove(vn);
            if (caller.env)
                caller.env->remove(vn);
            return;
        }
        if (v.isUnset())
            return;
        targetEnv->setLocal(vn, v);
        bool wroteReg = false;
        if (caller.chunk) {
            for (const auto &entry : caller.chunk->varMap) {
                if (entry.name == vn && entry.reg < caller.nregs) {
                    writeChunkVar(*caller.chunk, caller.R, caller.nregs,
                                  entry.name, entry.reg, v);
                    wroteReg = true;
                    break;
                }
            }
        }
        const bool trackInCallerDyn = !wroteReg
            || (caller.isScriptFrame && caller.chunk && !caller.chunk->assignedVars.contains(vn));
        if (trackInCallerDyn) {
            ensureCallerOwnedDynVars();
            caller.dynVars->put(keel::String::from(vn), v);
        } else if (caller.dynVars && caller.dynVars->contains(vn)) {
            caller.dynVars->put(keel::String::from(vn), v);
        }
        if (caller.env && !caller.isScriptFrame)
            caller.env->setLocal(vn, v);
    };

    for (const auto &[vn, reg] : scriptFrame.chunk->varMap) {
        if (reg >= scriptFrame.nregs || excluded.contains(vn.as_ref()))
            continue;
        const Value v = readChunkVar(*scriptFrame.chunk, scriptFrame.R, scriptFrame.nregs, vn, reg);
        if (v.isDeleted())
            applyToCaller(vn, v);
        else if (!v.isUnset() && scriptFrame.chunk->assignedVars.contains(vn))
            applyToCaller(vn, v);
    }
    if (scriptFrame.dynVars) {
        for (auto [dk, dv] : *scriptFrame.dynVars) {
            if (excluded.contains(dk.as_ref()) || (!dv.isDeleted() && dv.isUnset()))
                continue;
            bool inVarMap = false;
            for (const auto &ve : scriptFrame.chunk->varMap) {
                if (ve.name == dk) {
                    inVarMap = true;
                    break;
                }
            }
            if (!inVarMap)
                applyToCaller(dk, dv);
        }
    }
}

void exportTopLevelVariables(VmImpl &vm)
{
    VmFiber *fib = vm.fibers.current();
    if (!fib || fib->frames.empty())
        return;

    for (keel::usize i = fib->frames.size(); i-- > 1u;) {
        const CallFrame &f = fib->frames[i];
        if (f.chunk) {
            exportChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *f.chunk, f.R,
                                             f.nregs, f.isScriptFrame);
            if (f.isScriptFrame)
                syncNestedScriptFrameToCaller(vm, f, fib->frames[i - 1u]);
        }
    }

    CallFrame &topFrame = fib->frames[0];
    if (!topFrame.chunk)
        return;
    if (topFrame.isScriptFrame)
        rebuildLocalVarMap(vm.lastVarMap, *topFrame.chunk, topFrame.R, topFrame.nregs,
                           topFrame.dynVars);
    exportChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *topFrame.chunk, topFrame.R,
                                     topFrame.nregs, topFrame.isScriptFrame);
}

// ============================================================
// Frame environment materialization and caller-frame sync
// ============================================================

Environment *currentCallEnv(VmImpl &vm)
{
    VmFiber *fib = vm.fibers.current();
    if (!fib || fib->frames.empty())
        return &vm.host.workspaceEnv();
    CallFrame &frame = fib->frames.back();
    if (frame.isScriptFrame)
        return &vm.frameScriptEnv(frame);
    if (!frame.env) {
        if (!vm.envPool.empty()) {
            frame.env = keel::move(vm.envPool.back());
            vm.envPool.pop_back();
            frame.env->reset(&vm.host.constantsEnv(), &vm.host.globalsEnv());
        } else {
            frame.env = keel::make_unique<Environment>(
                &vm.host.constantsEnv(),
                &vm.host.globalsEnv());
        }
    }
    return frame.env.get();
}

Environment *materializeFrameEnv(VmImpl &vm, CallFrame &f, const Value *frameRegs)
{
    if (f.isScriptFrame)
        return f.env ? f.env.get() : &vm.frameScriptEnv(f);
    if (!f.env) {
        if (!vm.envPool.empty()) {
            f.env = keel::move(vm.envPool.back());
            vm.envPool.pop_back();
            f.env->reset(&vm.host.constantsEnv(), &vm.host.globalsEnv());
        } else {
            f.env = keel::make_unique<Environment>(
                &vm.host.constantsEnv(),
                &vm.host.globalsEnv());
        }
    }
    if (f.chunk && frameRegs) {
        if (!f.chunk->persistentNames.empty()) {
            f.env->bindPersistentBucket(vm.host.persistentBucketPtr(f.chunk->name));
            for (const auto &pname : f.chunk->persistentNames)
                f.env->declarePersistent(pname);
        }
        for (const auto &gname : f.chunk->globalNames)
            f.env->declareGlobal(gname);

        exportChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *f.chunk, frameRegs,
                                         f.nregs, /*isTopLevel=*/false);

        keel::HashSet<keel::StringRef> gset;
        for (const auto &gn : f.chunk->globalNames)
            gset.insert(gn.as_ref());
        keel::HashSet<keel::StringRef> pset;
        for (const auto &pn : f.chunk->persistentNames)
            pset.insert(pn.as_ref());
        for (const auto &[vn, reg] : f.chunk->varMap) {
            if (gset.contains(vn.as_ref()) || pset.contains(vn.as_ref()))
                continue;
            if (!whoVisible(vm.host, vn, *f.chunk) && vn != "nargin" && vn != "nargout")
                continue;
            Value v = readChunkVar(*f.chunk, frameRegs, f.nregs, vn, reg);
            if (!v.isUnset() && !v.isDeleted())
                f.env->setLocal(vn, v);
            else if (v.isDeleted())
                f.env->remove(vn);
        }
    }
    if (f.dynVars) {
        for (auto [dn, dv] : *f.dynVars) {
            if (!dv.isUnset() && !dv.isDeleted())
                f.env->setLocal(dn, dv);
        }
    }
    return f.env.get();
}

Environment *callerEnvAtDepth(VmImpl &vm, keel::i32 n)
{
    if (n < 0) n = 0;
    auto syncScriptFramesAbove = [&](Environment *target, keel::usize fromFrame,
                                     const keel::Array<CallFrame> &frames) {
        if (!target || fromFrame >= frames.size())
            return;
        for (keel::usize si = fromFrame; si < frames.size(); ++si) {
            const auto &sf = frames[si];
            if (!sf.isScriptFrame || !sf.chunk || !sf.R)
                continue;
            for (const auto &[vn, reg] : sf.chunk->varMap) {
                if (reg >= sf.nregs || !sf.chunk->assignedVars.contains(vn))
                    continue;
                const Value v = readChunkVar(*sf.chunk, sf.R, sf.nregs, vn, reg);
                if (!v.isUnset() && !v.isDeleted())
                    target->setLocal(vn, v);
            }
            if (sf.dynVars) {
                for (auto [dn, dv] : *sf.dynVars) {
                    if (!dv.isUnset() && !dv.isDeleted())
                        target->setLocal(dn, dv);
                }
            }
        }
    };
    keel::i32 seen = 0;
    Environment *matchedEnv = nullptr;
    VmFiber *innerFib = nullptr;
    vm.fibers.forEachFiberTopDown([&](VmFiber &fib, bool) {
        if (matchedEnv)
            return;
        for (keel::usize fi = fib.frames.size(); fi-- > 0;) {
            auto &f = fib.frames[fi];
            if (f.isScriptFrame)
                continue;
            if (seen == n) {
                Environment *e = materializeFrameEnv(vm, f, f.R);
                syncScriptFramesAbove(e, fi + 1u, fib.frames);
                if (innerFib)
                    syncScriptFramesAbove(e, 0u, innerFib->frames);
                matchedEnv = e;
                return;
            }
            ++seen;
        }
        innerFib = &fib;
    });
    if (matchedEnv)
        return matchedEnv;
    if (const VmFiber *cur = vm.fibers.current())
        syncScriptFramesAbove(&vm.host.workspaceEnv(), 0u, cur->frames);
    return &vm.host.workspaceEnv();
}

void assignInCallerFrame(VmImpl &vm, keel::i32 n, keel::StringRef name, const Value &val)
{
    if (n < 0) n = 0;
    keel::i32 seen = 0;
    bool assigned = false;
    vm.fibers.forEachFiberTopDown([&](VmFiber &fib, bool) {
        if (assigned)
            return;
        for (keel::usize fi = fib.frames.size(); fi-- > 0;) {
            auto &f = fib.frames[fi];
            if (f.isScriptFrame)
                continue;
            if (seen == n) {
                if (f.chunk) {
                    for (const auto &entry : f.chunk->varMap) {
                        if (entry.name == name && entry.reg < f.nregs) {
                            writeChunkVar(*f.chunk, f.R, f.nregs, entry.name, entry.reg, val);
                            break;
                        }
                    }
                }
                if (f.env)
                    writeToFrameMatchingEnv(vm, f.env.get(), name, val);
                assigned = true;
                return;
            }
            ++seen;
        }
    });
    if (assigned)
        return;
    // Walked off user-function frames (e.g. n == 0 in a top-level script): write to base frame(s)
    writeToFrameMatchingEnv(vm, &vm.host.workspaceEnv(), name, val);
}

void writeToFrameMatchingEnv(VmImpl &vm, Environment *env, keel::StringRef name,
                             const Value &val)
{
    if (!env) return;
    vm.fibers.forEachFiberTopDown([&](VmFiber &fib, bool) {
        for (keel::usize fi = fib.frames.size(); fi-- > 0;) {
            auto &f = fib.frames[fi];
            Environment *fEnv = f.env ? f.env.get()
                                      : (f.isScriptFrame ? &vm.frameScriptEnv(f) : nullptr);
            if (fEnv != env) continue;
            if (f.chunk) {
                for (const auto &entry : f.chunk->varMap) {
                    if (entry.name == name && entry.reg < f.nregs) {
                        writeChunkVar(*f.chunk, f.R, f.nregs, entry.name, entry.reg, val);
                        break;
                    }
                }
            }
            if (f.dynVars)
                f.dynVars->put(keel::String::from(name), val);
        }
    });
}

void syncFrameToEnv(VmImpl &vm, Environment *env)
{
    if (!env) return;
    vm.fibers.forEachFiberTopDown([&](VmFiber &fib, bool) {
        for (auto &f : fib.frames) {
            if (!f.isScriptFrame && f.env.get() == env)
                materializeFrameEnv(vm, f, f.R);
        }
    });
    const VmFiber *cur = vm.fibers.current();
    if (env == &vm.host.workspaceEnv()
        || (cur && !cur->frames.empty() && env == cur->frames[0].scriptScope))
        flushWorkspaceFrame(vm);
}

void syncEnvRemovalsToFrame(VmImpl &vm, Environment *env)
{
    if (!env) return;
    auto syncOne = [&](CallFrame &f, Value *regs) {
        if (!f.chunk || !regs) return;
        for (const auto &[vn, reg] : f.chunk->varMap) {
            if (reg >= f.nregs) continue;
            if (vm.host.isReservedName(vn) && !f.chunk->assignedVars.contains(vn))
                continue;
            if (vn == "nargin" || vn == "nargout")
                continue;
            const bool stillPresent = (env->getLocal(vn) != nullptr)
                                      || (env->isGlobal(vn) && env->get(vn) != nullptr)
                                      || env->isPersistent(vn);
            if (!stillPresent) {
                Value cur = readChunkVar(*f.chunk, regs, f.nregs, vn, reg);
                if (!cur.isUnset() && !cur.isDeleted())
                    writeChunkVar(*f.chunk, regs, f.nregs, vn, reg, Value::deleted());
            }
        }
        if (f.dynVars) {
            keel::Array<keel::String> toRemove;
            for (auto [dk, dv] : *f.dynVars) {
                if (env->getLocal(dk) == nullptr && !env->isGlobal(dk)
                    && !env->isPersistent(dk))
                    toRemove.push_back(dk.clone());
            }
            for (const auto &dk : toRemove)
                f.dynVars->remove(dk);
        }
    };
    vm.fibers.forEachFiberTopDown([&](VmFiber &fib, bool) {
        for (keel::usize fi = fib.frames.size(); fi-- > 0;) {
            auto &f = fib.frames[fi];
            Environment *fEnv = f.env ? f.env.get()
                                      : (f.isScriptFrame ? &vm.frameScriptEnv(f) : nullptr);
            if (fEnv == env)
                syncOne(f, f.R);
        }
    });
}

void flushWorkspaceFrame(VmImpl &vm)
{
    auto flushOne = [&](const CallFrame &f, const Value *regs, Environment &ws) {
        if (!f.chunk || !regs || f.env) return;
        keel::HashSet<keel::StringRef> excluded;
        for (const auto &gn : f.chunk->globalNames)
            excluded.insert(gn.as_ref());
        for (const auto &pn : f.chunk->persistentNames)
            excluded.insert(pn.as_ref());
        for (const auto &entry : f.chunk->varMap) {
            if (entry.reg < f.nregs && !excluded.contains(entry.name.as_ref())) {
                if (!whoVisible(vm.host, entry.name, *f.chunk))
                    continue;
                Value v = readChunkVar(*f.chunk, regs, f.nregs, entry.name, entry.reg);
                if (!v.isUnset() && !v.isDeleted())
                    ws.set(entry.name, keel::move(v));
                else if (v.isDeleted())
                    ws.remove(entry.name);
            }
        }
        if (f.dynVars) {
            for (const auto &[dk, dv] : *f.dynVars) {
                if (excluded.contains(dk.as_ref()))
                    continue;
                bool inAssignedVarMap = false;
                for (const auto &entry : f.chunk->varMap) {
                    if (entry.name == dk && whoVisible(vm.host, entry.name, *f.chunk)) {
                        inAssignedVarMap = true;
                        break;
                    }
                }
                if (inAssignedVarMap)
                    continue;
                if (!dv.isUnset() && !dv.isDeleted())
                    ws.set(dk, dv);
                else if (dv.isDeleted())
                    ws.remove(dk);
            }
        }
        exportChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *f.chunk, regs, f.nregs,
                                         /*isTopLevel=*/true);
    };
    vm.fibers.forEachFiberTopDown([&](const VmFiber &fib, bool) {
        if (!fib.frames.empty() && fib.frames[0].isScriptFrame) {
            Environment &ws = vm.frameScriptEnv(fib.frames[0]);
            flushOne(fib.frames[0], fib.frames[0].R, ws);
        }
    });
}

keel::HashMap<keel::String, Value> snapshotFrameVars(VmImpl &vm, Environment *frameEnv)
{
    keel::HashMap<keel::String, Value> out;
    if (!frameEnv) return out;
    const CallFrame *match = nullptr;
    vm.fibers.forEachFiberTopDown([&](const VmFiber &fib, bool) {
        if (match)
            return;
        for (keel::usize fi = fib.frames.size(); fi-- > 0;) {
            const auto &f = fib.frames[fi];
            Environment *fEnv = f.env ? f.env.get()
                                      : (f.isScriptFrame ? &vm.frameScriptEnv(f) : nullptr);
            if (fEnv == frameEnv) { match = &f; return; }
        }
    });
    if (match && match->chunk && match->R) {
        const Value *matchRegs = match->R;
        for (const auto &entry : match->chunk->varMap) {
            if (entry.reg < match->nregs) {
                Value v = readChunkVar(*match->chunk, matchRegs, match->nregs, entry.name, entry.reg);
                if (!v.isUnset() && !v.isDeleted())
                    out.try_insert(entry.name.clone(), keel::move(v));
            }
        }
        if (match->dynVars) {
            for (auto [dk, dv] : *match->dynVars) {
                if (!dv.isUnset() && !dv.isDeleted())
                    out.put(dk.clone(), dv);
            }
        }
    }
    return out;
}

void applyFrameOverlay(VmImpl &vm, keel::usize depthFromTop,
                       const keel::HashMap<keel::String, Value> &overlay)
{
    if (overlay.empty())
        return;
    VmFiber *fib = vm.fibers.current();
    if (!fib || depthFromTop >= fib->frames.size())
        return;
    CallFrame &f = fib->frames[fib->frames.size() - 1u - depthFromTop];
    if (!f.ownedDynVars) {
        f.ownedDynVars = keel::make_unique<keel::HashMap<keel::String, Value>>();
        if (f.dynVars) {
            for (auto [dk, dv] : *f.dynVars)
                f.ownedDynVars->put(dk.clone(), dv);
        }
        f.dynVars = f.ownedDynVars.get();
    }
    Environment *scriptEnv = f.isScriptFrame ? &vm.frameScriptEnv(f) : nullptr;
    for (const auto &[k, v] : overlay) {
        bool wroteReg = false;
        if (f.chunk && f.R) {
            for (const auto &entry : f.chunk->varMap) {
                if (entry.name == k && entry.reg < f.nregs) {
                    writeChunkVar(*f.chunk, f.R, f.nregs, entry.name, entry.reg, v);
                    wroteReg = true;
                    break;
                }
            }
        }
        if (v.isDeleted() || v.isUnset()) {
            f.ownedDynVars->remove(k);
            if (f.env)
                f.env->remove(k);
            if (scriptEnv)
                scriptEnv->remove(k);
            continue;
        }
        if (!wroteReg || (f.isScriptFrame && f.chunk && !f.chunk->assignedVars.contains(k)))
            f.ownedDynVars->put(k.clone(), v);
        if (f.env && !f.isScriptFrame)
            f.env->setLocal(k, v);
        if (scriptEnv)
            scriptEnv->set(k, v);
    }
}

namespace {
Environment *resolveCallEnvPtr(void *ctx)
{
    return currentCallEnv(*static_cast<VmImpl *>(ctx));
}
} // namespace

vm_kernels::CallEnvRef makeCallEnvRef(VmImpl &vm) noexcept
{
    return vm_kernels::CallEnvRef{resolveCallEnvPtr, &vm};
}

} // namespace numkit::vm_env
