// src/vm/frame_env_sync.cpp
// Caller/workspace frame writes, removals, snapshots, and debug overlay application.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "vm/env_bridge.hpp"
#include "vm/internal.hpp"
#include "vm/vm_impl.hpp"

namespace numkit::vm_env {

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
