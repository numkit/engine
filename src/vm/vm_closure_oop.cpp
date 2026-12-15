// src/vm/vm_closure_oop.cpp
// Variable sync, frame environment materialization, globals/persistents,
// callback/closure continuations, and dynamic frame helpers.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/core/engine.hpp>
#include "engine/engine_internal.hpp"
#include "vm/vm.hpp"
#include "vm/vm_internal.hpp"
#include <numkit/value/fn_handle.hpp>

namespace numkit {

void exportChunkGlobalsAndPersistents(Engine &engine, Environment &globalsEnv,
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
        auto &bucket = EngineAccess::persistentBucket(engine, chunk.name);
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

void importChunkGlobalsAndPersistents(Engine &engine, Environment &globalsEnv,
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
        auto &bucket = EngineAccess::persistentBucket(engine, chunk.name);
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
void rebuildLocalVarMap(keel::Array<keel::Pair<keel::String, Value>> &out,
                        const BytecodeChunk &chunk, const Value *R, keel::u32 nregs)
{
    out.clear();
    const auto &assigned = chunk.assignedVars;
    if (chunk.globalNames.empty() && chunk.persistentNames.empty()) {
        for (const auto &[name, reg] : chunk.varMap)
            if (reg < nregs && assigned.contains(name))
                out.push_back({name.clone(), readChunkVar(chunk, R, nregs, name, reg)});
        return;
    }
    keel::HashSet<keel::StringRef> excluded;
    for (const auto &gn : chunk.globalNames)
        excluded.insert(gn.as_ref());
    for (const auto &pn : chunk.persistentNames)
        excluded.insert(pn.as_ref());
    for (const auto &[name, reg] : chunk.varMap)
        if (reg < nregs && assigned.contains(name) && !excluded.contains(name.as_ref()))
            out.push_back({name.clone(), readChunkVar(chunk, R, nregs, name, reg)});
}

void VM::exportTopLevelVariables()
{
    if (frames_.empty())
        return;

    CallFrame &topFrame = frames_[0];
    if (!topFrame.chunk)
        return;
    if (topFrame.isScriptFrame)
        rebuildLocalVarMap(lastVarMap_, *topFrame.chunk, topFrame.R, topFrame.nregs);
    exportChunkGlobalsAndPersistents(engine_, *engine_.globalsEnv_, *topFrame.chunk, topFrame.R,
                                     topFrame.nregs, topFrame.isScriptFrame);
}

// ============================================================
// Frame environment materialization and caller-frame sync
// ============================================================

Environment *VM::currentCallEnv()
{
    if (frames_.empty() || frames_.back().isScriptFrame)
        return inheritedScope_ ? inheritedScope_ : &engine_.workspaceEnv();
    auto &frame = frames_.back();
    if (!frame.env) {
        if (!envPool_.empty()) {
            frame.env = keel::move(envPool_.back());
            envPool_.pop_back();
            frame.env->reset(&engine_.constantsEnv(), engine_.globalsEnv_.get());
        } else {
            frame.env = keel::make_unique<Environment>(
                &engine_.constantsEnv(),
                engine_.globalsEnv_.get());
        }
    }
    return frame.env.get();
}

Environment *VM::materializeFrameEnv(CallFrame &f, const Value *frameRegs)
{
    if (f.isScriptFrame)
        return f.env ? f.env.get() : (inheritedScope_ ? inheritedScope_ : &engine_.workspaceEnv());
    if (!f.env) {
        if (!envPool_.empty()) {
            f.env = keel::move(envPool_.back());
            envPool_.pop_back();
            f.env->reset(&engine_.constantsEnv(), engine_.globalsEnv_.get());
        } else {
            f.env = keel::make_unique<Environment>(
                &engine_.constantsEnv(),
                engine_.globalsEnv_.get());
        }
    }
    if (f.chunk && frameRegs) {
        if (!f.chunk->persistentNames.empty()) {
            f.env->bindPersistentBucket(engine_.persistentBucketPtr(f.chunk->name));
            for (const auto &pname : f.chunk->persistentNames)
                f.env->declarePersistent(pname);
        }
        for (const auto &gname : f.chunk->globalNames)
            f.env->declareGlobal(gname);

        exportChunkGlobalsAndPersistents(engine_, *engine_.globalsEnv_, *f.chunk, frameRegs,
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
            if (!whoVisible(engine_, vn, *f.chunk) && vn != "nargin" && vn != "nargout")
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

Environment *VM::callerEnvAtDepth(keel::i32 n)
{
    if (n < 0) n = 0;
    auto syncScriptFramesAbove = [&](Environment *target, keel::usize fromFrame, keel::usize toFrame,
                                     const CallFrame *frames, keel::usize totalFrames,
                                     const keel::Array<Value> *regSnap) {
        if (!target || fromFrame >= toFrame || toFrame > totalFrames)
            return;
        for (keel::usize si = fromFrame; si < toFrame; ++si) {
            const auto &sf = frames[si];
            if (!sf.isScriptFrame || !sf.chunk)
                continue;
            const Value *sr = regSnap
                ? ((sf.regBase + sf.nregs <= regSnap->size()) ? &(*regSnap)[sf.regBase] : nullptr)
                : sf.R;
            if (!sr)
                continue;
            for (const auto &[vn, reg] : sf.chunk->varMap) {
                if (reg >= sf.nregs || !sf.chunk->assignedVars.contains(vn))
                    continue;
                const Value v = readChunkVar(*sf.chunk, sr, sf.nregs, vn, reg);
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
    for (keel::usize fi = frames_.size(); fi-- > 0;) {
        auto &f = frames_[fi];
        if (f.isScriptFrame)
            continue;
        if (seen == n) {
            Environment *e = materializeFrameEnv(f, f.R);
            syncScriptFramesAbove(e, fi + 1u, frames_.size(), frames_.data(), frames_.size(), nullptr);
            return e;
        }
        ++seen;
    }
    for (keel::usize psi = activePausedStates_.size(); psi-- > 0;) {
        PausedState *ps = activePausedStates_[psi];
        if (!ps) continue;
        for (keel::usize fi = ps->frames.size(); fi-- > 0;) {
            auto &f = ps->frames[fi];
            if (f.isScriptFrame)
                continue;
            if (seen == n) {
                const Value *psR = (f.regBase + f.nregs <= ps->regSnapshot.size())
                                       ? &ps->regSnapshot[f.regBase]
                                       : nullptr;
                Environment *e = materializeFrameEnv(f, psR);
                syncScriptFramesAbove(e, fi + 1u, ps->frames.size(),
                                      ps->frames.data(), ps->frames.size(), &ps->regSnapshot);
                if (psi == activePausedStates_.size() - 1u)
                    syncScriptFramesAbove(e, 0u, frames_.size(), frames_.data(), frames_.size(), nullptr);
                return e;
            }
            ++seen;
        }
    }
    syncScriptFramesAbove(&engine_.workspaceEnv(), 0u, frames_.size(), frames_.data(), frames_.size(), nullptr);
    return &engine_.workspaceEnv();
}

void VM::assignInCallerFrame(keel::i32 n, keel::StringRef name, const Value &val)
{
    if (n < 0) n = 0;
    keel::i32 seen = 0;
    for (keel::usize fi = frames_.size(); fi-- > 0;) {
        auto &f = frames_[fi];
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
                writeToFrameMatchingEnv(f.env.get(), name, val);
            return;
        }
        ++seen;
    }
    for (keel::usize psi = activePausedStates_.size(); psi-- > 0;) {
        PausedState *ps = activePausedStates_[psi];
        if (!ps) continue;
        for (keel::usize fi = ps->frames.size(); fi-- > 0;) {
            auto &f = ps->frames[fi];
            if (f.isScriptFrame)
                continue;
            if (seen == n) {
                if (f.chunk && f.regBase + f.nregs <= ps->regSnapshot.size()) {
                    Value *psR = &ps->regSnapshot[f.regBase];
                    for (const auto &entry : f.chunk->varMap) {
                        if (entry.name == name && entry.reg < f.nregs) {
                            writeChunkVar(*f.chunk, psR, f.nregs, entry.name, entry.reg, val);
                            break;
                        }
                    }
                }
                if (f.env)
                    writeToFrameMatchingEnv(f.env.get(), name, val);
                return;
            }
            ++seen;
        }
    }
    // Walked off user-function frames (e.g. n == 0 in a top-level script): write to base frame(s)
    writeToFrameMatchingEnv(&engine_.workspaceEnv(), name, val);
}

void VM::writeToFrameMatchingEnv(Environment *env, keel::StringRef name,
                                 const Value &val)
{
    if (!env) return;
    for (keel::usize fi = frames_.size(); fi-- > 0;) {
        auto &f = frames_[fi];
        Environment *fEnv = f.env ? f.env.get()
                                  : (f.isScriptFrame
                                         ? (inheritedScope_ ? inheritedScope_ : &engine_.workspaceEnv())
                                         : nullptr);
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
    for (keel::usize psi = activePausedStates_.size(); psi-- > 0;) {
        PausedState *ps = activePausedStates_[psi];
        if (!ps) continue;
        for (keel::usize fi = ps->frames.size(); fi-- > 0;) {
            auto &f = ps->frames[fi];
            Environment *fEnv = f.env ? f.env.get()
                                      : (f.isScriptFrame ? &engine_.workspaceEnv() : nullptr);
            if (fEnv != env) continue;
            if (f.chunk && f.regBase + f.nregs <= ps->regSnapshot.size()) {
                Value *psR = &ps->regSnapshot[f.regBase];
                for (const auto &entry : f.chunk->varMap) {
                    if (entry.name == name && entry.reg < f.nregs) {
                        writeChunkVar(*f.chunk, psR, f.nregs, entry.name, entry.reg, val);
                        break;
                    }
                }
            }
            if (f.dynVars)
                f.dynVars->put(keel::String::from(name), val);
        }
    }
}

void VM::syncFrameToEnv(Environment *env)
{
    if (!env) return;
    for (keel::usize psi = 0; psi < activePausedStates_.size(); ++psi) {
        PausedState *ps = activePausedStates_[psi];
        if (!ps) continue;
        for (keel::usize fi = 0; fi < ps->frames.size(); ++fi) {
            auto &f = ps->frames[fi];
            if (!f.isScriptFrame && f.env.get() == env) {
                const Value *psR = (f.regBase + f.nregs <= ps->regSnapshot.size())
                                       ? &ps->regSnapshot[f.regBase]
                                       : nullptr;
                materializeFrameEnv(f, psR);
            }
        }
    }
    for (keel::usize fi = 0; fi < frames_.size(); ++fi) {
        auto &f = frames_[fi];
        if (!f.isScriptFrame && f.env.get() == env)
            materializeFrameEnv(f, f.R);
    }
    if (env == &engine_.workspaceEnv() || env == inheritedScope_)
        flushWorkspaceFrame();
}

void VM::syncEnvRemovalsToFrame(Environment *env)
{
    if (!env) return;
    auto syncOne = [&](CallFrame &f, Value *regs) {
        if (!f.chunk || !regs) return;
        for (const auto &[vn, reg] : f.chunk->varMap) {
            if (reg >= f.nregs) continue;
            if (engine_.isReservedName(vn) && !f.chunk->assignedVars.contains(vn))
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
    for (keel::usize fi = frames_.size(); fi-- > 0;) {
        auto &f = frames_[fi];
        Environment *fEnv = f.env ? f.env.get()
                                  : (f.isScriptFrame
                                         ? (inheritedScope_ ? inheritedScope_ : &engine_.workspaceEnv())
                                         : nullptr);
        if (fEnv == env)
            syncOne(f, f.R);
    }
    for (keel::usize psi = activePausedStates_.size(); psi-- > 0;) {
        PausedState *ps = activePausedStates_[psi];
        if (!ps) continue;
        for (keel::usize fi = ps->frames.size(); fi-- > 0;) {
            auto &f = ps->frames[fi];
            Environment *fEnv = f.env ? f.env.get()
                                      : (f.isScriptFrame ? &engine_.workspaceEnv() : nullptr);
            if (fEnv == env && f.regBase + f.nregs <= ps->regSnapshot.size())
                syncOne(f, &ps->regSnapshot[f.regBase]);
        }
    }
}

void VM::flushWorkspaceFrame()
{
    auto flushOne = [&](const CallFrame &f, const Value *regs, Environment &ws) {
        if (!f.chunk || !regs || f.env) return;
        for (const auto &entry : f.chunk->varMap) {
            if (entry.reg < f.nregs) {
                if (!whoVisible(engine_, entry.name, *f.chunk))
                    continue;
                Value v = readChunkVar(*f.chunk, regs, f.nregs, entry.name, entry.reg);
                if (!v.isUnset() && !v.isDeleted())
                    ws.set(entry.name, keel::move(v));
                else if (v.isDeleted())
                    ws.remove(entry.name);
            }
        }
        exportChunkGlobalsAndPersistents(engine_, *engine_.globalsEnv_, *f.chunk, regs, f.nregs,
                                         /*isTopLevel=*/true);
    };
    if (!frames_.empty() && frames_[0].isScriptFrame) {
        Environment &ws = inheritedScope_ ? *inheritedScope_ : engine_.workspaceEnv();
        flushOne(frames_[0], frames_[0].R, ws);
    }
    for (const PausedState *ps : activePausedStates_) {
        if (!ps || ps->frames.empty() || !ps->frames[0].isScriptFrame) continue;
        const auto &f0 = ps->frames[0];
        if (f0.regBase + f0.nregs <= ps->regSnapshot.size())
            flushOne(f0, &ps->regSnapshot[f0.regBase], engine_.workspaceEnv());
    }
}

keel::HashMap<keel::String, Value> VM::snapshotFrameVars(Environment *frameEnv)
{
    keel::HashMap<keel::String, Value> out;
    if (!frameEnv) return out;
    const CallFrame *match = nullptr;
    const Value *matchRegs = nullptr;
    for (keel::usize fi = frames_.size(); fi-- > 0;) {
        const auto &f = frames_[fi];
        Environment *fEnv = f.env ? f.env.get()
                                  : (f.isScriptFrame
                                         ? (inheritedScope_ ? inheritedScope_ : &engine_.workspaceEnv())
                                         : nullptr);
        if (fEnv == frameEnv) { match = &f; matchRegs = f.R; break; }
    }
    if (!match) {
        for (keel::usize psi = activePausedStates_.size(); psi-- > 0 && !match;) {
            const PausedState *ps = activePausedStates_[psi];
            if (!ps) continue;
            for (keel::usize fi = ps->frames.size(); fi-- > 0;) {
                const auto &f = ps->frames[fi];
                Environment *fEnv = f.env ? f.env.get()
                                          : (f.isScriptFrame ? &engine_.workspaceEnv() : nullptr);
                if (fEnv == frameEnv && f.regBase + f.nregs <= ps->regSnapshot.size()) {
                    match = &f;
                    matchRegs = &ps->regSnapshot[f.regBase];
                    break;
                }
            }
        }
    }
    if (match && match->chunk && matchRegs) {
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

// ============================================================
// Continuations and closure callback dispatch
// ============================================================

bool VM::startContinuation(keel::Arc<VmContinuation> cont)
{
    // First step: no prior callback result yet.
    return cont->step(*this, nullptr, cont);
}

bool VM::pushCallbackFrame(const Value &handle, keel::ArrayRef<Value> args, keel::usize nargout,
                           keel::Arc<VmContinuation> cont)
{
    // Unwrap a closure cell {handle, captures...}: captures append to the args,
    // matching the [user_params..., captures...] chunk parameter layout (same as
    // callFunctionHandleMulti).
    if (!handle.isFuncHandle())
        return false;
    keel::Array<Value> withCaptures;
    if (fn_handle::captureCount(handle) > 0) {
        const keel::usize ncaps = fn_handle::captureCount(handle);
        withCaptures.reserve(args.size() + ncaps);
        for (const auto &a : args)
            withCaptures.push_back(a);
        for (keel::usize i = 0; i < ncaps; ++i)
            withCaptures.push_back(fn_handle::capture(handle, i));
        args = keel::ArrayRef<Value>(withCaptures.data(), withCaptures.size());
    }
    const keel::StringRef fhName = fn_handle::nameRef(handle);
    const UserFunction *uf = nullptr;
    if (!frames_.empty() && frames_.back().chunk && frames_.back().chunk->fileSubfuncs) {
        if (const keel::String *q = frames_.back().chunk->fileSubfuncs->get(fhName))
            uf = engine_.lookupUserFunctionLocal(*q);
    }
    if (!uf)
        uf = engine_.lookupUserFunctionLocal(fhName);
    if (!uf)
        uf = engine_.lookupUserFunction(fhName, currentCallEnv());
    if (!uf) {
        if (const BytecodeChunk *fc = findCompiledFunc(fhName)) {
            pushCallFrame(*fc, args.data(), args.size(), /*destReg=*/0, nargout,
                          /*isMulti=*/false, 0, 0, keel::StringRef{}, /*isCtor=*/false,
                          /*ctorSeed=*/nullptr, /*allowTieredJit=*/false);
            frames_.back().cont = keel::move(cont);
            return true;
        }
        return false; // not user code — caller must use the synchronous path
    }
    const BytecodeChunk *cc = engine_.ensureClassMethodChunk(*uf);
    if (!cc)
        return false;
    pushCallFrame(*cc, args.data(), args.size(), /*destReg=*/0, nargout,
                  /*isMulti=*/false, 0, 0, keel::StringRef{}, /*isCtor=*/false,
                  /*ctorSeed=*/nullptr, /*allowTieredJit=*/false);
    frames_.back().cont = keel::move(cont);
    return true;
}

bool LoopContinuation::step(VM &vm, Value *prevResult,
                            const keel::Arc<VmContinuation> &self)
{
    if (prevResult) {
        results.push_back(keel::move(*prevResult));
        ++i;
    }
    if (i >= n) {
        *dest = pack ? pack(results) : Value();
        return false; // finished — output written
    }
    keel::Array<Value> a = makeArgs(i);
    return vm.pushCallbackFrame(handle, keel::ArrayRef<Value>(a.data(), a.size()), 1, self);
}

void VM::setFrameDynVars(keel::HashMap<keel::String, Value> *dv)
{
    if (!frames_.empty())
        frames_.back().dynVars = dv;
}

} // namespace numkit
