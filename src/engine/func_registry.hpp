// src/engine/func_registry.hpp
//
// Function, namespace, callback-builtin, user-function, and persistent store
// registry owned by EngineImpl.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/memory.h>
#include <keel/small_array.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/sys/plugin.hpp>

namespace numkit {

enum class NamespaceMode;
struct CallbackBuiltin;
struct EngineImpl;
struct UserFunction;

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
    keel::HashMap<keel::String, keel::Arc<CallbackBuiltin>> callbackBuiltins;
    keel::HashMap<keel::String, keel::Arc<UserFunction>> userFuncs;
    keel::HashMap<keel::String, keel::Arc<UserFunction>> scriptLocalUserFuncs;
    keel::Array<keel::HashMap<keel::String, keel::Arc<UserFunction>>> savedScriptLocalUserFuncs;
    keel::HashMap<keel::String, keel::Arc<keel::HashMap<keel::String, Value>>> persistentStore;
    keel::Array<keel::String> builtinMSourceTexts;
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
    bool registerFunctionIfAbsent(keel::StringRef name, BuiltinFn fn);
    bool registerFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, BuiltinFn fn);
    void registerHostCallback(keel::StringRef ns, keel::StringRef name,
                              HostCallbackFn fn, OpaqueFnPtr targetFn, void *userData);

    void registerDynamicFunction(keel::StringRef name, ExternalFunc func);
    void registerDynamicFunction(keel::StringRef ns, keel::StringRef name, ExternalFunc func);
    bool registerDynamicFunctionIfAbsent(keel::StringRef name, ExternalFunc func);
    bool registerDynamicFunctionIfAbsent(keel::StringRef ns, keel::StringRef name, ExternalFunc func);

    void registerCallbackBuiltin(keel::StringRef name, keel::Arc<CallbackBuiltin> cb);
    CallbackBuiltin *callbackBuiltin(keel::StringRef name) const;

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
    bool hasUserFunction(keel::StringRef name) const;
    bool hasExternalFunction(keel::StringRef name) const;
    bool hasCallableName(keel::StringRef name) const;
    bool hasDirectExternalFunction(keel::StringRef name) const;

    void putUserFunction(keel::String key, keel::Arc<UserFunction> uf);
    void putScriptLocalUserFunction(keel::String key, keel::Arc<UserFunction> uf);
    void adoptUserFunction(keel::StringRef name, UserFunction uf, bool scriptScope = false);
    void evictUserFunction(keel::StringRef name);
    void clearUserFunctions();
    bool inScriptScope() const noexcept { return !state_.savedScriptLocalUserFuncs.empty(); }

    const UserFunction *lookupUserFunctionLocal(keel::StringRef name) const;
    keel::Arc<UserFunction> lookupUserFunctionLocalArc(keel::StringRef name) const;

    const keel::Arc<keel::HashMap<keel::String, Value>> &persistentBucketPtr(keel::StringRef funcName);
    keel::HashMap<keel::String, Value> &persistentBucket(keel::StringRef funcName);
    void clearPersistentForFunc(keel::StringRef funcName);
    void clearAllPersistent();

    void registerBuiltinMSource(keel::StringRef src);
    void adoptBuiltinMSource(keel::StringRef src);

    keel::Array<keel::String> externalFunctionNames(keel::Allocator *alloc = nullptr) const;
    keel::Array<keel::String> userFunctionNames(keel::Allocator *alloc = nullptr) const;

private:
    EngineImpl &eng_;
    FunctionRegistryState state_;
};

} // namespace numkit
