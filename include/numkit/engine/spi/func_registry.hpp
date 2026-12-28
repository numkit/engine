// src/engine/func_registry.hpp
//
// Pure language-agnostic function, namespace, callback-builtin, and
// persistent store registry owned by EngineImpl.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/memory.h>
#include <keel/small_array.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/sys/aot_module.hpp>
#include <numkit/sys/plugin.hpp>

namespace numkit {

enum class NamespaceMode;
struct EngineImpl;

struct FunctionRegistryState
{
    keel::HashMap<keel::String, keel::Arc<ExternalFunc>> externalFuncs;
    keel::HashMap<keel::usize, keel::i32> externalMaxOuts;
    keel::HashMap<keel::String, keel::SmallArray<keel::String, 2>> shortNameIndex;
    keel::Array<keel::String> namespaceOrder;
    keel::HashSet<keel::String> namespaceSet;
    keel::HashSet<keel::String> pluginNamespaces;
    keel::HashSet<keel::String> isolatedPluginNamespaces;
    NamespaceMode namespaceMode{};
    keel::Array<sys::AotModuleDef> aotModules;
    keel::HashMap<keel::String, keel::Arc<keel::HashMap<keel::String, Value>>> persistentStore;
};

class FunctionRegistry
{
public:
    explicit FunctionRegistry(EngineImpl &eng) noexcept;

    FunctionRegistryState &state() noexcept { return state_; }
    const FunctionRegistryState &state() const noexcept { return state_; }

    bool registerFunctionImpl(keel::StringRef fullName, keel::StringRef leafName,
                              ExternalFunc func, bool ignoreDuplicate = false);
    void registerFunction(keel::StringRef name, BuiltinFn fn);
    void registerFunction(keel::StringRef ns, keel::StringRef name, BuiltinFn fn);
    void registerFunctionArity(keel::StringRef ns, keel::StringRef name, keel::i32 maxOut);
    void registerFunctionArity(keel::StringRef name, keel::i32 maxOut);
    void registerCoreFunction(keel::StringRef ns, keel::StringRef name, BuiltinFn fn, keel::i32 maxOut = -1);
    bool registerFunctionIfAbsent(keel::StringRef name, BuiltinFn fn);
    bool registerFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, BuiltinFn fn);
    void registerHostCallback(keel::StringRef ns, keel::StringRef name,
                              HostCallbackFn fn, OpaqueFnPtr targetFn, void *userData);
    void registerAotModule(const sys::AotModuleView &view, keel::StringRef prefixNs = "",
                           bool fromPlugin = false);
    [[nodiscard]] keel::ArrayRef<sys::AotModuleDef> aotModules() const noexcept
    {
        return state_.aotModules.as_ref();
    }

    void registerDynamicFunction(keel::StringRef name, ExternalFunc func);
    void registerDynamicFunction(keel::StringRef ns, keel::StringRef name, ExternalFunc func);
    bool registerDynamicFunctionIfAbsent(keel::StringRef name, ExternalFunc func);
    bool registerDynamicFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, ExternalFunc func);
    void removeExternalFunction(keel::StringRef name);

    void setNamespaceMode(NamespaceMode mode) noexcept;
    NamespaceMode namespaceMode() const noexcept { return state_.namespaceMode; }
    void markPluginNamespace(keel::StringRef topNs, bool isolated = false);
    bool isPluginNamespace(keel::StringRef topNs) const;
    bool isIsolatedPluginNamespace(keel::StringRef topNs) const;
    keel::String formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const;
    const keel::Array<keel::String> &namespaces() const noexcept { return state_.namespaceOrder; }
    const keel::HashMap<keel::String, keel::SmallArray<keel::String, 2>> &shortNameIndex() const noexcept
    {
        return state_.shortNameIndex;
    }

    bool hasFunction(keel::StringRef name) const;
    bool hasExternalFunction(keel::StringRef name) const;
    bool hasDirectExternalFunction(keel::StringRef name) const;

    const keel::Arc<keel::HashMap<keel::String, Value>> &persistentBucketPtr(keel::StringRef funcName);
    keel::HashMap<keel::String, Value> &persistentBucket(keel::StringRef funcName);
    void clearPersistentForFunc(keel::StringRef funcName);
    void clearAllPersistent();

    keel::Array<keel::String> externalFunctionNames(keel::Allocator *alloc = nullptr) const;

private:
    EngineImpl &eng_;
    FunctionRegistryState state_;
};

} // namespace numkit
