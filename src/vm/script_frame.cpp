// src/vm/script_frame.cpp
// Single-fiber nested script and run(...) frame setup on the active VM fiber.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "vm/env_bridge.hpp"
#include "vm/internal.hpp"
#include "vm/vm_impl.hpp"
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

void pushCompiledScriptFrameOnFiber(VmImpl &vm,
                                    const keel::Arc<BytecodeChunk> &scriptChunk,
                                    Environment *targetEnv,
                                    keel::UniquePtr<keel::HashMap<keel::String, Value>> seedVars,
                                    keel::u16 dstReg,
                                    bool returnScriptAns,
                                    bool hasLocalScriptScope,
                                    const Instruction *nextIp,
                                    Value *&R)
{
    VmFiber &fib = vm.activeFiber();
    CallFrame &caller = fib.frames.back();
    caller.ip = nextIp;

    const keel::u32 nregs = scriptChunk->numRegisters;
    fib.ensureRegCapacity(fib.regStackTop + nregs, vm.debugCtl());
    Value *newR = fib.regStack.data() + fib.regStackTop;
    for (keel::u32 i = 0; i < nregs; ++i)
        newR[i] = Value();

    for (const auto &g : scriptChunk->ownGlobalDecls) {
        if (targetEnv)
            targetEnv->declareGlobal(g);
        if (!vm.host.globalsEnv().get(g))
            vm.host.globalsEnv().set(g, Value::Empty);
    }

    // Seed script registers from the caller's live variable snapshot so reads work cleanly.
    if (seedVars) {
        for (const auto &entry : scriptChunk->varMap) {
            if (entry.reg >= nregs)
                continue;
            if (const Value *sv = seedVars->get(entry.name); sv && !sv->isUnset() && !sv->isDeleted())
                newR[entry.reg] = *sv;
        }
    }
    if (!scriptChunk->globalNames.empty() || !scriptChunk->persistentNames.empty()) {
        vm_env::importChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *scriptChunk,
                                                 newR, nregs, /*isTopLevel=*/true,
                                                 /*seedMissing=*/false);
    }

    const keel::usize originDepth = vm.host.scriptOriginDepth();
    vm.host.pushScriptOrigin(scriptChunk->originFs, scriptChunk->originDir,
                             scriptChunk->originFile);

    CallFrame cf;
    cf.chunkOwner = scriptChunk;
    cf.chunk = scriptChunk.get();
    cf.ip = scriptChunk->code.data();
    cf.R = newR;
    cf.regBase = fib.regStackTop;
    cf.nregs = nregs;
    cf.forStackBase = fib.forStack.size();
    cf.tryStackBase = fib.tryStack.size();
    cf.destReg = dstReg;
    cf.isScriptFrame = true;
    cf.returnScriptAns = returnScriptAns;
    cf.hasLocalScriptScope = hasLocalScriptScope;
    cf.scriptScope = targetEnv;
    cf.ownedDynVars = nullptr;
    cf.dynVars = nullptr;
    cf.originDepth = originDepth;
    cf.scriptFile = scriptChunk->originFile.clone();
    fib.frames.push_back(keel::move(cf));

    fib.regStackTop += nregs;
    R = newR;

    if (auto *ctl = vm.debugCtl()) {
        DebugCallFrame sf;
        sf.file = scriptChunk->originFile.clone();
        sf.functionName = scriptChunk->name.clone();
        sf.chunk = scriptChunk.get();
        sf.registers = newR;
        ctl->pushFrame(keel::move(sf));
    }
}

