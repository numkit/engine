// modules/numkit/src/engine/engine_registry.cpp
// Function/plugin/variable/output registration and symbol-presence predicates.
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
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"

namespace numkit {

void Engine::registerFunction(keel::StringRef ns,
                              keel::StringRef name,
                              BuiltinFn fn)
{
    registerDynamicFunction(ns, name, ExternalFunc(fn));
}

void Engine::registerFunctionArity(keel::StringRef ns,
                                   keel::StringRef name,
                                   keel::i32 maxOut)
{
    if (maxOut < 0 || name.empty())
        return;
    const keel::String full = ns.empty() ? keel::String::from(name) : keel::format("{}.{}", ns, name);
    if (const auto *arc = funcReg_->externalFuncs.get(full); arc && *arc)
        funcReg_->externalMaxOuts.put(reinterpret_cast<keel::usize>(arc->get()), maxOut);
}

void Engine::registerFunctionArity(keel::StringRef name, keel::i32 maxOut)
{
    registerFunctionArity(keel::StringRef{}, name, maxOut);
}

bool Engine::registerFunctionIfAbsent(keel::StringRef ns,
                                      keel::StringRef name,
                                      BuiltinFn fn)
{
    return registerDynamicFunctionIfAbsent(ns, name, ExternalFunc(fn));
}

void Engine::registerHostCallback(keel::StringRef ns,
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
    if (ns.empty()) {
        registerDynamicFunction(name, keel::move(wrapped));
    } else {
        registerDynamicFunction(ns, name, keel::move(wrapped));
    }
}

void Engine::registerDynamicFunction(keel::StringRef ns,
                                     keel::StringRef name,
                                     ExternalFunc func)
{
    if (ns.empty()) {
        registerFunctionImpl_(name, name, keel::move(func), false);
    } else {
        keel::String full = keel::format("{}.{}", ns, name);
        registerFunctionImpl_(full, name, keel::move(func), false);
    }
}

bool Engine::registerDynamicFunctionIfAbsent(keel::StringRef ns,
                                             keel::StringRef name,
                                             ExternalFunc func)
{
    if (ns.empty()) {
        return registerFunctionImpl_(name, name, keel::move(func), true);
    }
    keel::String full = keel::format("{}.{}", ns, name);
    return registerFunctionImpl_(full, name, keel::move(func), true);
}

void Engine::markPluginNamespace(keel::StringRef ns, bool isolated)
{
    if (ns.empty()) return;
    const keel::usize dot = ns.find('.');
    keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
    funcReg_->pluginNamespaces.insert(keel::String::from(topNs));
    if (isolated) {
        funcReg_->isolatedPluginNamespaces.insert(keel::String::from(topNs));
    }
    bumpCallCacheEpoch();
}

bool Engine::isPluginNamespace(keel::StringRef ns) const
{
    const keel::usize dot = ns.find('.');
    keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
    return funcReg_->pluginNamespaces.contains(topNs);
}

bool Engine::isIsolatedPluginNamespace(keel::StringRef ns) const
{
    const keel::usize dot = ns.find('.');
    keel::StringRef topNs = (dot != keel::kInvalidIndex) ? ns.substr(0, dot) : ns;
    return funcReg_->isolatedPluginNamespaces.contains(topNs);
}

keel::String Engine::formatUndefinedFunctionError(keel::StringRef name,
                                                  keel::StringRef baseMsg) const
{
    if (name.find('.') != keel::kInvalidIndex)
        return keel::String::from(baseMsg);

    if (funcReg_->namespaceMode == NamespaceMode::Isolated) {
        keel::String modName;
        if (const auto *vec = funcReg_->shortNameIndex.get(name)) {
            for (const auto &full : *vec) {
                const keel::usize dot = full.find('.');
                if (dot != keel::kInvalidIndex) {
                    keel::StringRef topNs = full.substr(0, dot);
                    if (funcReg_->pluginNamespaces.contains(topNs)) {
                        modName.assign(topNs);
                        break;
                    }
                }
            }
        }
        if (modName.empty()) {
            modName = pluginLoader_->moduleProvidingFunction(name);
        }
        if (!modName.empty()) {
            return keel::format(
                "{} (isolated namespace mode: '{}' is in module '{}' — use '{}.{}(...)' or 'import {}.*')",
                baseMsg, name, modName, modName, name, modName);
        }
    } else {
        if (const auto *vec = funcReg_->shortNameIndex.get(name)) {
            for (const auto &full : *vec) {
                const keel::usize dot = full.find('.');
                if (dot != keel::kInvalidIndex) {
                    keel::StringRef topNs = full.substr(0, dot);
                    if (funcReg_->isolatedPluginNamespaces.contains(topNs)) {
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

PluginLoader &Engine::pluginLoader()
{
    return *pluginLoader_;
}

const PluginLoader &Engine::pluginLoader() const
{
    return *pluginLoader_;
}

void Engine::registerVarDeclCommand(keel::StringRef cmdName, PluginContext::VarDeclExtractor fn)
{
    session_->varDeclCommands.put(keel::String::from(cmdName), keel::move(fn));
}

bool Engine::isVarDeclCommand(keel::StringRef cmdName) const
{
    if (session_->varDeclCommands.contains(cmdName))
        return true;
    return pluginLoader_->isVarDeclCommand(cmdName);
}

void Engine::extractVarDeclCommandNames(keel::StringRef cmdName,
                                        keel::ArrayRef<keel::StringRef> args,
                                        keel::Array<keel::String> &outNames) const
{
    const auto *fn = session_->varDeclCommands.get(cmdName);
    if (!fn) {
        if (pluginLoader_->isVarDeclCommand(cmdName))
            keel::discard(pluginLoader_->tryAutoLoadForFunction(cmdName));
        fn = session_->varDeclCommands.get(cmdName);
    }
    if (fn && *fn)
        (*fn)(args, outNames);
}

void Engine::setVariable(keel::StringRef name, Value val)
{
    workspaceEnv_->set(name, keel::move(val));
}

Value *Engine::getVariable(keel::StringRef name)
{
    // Environment::get already routes a name the base workspace declared global
    // to globalsEnv_ (its isGlobal delegation), and resolves everything else
    // against local storage then the constants parent. That single call is the
    // whole gate: a function's `global G; G=5` lives in globalsEnv_ but the base
    // never declared G global, so workspaceEnv_->get("G") never consults
    // globalsEnv_ — no leak into the base who/exist/IDE-viewer view. Base
    // membership is the single set workspaceEnv_->globals_, populated by every
    // top-level `global X` (e.g. Engine::runOneChunk's updateTopLevelGlobals).
    // See FrameIntrospectionEdgesTest.GlobalInsideEvalinBase.
    return workspaceEnv_->get(name);
}

void Engine::setOutputFunc(OutputFunc f)
{
    outputFunc_ = keel::move(f);
}

Engine::OutputFunc Engine::swapOutputFunc(OutputFunc f)
{
    OutputFunc old = keel::move(outputFunc_);
    outputFunc_ = keel::move(f);
    return old;
}

void Engine::setMaxRecursionDepth(keel::i32 d)
{
    maxRecursionDepth_ = (d > 0) ? d : 1;
}

void Engine::outputText(keel::StringRef s)
{
    if (outputFunc_) {
        outputFunc_(s);
    } else {
        keel::stdout_write(s);
        keel::stdout_flush();
    }
}

bool Engine::hasFunction(keel::StringRef name) const
{
    return funcReg_->externalFuncs.contains(name) || hasUserFunction(name);
}

bool Engine::hasUserFunction(keel::StringRef name) const
{
    return funcReg_->scriptLocalUserFuncs.contains(name)
           || funcReg_->userFuncs.contains(name);
}

bool Engine::hasExternalFunction(keel::StringRef name) const
{
    if (funcReg_->externalFuncs.contains(name))
        return true;
    if (name.find('.') != keel::kInvalidIndex) {
        return findExternal(name, workspaceEnv_.get()) != nullptr;
    }
    return false;
}

bool Engine::hasCallableName(keel::StringRef name) const
{
    return funcReg_->externalFuncs.contains(name)
        || !bareNameSource(name).empty()
        || lookupUserFunctionLocal(name) != nullptr;
}

} // namespace numkit
