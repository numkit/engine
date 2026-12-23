// src/core/src/plugin_loader.cpp
#include <keel/array.h>
#include <keel/algo.h>
#include <keel/core.h>
#include <keel/dynlib.h>
#include <keel/env.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/sync.h>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/sys/plugin.hpp>
#include <numkit/value/error.hpp>
#include <numkit/engine/engine.hpp>
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"


namespace numkit {

namespace {

class HostPluginContext final : public PluginContext {
public:
    HostPluginContext(Engine &engine, keel::StringRef prefixNs, keel::StringRef defaultNs)
        : engine_(engine),
          prefixNs_(keel::String::from(prefixNs)),
          defaultNs_(keel::String::from(defaultNs))
    {
        if (!prefixNs_.empty()) {
            keel::usize dot = prefixNs_.find('.');
            keel::StringRef topNs = (dot != keel::kInvalidIndex) ? prefixNs_.substr(0, dot) : prefixNs_.as_ref();
            engineImpl(engine_).funcs->markPluginNamespace(topNs, /*isolated=*/true);
        } else if (!defaultNs_.empty()) {
            engineImpl(engine_).funcs->markPluginNamespace(defaultNs_, /*isolated=*/false);
        }
    }

    keel::Allocator *allocator() const noexcept override {
        return engine_.allocator();
    }

    void registerFunction(keel::StringRef ns, keel::StringRef name, BuiltinFn fn) override {
        if (name.empty() || !fn) return;
        forEachTarget_(ns, name, [&](keel::StringRef targetNs, keel::StringRef fnName) {
            if (targetNs.empty())
                engineImpl(engine_).funcs->registerFunctionIfAbsent(fnName, fn);
            else
                engineImpl(engine_).funcs->registerFunctionIfAbsent(targetNs, fnName, fn);
        });
    }

    void registerFunction(keel::StringRef name, BuiltinFn fn) override {
        if (name.empty() || !fn) return;
        forEachTarget_(keel::StringRef{}, name, [&](keel::StringRef targetNs, keel::StringRef fnName) {
            if (targetNs.empty())
                engineImpl(engine_).funcs->registerFunctionIfAbsent(fnName, fn);
            else
                engineImpl(engine_).funcs->registerFunctionIfAbsent(targetNs, fnName, fn);
        });
    }

    void registerFunctionArity(keel::StringRef ns, keel::StringRef name, keel::i32 maxOut) override {
        if (name.empty() || maxOut < 0) return;
        forEachTarget_(ns, name, [&](keel::StringRef targetNs, keel::StringRef fnName) {
            engine_.registerFunctionArity(targetNs, fnName, maxOut);
        });
    }

    void registerFunctionArity(keel::StringRef name, keel::i32 maxOut) override {
        if (name.empty() || maxOut < 0) return;
        forEachTarget_(keel::StringRef{}, name, [&](keel::StringRef targetNs, keel::StringRef fnName) {
            engine_.registerFunctionArity(targetNs, fnName, maxOut);
        });
    }

private:
    template <typename Fn>
    void forEachTarget_(keel::StringRef ns, keel::StringRef name, Fn &&fn) {
        if (!prefixNs_.empty()) {
            keel::StringRef sub = ns;
            const keel::usize dot = sub.find('.');
            if (dot != keel::kInvalidIndex)
                sub = sub.substr(dot + 1);
            fn(prefixNs_.as_ref(), name);
            if (!sub.empty() && sub != prefixNs_.as_ref()) {
                keel::String fullSub = keel::format("{}.{}", prefixNs_, sub);
                fn(fullSub.as_ref(), name);
            }
        } else if (ns.empty()) {
            fn(defaultNs_.as_ref(), name);
        } else {
            const keel::usize dot = ns.find('.');
            const keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
            engineImpl(engine_).funcs->markPluginNamespace(topNs, /*isolated=*/false);
            fn(ns, name);
            if (dot != keel::kInvalidIndex)
                fn(topNs, name);
        }
    }

public:

