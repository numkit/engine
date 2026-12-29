// src/engine/plugin_manifest.cpp — plugin directory search & manifest indexing.

#include "engine/plugin_loader_impl.hpp"

#include <keel/algo.h>
#include <keel/dynlib.h>
#include <keel/env.h>
#include <keel/format.h>
#include <keel/fs.h>

namespace numkit {

namespace {

bool parseManifest(keel::StringRef content, keel::String &libName,
                   keel::Array<keel::String> &funcs,
                   keel::Array<keel::String> &varDeclCmds) {
    auto extractStringField = [&](keel::StringRef key) -> keel::String {
        const keel::usize pos = content.find(key);
        if (pos == keel::kInvalidIndex) return {};
        const keel::usize colon = content.find(':', pos);
        if (colon == keel::kInvalidIndex) return {};
        const keel::usize q1 = content.find('"', colon);
        if (q1 == keel::kInvalidIndex) return {};
        const keel::usize q2 = content.find('"', q1 + 1);
        if (q2 == keel::kInvalidIndex) return {};
        return keel::String::from(content.substr(q1 + 1, q2 - q1 - 1));
    };
    auto extractStringArray = [&](keel::StringRef key, keel::Array<keel::String> &out) {
        const keel::usize pos = content.find(key);
        if (pos == keel::kInvalidIndex) return false;
        const keel::usize bOpen = content.find('[', pos);
        const keel::usize bClose = (bOpen != keel::kInvalidIndex) ? content.find(']', bOpen) : keel::kInvalidIndex;
        if (bOpen == keel::kInvalidIndex || bClose == keel::kInvalidIndex) return false;
        keel::usize cur = bOpen + 1;
        while (cur < bClose) {
            const keel::usize q1 = content.find('"', cur);
            if (q1 == keel::kInvalidIndex || q1 >= bClose) break;
            const keel::usize q2 = content.find('"', q1 + 1);
            if (q2 == keel::kInvalidIndex || q2 >= bClose) break;
            out.push_back(keel::String::from(content.substr(q1 + 1, q2 - q1 - 1)));
            cur = q2 + 1;
        }
        return true;
    };

    libName = extractStringField("\"library\"");
    if (libName.empty()) {
        const keel::String pkgName = extractStringField("\"name\"");
        if (!pkgName.empty()) {
            libName = keel::format("numkit_{}", pkgName);
        }
    }

    if (!extractStringArray("\"functions\"", funcs)) {
        extractStringArray("\"exports\"", funcs);
    }
    extractStringArray("\"varDeclCommands\"", varDeclCmds);
    return !libName.empty();
}

bool sharedLibExistsInDir(keel::StringRef dir, keel::StringRef libName) {
    if (!keel::fs_exists(dir)) return false;
    const keel::StringRef candidates[] = {
        keel::StringRef(""),
        keel::dynlib_extension(),
#if defined(__APPLE__)
        keel::StringRef(".so"),
#endif
    };
    const keel::StringRef prefix = keel::dynlib_prefix();
    for (keel::StringRef ext : candidates) {
        const keel::String leaf = keel::format("{}{}", libName, ext);
        const keel::PathBuf cand = keel::path_join_buf(dir, leaf);
        if (keel::fs_is_file(cand)) return true;
        if (!prefix.empty()) {
            const keel::String libLeaf = keel::format("{}{}{}", prefix, libName, ext);
            const keel::PathBuf libCand = keel::path_join_buf(dir, libLeaf);
            if (keel::fs_is_file(libCand)) return true;
        }
    }
    return false;
}

} // namespace

PluginLoader::Impl::Impl(Engine &eng)
    : engine(eng)
{
    auto addUnique = [&](keel::StringRef p) {
        if (p.empty()) return;
        keel::String norm = keel::path_normalize(p);
        for (const auto &existing : searchPaths) {
            if (existing == norm) return;
        }
        searchPaths.push_back(keel::move(norm));
    };

    if (auto envMod = keel::env_get("NUMKIT_MODULES_PATH")) {
        if (!envMod->empty()) addUnique(*envMod);
    }

    if (auto envPrefix = keel::env_get("NUMKIT_PREFIX")) {
        if (!envPrefix->empty()) addUnique(keel::path_join(*envPrefix, "modules"));
    }

    addUnique(".");
    addUnique("modules");
    addUnique("../modules");
    addUnique("..");

    if (auto home = keel::fs_home_dir(); home.is_ok() && !home->empty()) {
        addUnique(keel::path_join(*home, ".numkit", "modules"));
    }

    if (auto exeDir = keel::fs_exe_dir(); exeDir.is_ok() && !exeDir->empty()) {
        addUnique(*exeDir);
        addUnique(keel::path_join(*exeDir, "modules"));
        addUnique(keel::path_join(*exeDir, "..", "modules"));
        addUnique(keel::path_join(*exeDir, "..", ".."));
        addUnique(keel::path_join(*exeDir, "..", "..", ".."));
    }
}

void PluginLoader::addSearchPath(keel::StringRef dir)
{
    impl_->searchPaths.push_back(keel::String::from(dir));
    impl_->manifestsScanned = false;
}

void PluginLoader::Impl::scanManifests()
{
    if (manifestsScanned) return;
    manifestsScanned = true;

    for (const auto &sp : searchPaths) {
        if (!keel::fs_exists(sp)) continue;

        auto checkManifest = [&](keel::StringRef manifestPath, keel::StringRef dir) {
            auto textRes = keel::fs_read_text(manifestPath);
            if (!textRes.is_ok()) return;
            keel::String libName;
            keel::Array<keel::String> funcs;
            keel::Array<keel::String> varDeclCmds;
            if (parseManifest(textRes->as_ref(), libName, funcs, varDeclCmds)) {
                if (!sharedLibExistsInDir(dir, libName)) return;
                keel::String libPath = keel::path_join(dir, libName);
                for (const auto &fn : funcs) {
                    manifestIndex.put(fn.clone(), libPath.clone());
                }
                for (const auto &cmd : varDeclCmds) {
                    varDeclCommands.insert(cmd.clone());
                }
                keel::StringRef pkgName = libName.as_ref();
                if (pkgName.starts_with("numkit_")) {
                    pkgName = pkgName.substr(7);
                }
                if (!pkgName.empty()) {
                    manifestIndex.put(keel::format("@pkg:{}", pkgName), keel::move(libPath));
                }
            }
        };

        if (keel::fs_is_dir(sp)) {
            const keel::String spManifest = keel::path_join(sp, "manifest.json");
            checkManifest(spManifest, sp);
            checkManifest(spManifest, keel::path_join(sp, "lib"));
            checkManifest(spManifest, keel::path_join(sp, "build"));
            checkManifest(spManifest, keel::path_join(sp, "build", "Release"));

            keel::Array<keel::String> subdirs;
            keel::discard(keel::fs_read_dir(sp, [&](const keel::DirEntry &entry) {
                if (entry.is_dir) {
                    subdirs.push_back(keel::String::from(entry.full_path));
                }
                return true;
            }));
            keel::sort(subdirs.begin(), subdirs.end());
            for (const auto &subdir : subdirs) {
                const keel::String subManifest = keel::path_join(subdir, "manifest.json");
                checkManifest(subManifest, subdir);
                checkManifest(subManifest, keel::path_join(subdir, "lib"));
                checkManifest(subManifest, keel::path_join(subdir, "build"));
                checkManifest(subManifest, keel::path_join(subdir, "build", "Release"));
            }
        }
    }

    {
        auto &reg = detail::pinnedPluginRegistry();
        keel::LockGuard<keel::Mutex> lock(reg.mutex);
        for (const auto &sm : reg.staticModules) {
            keel::String pkgKey = keel::format("@pkg:{}", sm.pkgName);
            if (!manifestIndex.get(pkgKey)) {
                manifestIndex.put(keel::move(pkgKey), sm.libKey.clone());
            }
            if (!sm.manifestJson.empty()) {
                keel::String parsedLibName;
                keel::Array<keel::String> funcs;
                keel::Array<keel::String> cmds;
                if (parseManifest(sm.manifestJson.as_ref(), parsedLibName, funcs, cmds)) {
                    for (const auto &fn : funcs) {
                        if (!manifestIndex.get(fn)) {
                            manifestIndex.put(fn.clone(), sm.libKey.clone());
                        }
                    }
                    for (const auto &cmd : cmds) {
                        varDeclCommands.insert(cmd.clone());
                    }
                }
            }
        }
    }
}

keel::String PluginLoader::moduleProvidingFunction(keel::StringRef functionName)
{
    if (functionName.contains('.')) return {};
    impl_->scanManifests();
    const auto *libPath = impl_->manifestIndex.get(functionName);
    if (!libPath) return {};
    keel::StringRef stem = keel::path_stem(*libPath);
    if (stem.starts_with("lib") && stem.size() > 3) stem = stem.substr(3);
    if (stem.starts_with("numkit_") && stem.size() > 7) stem = stem.substr(7);
    return keel::String::from(stem);
}

keel::String PluginLoader::findPackageLibrary(keel::StringRef pkgNameInput)
{
    impl_->scanManifests();
    keel::StringRef pkg = pkgNameInput;
    if (pkg.starts_with("numkit_") || pkg.starts_with("numkit-")) {
        pkg = pkg.substr(7);
    }
    const keel::String key = keel::format("@pkg:{}", pkg);
    if (const auto *libPath = impl_->manifestIndex.get(key)) {
        return libPath->clone();
    }
    return {};
}

bool PluginLoader::isVarDeclCommand(keel::StringRef name)
{
    impl_->scanManifests();
    return impl_->varDeclCommands.contains(name);
}

} // namespace numkit
