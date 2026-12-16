// modules/numkit/src/engine/engine_search_path.cpp
// Search path (addPath/rmPath), builtin M/class source retention, and
// m-file cache invalidation, stale refresh, and rehash.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/io.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/lexer.hpp>
#include <numkit/engine/parser.hpp>
#include <numkit/value/error.hpp>
#include "compiler/compiler.hpp"
#include "engine/code_registry.hpp"
#include "engine/engine_internal.hpp"

namespace numkit {

void Engine::addPath(keel::StringRef dir)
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
        ResolvedPath rp = fsCtx_.resolvePath(dir);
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
    for (const auto &p : mFileReg_->mPath) {
        if (p == effectiveDir || p == dir) return;
    }
    mFileReg_->mFileMissCache.clear();
    mFileReg_->mPath.push_back(keel::move(effectiveDir));
    bumpCallCacheEpoch();
}

void Engine::rmPath(keel::StringRef dir)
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
        ResolvedPath rp = fsCtx_.resolvePath(dir);
        if (rp.fs) {
            keel::String fsName = rp.fs->name();
            effectiveDir = (fsName != "native")
                ? keel::format("{}:{}", fsName, rp.path)
                : rp.path.clone();
        }
    } catch (const keel::Exception &) {
        // Unregistered VFS prefix or invalid path — keep literal `dir` entry.
    }
    for (keel::usize i = 0; i < mFileReg_->mPath.size(); ++i) {
        if (mFileReg_->mPath[i] == dir || mFileReg_->mPath[i] == effectiveDir) {
            mFileReg_->mFileMissCache.clear();
            mFileReg_->mPath.remove_at(i);
            bumpCallCacheEpoch();
            break;
        }
    }
}

void Engine::adoptUserFunction(keel::StringRef name,
                                UserFunction uf,
                                bool scriptScope)
{
    clearPersistentForFunc(name);
    auto arc = keel::make_arc<UserFunction>(keel::move(uf));
    if (scriptScope)
        funcReg_->scriptLocalUserFuncs.put(keel::String::from(name), keel::move(arc));
    else
        funcReg_->userFuncs.put(keel::String::from(name), keel::move(arc));
    bumpCallCacheEpoch();
}

void Engine::registerBuiltinMSource(keel::StringRef src)
{
    funcReg_->builtinMSourceTexts.push_back(keel::String::from(src));
    adoptBuiltinMSource_(src);
}

// Parse and register one startup m-source: the parse+adopt half of
// registerBuiltinMSource, factored out so reinstallBuiltinSources() can
// replay a retained text without re-appending it to the retention list.
void Engine::adoptBuiltinMSource_(keel::StringRef src)
{
    Lexer lexer(src);
    Parser parser(lexer.tokenize());
    auto ast = parser.parse();
    // Persistently register one parsed `function` def (mirrors the m-file
    // loader): VM compiled chunk via registerFunctionAs + AST entry in funcReg_->userFuncs.
    auto adopt = [this](const ASTNode *fd) {
        UserFunction func;
        func.name = fd->strValue.clone();
        func.params = fd->paramNames.clone();
        func.returns = fd->returnNames.clone();
        func.body = keel::Arc<const ASTNode>(cloneNode(fd->children[0].get()));
        func.closureEnv = nullptr;
        if (compiler_) {
            try {
                compiler_->registerFunctionAs(func.name, fd);
            } catch (const keel::Exception &) {
                // Non-fatal at adopt time — funcReg_->userFuncs remains populated and
                // VM call sites re-trigger compilation via ensureClassMethodChunk.
            }
        }
        keel::String key = func.name.clone();
        funcReg_->userFuncs.put(keel::move(key), keel::make_arc<UserFunction>(keel::move(func)));
        bumpCallCacheEpoch();
    };
    if (ast->type == NodeType::FUNCTION_DEF) {
        adopt(ast.get());
    } else {
        for (const auto &c : ast->children)
            if (c && c->type == NodeType::FUNCTION_DEF)
                adopt(c.get());
    }
}

void Engine::registerBuiltinClassSource(keel::StringRef src)
{
    classReg_->builtinClassSourceTexts.push_back(keel::String::from(src));
    adoptBuiltinClassSource_(src);
}

// Parse and register each top-level CLASSDEF_DEF in one startup source —
// the identical registerClassDef call the compiler makes for a classdef
// statement, so direct registration is equivalent to evalSafe minus the
// (codeless) run.
void Engine::adoptBuiltinClassSource_(keel::StringRef src)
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

