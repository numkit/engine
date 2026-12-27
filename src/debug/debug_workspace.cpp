// src/debug/debug_workspace.cpp
#include <keel/array.h>
#include <keel/core.h>
#include "debug/debug_workspace.hpp"
#include <numkit/engine/spi/engine_impl.hpp>
#include <numkit/engine/spi/session_context.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/lang_backend.hpp>

namespace numkit {

bool DebugWorkspace::isHiddenName(keel::StringRef name) const
{
    if (engine_ && engineImpl(*engine_).session->isReservedName(name))
        return true;
    return hiddenNames_.contains(name);
}

void DebugWorkspace::applyBinding(DebugFrameBinding &&binding, Engine &engine)
{
    engine_ = &engine;
    framePtrs_ = keel::move(binding.framePtrs);
    assignedInFrame_ = keel::move(binding.assignedInFrame);
    hiddenNames_ = keel::move(binding.hiddenNames);
    overlay_.clear();
}

void DebugWorkspace::unbindFrame()
{
    framePtrs_.clear();
    assignedInFrame_.clear();
    hiddenNames_.clear();
}

void DebugWorkspace::reset()
{
    unbindFrame();
    overlay_.clear();
    shadowedBuiltins_.clear();
}

const Value *DebugWorkspace::get(keel::StringRef name) const
{
    if (Value *const *pp = framePtrs_.get(name)) {
        const Value *p = *pp;
        if (p && !p->isUnset() && !p->isDeleted())
            return p;
        return nullptr;
    }
    if (const Value *vp = overlay_.get(name))
        return vp;
    return nullptr;
}

void DebugWorkspace::set(keel::StringRef name, const Value &val)
{
    if (Value *const *pp = framePtrs_.get(name); pp && *pp) {
        **pp = val;
    } else {
        overlay_.put(keel::String::from(name), val);
    }
    if (isHiddenName(name))
        shadowedBuiltins_.insert(keel::String::from(name));
}

void DebugWorkspace::remove(keel::StringRef name)
{
    if (Value *const *pp = framePtrs_.get(name); pp && *pp)
        **pp = Value::deleted();
    overlay_.remove(name);
    shadowedBuiltins_.remove(name);
}

void DebugWorkspace::clearAll()
{
    for (auto [_, ptr] : framePtrs_) {
        if (ptr) *ptr = Value::deleted();
    }
    overlay_.clear();
    shadowedBuiltins_.clear();
}

keel::Array<keel::String> DebugWorkspace::names() const
{
    keel::Array<keel::String> out;
    keel::HashSet<keel::String> seen;
    for (const auto &[k, ptr] : framePtrs_) {
        if (!ptr || ptr->isUnset() || ptr->isDeleted())
            continue;
        if (isHiddenName(k) && !assignedInFrame_.contains(k) && !shadowedBuiltins_.contains(k))
            continue;
        if (seen.insert(k.clone()))
            out.push_back(k.clone());
    }
    for (const auto &[k, _] : overlay_) {
        if (seen.insert(k.clone()))
            out.push_back(k.clone());
    }
    return out;
}

keel::Array<keel::String> DebugWorkspace::allNames() const
{
    keel::Array<keel::String> out;
    keel::HashSet<keel::String> seen;
    for (const auto &[k, ptr] : framePtrs_) {
        if (!ptr || ptr->isUnset() || ptr->isDeleted())
            continue;
        if (seen.insert(k.clone()))
            out.push_back(k.clone());
    }
    for (const auto &[k, _] : overlay_) {
        if (seen.insert(k.clone()))
            out.push_back(k.clone());
    }
    return out;
}

} // namespace numkit
