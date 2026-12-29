// include/numkit/engine/plugin_loader.hpp
//
// PluginLoader: opaque dynamic loading and manifest discovery for NumKit modules (.dll / .so).
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>

namespace numkit {

class Engine;
class PluginContext;

class PluginLoader
{
public:
    using PluginInstallFn = void (*)(PluginContext &);

    static void registerStaticModule(
        keel::StringRef pkgName,
        PluginInstallFn installFn,
        keel::StringRef manifestJson = {}
    );
    [[nodiscard]] static bool hasStaticModule(keel::StringRef pkgName);

    explicit PluginLoader(Engine &engine);
    ~PluginLoader();

    PluginLoader(const PluginLoader &) = delete;
    PluginLoader &operator=(const PluginLoader &) = delete;

    bool loadModule(keel::StringRef path, keel::StringRef targetNamespace = "");
    void addSearchPath(keel::StringRef dir);
    [[nodiscard]] keel::ArrayRef<keel::String> searchPaths() const noexcept;
    bool tryAutoLoadForFunction(keel::StringRef functionName);
    keel::String moduleProvidingFunction(keel::StringRef functionName);
    keel::String findPackageLibrary(keel::StringRef pkgName);
    bool isVarDeclCommand(keel::StringRef name);
    bool isLoaded(keel::StringRef path) const;
    keel::Array<keel::String> loadedModules() const;

private:
    struct Impl;
    keel::UniquePtr<Impl> impl_;
};

} // namespace numkit
