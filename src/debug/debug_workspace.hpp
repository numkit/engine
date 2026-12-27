// src/debug/debug_workspace.hpp
//
// Pure language-agnostic DebugWorkspace — unified view of variables visible
// at a debug pause, populated via DebugFrameBinding from any language backend.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/value/value.hpp>

namespace numkit {

class Engine;
struct DebugFrameBinding;

class DebugWorkspace
{
public:
    DebugWorkspace() = default;
    ~DebugWorkspace() = default;

    DebugWorkspace(const DebugWorkspace &) = delete;
    DebugWorkspace &operator=(const DebugWorkspace &) = delete;

    void applyBinding(DebugFrameBinding &&binding, Engine &engine);
    void unbindFrame();
    void reset();

    const Value *get(keel::StringRef name) const;
    void set(keel::StringRef name, const Value &val);
    void remove(keel::StringRef name);
    void clearAll();

    keel::Array<keel::String> names() const;
    keel::Array<keel::String> allNames() const;

    bool hasFrameVar(keel::StringRef name) const
    {
        return framePtrs_.contains(name);
    }

    keel::HashMap<keel::String, Value> &overlay() { return overlay_; }
    const keel::HashMap<keel::String, Value> &overlay() const { return overlay_; }
    void clearOverlay() noexcept { overlay_.clear(); }

private:
    keel::HashMap<keel::String, Value *> framePtrs_;
    keel::HashMap<keel::String, Value> overlay_;
    keel::HashSet<keel::String> assignedInFrame_;
    keel::HashSet<keel::String> hiddenNames_;
    keel::HashSet<keel::String> shadowedBuiltins_;
    Engine *engine_ = nullptr;

    bool isHiddenName(keel::StringRef name) const;
};

} // namespace numkit