Environment *prepareCallerScopeAndSnapshot(
    VmImpl &vm,
    keel::UniquePtr<keel::HashMap<keel::String, Value>> &outSnap)
{
    VmFiber &fib = vm.activeFiber();
    CallFrame &caller = fib.frames.back();
    if (caller.chunk && (!caller.chunk->globalNames.empty() || !caller.chunk->persistentNames.empty())) {
        vm_env::exportChunkGlobalsAndPersistents(vm.host, vm.host.globalsEnv(), *caller.chunk,
                                                 caller.R, caller.nregs, caller.isScriptFrame);
    }
    Environment *targetEnv = nullptr;
    outSnap = keel::make_unique<keel::HashMap<keel::String, Value>>();
    if (caller.isScriptFrame) {
        targetEnv = &vm.frameScriptEnv(caller);
        if (caller.chunk) {
            for (const auto &[vn, reg] : caller.chunk->varMap) {
                if (reg >= caller.nregs)
                    continue;
                const Value v = readChunkVar(*caller.chunk, caller.R, caller.nregs, vn, reg);
                if (!v.isUnset() && !v.isDeleted()) {
                    targetEnv->setLocal(vn, v);
                    outSnap->put(vn.clone(), v);
                } else if (v.isDeleted()) {
                    targetEnv->remove(vn);
                }
            }
        }
        if (caller.dynVars) {
            for (auto [dk, dv] : *caller.dynVars) {
                if (!dv.isUnset() && !dv.isDeleted()) {
                    targetEnv->setLocal(dk, dv);
                    outSnap->put(dk.clone(), dv);
                }
            }
        }
    } else {
        targetEnv = vm_env::materializeFrameEnv(vm, caller, caller.R);
    }
    if (targetEnv) {
        targetEnv->forEachLocal([&](const keel::String &n, const Value &v) {
            if (!v.isUnset() && !v.isDeleted())
                outSnap->put(n.clone(), v);
        });
    }
    return targetEnv;
}

} // namespace

bool VmImpl::pushNestedScriptFrame(keel::StringRef funcName, keel::usize nargs,
                                   keel::usize nargout, bool isMulti,
                                   keel::u16 dstReg, const Instruction *nextIp,
                                   Value *&R)
{
    if (fibers.empty() || fibers.current()->frames.empty())
        return false;
    keel::String leafName;
    if (!host.isScriptMFile(funcName, vm_env::currentCallEnv(*this), &leafName))
        return false;
    if (nargs > 0u || nargout > 0u || isMulti) {
        throw numkit::Error(
            keel::format("Attempt to execute SCRIPT {} as a function.", leafName),
            0, 0, leafName, "", "numkit:script:CalledAsFunction");
    }
    keel::UniquePtr<keel::HashMap<keel::String, Value>> snap;
    Environment *targetEnv = prepareCallerScopeAndSnapshot(*this, snap);
    bool openedScriptScope = false;
    keel::Arc<BytecodeChunk> scriptChunk = host.compileNestedScriptMFile(
        funcName, targetEnv, snap.get(), leafName, openedScriptScope);
    if (!scriptChunk) {
        if (openedScriptScope)
            host.endScriptScope();
        return false;
    }
    try {
        pushCompiledScriptFrameOnFiber(*this, scriptChunk, targetEnv, keel::move(snap),
                                       dstReg, /*returnScriptAns=*/false, openedScriptScope,
                                       nextIp, R);
    } catch (...) {
        if (openedScriptScope)
            host.endScriptScope();
        throw;
    }
    return true;
}

bool VmImpl::pushRunScriptFrame(keel::StringRef userPath, keel::usize nargout,
                                bool isMulti, keel::u16 dstReg,
                                const Instruction *nextIp, Value *&R)
{
    if (isMulti || fibers.empty() || fibers.current()->frames.empty())
        return false;
    keel::UniquePtr<keel::HashMap<keel::String, Value>> snap;
    Environment *targetEnv = prepareCallerScopeAndSnapshot(*this, snap);
    bool notScript = false;
    bool openedScriptScope = false;
    keel::Arc<BytecodeChunk> scriptChunk = host.compileRunScriptFile(
        userPath, targetEnv, snap.get(), notScript, openedScriptScope);
    if (notScript || !scriptChunk) {
        if (openedScriptScope)
            host.endScriptScope();
        return false;
    }
    try {
        pushCompiledScriptFrameOnFiber(*this, scriptChunk, targetEnv, keel::move(snap),
                                       dstReg, /*returnScriptAns=*/(nargout > 0u),
                                       openedScriptScope, nextIp, R);
    } catch (...) {
        if (openedScriptScope)
            host.endScriptScope();
        throw;
    }
    return true;
}

} // namespace numkit
