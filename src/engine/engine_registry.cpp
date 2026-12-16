// modules/numkit/src/engine/engine_registry.cpp
// Function, namespace, callback-builtin, persistent, and symbol-presence registry.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/io.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include "common/user_function.hpp"
#include "engine/code_registry.hpp"
#include "engine/engine_impl.hpp"
#include "engine/environment.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include <numkit/value/error.hpp>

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

void FunctionRegistry::registerCallbackBuiltin(keel::StringRef name, keel::Arc<CallbackBuiltin> cb)
{
    state_.callbackBuiltins.put(keel::String::from(name), keel::move(cb));
    eng_.bumpCallCacheEpoch();
}

CallbackBuiltin *FunctionRegistry::callbackBuiltin(keel::StringRef name) const
{
    const auto *p = state_.callbackBuiltins.get(name);
    return p ? p->get() : nullptr;
}

void FunctionRegistry::setNamespaceMode(NamespaceMode mode) noexcept
{
    state_.namespaceMode = mode;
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
    return state_.externalFuncs.contains(name) || hasUserFunction(name);
}

bool FunctionRegistry::hasUserFunction(keel::StringRef name) const
{
    return state_.scriptLocalUserFuncs.contains(name)
           || state_.userFuncs.contains(name);
}

bool FunctionRegistry::hasExternalFunction(keel::StringRef name) const
{
    if (state_.externalFuncs.contains(name))
        return true;
    if (name.find('.') != keel::kInvalidIndex)
        return eng_.mfiles->findExternal(name, &eng_.session->workspaceEnv()) != nullptr;
    return false;
}

bool FunctionRegistry::hasCallableName(keel::StringRef name) const
{
    return state_.externalFuncs.contains(name)
        || !eng_.mfiles->bareNameSource(name).empty()
        || lookupUserFunctionLocal(name) != nullptr;
}

bool FunctionRegistry::hasDirectExternalFunction(keel::StringRef name) const
{
    return state_.externalFuncs.contains(name);
}

void FunctionRegistry::putUserFunction(keel::String key, keel::Arc<UserFunction> uf)
{
    state_.userFuncs.put(keel::move(key), keel::move(uf));
}

void FunctionRegistry::putScriptLocalUserFunction(keel::String key, keel::Arc<UserFunction> uf)
{
    state_.scriptLocalUserFuncs.put(keel::move(key), keel::move(uf));
}

void FunctionRegistry::clearUserFunctions()
{
    state_.userFuncs.clear();
    clearAllPersistent();
    if (eng_.codeReg)
        eng_.codeReg->clearWorkspace();
    eng_.bumpCallCacheEpoch();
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

keel::Array<keel::String> FunctionRegistry::userFunctionNames(keel::Allocator *alloc) const
{
    keel::Array<keel::String> names(alloc);
    names.reserve(state_.userFuncs.size());
    for (const auto &[k, _] : state_.userFuncs)
        names.push_back(k.clone(alloc));
    return names;
}

} // namespace numkit
