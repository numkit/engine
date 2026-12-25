#pragma once
// src/engine/plugin_loader_impl.hpp — private state shared between
// plugin_loader.cpp and plugin_manifest.cpp.

#include <keel/array.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/sys/plugin.hpp>

namespace numkit {

namespace detail {

struct StaticModuleEntry {
    keel::String pkgName;
    keel::String libKey;
    PluginLoader::PluginInstallFn installFn = nullptr;
    keel::String manifestJson;
};

struct PinnedPluginRegistry {
    keel::Mutex mutex;
    keel::HashMap<keel::String, NumkitPluginInitFn> loadedInitFns;
    keel::Array<StaticModuleEntry> staticModules;
    keel::Array<void *> pinnedHandles;
};

PinnedPluginRegistry &pinnedPluginRegistry();

} // namespace detail

struct PluginLoader::Impl {
    explicit Impl(Engine &eng);
    void scanManifests();

    Engine &engine;
    keel::Array<keel::String> searchPaths;
    keel::HashSet<keel::String> loadedPaths;
    keel::HashMap<keel::String, keel::String> manifestIndex;
    keel::HashSet<keel::String> varDeclCommands;
    bool manifestsScanned = false;
};

} // namespace numkit