    void registerHostCallback(keel::StringRef ns, keel::StringRef name,
                              HostCallbackFn fn, OpaqueFnPtr targetFn,
                              void *userData) override {
        if (name.empty() || !fn) return;
        ExternalFunc func([fn, targetFn, userData](keel::ArrayRef<Value> args,
                                                 keel::usize nargout,
                                                 keel::MutArrayRef<Value> outs,
                                                 CallContext &ctx) {
            fn(targetFn, userData, args, nargout, outs, ctx);
        });
        auto makeSharedWrapper = [](const keel::Arc<ExternalFunc> &sharedFn) -> ExternalFunc {
            return [sharedFn](keel::ArrayRef<Value> a, keel::usize n, keel::MutArrayRef<Value> o, CallContext &c) {
                (*sharedFn)(a, n, o, c);
            };
        };
        if (!prefixNs_.empty()) {
            keel::StringRef sub = ns;
            keel::usize dot = sub.find('.');
            if (dot != keel::kInvalidIndex) {
                sub = sub.substr(dot + 1);
            }
            if (!sub.empty() && sub != prefixNs_.as_ref()) {
                auto sharedFn = keel::make_arc<ExternalFunc>(keel::move(func));
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(prefixNs_, name, makeSharedWrapper(sharedFn));
                keel::String fullSub = keel::format("{}.{}", prefixNs_, sub);
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(fullSub, name, makeSharedWrapper(sharedFn));
            } else {
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(prefixNs_, name, keel::move(func));
            }
        } else if (ns.empty()) {
            if (!defaultNs_.empty()) {
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(defaultNs_, name, keel::move(func));
            } else {
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(name, keel::move(func));
            }
        } else {
            keel::usize dot = ns.find('.');
            keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
            engineImpl(engine_).funcs->markPluginNamespace(topNs, /*isolated=*/false);
            if (dot != keel::kInvalidIndex) {
                auto sharedFn = keel::make_arc<ExternalFunc>(keel::move(func));
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(ns, name, makeSharedWrapper(sharedFn));
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(topNs, name, makeSharedWrapper(sharedFn));
            } else {
                engineImpl(engine_).funcs->registerDynamicFunctionIfAbsent(ns, name, keel::move(func));
            }
        }
    }

    Value callFunctionHandle(const Value &handle, keel::ArrayRef<Value> args, Environment *env = nullptr) override {
        return engine_.callFunctionHandle(handle, args, env);
    }

    keel::Array<Value> callFunctionHandleMulti(const Value &handle, keel::ArrayRef<Value> args, keel::usize nargout, Environment *env = nullptr) override {
        return engine_.callFunctionHandleMulti(handle, args, nargout, env);
    }

    sys::RngContext &rng() override {
        return engine_.rng();
    }

    const FsContext *fsContextPtr() const noexcept override {
        return &engine_.fsContext();
    }

    FsContext::ResolvedPath resolvePath(keel::StringRef userPath) const override {
        return engine_.resolvePath(userPath);
    }

    void registerBuiltinMSource(keel::StringRef src) override {
        engine_.registerBuiltinMSource(src);
    }

    void registerBuiltinClassSource(keel::StringRef src) override {
        engine_.registerBuiltinClassSource(src);
    }

    FsContext *fsContextMutPtr() noexcept override {
        return engine_.fsContextMutPtr();
    }

    void outputText(keel::StringRef s) override {
        engine_.outputText(s);
    }

    void syncEnv(Environment *env) override {
        engine_.syncEnv(env);
    }

    Environment *callerEnv(keel::usize depth = 0u) const noexcept override {
        return engine_.callerEnv(depth);
    }

    void forEachEnvVar(Environment *env, keel::FunctionRef<void(keel::StringRef, const Value &)> fn) const override {
        engine_.forEachEnvVar(env, fn);
    }

    const Value *getEnvVar(Environment *env, keel::StringRef name) const override {
        return engine_.getEnvVar(env, name);
    }

    void setEnvVar(Environment *env, keel::StringRef name, Value val) override {
        engine_.setEnvVar(env, name, keel::move(val));
    }

    void registerBinaryOpFn(keel::StringRef op, BinaryOpFn fn) override {
        engine_.registerBinaryOpFn(op, fn);
    }

    void registerUnaryOpFn(keel::StringRef op, UnaryOpFn fn) override {
        engine_.registerUnaryOpFn(op, fn);
    }

    void registerGemmFastPaths(MtimesTransposedFn transFn, MtimesAccumulateFn accFn) override {
        engine_.registerGemmFastPaths(transFn, accFn);
    }

    void registerHelpTopic(keel::StringRef category, keel::StringRef title,
                           bool isToolbox, keel::ArrayRef<HelpItem> items) override {
        engine_.registerHelpTopic(category, title, isToolbox, items);
    }

    const ExternalFunc *findExternal(keel::StringRef name, const Environment *env = nullptr) const override {
        return engine_.findExternal(name, env);
    }

