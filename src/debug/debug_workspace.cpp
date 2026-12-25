// src/debug_workspace.cpp
#include <keel/core.h>
#include <keel/array.h>
#include "debug/debug_workspace.hpp"
#include "common/bytecode.hpp"
#include "engine/engine_impl.hpp"
#include "engine/nk_vm.hpp"
#include "engine/session_context.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/types.hpp>
#include "vm/vm.hpp"

namespace numkit {

// Names that don't qualify as user variables by default. Covers the
// compile-time built-ins (pi, eps, …), runtime pseudo-vars (nargin,
// nargout, ans, end), and any host-registered constants from
// `Engine::registerConstant`. They all end up in the chunk's varMap, but
// the debug snapshot only lists them once the user has actually shadowed
// them — matching `whos` in debug console.
bool DebugWorkspace::isHiddenName(keel::StringRef name) const
{
    if (engine_ && engineImpl(*engine_).session->isReservedName(name))
        return true;
    return isBuiltinName(name);
}

void DebugWorkspace::bindVMFrame(VM &vm, Engine &engine, keel::usize depthFromTop)
{
    engine_ = &engine;
    framePtrs_.clear();
    assignedInFrame_.clear();

    auto frame = vm.frameViewAt(depthFromTop);
    if (!frame.chunk || !frame.registers)
        return;

    // Bind all names in varMap — including pseudo-vars (nargin, nargout) and
    // constants (pi, eps, …). They must be reachable by debug-console eval
    // even if we don't show them in the snapshot.
    for (const auto &[name, reg] : frame.chunk->varMap) {
        if (reg < frame.chunk->numRegisters)
            framePtrs_.put(name.clone(), &frame.registers[reg]);
    }

    // Copy the chunk's "assigned" set — the compiler records every name it
    // emits a write for. Built-ins gain visibility only when this set (or
    // the runtime shadow set) contains them.
    assignedInFrame_ = frame.chunk->assignedVars.clone();

    // Also bind live dynamic frame variables (e.g. created by a nested script,
    // `eval`, or prior debug-console overlay in this frame). `frame.dynVars`
    // does not rehash while paused (new console names enter `overlay_`), so
    // slot pointers stay stable for the duration of the pause.
    if (frame.dynVars != nullptr) {
        for (const auto &kv : *frame.dynVars) {
            Value *slot = frame.dynVars->get(kv.key);
            if (!slot)
                continue;
            if (!framePtrs_.contains(kv.key))
                framePtrs_.put(kv.key.clone(), slot);
            if (!slot->isUnset() && !slot->isDeleted() && !assignedInFrame_.contains(kv.key))
                assignedInFrame_.insert(kv.key.clone());
        }
    }
}

void DebugWorkspace::bindNkFrame(NkVm &nkVm, Engine &engine, keel::usize depthFromTop)
{
    engine_ = &engine;
    framePtrs_.clear();
    assignedInFrame_.clear();

    const NkChunk *ch = nkVm.frameChunkAt(depthFromTop);
    if (!ch) return;
    const keel::u32 pc = nkVm.framePcAt(depthFromTop);
    for (const auto &dl : ch->debugLocals) {
        if (pc >= dl.startPc && pc <= dl.endPc) {
            if (Value *p = nkVm.frameRegPtr(depthFromTop, dl.reg)) {
                framePtrs_.put(dl.name.clone(), p);
                assignedInFrame_.insert(dl.name.clone());
            }
        }
    }
    // Expose module globals (including [internal] non-pub symbols) for debugger inspection
    if (const NkCompiledProgram *prog = nkVm.activeProgram()) {
        const NkModuleId mid = ch->moduleId;
        if (mid < prog->modules.size() && mid < nkVm.moduleGlobals().size()) {
            const auto &mod = prog->modules[mid];
            auto &gs = nkVm.moduleGlobals()[mid].slots;
            for (const auto &[nm, slot] : mod.globalSlots) {
                if (slot < gs.size() && !framePtrs_.contains(nm)) {
                    framePtrs_.put(nm.clone(), &gs[slot]);
                    assignedInFrame_.insert(nm.clone());
                }
            }
        }
    }
}

void DebugWorkspace::unbindFrame()
{
    framePtrs_.clear();
    assignedInFrame_.clear();
}

void DebugWorkspace::reset()
{
    framePtrs_.clear();
    assignedInFrame_.clear();
    overlay_.clear();
    shadowedBuiltins_.clear();
}

const Value *DebugWorkspace::get(keel::StringRef name) const
{
    if (Value *const *pp = framePtrs_.get(name)) {
        const Value *p = *pp;
        if (p && !p->isUnset() && !p->isDeleted())
            return p;
        // Frame slot is cleared — fall through to overlay in case the
        // console later recreated it. (Usually overlay won't hold it, but
        // this keeps the API symmetric.)
    }
    if (const Value *ov = overlay_.get(name)) {
        if (!ov->isUnset() && !ov->isDeleted())
            return ov;
    }
    return nullptr;
}

void DebugWorkspace::set(keel::StringRef name, const Value &val)
{
    // Console write to a built-in name is an explicit user-level shadow —
    // `whos` shows it after this point.
    if (isHiddenName(name) && !shadowedBuiltins_.contains(name))
        shadowedBuiltins_.insert(keel::String::from(name));

    if (Value **pp = framePtrs_.get(name)) {
        **pp = val;
        // Writing through a frame slot shadows any same-named overlay entry.
        overlay_.remove(name);
        return;
    }
    if (Value *ov = overlay_.get(name))
        *ov = val;
    else
        overlay_.put(keel::String::from(name), val);
}

void DebugWorkspace::remove(keel::StringRef name)
{
    if (Value **pp = framePtrs_.get(name))
        **pp = Value::deleted();
    overlay_.remove(name);
    // Symmetry with set(): removing a built-in via the console un-shadows it.
    shadowedBuiltins_.remove(name);
}

void DebugWorkspace::clearAll()
{
    for (auto [name, ptr] : framePtrs_)
        *ptr = Value::deleted();
    overlay_.clear();
}

keel::Array<keel::String> DebugWorkspace::names() const
{
    keel::Array<keel::String> result;
    result.reserve(framePtrs_.size() + overlay_.size());

    // Visibility rule:
    //   - non-builtin names are shown whenever they hold a live value;
    //   - built-in names (pi, nargin, …) are shown only if they have been
    //     shadowed by either the script (tracked via assignedInFrame_) or
    //     by the debug console (tracked via shadowedBuiltins_).
    auto builtinVisible = [&](keel::StringRef name) {
        return assignedInFrame_.contains(name) || shadowedBuiltins_.contains(name);
    };

    for (auto [name, ptr] : framePtrs_) {
        if (!ptr || ptr->isUnset() || ptr->isDeleted())
            continue;
        if (isHiddenName(name) && !builtinVisible(name))
            continue;
        result.push_back(name.clone());
    }

    for (auto [name, val] : overlay_) {
        if (val.isUnset() || val.isDeleted() || framePtrs_.contains(name))
            continue;
        if (isHiddenName(name) && !builtinVisible(name))
            continue;
        result.push_back(name.clone());
    }

    return result;
}

keel::Array<keel::String> DebugWorkspace::allNames() const
{
    keel::Array<keel::String> result;
    result.reserve(framePtrs_.size() + overlay_.size());

    for (auto [name, ptr] : framePtrs_)
        if (ptr && !ptr->isUnset() && !ptr->isDeleted())
            result.push_back(name.clone());

    for (auto [name, val] : overlay_)
        if (!val.isUnset() && !val.isDeleted() && !framePtrs_.contains(name))
            result.push_back(name.clone());

    return result;
}

} // namespace numkit
