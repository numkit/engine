// modules/numkit/src/engine/engine_search_path.cpp
// Search path (addPath/rmPath), builtin M/class source retention, and
// m-file cache invalidation, stale refresh, and rehash.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/io.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/error.hpp>
#include "common/user_function.hpp"
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "common/code_registry.hpp"
#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"

namespace numkit {

namespace {

[[nodiscard]] bool sameSearchPathEntry(keel::StringRef a, keel::StringRef b) noexcept
{
    if (a == b)
        return true;
    if (keel::fs_native_sep() == '\\') {
        // Native Windows paths (no custom VFS `scheme:` prefix with len >= 2) compare case-insensitively.
        auto hasVfsScheme = [](keel::StringRef s) noexcept {
            const keel::usize c = s.find(':');
            return c != keel::kInvalidIndex && c >= 2u;
        };
        if (!hasVfsScheme(a) && !hasVfsScheme(b))
            return a.equals_ignore_ascii_case(b);
    }
    return false;
}

[[nodiscard]] keel::String canonicalizeResolvedSearchDir(const FsContext::ResolvedPath &rp)
{
    const keel::String fsName = rp.fs->name();
    if (fsName != "native")
        return keel::format("{}:{}", fsName, rp.path);

    keel::String candidate = rp.path.clone();
    if (!keel::path_is_absolute(candidate.as_ref())) {
        const keel::String vfsCwd = rp.fs->cwd();
        if (!vfsCwd.empty()) {
            candidate = keel::path_join(vfsCwd.as_ref(), candidate.as_ref());
        } else if (auto osCwd = keel::fs_current_dir(); osCwd.is_ok()) {
            candidate = keel::path_join(osCwd.value().as_ref(), candidate.as_ref());
        }
    }
    if (auto realRes = keel::fs_realpath(candidate.as_ref()); realRes.is_ok())
        return keel::path_normalize(realRes.value().as_ref());
    return keel::path_normalize(candidate.as_ref());
}

} // namespace

void MFileResolver::addPath(keel::StringRef dir)
{
    if (dir.find(';') != keel::kInvalidIndex) {
        keel::usize start = 0;
        while (start <= dir.size()) {
            keel::usize pos = dir.find(';', start);
            keel::StringRef part = (pos == keel::kInvalidIndex)
                ? dir.substr(start)
                : dir.substr(start, pos - start);
            if (!part.empty()) addPath(part);
            if (pos == keel::kInvalidIndex) break;
            start = pos + 1;
        }
        return;
    }
    if (dir.empty() || dir == "-begin" || dir == "-end" || dir == "-frozen")
        return;
    keel::String effectiveDir = keel::String::from(dir);
    try {
        FsContext::ResolvedPath rp = eng_.session->resolvePath(dir);
        if (rp.fs && rp.fs->exists(rp.path)) {
            keel::String fsName = rp.fs->name();
            effectiveDir = (fsName != "native")
                ? keel::format("{}:{}", fsName, rp.path)
                : rp.path.clone();
        }
    } catch (const keel::Exception &) {
        // Unregistered VFS prefix or invalid path — keep literal `dir` entry.
    }
    // De-dup: ignore if already present.
    for (const auto &p : state_.mPath) {
        if (p == effectiveDir || p == dir) return;
    }
    state_.mFileMissCache.clear();
    state_.mPath.push_back(keel::move(effectiveDir));
    eng_.bumpCallCacheEpoch();
}

void MFileResolver::rmPath(keel::StringRef dir)
{
    if (dir.find(';') != keel::kInvalidIndex) {
        keel::usize start = 0;
        while (start <= dir.size()) {
            keel::usize pos = dir.find(';', start);
            keel::StringRef part = (pos == keel::kInvalidIndex)
                ? dir.substr(start)
                : dir.substr(start, pos - start);
            if (!part.empty()) rmPath(part);
            if (pos == keel::kInvalidIndex) break;
            start = pos + 1;
        }
        return;
    }
    keel::String effectiveDir = keel::String::from(dir);
    try {
        FsContext::ResolvedPath rp = eng_.session->resolvePath(dir);
        if (rp.fs) {
            keel::String fsName = rp.fs->name();
            effectiveDir = (fsName != "native")
                ? keel::format("{}:{}", fsName, rp.path)
                : rp.path.clone();
        }
    } catch (const keel::Exception &) {
        // Unregistered VFS prefix or invalid path — keep literal `dir` entry.
    }
    for (keel::usize i = 0; i < state_.mPath.size(); ++i) {
        if (state_.mPath[i] == dir || state_.mPath[i] == effectiveDir) {
            state_.mFileMissCache.clear();
            state_.mPath.remove_at(i);
            eng_.bumpCallCacheEpoch();
            break;
        }
    }
}

bool MFileResolver::addValidatedDirectory(keel::StringRef dir, SearchPathPos pos, keel::usize *ioFrontIdx)
{
    if (dir.empty())
        return false;
    if (dir.find('*') != keel::kInvalidIndex || dir.find('?') != keel::kInvalidIndex)
        return false;

    FsContext::ResolvedPath rp;
    try {
        rp = eng_.session->resolvePath(dir);
    } catch (const keel::Exception &) {
        return false;
    }
    if (!rp.fs)
        return false;

    keel::Optional<FileStat> st;
    try {
        st = rp.fs->stat(rp.path);
    } catch (const keel::Exception &) {
        return false;
    }
    if (!st || st->kind != FileStat::Kind::Directory)
        return false;

    keel::String effectiveDir = canonicalizeResolvedSearchDir(rp);

    for (keel::usize i = 0u; i < state_.mPath.size(); ++i) {
        if (sameSearchPathEntry(state_.mPath[i].as_ref(), effectiveDir.as_ref())
            || sameSearchPathEntry(state_.mPath[i].as_ref(), dir)) {
            state_.mPath.remove_at(i);
            if (ioFrontIdx != nullptr && i < *ioFrontIdx)
                --(*ioFrontIdx);
            break;
        }
    }

    if (pos == SearchPathPos::Begin) {
        const keel::usize insPos = (ioFrontIdx != nullptr)
            ? keel::min(*ioFrontIdx, state_.mPath.size())
            : 0u;
        state_.mPath.push_back(keel::String{});
        for (keel::usize k = state_.mPath.size() - 1u; k > insPos; --k)
            state_.mPath[k] = keel::move(state_.mPath[k - 1u]);
        state_.mPath[insPos] = keel::move(effectiveDir);
        if (ioFrontIdx != nullptr)
            *ioFrontIdx = insPos + 1u;
    } else {
        state_.mPath.push_back(keel::move(effectiveDir));
    }

    state_.mFileMissCache.clear();
    eng_.bumpCallCacheEpoch();
    return true;
}

bool MFileResolver::rmValidatedDirectory(keel::StringRef dir)
{
    if (dir.empty())
        return false;

    keel::String effectiveDir = keel::String::from(dir);
    try {
        FsContext::ResolvedPath rp = eng_.session->resolvePath(dir);
        if (rp.fs) {
            effectiveDir = canonicalizeResolvedSearchDir(rp);
        }
    } catch (const keel::Exception &) {
        // Unregistered VFS prefix or invalid path — fall back to literal `dir`.
    }

    for (keel::usize i = 0u; i < state_.mPath.size(); ++i) {
        if (sameSearchPathEntry(state_.mPath[i].as_ref(), effectiveDir.as_ref())
            || sameSearchPathEntry(state_.mPath[i].as_ref(), dir)) {
            state_.mFileMissCache.clear();
            state_.mPath.remove_at(i);
            eng_.bumpCallCacheEpoch();
            return true;
        }
    }
    return false;
}

void FunctionRegistry::adoptUserFunction(keel::StringRef name,
                                         UserFunction uf,
                                         bool scriptScope)
{
    clearPersistentForFunc(name);
    auto arc = keel::make_arc<UserFunction>(keel::move(uf));
    if (scriptScope)
        state_.scriptLocalUserFuncs.put(keel::String::from(name), keel::move(arc));
    else
        state_.userFuncs.put(keel::String::from(name), keel::move(arc));
    eng_.bumpCallCacheEpoch();
}

void FunctionRegistry::registerBuiltinMSource(keel::StringRef src)
{
    state_.builtinMSourceTexts.push_back(keel::String::from(src));
    adoptBuiltinMSource(src);
}

// Parse and register one startup m-source: the parse+adopt half of
// registerBuiltinMSource, factored out so reinstallBuiltinSources() can
// replay a retained text without re-appending it to the retention list.
void FunctionRegistry::adoptBuiltinMSource(keel::StringRef src)
{
    Lexer lexer(src);
    Parser parser(lexer.tokenize());
    auto ast = parser.parse();
    // Persistently register one parsed `function` def (mirrors the m-file
    // loader): VM compiled chunk via registerFunctionAs + AST entry in state_.userFuncs.
    auto adopt = [this](const ASTNode *fd) {
        UserFunction func;
        func.name = fd->strValue.clone();
        func.params = fd->paramNames.clone();
        func.returns = fd->returnNames.clone();
        func.body = keel::Arc<const ASTNode>(cloneNode(fd->children[0].get()));
        func.closureEnv = nullptr;
        if (eng_.compiler) {
            try {
                eng_.compiler->registerFunctionAs(func.name, fd);
            } catch (const keel::Exception &) {
                // Non-fatal at adopt time — state_.userFuncs remains populated and
                // VM call sites re-trigger compilation via ensureClassMethodChunk.
            }
        }
        keel::String key = func.name.clone();
        state_.userFuncs.put(keel::move(key), keel::make_arc<UserFunction>(keel::move(func)));
        eng_.bumpCallCacheEpoch();
    };
    if (ast->type == NodeType::FUNCTION_DEF) {
        adopt(ast.get());
    } else {
        for (const auto &c : ast->children)
            if (c && c->type == NodeType::FUNCTION_DEF)
                adopt(c.get());
    }
}

void ClassSystem::registerBuiltinClassSource(keel::StringRef src)
{
    state_.builtinClassSourceTexts.push_back(keel::String::from(src));
    adoptBuiltinClassSource(src);
}

// Parse and register each top-level CLASSDEF_DEF in one startup source —
// the identical registerClassDef call the compiler makes for a classdef
// statement, so direct registration is equivalent to evalSafe minus the
// (codeless) run.
void ClassSystem::adoptBuiltinClassSource(keel::StringRef src)
{
    Lexer lexer(src);
    Parser parser(lexer.tokenize());
    auto ast = parser.parse();
    if (ast->type == NodeType::CLASSDEF_DEF) {
        registerClassDef(ast.get());
    } else {
        for (const auto &c : ast->children)
            if (c && c->type == NodeType::CLASSDEF_DEF)
                registerClassDef(c.get());
    }
}

void FunctionRegistry::evictUserFunction(keel::StringRef name)
{
    state_.userFuncs.remove(name);
    clearPersistentForFunc(name);
    const keel::String subPrefix = keel::format("{}>", name);
    keel::Array<keel::String> staleSubs;
    for (auto [k, v] : state_.userFuncs) {
        keel::unused(v);
        if (k.size() > subPrefix.size() && k.starts_with(subPrefix))
            staleSubs.push_back(k.clone());
    }
    for (const auto &sk : staleSubs) {
        state_.userFuncs.remove(sk);
        clearPersistentForFunc(sk);
    }
    if (eng_.codeReg)
        eng_.codeReg->erase(name);
}

void MFileResolver::rehashMFiles()
{
    // Drop cache entries AND the user-function/compiled mirrors created
    // by resolveMFile. Functions registered by execFunctionDef from
    // top-level scripts are kept — only m-file-loaded ones should go.
    // The compiler stores chunks under the same key resolveMFile used
    // (qualified for +pkg/foo.m, bare for plain foo.m), so erase that exact
    // key — NOT clearCompiledFuncs(), which would also nuke script-defined
    // compiled functions (contradicting the "kept" promise above).
    keel::Array<keel::String> unregisteredClasses;
    for (auto [name, entry] : state_.mFileCache) {
        eng_.funcs->evictUserFunction(name);
        if (eng_.classes->state().classDefs.contains(name)) {
            // A class loaded from `Name.m`: evicting the bare chunk above is not
            // enough — the class machinery (registry, descriptor, `Name>method`
            // chunks, qualified externals) and the bare constructor external all
            // persist and would shadow the edited file. Drop them so the next
            // reference re-reads and re-registers. (mFileCache_ is still
            // populated here, so the ctor-external guard passes.)
            dropFileClassCtorExternal(name);
            eng_.classes->unregisterClassDef(name);
            unregisteredClasses.push_back(name.clone());
        } else if (entry.hasExternal) {
            dropFileClassCtorExternal(name);
        }
    }
    state_.mFileCache.clear();
    state_.mFileMissCache.clear();
    eng_.bumpCallCacheEpoch();

    // An INLINE subclass of a just-unregistered file base survives rehash still
    // holding the old base snapshot (it is not in mFileCache_, so the loop above
    // didn't touch it). File subclasses need no help — they were unregistered
    // too and reload lazily on next use.
    reloadEvictedClassBases(unregisteredClasses);
}

void MFileResolver::refreshStaleMFiles()
{
    state_.mFileMissCache.clear();
    if (state_.mFileCache.empty())
        return;
    keel::Array<keel::String> stale;
    keel::Array<keel::String> evictedClasses;
    for (auto [name, entry] : state_.mFileCache) {
        FsContext::ResolvedPath rp;
        try {
            rp = eng_.session->resolvePath(entry.fullPath);
        } catch (...) {
            stale.push_back(name.clone());
            continue;
        }
        if (!rp.fs || !rp.fs->exists(rp.path)) {
            stale.push_back(name.clone());
            continue;
        }
        auto st = rp.fs->stat(rp.path);
        const bool haveCachedStat = (entry.mtime != 0 || entry.mtimeNs != 0);
        const bool haveCurStat = st.has_value() && (st->mtime != 0 || st->mtimeNs != 0);
        if (haveCachedStat && haveCurStat) {
            const bool sameMtime = (entry.mtimeNs != 0 && st->mtimeNs != 0)
                ? (st->mtimeNs == entry.mtimeNs)
                : (st->mtime == entry.mtime);
            const bool sameSize = (entry.fileSize < 0) || (st->size == entry.fileSize);
            if (!sameMtime || !sameSize)
                stale.push_back(name.clone());
        } else {
            try {
                keel::String content = rp.fs->readFile(rp.path);
                if (entry.sourceCode && content.as_ref() != entry.sourceCode->as_ref())
                    stale.push_back(name.clone());
            } catch (...) {
                stale.push_back(name.clone());
            }
        }
    }
    if (!stale.empty())
        eng_.bumpCallCacheEpoch();
    for (const auto &name : stale) {
        if (const auto *entry = state_.mFileCache.get(name)) {
            const bool hadExternal = entry->hasExternal;
            eng_.funcs->evictUserFunction(name);
            if (eng_.classes->state().classDefs.contains(name)) {
                dropFileClassCtorExternal(name);
                eng_.classes->unregisterClassDef(name);
                evictedClasses.push_back(name.clone());
            } else if (hadExternal) {
                dropFileClassCtorExternal(name);
            }
            state_.mFileCache.remove(name);
        }
    }
    // Without this cascade an inline subclass of an evicted base keeps its
    // stale base snapshot (d9ab393f regression: the manual `rehash` that
    // follows this refresh found nothing left to reload).
    reloadEvictedClassBases(evictedClasses);
}

void MFileResolver::reloadEvictedClassBases(keel::ArrayRef<keel::String> bases)
{
    for (const auto &base : bases) {
        if (eng_.classes->findClass(base))
            continue; // already pulled back in by an earlier base's reload
        bool hasLiveDependent = false;
        for (auto [cn, desc] : eng_.classes->state().classDefs) {
            keel::unused(cn);
            if (keel::find(desc->superclasses.begin(), desc->superclasses.end(), base)
                != desc->superclasses.end()) {
                hasLiveDependent = true;
                break;
            }
        }
        if (hasLiveDependent)
            resolveMFile(base); // reload from the edited file + cascade to subclasses
    }
}

} // namespace numkit