    void registerClass(BuiltinClass cls) override {
        engineImpl(engine_).classes->registerClassIfAbsent(keel::move(cls));
    }

    const BuiltinClass *findClass(keel::StringRef name) const override {
        return engine_.findClass(name);
    }

    void assignToCaller(keel::i32 n, keel::StringRef name, Value val) override {
        engine_.assignToCaller(n, name, keel::move(val));
    }

    void registerVarDeclCommand(keel::StringRef cmdName, VarDeclExtractor fn) override {
        engine_.registerVarDeclCommand(cmdName, keel::move(fn));
    }

    void checkCancelled() const override {
        engine_.checkCancelled();
    }

    bool isCancelRequested() const noexcept override {
        return engine_.isCancelRequested();
    }

    void notifyDrawnow(sys::DrawnowMode mode, bool allowCallbacks) override {
        engine_.notifyDrawnow(mode, allowCallbacks);
    }

    void notifyIdleSlice() override {
        engine_.notifyIdleSlice();
    }

private:
    Engine &engine_;
    keel::String prefixNs_;
    keel::String defaultNs_;
};

static bool parseManifest(keel::StringRef content, keel::String &libName,
                          keel::Array<keel::String> &funcs,
                          keel::Array<keel::String> &varDeclCmds) {
    auto extractStringField = [&](keel::StringRef key) -> keel::String {
        keel::usize pos = content.find(key);
        if (pos == keel::kInvalidIndex) return {};
        keel::usize colon = content.find(':', pos);
        if (colon == keel::kInvalidIndex) return {};
        keel::usize q1 = content.find('"', colon);
        if (q1 == keel::kInvalidIndex) return {};
        keel::usize q2 = content.find('"', q1 + 1);
        if (q2 == keel::kInvalidIndex) return {};
        return keel::String::from(content.substr(q1 + 1, q2 - q1 - 1));
    };
    auto extractStringArray = [&](keel::StringRef key, keel::Array<keel::String> &out) {
        keel::usize pos = content.find(key);
        if (pos == keel::kInvalidIndex) return false;
        keel::usize bOpen = content.find('[', pos);
        keel::usize bClose = (bOpen != keel::kInvalidIndex) ? content.find(']', bOpen) : keel::kInvalidIndex;
        if (bOpen == keel::kInvalidIndex || bClose == keel::kInvalidIndex) return false;
        keel::usize cur = bOpen + 1;
        while (cur < bClose) {
            keel::usize q1 = content.find('"', cur);
            if (q1 == keel::kInvalidIndex || q1 >= bClose) break;
            keel::usize q2 = content.find('"', q1 + 1);
            if (q2 == keel::kInvalidIndex || q2 >= bClose) break;
            out.push_back(keel::String::from(content.substr(q1 + 1, q2 - q1 - 1)));
            cur = q2 + 1;
        }
        return true;
    };

    libName = extractStringField("\"library\"");
    if (libName.empty()) {
        keel::String pkgName = extractStringField("\"name\"");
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

static bool sharedLibExistsInDir(keel::StringRef dir, keel::StringRef libName) {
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
        keel::String leaf = keel::format("{}{}", libName, ext);
        const keel::PathBuf cand = keel::path_join_buf(dir, leaf);
        if (keel::fs_is_file(cand)) {
            return true;
        }
        if (!prefix.empty()) {
            keel::String libLeaf = keel::format("{}{}{}", prefix, libName, ext);
            const keel::PathBuf libCand = keel::path_join_buf(dir, libLeaf);
            if (keel::fs_is_file(libCand)) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

struct PluginLoader::Impl
{
    explicit Impl(Engine &eng)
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

    void scanManifests();

    Engine &engine;
    keel::Array<keel::String> searchPaths;
    keel::HashSet<keel::String> loadedPaths;
    keel::HashMap<keel::String, keel::String> manifestIndex;
    keel::HashSet<keel::String> varDeclCommands;
    bool manifestsScanned = false;
};

PluginLoader::PluginLoader(Engine &engine)
    : impl_(keel::make_unique<Impl>(engine))
{}

PluginLoader::~PluginLoader() = default;

namespace {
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

PinnedPluginRegistry &pinnedPluginRegistry() {
    static PinnedPluginRegistry reg;
    return reg;
}
} // namespace

void PluginLoader::registerStaticModule(
    keel::StringRef pkgName,
    PluginInstallFn installFn,
    keel::StringRef manifestJson
)
{
    if (pkgName.empty() || !installFn) {
        return;
    }
    auto &reg = pinnedPluginRegistry();
    keel::LockGuard<keel::Mutex> lock(reg.mutex);
    for (auto &sm : reg.staticModules) {
        if (sm.pkgName == pkgName) {
            sm.installFn = installFn;
            sm.manifestJson = keel::String::from(manifestJson);
            return;
        }
    }
    StaticModuleEntry entry;
    entry.pkgName = keel::String::from(pkgName);
    entry.libKey = keel::format("numkit_{}", pkgName);
    entry.installFn = installFn;
    entry.manifestJson = keel::String::from(manifestJson);
    reg.staticModules.push_back(keel::move(entry));
}

bool PluginLoader::loadModule(keel::StringRef pathInput, keel::StringRef targetNamespace)
{
    keel::String path = keel::String::from(pathInput);
    if (!path.contains('/') && !path.contains('\\')) {
        keel::String resolved = findPackageLibrary(path);
        if (!resolved.empty()) {
            path = keel::move(resolved);
        }
    }

    keel::String normPath = keel::path_normalize(path);
    keel::String cacheKey = targetNamespace.empty()
                                ? normPath.clone()
                                : keel::format("{}#{}", normPath, targetNamespace);
    if (impl_->loadedPaths.contains(cacheKey)) {
        return true;
    }

    PluginInstallFn staticInstallFn = nullptr;
    keel::String staticPkgName;
    {
        auto &reg = pinnedPluginRegistry();
        keel::LockGuard<keel::Mutex> lock(reg.mutex);
        for (const auto &sm : reg.staticModules) {
            if (normPath == sm.libKey || normPath == sm.pkgName) {
                staticInstallFn = sm.installFn;
                staticPkgName = sm.pkgName.clone();
                break;
            }
        }
    }
    if (staticInstallFn) {
        HostPluginContext ctx(impl_->engine, targetNamespace, staticPkgName.as_ref());
        staticInstallFn(ctx);
        impl_->loadedPaths.insert(keel::move(cacheKey));
        if (targetNamespace.empty()) {
            impl_->loadedPaths.insert(keel::move(normPath));
        }
        return true;
    }

    const keel::StringRef extRef = keel::path_extension(path);
    NumkitPluginInitFn initFn = nullptr;
    {
        auto &reg = pinnedPluginRegistry();
        keel::LockGuard<keel::Mutex> lock(reg.mutex);
        if (const auto *fnPtr = reg.loadedInitFns.get(normPath)) {
            initFn = *fnPtr;
        } else {
            auto tryOpen = [&](keel::StringRef cand) -> keel::Result<keel::DynLib> {
                return keel::DynLib::open(cand, keel::DynLibFlags::Global);
            };

            auto libRes = tryOpen(path);
            const keel::StringRef dynExt = keel::dynlib_extension();
            const keel::StringRef dynPrefix = keel::dynlib_prefix();
            if (libRes.is_err()) {
                keel::String withExt = path.clone();
                if (extRef != dynExt) withExt.append(dynExt);
                libRes = tryOpen(withExt);
                if (libRes.is_err() && !dynPrefix.empty()) {
                    const keel::StringRef baseRef = keel::path_basename(path);
                    const keel::StringRef dirRef = keel::path_dirname(path);
                    keel::String libLeaf = keel::format("{}{}", dynPrefix, baseRef);
                    keel::String libPrefixed = (dirRef == "." && !path.contains('/') && !path.contains('\\'))
                        ? keel::move(libLeaf)
                        : keel::path_join(dirRef, libLeaf);
                    const keel::StringRef lpExt = keel::path_extension(libPrefixed);
                    if (lpExt != dynExt) libPrefixed.append(dynExt);
                    libRes = tryOpen(libPrefixed);
                }
            }

            if (libRes.is_err()) {
                keel::String msg = keel::format(
                    "loadmodule: failed to load '{}': {}",
                    pathInput,
                    keel::error_message(libRes.error()));
                throw numkit::Error(msg.c_str());
            }

            keel::DynLib lib = keel::move(*libRes);
            auto abiFn = lib.symbol<NumkitPluginAbiVersionFn>("numkit_plugin_abi_version");
            const keel::u32 pluginAbi = abiFn ? abiFn() : 0u;
            if (pluginAbi != NUMKIT_PLUGIN_ABI_VERSION) {
                keel::String msg = keel::format(
                    "loadmodule: library '{}' has incompatible ABI (found v{}, expected v{}; rebuild with 'numkit pkg install')",
                    pathInput, pluginAbi, keel::u32{NUMKIT_PLUGIN_ABI_VERSION});
                throw numkit::Error(msg.c_str());
            }

            initFn = lib.symbol<NumkitPluginInitFn>("numkit_plugin_init");
            if (!initFn) {
                keel::String msg = keel::format(
                    "loadmodule: library '{}' does not export numkit_plugin_init entry point", pathInput);
                throw numkit::Error(msg.c_str());
            }

            // Pin valid plugin shared libraries for the process lifetime so
            // NativePayload / callback vtables inside Values outliving an
            // Engine or shared across Engines can never dangle.
            reg.pinnedHandles.push_back(lib.release());
            reg.loadedInitFns.put(normPath.clone(), initFn);
        }
    }

    keel::StringRef stem = keel::path_stem(path);
    if (stem.starts_with("lib") && stem.size() > 3) {
        stem = stem.substr(3);
    }
    if (stem.starts_with("numkit_") && stem.size() > 7) {
        stem = stem.substr(7);
    } else if (stem.starts_with("numkit-") && stem.size() > 7) {
        stem = stem.substr(7);
    }

    HostPluginContext ctx(impl_->engine, targetNamespace, stem);
    if (!initFn(ctx)) {
        keel::String msg = keel::format("loadmodule: initialization failed for '{}' (ABI mismatch)", pathInput);
        throw numkit::Error(msg.c_str());
    }

    impl_->loadedPaths.insert(keel::move(cacheKey));
    if (targetNamespace.empty()) {
        impl_->loadedPaths.insert(keel::move(normPath));
    }
    return true;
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
            keel::String spManifest = keel::path_join(sp, "manifest.json");
            checkManifest(spManifest, sp);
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
                keel::String subManifest = keel::path_join(subdir, "manifest.json");
                checkManifest(subManifest, subdir);
                checkManifest(subManifest, keel::path_join(subdir, "build"));
                checkManifest(subManifest, keel::path_join(subdir, "build", "Release"));
            }
        }
    }

    {
        auto &reg = pinnedPluginRegistry();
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

bool PluginLoader::tryAutoLoadForFunction(keel::StringRef functionName)
{
    impl_->scanManifests();
    keel::usize firstDot = functionName.find('.');
    if (firstDot != keel::kInvalidIndex) {
        keel::String pkgKey = keel::format("@pkg:{}", functionName.substr(0, firstDot));
        const auto *libPath = impl_->manifestIndex.get(pkgKey);
        if (libPath) {
            try {
                return loadModule(*libPath);
            } catch (...) {
                return false;
            }
        }
        // Fallback: allow a plugin manifest to export a dotted symbol directly
        // (e.g. "dsp.IIRFilter" exported by numkit_signal).
    }

    const auto *libPath = impl_->manifestIndex.get(functionName);
    if (!libPath) {
        return false;
    }

    try {
        return loadModule(*libPath);
    } catch (...) {
        return false;
    }
}

keel::String PluginLoader::moduleProvidingFunction(keel::StringRef functionName)
{
    if (functionName.contains('.')) {
        return {};
    }
    impl_->scanManifests();
    const auto *libPath = impl_->manifestIndex.get(functionName);
    if (!libPath) {
        return {};
    }
    keel::StringRef stem = keel::path_stem(*libPath);
    if (stem.starts_with("lib") && stem.size() > 3) {
        stem = stem.substr(3);
    }
    if (stem.starts_with("numkit_") && stem.size() > 7) {
        stem = stem.substr(7);
    }
    return keel::String::from(stem);
}

keel::String PluginLoader::findPackageLibrary(keel::StringRef pkgNameInput)
{
    impl_->scanManifests();
    keel::StringRef pkg = pkgNameInput;
    if (pkg.starts_with("numkit_")) {
        pkg = pkg.substr(7);
    } else if (pkg.starts_with("numkit-")) {
        pkg = pkg.substr(7);
    }
    keel::String key = keel::format("@pkg:{}", pkg);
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

bool PluginLoader::isLoaded(keel::StringRef path) const
{
    keel::String norm = keel::path_normalize(path);
    return impl_->loadedPaths.contains(norm);
}

keel::Array<keel::String> PluginLoader::loadedModules() const
{
    keel::Array<keel::String> out;
    out.reserve(impl_->loadedPaths.size());
    for (const auto &p : impl_->loadedPaths) {
        out.push_back(p.clone());
    }
    return out;
}

} // namespace numkit