// The reference engine reloads cleared functions/classes from disk on the next call;
// engine-startup registrations have no disk backing, so after
// clearUserFunctions()/clearClassDefs() wipe them, re-register from the
// retained texts. Parser/registry work only — no VM run — safe to call
// from inside the `clear` external mid-chunk.
void Engine::reinstallBuiltinSources()
{
    for (const auto &src : funcReg_->builtinMSourceTexts)
        adoptBuiltinMSource_(src);
    for (const auto &src : classReg_->builtinClassSourceTexts)
        adoptBuiltinClassSource_(src);
}

void Engine::evictUserFunction_(keel::StringRef name)
{
    funcReg_->userFuncs.remove(name);
    clearPersistentForFunc(name);
    const keel::String subPrefix = keel::format("{}>", name);
    keel::Array<keel::String> staleSubs;
    for (auto [k, v] : funcReg_->userFuncs) {
        keel::unused(v);
        if (k.size() > subPrefix.size() && k.starts_with(subPrefix))
            staleSubs.push_back(k.clone());
    }
    for (const auto &sk : staleSubs) {
        funcReg_->userFuncs.remove(sk);
        clearPersistentForFunc(sk);
    }
    if (codeReg_)
        codeReg_->erase(name);
}

void Engine::rehashMFiles()
{
    // Drop cache entries AND the user-function/compiled mirrors created
    // by resolveMFile_. Functions registered by execFunctionDef from
    // top-level scripts are kept — only m-file-loaded ones should go.
    // The compiler stores chunks under the same key resolveMFile_ used
    // (qualified for +pkg/foo.m, bare for plain foo.m), so erase that exact
    // key — NOT clearCompiledFuncs(), which would also nuke script-defined
    // compiled functions (contradicting the "kept" promise above).
    keel::Array<keel::String> unregisteredClasses;
    for (auto [name, entry] : mFileReg_->mFileCache) {
        evictUserFunction_(name);
        if (classReg_->classDefs.contains(name)) {
            // A class loaded from `Name.m`: evicting the bare chunk above is not
            // enough — the class machinery (registry, descriptor, `Name>method`
            // chunks, qualified externals) and the bare constructor external all
            // persist and would shadow the edited file. Drop them so the next
            // reference re-reads and re-registers. (mFileCache_ is still
            // populated here, so the ctor-external guard passes.)
            dropFileClassCtorExternal_(name);
            unregisterClassDef(name);
            unregisteredClasses.push_back(name.clone());
        } else if (entry.hasExternal) {
            dropFileClassCtorExternal_(name);
        }
    }
    mFileReg_->mFileCache.clear();
    mFileReg_->mFileMissCache.clear();
    bumpCallCacheEpoch();

    // An INLINE subclass of a just-unregistered file base survives rehash still
    // holding the old base snapshot (it is not in mFileCache_, so the loop above
    // didn't touch it). File subclasses need no help — they were unregistered
    // too and reload lazily on next use.
    reloadEvictedClassBases_(unregisteredClasses);
}

void Engine::refreshStaleMFiles()
{
    mFileReg_->mFileMissCache.clear();
    if (mFileReg_->mFileCache.empty())
        return;
    keel::Array<keel::String> stale;
    keel::Array<keel::String> evictedClasses;
    for (auto [name, entry] : mFileReg_->mFileCache) {
        ResolvedPath rp;
        try {
            rp = resolvePath(entry.fullPath);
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
        bumpCallCacheEpoch();
    for (const auto &name : stale) {
        if (const auto *entry = mFileReg_->mFileCache.get(name)) {
            const bool hadExternal = entry->hasExternal;
            evictUserFunction_(name);
            if (classReg_->classDefs.contains(name)) {
                dropFileClassCtorExternal_(name);
                unregisterClassDef(name);
                evictedClasses.push_back(name.clone());
            } else if (hadExternal) {
                dropFileClassCtorExternal_(name);
            }
            mFileReg_->mFileCache.remove(name);
        }
    }
    // Without this cascade an inline subclass of an evicted base keeps its
    // stale base snapshot (d9ab393f regression: the manual `rehash` that
    // follows this refresh found nothing left to reload).
    reloadEvictedClassBases_(evictedClasses);
}

void Engine::reloadEvictedClassBases_(keel::ArrayRef<keel::String> bases)
{
    for (const auto &base : bases) {
        if (findClass(base))
            continue; // already pulled back in by an earlier base's reload
        bool hasLiveDependent = false;
        for (auto [cn, desc] : classReg_->classDefs) {
            keel::unused(cn);
            if (keel::find(desc->superclasses.begin(), desc->superclasses.end(), base)
                != desc->superclasses.end()) {
                hasLiveDependent = true;
                break;
            }
        }
        if (hasLiveDependent)
            resolveMFile_(base); // reload from the edited file + cascade to subclasses
    }
}

} // namespace numkit
