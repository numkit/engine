// src/engine/func_registry.cpp
// Pure language-agnostic function, namespace, callback-builtin, and persistent registry.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/lang_backend.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/value/error.hpp>
#include <numkit/engine/spi/engine_impl.hpp>
#include <numkit/engine/spi/func_registry.hpp>
#include <numkit/engine/spi/session_context.hpp>

namespace numkit {

FunctionRegistry::FunctionRegistry(EngineImpl &eng) noexcept
    : eng_(eng)
{}

bool FunctionRegistry::registerFunctionImpl(keel::StringRef fullName,
                                            keel::StringRef leafName,
                                            ExternalFunc func,
                                            bool ignoreDuplicate)
{
    if (state_.externalFuncs.contains(fullName)) {
        if (ignoreDuplicate)
            return false;
        auto msg = keel::format("duplicate function registration: {}", fullName);
        throw numkit::Error(msg.c_str());
    }
    state_.externalFuncs.put(keel::String::from(fullName),
                             keel::make_arc<ExternalFunc>(keel::move(func)));
    state_.shortNameIndex.get_or_insert(keel::String::from(leafName),
                                        keel::SmallArray<keel::String, 2>{})
        .push_back(keel::String::from(fullName));
    eng_.bumpCallCacheEpoch();

    const keel::usize dot = fullName.find('.');
    if (dot != keel::kInvalidIndex) {
        keel::StringRef topNs = fullName.substr(0, dot);
        if (state_.namespaceSet.insert(keel::String::from(topNs)))
            state_.namespaceOrder.push_back(keel::String::from(topNs));
    }
    return true;
}

void FunctionRegistry::registerFunction(keel::StringRef name, BuiltinFn fn)
{
    registerFunctionImpl(name, name, ExternalFunc(fn), false);
}

void FunctionRegistry::registerFunction(keel::StringRef ns,
                                        keel::StringRef name,
                                        BuiltinFn fn)
{
    registerDynamicFunction(ns, name, ExternalFunc(fn));
}

void FunctionRegistry::registerFunctionArity(keel::StringRef ns,
                                             keel::StringRef name,
                                             keel::i32 maxOut)
{
    if (maxOut < 0 || name.empty())
        return;
    const keel::String full = ns.empty() ? keel::String::from(name) : keel::format("{}.{}", ns, name);
    if (const auto *arc = state_.externalFuncs.get(full); arc && *arc)
        state_.externalMaxOuts.put(reinterpret_cast<keel::usize>(arc->get()), maxOut);
}

void FunctionRegistry::registerFunctionArity(keel::StringRef name, keel::i32 maxOut)
{
    registerFunctionArity(keel::StringRef{}, name, maxOut);
}

void FunctionRegistry::registerCoreFunction(keel::StringRef ns,
                                            keel::StringRef name,
                                            BuiltinFn fn,
                                            keel::i32 maxOut)
{
    if (ns.empty()) {
        registerFunction(name, fn);
        if (maxOut >= 0) registerFunctionArity(name, maxOut);
        return;
    }
    const keel::String fullName = keel::format("{}.{}", ns, name);
    if (state_.externalFuncs.contains(fullName)) {
        auto msg = keel::format("duplicate function registration: {}", fullName);
        throw numkit::Error(msg.c_str());
    }
    if (state_.externalFuncs.contains(name)) {
        auto msg = keel::format("duplicate function registration: {}", name);
        throw numkit::Error(msg.c_str());
    }
    auto arc = keel::make_arc<ExternalFunc>(ExternalFunc(fn));
    const keel::usize fnKey = reinterpret_cast<keel::usize>(arc.get());
    state_.externalFuncs.put(fullName.clone(), arc);
    state_.externalFuncs.put(keel::String::from(name), keel::move(arc));
    state_.shortNameIndex.get_or_insert(keel::String::from(name),
                                        keel::SmallArray<keel::String, 2>{})
        .push_back(fullName.clone());
    if (maxOut >= 0)
        state_.externalMaxOuts.put(fnKey, maxOut);
    const keel::usize dot = fullName.find('.');
    if (dot != keel::kInvalidIndex) {
        keel::StringRef topNs = fullName.substr(0, dot);
        if (state_.namespaceSet.insert(keel::String::from(topNs)))
            state_.namespaceOrder.push_back(keel::String::from(topNs));
    }
    eng_.bumpCallCacheEpoch();
}

bool FunctionRegistry::registerFunctionIfAbsent(keel::StringRef name, BuiltinFn fn)
{
    return registerFunctionImpl(name, name, ExternalFunc(fn), true);
}

bool FunctionRegistry::registerFunctionIfAbsent(keel::StringRef ns,
                                                keel::StringRef name,
                                                BuiltinFn fn)
{
    return registerDynamicFunctionIfAbsent(ns, name, ExternalFunc(fn));
}

void FunctionRegistry::registerHostCallback(keel::StringRef ns,
                                            keel::StringRef name,
                                            HostCallbackFn fn,
                                            OpaqueFnPtr targetFn,
                                            void *userData)
{
    if (name.empty() || !fn) return;
    ExternalFunc wrapped([fn, targetFn, userData](keel::ArrayRef<Value> args,
                                                  keel::usize nargout,
                                                  keel::MutArrayRef<Value> outs,
                                                  CallContext &ctx) {
        fn(targetFn, userData, args, nargout, outs, ctx);
    });
    if (ns.empty())
        registerDynamicFunction(name, keel::move(wrapped));
    else
        registerDynamicFunction(ns, name, keel::move(wrapped));
}

void FunctionRegistry::registerDynamicFunction(keel::StringRef name, ExternalFunc func)
{
    registerFunctionImpl(name, name, keel::move(func), false);
}

void FunctionRegistry::registerDynamicFunction(keel::StringRef ns,
                                               keel::StringRef name,
                                               ExternalFunc func)
{
    if (ns.empty()) {
        registerFunctionImpl(name, name, keel::move(func), false);
    } else {
        keel::String full = keel::format("{}.{}", ns, name);
        registerFunctionImpl(full, name, keel::move(func), false);
    }
}

bool FunctionRegistry::registerDynamicFunctionIfAbsent(keel::StringRef name, ExternalFunc func)
{
    return registerFunctionImpl(name, name, keel::move(func), true);
}

bool FunctionRegistry::registerDynamicFunctionIfAbsent(keel::StringRef ns,
                                                       keel::StringRef name,
                                                       ExternalFunc func)
{
    if (ns.empty())
        return registerFunctionImpl(name, name, keel::move(func), true);
    keel::String full = keel::format("{}.{}", ns, name);
    return registerFunctionImpl(full, name, keel::move(func), true);
}

void FunctionRegistry::removeExternalFunction(keel::StringRef name)
{
    state_.externalFuncs.remove(name);
    eng_.bumpCallCacheEpoch();
}

void FunctionRegistry::registerAotModule(const sys::AotModuleView &view,
                                         keel::StringRef prefixNs,
                                         bool fromPlugin)
{
    const keel::StringRef effName = !prefixNs.empty() ? prefixNs : view.name;
    if (effName.empty())
        return;
    sys::AotModuleDef def = sys::AotModuleDef::fromView(view, eng_.mr);
    def.name = keel::String::from(effName, eng_.mr);
    def.isPlugin = fromPlugin;
    if (!prefixNs.empty()) {
        def.isIsolated = true;
        for (auto &fn : def.funcs)
            fn.scope = ExportScope::NamespaceOnly;
    } else {
        def.isIsolated = fromPlugin
            && (state_.namespaceMode == NamespaceMode::Isolated
                || state_.isolatedPluginNamespaces.contains(def.name.as_ref()));
    }
    for (auto &existing : state_.aotModules) {
        if (existing.name == def.name) {
            existing = keel::move(def);
            return;
        }
    }
    state_.aotModules.push_back(keel::move(def));
}

void FunctionRegistry::setNamespaceMode(NamespaceMode mode) noexcept
{
    state_.namespaceMode = mode;
    for (auto &m : state_.aotModules) {
        if (m.isPlugin) {
            m.isIsolated = (mode == NamespaceMode::Isolated)
                || state_.isolatedPluginNamespaces.contains(m.name.as_ref());
        }
    }
    eng_.bumpCallCacheEpoch();
}

void FunctionRegistry::markPluginNamespace(keel::StringRef ns, bool isolated)
{
    if (ns.empty()) return;
    const keel::usize dot = ns.find('.');
    keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
    state_.pluginNamespaces.insert(keel::String::from(topNs));
    if (isolated)
        state_.isolatedPluginNamespaces.insert(keel::String::from(topNs));
    eng_.bumpCallCacheEpoch();
}

bool FunctionRegistry::isPluginNamespace(keel::StringRef ns) const
{
    const keel::usize dot = ns.find('.');
    keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
    return state_.pluginNamespaces.contains(topNs);
}

bool FunctionRegistry::isIsolatedPluginNamespace(keel::StringRef ns) const
{
    const keel::usize dot = ns.find('.');
    keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
    return state_.isolatedPluginNamespaces.contains(topNs);
}

keel::String FunctionRegistry::formatUndefinedFunctionError(keel::StringRef name,
                                                            keel::StringRef baseMsg) const
{
    if (name.find('.') != keel::kInvalidIndex)
        return keel::String::from(baseMsg);

    if (state_.namespaceMode == NamespaceMode::Isolated) {
        keel::String modName;
        if (const auto *vec = state_.shortNameIndex.get(name)) {
            for (const auto &full : *vec) {
                const keel::usize dot = full.find('.');
                if (dot != keel::kInvalidIndex) {
                    keel::StringRef topNs = full.substr(0, dot);
                    if (state_.pluginNamespaces.contains(topNs)) {
                        modName.assign(topNs);
                        break;
                    }
                }
            }
        }
        if (modName.empty())
            modName = eng_.session->pluginLoader().moduleProvidingFunction(name);
        if (!modName.empty()) {
            return keel::format(
                "{} (isolated namespace mode: '{}' is in module '{}' — use '{}.{}(...)' or 'import {}.*')",
                baseMsg, name, modName, modName, name, modName);
        }
    } else {
        if (const auto *vec = state_.shortNameIndex.get(name)) {
            for (const auto &full : *vec) {
                const keel::usize dot = full.find('.');
                if (dot != keel::kInvalidIndex) {
                    keel::StringRef topNs = full.substr(0, dot);
                    if (state_.isolatedPluginNamespaces.contains(topNs)) {
                        return keel::format(
                            "{} ('{}' is loaded in isolated namespace '{}' — use '{}.{}(...)' or 'import {}.*')",
                            baseMsg, name, topNs, topNs, name, topNs);
                    }
                }
            }
        }
    }
    return keel::String::from(baseMsg);
}

bool FunctionRegistry::hasFunction(keel::StringRef name) const
{
    if (state_.externalFuncs.contains(name))
        return true;
    for (const auto &b : eng_.languageBackends) {
        if (b && b->hasCallable(name))
            return true;
    }
    return false;
}

bool FunctionRegistry::hasExternalFunction(keel::StringRef name) const
{
    if (state_.externalFuncs.contains(name))
        return true;
    if (name.find('.') != keel::kInvalidIndex) {
        for (const auto &b : eng_.languageBackends) {
            if (b && b->findExternal(name, &eng_.session->workspaceEnv()) != nullptr)
                return true;
        }
    }
    return false;
}

bool FunctionRegistry::hasDirectExternalFunction(keel::StringRef name) const
{
    return state_.externalFuncs.contains(name);
}

const keel::Arc<keel::HashMap<keel::String, Value>> &
FunctionRegistry::persistentBucketPtr(keel::StringRef funcName)
{
    if (auto *existing = state_.persistentStore.get(funcName)) {
        if (!*existing)
            *existing = keel::make_arc<keel::HashMap<keel::String, Value>>();
        return *existing;
    }
    auto res = state_.persistentStore.try_insert(
        keel::String::from(funcName),
        keel::make_arc<keel::HashMap<keel::String, Value>>());
    return *res.value;
}

keel::HashMap<keel::String, Value> &FunctionRegistry::persistentBucket(keel::StringRef funcName)
{
    return *persistentBucketPtr(funcName);
}

void FunctionRegistry::clearPersistentForFunc(keel::StringRef funcName)
{
    if (auto *bp = state_.persistentStore.get(funcName); bp && *bp)
        (*bp)->clear();
    const keel::String prefix = keel::format("{}>", funcName);
    for (auto [key, bucket] : state_.persistentStore) {
        if (bucket && key.starts_with(prefix))
            bucket->clear();
    }
}

void FunctionRegistry::clearAllPersistent()
{
    for (auto [k, b] : state_.persistentStore)
        if (b)
            b->clear();
}

keel::Array<keel::String> FunctionRegistry::externalFunctionNames(keel::Allocator *alloc) const
{
    keel::Array<keel::String> names(alloc);
    names.reserve(state_.externalFuncs.size());
    for (const auto &[k, _] : state_.externalFuncs)
        names.push_back(k.clone(alloc));
    return names;
}

} // namespace numkit
