// modules/numkit/src/engine/engine_resolve.cpp
// Engine symbol & import resolution: namespace lookups and callable/handle resolution.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "engine/code_registry.hpp"
#include "engine/engine_impl.hpp"
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"

namespace numkit {

// Internal helper: walk active imports across env->parent chain plus the
// engine's workspace fallback, calling `tryQualified(qualified)` for each
// candidate. Returns true the first time the callback returns true.
//
// Resolution rules (mirrors namespace_design.md §4):
//   * `import a.b.*`     -> tries "a.b.<name>" first, then "deep" candidates
//                           via funcReg_->shortNameIndex: any registered fullname that
//                           starts with "a.b." and ends with ".<name>". This
//                           lets `import signal.*` find `signal.transforms.fft`
//                           when calling bare `fft()` — sub-namespaces are
//                           transparent for wildcard imports.
//   * `import a.b.<name>` -> tries "a.b.<name>" (when last path segment matches)
//   * `import a.b as x`   -> when `name` starts with "x.", rewrites to
//                            "a.b.<rest>" and tries that; otherwise skipped.
template <class ShortNameIndex, class Fn>
static bool walkImportCandidates_(keel::StringRef name,
                                   const Environment *env,
                                   const Environment *workspaceEnv,
                                   const ShortNameIndex &shortNameIndex,
                                   Fn &&tryQualified)
{
    auto buildPrefix = [](const keel::Array<keel::String> &path) {
        keel::String s;
        s.reserve(64);
        for (const auto &p : path) {
            if (!s.empty()) s.push_back('.');
            s.append(p);
        }
        return s;
    };

    // Visit every import visible from `env`, child-most env first and
    // newest-first within an env (the same shadowing order the walk
    // below uses), until `fn` returns true. Returns whether `fn` did.
    // The workspace fallback ensures function local envs that parent
    // at constantsEnv (not workspaceEnv) still see top-level imports.
    auto eachVisibleImport = [&](auto &&fn) -> bool {
        for (const Environment *cur = env; cur != nullptr;
             cur = cur->parentForImports()) {
            const auto &imps = cur->activeImports();
            for (keel::usize i = imps.size(); i > 0; --i)
                if (fn(imps[i - 1]))
                    return true;
        }
        if (workspaceEnv && env != workspaceEnv) {
            const auto &imps = workspaceEnv->activeImports();
            for (keel::usize i = imps.size(); i > 0; --i)
                if (fn(imps[i - 1]))
                    return true;
        }
        return false;
    };

    // Chained aliases (`import ns as t1; import t1.sub as t2`): the
    // candidate built from one alias may still start with another
    // alias's name. Rewrite its head through the visible imports (one
    // shadowing-order match per hop) until a fixed point; the hop cap
    // guards cyclic imports (`import a as b; import b as a`)
    // (bugs/closed/core/import-alias-chain.md).
    auto resolveAliasHeads = [&](keel::String s) -> keel::String {
        for (keel::i32 hop = 0; hop < 8; ++hop) {
            keel::String next = s.clone();
            eachVisibleImport([&](const Import &imp) {
                if (imp.alias.empty())
                    return false;
                if (next.size() > imp.alias.size() + 1
                    && next.starts_with(imp.alias)
                    && next[imp.alias.size()] == '.') {
                    keel::String r = buildPrefix(imp.path);
                    r.push_back('.');
                    r.append(next.substr(imp.alias.size() + 1));
                    if (r != next) // self-alias counts as settled
                        next = keel::move(r);
                    return true;
                }
                return false;
            });
            if (next == s)
                break; // fixed point: no head matched (or settled)
            s = keel::move(next);
        }
        return s;
    };

    auto runOne = [&](const Environment *cur) -> bool {
        // Walk imports newest-first: in `import a.*; import b.*;` the
        // second import shadows the first when both contain the same
        // leaf. activeImports() pushes append-only, so iterate in
        // reverse order.
        const auto &imps = cur->activeImports();
        for (keel::usize i = imps.size(); i > 0; --i) {
            const auto &imp = imps[i - 1];
            if (imp.path.empty()) continue;
            if (imp.wildcard) {
                keel::String prefix = buildPrefix(imp.path);
                keel::String direct = keel::format("{}.{}", prefix, name);
                if (tryQualified(direct.as_ref()))
                    return true;
                // Deep scan: any registered "a.b.SUB.<name>" (or deeper)
                // also matches `import a.b.*`.
                keel::String dottedPrefix = keel::format("{}.", prefix);
                keel::String dottedSuffix = keel::format(".{}", name);
                if (const auto *vec = shortNameIndex.get(name)) {
                    for (const auto &full : *vec) {
                        if (full == direct) continue;            // already tried
                        if (full.size() <= dottedPrefix.size())  continue;
                        if (!full.starts_with(dottedPrefix))     continue;
                        if (!full.ends_with(dottedSuffix))       continue;
                        if (tryQualified(full.as_ref()))
                            return true;
                    }
                }
            } else if (!imp.alias.empty()) {
                // Alias import (`import a.b as alias`): rewrite a name
                // that begins with "alias." to "a.b.<rest>" and try the
                // registered qualified form. Bare names (no dot in
                // `name`) and names whose prefix doesn't match the
                // alias fall through.
                if (name.size() > imp.alias.size() + 1
                    && name.starts_with(imp.alias)
                    && name[imp.alias.size()] == '.') {
                    keel::String candidate = buildPrefix(imp.path);
                    candidate.push_back('.');
                    candidate.append(name.substr(imp.alias.size() + 1));
                    candidate = resolveAliasHeads(keel::move(candidate));
                    if (tryQualified(candidate.as_ref()))
                        return true;
                }
            } else if (imp.path.back() == name) {
                keel::String cand = buildPrefix(imp.path);
                if (tryQualified(cand.as_ref()))
                    return true;
            } else if (name.size() > imp.path.back().size() + 1
                       && name.starts_with(imp.path.back())
                       && name[imp.path.back().size()] == '.') {
                keel::String cand = buildPrefix(imp.path);
                cand.push_back('.');
                cand.append(name.substr(imp.path.back().size() + 1));
                if (tryQualified(cand.as_ref()))
                    return true;
            }
        }
        return false;
    };

    for (const Environment *cur = env; cur != nullptr;
         cur = cur->parentForImports()) {
        if (runOne(cur)) return true;
    }
    // Top-level imports always cascade into function calls. Detached user
    // function scopes parent localEnv at constantsEnv (not workspaceEnv), so
    // the parent-walk above doesn't reach workspaceEnv — this fallback ensures
    // workspace imports remain visible. VM frame.env parents at workspaceEnv
    // directly, so this re-visits an env we already walked (harmless).
    if (workspaceEnv && env != workspaceEnv) {
        if (runOne(workspaceEnv)) return true;
    }
    return false;
}

const ExternalFunc *MFileResolver::findExternal(keel::StringRef name,
                                                const Environment *env) const
{
    auto &fstate = eng_.funcs->state();
    auto getExt = [&](keel::StringRef key) -> const ExternalFunc * {
        if (const auto *e = fstate.externalFuncs.get(key))
            return e->get();
        return nullptr;
    };

    // 1. Direct hit — covers core, promotions, and already-qualified names.
    if (const ExternalFunc *direct = getExt(name))
        return direct;

    // 2. Walk active imports across env->parent -> workspaceEnv fallback.
    //    The workspace fallback is a pragmatic relaxation so that REPL /
    //    test code with imports at the top can flatten
    //    those names inside nested function bodies too.
    const ExternalFunc *hit = nullptr;
    walkImportCandidates_(name, env, &eng_.session->workspaceEnv(), fstate.shortNameIndex,
        [&](keel::StringRef qualified) {
            if (const ExternalFunc *q = getExt(qualified)) {
                hit = q;
                return true;
            }
            if (eng_.session->pluginLoader().tryAutoLoadForFunction(qualified)) {
                if (const ExternalFunc *q2 = getExt(qualified)) {
                    hit = q2;
                    return true;
                }
            }
            return false;
        });
    if (hit) return hit;

    auto allowBareFromFull = [&](keel::StringRef full) -> bool {
        const keel::usize dot = full.find('.');
        if (dot == keel::kInvalidIndex) return true;
        keel::StringRef topNs = full.substr(0, dot);
        if (fstate.isolatedPluginNamespaces.contains(topNs))
            return false;
        if (fstate.namespaceMode == NamespaceMode::Isolated
            && fstate.pluginNamespaces.contains(topNs))
            return false;
        return true;
    };

    // 3. Bare-name fallback (Standard mode; core-only in Isolated mode):
    //    shortNameIndex maps leaf names to full qualified names.
    //    For the rare leaf-name collision across namespaces, pick by namespace
    //    registration order (namespaceOrder), which is deterministic.
    const bool isQualified = (name.find('.') != keel::kInvalidIndex);
    if (!isQualified) {
        if (const auto *vec = fstate.shortNameIndex.get(name); vec && !vec->empty()) {
            // Fast path: unique leaf name (99%+ of cases) — one lookup.
            if (vec->size() == 1) {
                if (allowBareFromFull((*vec)[0])) {
                    if (const ExternalFunc *f = getExt((*vec)[0]))
                        return f;
                }
            } else {
                // Collision: multiple namespaces have this leaf name.
                // Pick the one whose top-level namespace registered first.
                auto rankOf = [&](keel::StringRef full) {
                    const keel::usize dot = full.find('.');
                    keel::StringRef topNs = (dot != keel::kInvalidIndex)
                                                ? full.substr(0, dot)
                                                : full;
                    for (keel::usize i = 0; i < fstate.namespaceOrder.size(); ++i)
                        if (fstate.namespaceOrder[i] == topNs)
                            return keel::as<keel::i32>(i);
                    return keel::as<keel::i32>(fstate.namespaceOrder.size());
                };
                const keel::String *best = nullptr;
                keel::i32 bestRank = keel::Limits<keel::i32>::kMax;
                for (const auto &full : *vec) {
                    if (!allowBareFromFull(full))
                        continue;
                    keel::i32 r = rankOf(full);
                    if (r < bestRank) {
                        bestRank = r;
                        best = &full;
                    }
                }
                if (best) {
                    if (const ExternalFunc *f = getExt(*best))
                        return f;
                }
            }
        }
    }

    // 4. Plugin / modular toolbox autoload fallback:
    //    If the function is provided by an installed plugin module in the manifest
    //    that has not been loaded yet, try to load it now on-demand.
    //    In Isolated mode, only qualified names (with '.') auto-load here;
    //    imported names were already handled in Step 2.
    if (isQualified || fstate.namespaceMode == NamespaceMode::Standard) {
        if (eng_.session->pluginLoader().tryAutoLoadForFunction(name)) {
            if (const ExternalFunc *f = getExt(name))
                return f;
            if (!isQualified) {
                if (const auto *vec2 = fstate.shortNameIndex.get(name)) {
                    for (const auto &full : *vec2) {
                        if (!allowBareFromFull(full))
                            continue;
                        if (const ExternalFunc *f = getExt(full))
                            return f;
                    }
                }
            }
        }
    }

    return nullptr;
}

keel::String MFileResolver::bareNameSource(keel::StringRef name) const
{
    if (name.find('.') != keel::kInvalidIndex)
        return {};
    const auto &fstate = eng_.funcs->state();
    const auto *vec = fstate.shortNameIndex.get(name);
    if (!vec || vec->empty())
        return {};

    auto allowBareFromFull = [&](keel::StringRef full) -> bool {
        const keel::usize dot = full.find('.');
        if (dot == keel::kInvalidIndex) return true;
        keel::StringRef topNs = full.substr(0, dot);
        if (fstate.isolatedPluginNamespaces.contains(topNs))
            return false;
        if (fstate.namespaceMode == NamespaceMode::Isolated
            && fstate.pluginNamespaces.contains(topNs))
            return false;
        return true;
    };

    // Unique leaf: return directly if allowed.
    if (vec->size() == 1) {
        return allowBareFromFull((*vec)[0]) ? (*vec)[0].clone() : keel::String{};
    }
    // Collision: same ranking as findExternal step 3.
    auto rankOf = [&](keel::StringRef full) {
        const keel::usize dot = full.find('.');
        keel::StringRef topNs = (dot != keel::kInvalidIndex)
                                    ? full.substr(0, dot)
                                    : full;
        for (keel::usize i = 0; i < fstate.namespaceOrder.size(); ++i)
            if (fstate.namespaceOrder[i] == topNs)
                return keel::as<keel::i32>(i);
        return keel::as<keel::i32>(fstate.namespaceOrder.size());
    };
    const keel::String *best = nullptr;
    keel::i32 bestRank = keel::Limits<keel::i32>::kMax;
    for (const auto &full : *vec) {
        if (!allowBareFromFull(full))
            continue;
        keel::i32 r = rankOf(full);
        if (r < bestRank) {
            bestRank = r;
            best = &full;
        }
    }
    return best ? best->clone() : keel::String{};
}

bool MFileResolver::isKnownLeafName(keel::StringRef name) const
{
    return findExternal(name, &eng_.session->workspaceEnv()) != nullptr;
}

bool EngineAccess::importTargetExists(Engine &e, const Import &imp)
{
    return engineImpl(e).mfiles->importTargetExists(imp);
}

bool MFileResolver::importTargetExists(const Import &imp) const
{
    if (imp.path.empty()) return false;
    keel::String full;
    for (keel::usize i = 0; i < imp.path.size(); ++i) {
        if (i > 0) full.push_back('.');
        full.append(imp.path[i]);
    }
    eng_.session->pluginLoader().tryAutoLoadForFunction(keel::format("{}.", imp.path[0]));
    if (!imp.wildcard)
        eng_.session->pluginLoader().tryAutoLoadForFunction(full.as_ref());

    const auto &fstate = eng_.funcs->state();
    const auto &cstate = eng_.classes->state();
    const keel::String subPrefix = keel::format("{}.", full);
    auto hasNsPrefix = [&]() -> bool {
        if (eng_.funcs->isPluginNamespace(full.as_ref())) return true;
        for (const auto &ns : eng_.funcs->namespaces()) {
            if (ns == full || ns.starts_with(subPrefix)) return true;
        }
        for (const auto &[k, _] : fstate.externalFuncs) {
            if (k == full || k.starts_with(subPrefix)) return true;
        }
        for (const auto &[k, _] : cstate.classes) {
            if (k == full || k.starts_with(subPrefix)) return true;
        }
        for (const auto &[k, _] : cstate.classDefs) {
            if (k == full || k.starts_with(subPrefix)) return true;
        }
        for (const auto &[k, _] : fstate.userFuncs) {
            if (k == full || k.starts_with(subPrefix)) return true;
        }
        return false;
    };
    if (hasNsPrefix()) return true;

    if (!imp.wildcard) {
        if (findExternal(full.as_ref(), nullptr) != nullptr) return true;
        if (eng_.classes->findClass(full.as_ref()) != nullptr) return true;
        if (eng_.funcs->lookupUserFunctionLocal(full.as_ref()) != nullptr) return true;
        // importTargetExists may be called via const introspection; resolveMFile needs mutable.
        if (const_cast<MFileResolver *>(this)->resolveMFile(full.as_ref()) != nullptr) return true;
    }

    keel::String pkgRel;
    for (keel::usize i = 0; i < imp.path.size(); ++i) {
        if (i > 0) pkgRel.push_back('/');
        pkgRel.push_back('+');
        pkgRel.append(imp.path[i]);
    }
    auto checkRootForPkg = [&](keel::StringRef root) -> bool {
        if (root.empty()) return false;
        const keel::String dir = keel::format("{}/{}", root, pkgRel);
        if (keel::fs_is_dir(dir.as_ref())) return true;
        if (!imp.wildcard && imp.path.size() >= 2u) {
            keel::String parentRel;
            for (keel::usize i = 0; i + 1u < imp.path.size(); ++i) {
                if (i > 0) parentRel.push_back('/');
                parentRel.push_back('+');
                parentRel.append(imp.path[i]);
            }
            const keel::StringRef leaf = imp.path.back();
            if (keel::fs_is_file(keel::format("{}/{}/{}.m", root, parentRel, leaf))
                || keel::fs_is_dir(keel::format("{}/{}/@{}", root, parentRel, leaf)))
                return true;
        }
        return false;
    };
    if (checkRootForPkg(eng_.session->fsContext().cwd().as_ref())) return true;
    for (const auto &p : state_.mPath) {
        if (checkRootForPkg(p.as_ref())) return true;
    }
    return false;
}

keel::Arc<UserFunction> FunctionRegistry::lookupUserFunctionLocalArc(keel::StringRef name) const
{
    if (const auto *f = state_.scriptLocalUserFuncs.get(name))
        return *f;
    if (const auto *f = state_.userFuncs.get(name))
        return *f;
    return nullptr;
}

const UserFunction *FunctionRegistry::lookupUserFunctionLocal(keel::StringRef name) const
{
    if (const auto *f = state_.scriptLocalUserFuncs.get(name))
        return f->get();
    if (const auto *f = state_.userFuncs.get(name))
        return f->get();
    return nullptr;
}

keel::Arc<UserFunction> MFileResolver::lookupUserFunctionArc(keel::StringRef name,
                                                             const Environment *env)
{
    if (const UserFunction *uf = lookupUserFunction(name, env))
        return eng_.funcs->lookupUserFunctionLocalArc(uf->name);
    return nullptr;
}

ResolvedCallable EvalDriver::resolveCallable(
    keel::StringRef name,
    const Environment *env,
    const keel::HashMap<keel::String, keel::String> *fileSubfuncs)
{
    if (fileSubfuncs) {
        if (const keel::String *q = fileSubfuncs->get(name)) {
            if (const UserFunction *sf = eng_.funcs->lookupUserFunctionLocal(*q))
                return {ResolvedCallable::Kind::UserFunc, sf, nullptr, nullptr};
        }
    }
    if (const UserFunction *uf = eng_.mfiles->lookupUserFunction(name, env))
        return {ResolvedCallable::Kind::UserFunc, uf, nullptr, nullptr};
    if (const ExternalFunc *ext = eng_.mfiles->findExternal(name, env))
        return {ResolvedCallable::Kind::External, nullptr, ext, nullptr};
    if (const BuiltinClass *cls = eng_.classes->findClass(name); cls && cls->construct)
        return {ResolvedCallable::Kind::ClassCtor, nullptr, nullptr, cls};
    return {};
}

ResolvedHandle EvalDriver::resolveFuncHandle(
    keel::StringRef name,
    const Environment *env,
    const keel::HashMap<keel::String, keel::String> *fileSubfuncs,
    bool includeCompiled)
{
    if (fileSubfuncs) {
        if (const keel::String *q = fileSubfuncs->get(name)) {
            if (const UserFunction *sf = eng_.funcs->lookupUserFunctionLocal(*q))
                return {ResolvedHandle::Kind::UserFunc, nullptr, sf, nullptr, nullptr};
        }
    }
    if (env) {
        if (const keel::StringRef sub = env->findFileSubfunc(name); !sub.empty()) {
            if (const UserFunction *sf = eng_.funcs->lookupUserFunctionLocal(sub))
                return {ResolvedHandle::Kind::UserFunc, nullptr, sf, nullptr, nullptr};
        }
    }
    if (includeCompiled && eng_.codeReg) {
        if (const BytecodeChunk *fc = eng_.codeReg->find(name))
            return {ResolvedHandle::Kind::CompiledChunk, fc, nullptr, nullptr, nullptr};
    }
    if (const UserFunction *uf = eng_.funcs->lookupUserFunctionLocal(name))
        return {ResolvedHandle::Kind::UserFunc, nullptr, uf, nullptr, nullptr};
    if (const ExternalFunc *ext = eng_.mfiles->findExternal(name, env))
        return {ResolvedHandle::Kind::External, nullptr, nullptr, ext, nullptr};
    if (const UserFunction *uf = eng_.mfiles->lookupUserFunction(name, env))
        return {ResolvedHandle::Kind::UserFunc, nullptr, uf, nullptr, nullptr};
    // Re-check externals in case lookupUserFunction lazy-loaded a classdef or script .m file.
    if (const ExternalFunc *ext = eng_.mfiles->findExternal(name, env))
        return {ResolvedHandle::Kind::External, nullptr, nullptr, ext, nullptr};
    if (const BuiltinClass *cls = eng_.classes->findClass(name); cls && cls->construct)
        return {ResolvedHandle::Kind::ClassCtor, nullptr, nullptr, nullptr, cls};
    return {};
}

const UserFunction *MFileResolver::lookupUserFunction(keel::StringRef name,
                                                      const Environment *env)
{
    if (env) {
        if (const keel::StringRef sub = env->findFileSubfunc(name); !sub.empty()) {
            if (auto *f = eng_.funcs->lookupUserFunctionLocal(sub))
                return f;
        }
    }
    if (name.find('.') == keel::kInvalidIndex) {
        if (auto *pf = resolvePrivateMFile(name))
            return pf;
    }
    if (auto *f = eng_.funcs->lookupUserFunctionLocal(name))
        return f;
    // Direct path: parse-and-load <name>.m (or +pkg/.../<leaf>.m for a
    // dotted name) from the search path.
    if (auto *f = resolveMFile(name))
        return f;
    if (auto *af = resolveAtFolderClass(name))
        return af;

    // Dotted `ClassName.staticMember` / `pkg.ClassName.staticMember`: loading
    // the class prefix registers its static methods and Constant properties as
    // qualified externals, which findExternal() picks up on the next check.
    if (const keel::usize lastDot = name.rfind('.'); lastDot != keel::kInvalidIndex && lastDot > 0) {
        keel::StringRef clsPrefix = name.substr(0, lastDot);
        if (!eng_.classes->findClass(clsPrefix))
            resolveMFile(clsPrefix);
    }

    // No scope to walk imports from — nothing more to try.
    if (!env)
        return nullptr;
    // Bare names walk wildcard / single-symbol / alias imports below.
    // Dotted names only benefit from alias rewriting (`x.foo` -> `a.b.foo`
    // when `import a.b as x` is active); the wildcard / single-symbol
    // branches in walkImportCandidates_ no-op for dotted names.

    // Walk imports across env->parent -> workspaceEnv fallback. Each
    // successful resolveMFile caches the entry under its full
    // qualified key, so subsequent calls hit userFuncs directly.
    const UserFunction *hit = nullptr;
    walkImportCandidates_(name, env, &eng_.session->workspaceEnv(), eng_.funcs->state().shortNameIndex,
        [&](keel::StringRef qualified) {
            if (auto *f = eng_.funcs->lookupUserFunctionLocal(qualified)) {
                hit = f;
                return true;
            }
            if (auto *f = resolveMFile(qualified)) {
                hit = f;
                return true;
            }
            return false;
        });
    return hit;
}

} // namespace numkit
