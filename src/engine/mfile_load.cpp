// modules/numkit/src/engine/engine_mfile_load.cpp
// On-demand .m-file loading, caching, classdef/script/function dispatch,
// and file-private subfunction registration.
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
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/error.hpp>
#include "common/user_function.hpp"
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "common/code_registry.hpp"
#include "engine/engine_impl.hpp"
#include "common/environment.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"

namespace numkit {

static keel::usize findLastPathSep(keel::StringRef s) noexcept
{
    for (keel::usize i = s.size(); i > 0; --i) {
        if (s[i - 1] == '/' || s[i - 1] == '\\')
            return i - 1;
    }
    return keel::kInvalidIndex;
}

const UserFunction *MFileResolver::resolveMFile(keel::StringRef name)
{
    // Negative-lookup fast path: avoid walking searchDirs and hitting OS
    // filesystem stat/exists on every builtin call inside a hot loop.
    const keel::String *curDir = eng_.session->currentScriptDir();
    keel::StringRef curDirRef = curDir ? curDir->as_ref() : keel::StringRef{};
    keel::String missKey = !curDirRef.empty()
                               ? keel::format("{}\n{}", curDirRef, name)
                               : keel::String::from(name);
    if (state_.mFileMissCache.contains(missKey))
        return nullptr;

    // Build search-path list: script-dir first (if any), then current working
    // folder (pwd), then mPath. The reference engine always resolves the
    // current working folder ahead of entries on the search path.
    keel::String actualCwd = eng_.session->fsContext().cwd().clone();
    if (actualCwd.empty()) {
        if (auto *nfs = eng_.session->findVirtualFS("native"))
            actualCwd = nfs->cwd();
    }
    keel::Array<keel::StringRef> searchDirs;
    searchDirs.reserve(state_.mPath.size() + 2);
    if (!curDirRef.empty())
        searchDirs.push_back(curDirRef);
    if (!actualCwd.empty() && actualCwd.as_ref() != curDirRef)
        searchDirs.push_back(actualCwd.as_ref());
    for (const auto &p : state_.mPath)
        searchDirs.push_back(p.as_ref());

    // Decompose dotted name. "pkg.sub.foo" -> +pkg/+sub/foo.m. The leaf
    // (last segment) is the function name and what we cache under; the
    // earlier segments become +<seg>/ directory components per
    // the reference engine's package-folder convention.
    keel::String leafName = keel::String::from(name);
    keel::String nsPrefix;            // "+pkg/+sub/" form, empty for unqualified
    {
        keel::usize dot = name.find('.');
        if (dot != keel::kInvalidIndex) {
            keel::StringRef tail = name;
            while ((dot = tail.find('.')) != keel::kInvalidIndex) {
                nsPrefix.push_back('+');
                nsPrefix.append(tail.substr(0, dot));
                nsPrefix.push_back('/');
                tail = tail.substr(dot + 1);
            }
            leafName.assign(tail);
        }
    }

    for (keel::StringRef dir : searchDirs) {
        keel::String userPath = keel::String::from(dir);
        if (!userPath.empty() && userPath.back() != '/' && userPath.back() != '\\')
            userPath.push_back('/');
        userPath.append(nsPrefix);
        userPath.append(leafName);
        userPath.append(".m");

        FsContext::ResolvedPath rp;
        try {
            rp = eng_.session->resolvePath(userPath);
        } catch (const keel::Exception &) {
            continue;
        }
        if (!rp.fs || !rp.fs->exists(rp.path))
            continue;
        const keel::String canonPath = rp.fs->canonicalPath(rp.path.as_ref());
        keel::StringRef rpPath = canonPath.as_ref();
        keel::String rpFsName = rp.fs->name();
        {
            keel::String wantFile = keel::format("{}.m", leafName);
            const keel::usize slashPos = findLastPathSep(rpPath);
            keel::StringRef parentDir = (slashPos == keel::kInvalidIndex)
                                            ? keel::StringRef(".")
                                            : rpPath.substr(0, slashPos);
            auto entries = rp.fs->listDir(parentDir);
            if (!entries.empty()) {
                bool exactFound = false;
                for (const auto &ent : entries) {
                    if (ent.name.as_ref() == wantFile) {
                        exactFound = true;
                        break;
                    }
                }
                if (!exactFound)
                    continue;
            }
        }

        const keel::String cachePath = (rpFsName != "native")
            ? keel::format("{}:{}", rpFsName, rpPath)
            : keel::String::from(rpPath);

        // Cache hit? Validate via mtime; re-parse if stale.
        if (const auto *ce = state_.mFileCache.get(name);
            ce && (ce->fullPath == cachePath || ce->fullPath == userPath)) {
            auto st = rp.fs->stat(rp.path);
            const bool haveCachedStat = (ce->mtime != 0 || ce->mtimeNs != 0);
            const bool haveCurStat = st.has_value() && (st->mtime != 0 || st->mtimeNs != 0);
            if (haveCachedStat && haveCurStat) {
                const bool sameMtime = (ce->mtimeNs != 0 && st->mtimeNs != 0)
                    ? (st->mtimeNs == ce->mtimeNs)
                    : (st->mtime == ce->mtime);
                const bool sameSize = (ce->fileSize < 0) || (st->size == ce->fileSize);
                if (sameMtime && sameSize) {
                    if (auto *uf = eng_.funcs->lookupUserFunctionLocal(name))
                        return uf;
                    if (ce->hasExternal && eng_.funcs->hasDirectExternalFunction(name))
                        return nullptr;
                }
            }
            // Stale or no mtime — drop and re-parse.
            const bool hadExternal = ce->hasExternal;
            if (hadExternal)
                dropFileClassCtorExternal(name);
            state_.mFileCache.remove(name);
            eng_.funcs->evictUserFunction(name);
            eng_.bumpCallCacheEpoch();
        }

        // Read + parse + extract FUNCTION_DEF. The file EXISTS (checked above),
        // so a read/lex/parse failure is a real error in the matched m-file —
        // surface it (with the path) instead of silently skipping to the next
        // search dir, which would mask a syntax error as "undefined function".
        // The reference engine likewise reports the first path-matched file's error.
        auto loadError = [&](const keel::Exception &e) -> Error {
            return Error(keel::format("error loading '{}': {}", userPath, e.what()),
                         0, 0, "", "", "numkit:mfile:loadError");
        };
        keel::String content;
        try {
            content = rp.fs->readFile(rp.path);
        } catch (const keel::Exception &e) {
            throw loadError(e);
        }

        Lexer lexer(content);
        keel::Array<Token> tokens;
        try {
            tokens = lexer.tokenize();
        } catch (const keel::Exception &e) {
            throw loadError(e);
        }
        Parser parser(keel::move(tokens));
        ASTNodePtr ast;
        try {
            ast = parser.parse();
        } catch (const keel::Exception &e) {
            throw loadError(e);
        }
        if (!ast) continue;

        // First top-level FUNCTION_DEF whose name matches the leaf. The
        // function-def name inside a +pkg/foo.m file is "foo" — the
        // package qualification lives in the path, not the source.
        const ASTNode *funcDef = nullptr;
        if (ast->type == NodeType::BLOCK) {
            for (const auto &c : ast->children) {
                if (c && c->type == NodeType::FUNCTION_DEF && c->strValue == leafName) {
                    funcDef = c.get();
                    break;
                }
            }
            if (!funcDef && !ast->children.empty() && ast->children[0]
                && ast->children[0]->type == NodeType::FUNCTION_DEF) {
                funcDef = ast->children[0].get();
            }
        } else if (ast->type == NodeType::FUNCTION_DEF) {
            funcDef = ast.get();
        }

        // classdef file `Name.m`: register the class and a constructor
        // external under `name` so this very call resolves (subsequent calls
        // hit findClass directly). Mirrors the FUNCTION_DEF path's caching.
        // Provenance (dir extracted exactly like the run() builtin does
        // it — root-level files keep "/", separator-less paths keep "")
        // backs mfilename() inside the loaded code: file functions report
        // this file, classdef methods report the class file, and sibling
        // lookups keep working transitively through function calls.
        keel::String scriptDir;
        {
            const keel::usize slash = findLastPathSep(rpPath);
            if (slash == 0)
                scriptDir.push_back(rpPath[0]);
            else if (slash != keel::kInvalidIndex)
                scriptDir.assign(rpPath.substr(0, slash));
        }

        if (!funcDef) {
            const ASTNode *classDef = nullptr;
            if (ast->type == NodeType::BLOCK) {
                for (const auto &c : ast->children)
                    if (c && c->type == NodeType::CLASSDEF_DEF && c->strValue == leafName) {
                        classDef = c.get();
                        break;
                    }
            } else if (ast->type == NodeType::CLASSDEF_DEF && ast->strValue == leafName) {
                classDef = ast.get();
            }
            if (classDef) {
                // Register under the QUALIFIED lookup name so a `+pkg/Name.m`
                // class is identified as `pkg.Name` (class()/isa()/registry keys)
                // — the source node carries only the leaf. The ctor external and
                // mFileCache_ key below already use the qualified `name`, so all
                // three now agree (clear/rehash evict cleanly).
                eng_.classes->registerClassDefFrom(classDef, name, rpFsName, scriptDir, rpPath);
                keel::String cn = keel::String::from(name);
                eng_.funcs->registerDynamicFunction(name, [cn = keel::move(cn)](keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                                            CallContext &ctx) {
                    const BuiltinClass *c = ctx.engine->findClass(cn);
                    if (!c || !c->construct) {
                        auto msg = keel::format("classdef '{}' has no constructor", cn);
                        throw numkit::Error(msg.c_str());
                    }
                    outs[0] = engineImpl(coreEngine(ctx)).classes->constructChecked(c, args, ctx);
                });
                MFileCacheEntry ce;
                ce.fullPath = cachePath.clone();
                if (auto st = rp.fs->stat(rp.path)) {
                    ce.mtime = st->mtime;
                    ce.mtimeNs = st->mtimeNs;
                    ce.fileSize = st->size;
                }
                ce.sourceCode = keel::make_arc<const keel::String>(keel::move(content));
                ce.hasExternal = true;
                state_.mFileCache.put(keel::String::from(name), keel::move(ce));
                eng_.bumpCallCacheEpoch();
                return nullptr; // class + ctor-external resolve the call
            }
            if (!eng_.funcs->hasExternalFunction(name) && !findExternal(name, nullptr)) {
                keel::String scriptName = leafName.clone();
                keel::String fsName = keel::String::from(rpFsName);
                keel::String sDir = scriptDir.clone();
                keel::String sPath = keel::String::from(rpPath);
                auto srcPtr = keel::make_arc<const keel::String>(keel::move(content));
                eng_.funcs->registerDynamicFunction(name, [scriptName = keel::move(scriptName),
                                        fsName = keel::move(fsName),
                                        sDir = keel::move(sDir),
                                        sPath = keel::move(sPath),
                                        srcPtr](
                                           keel::ArrayRef<Value> args, keel::usize nargout,
                                           keel::MutArrayRef<Value> outs, CallContext &ctx) {
                    if (!args.empty() || nargout > 0)
                        throw Error(keel::format("Attempt to execute SCRIPT {} as a function.", scriptName),
                                    0, 0, scriptName, "", "numkit:script:CalledAsFunction");
                    auto keepSrc = srcPtr;
                    const keel::String keepFs = fsName.clone();
                    const keel::String keepDir = sDir.clone();
                    const keel::String keepPath = sPath.clone();
                    Environment *scope = ctx.env ? ctx.env : &coreEngine(ctx).workspaceEnv();
                    coreEngine(ctx).pushScriptOrigin(keepFs, keepDir, keepPath);
                    try {
                        coreEngine(ctx).eval(*keepSrc, scope);
                    } catch (...) {
                        coreEngine(ctx).popScriptOrigin();
                        throw;
                    }
                    coreEngine(ctx).popScriptOrigin();
                    if (!outs.empty()) {
                        const Value *ansVal = scope->getLocal("ans");
                        outs[0] = (ansVal && !ansVal->isUnset() && !ansVal->isDeleted())
                                      ? *ansVal
                                      : Value();
                    }
                });
                MFileCacheEntry ce;
                ce.fullPath = cachePath.clone();
                if (auto st = rp.fs->stat(rp.path)) {
                    ce.mtime = st->mtime;
                    ce.mtimeNs = st->mtimeNs;
                    ce.fileSize = st->size;
                }
                ce.sourceCode = srcPtr;
                ce.hasExternal = true;
                ce.isScript = true;
                ce.scriptLeafName = leafName.clone();
                ce.originFs = keel::String::from(rpFsName);
                ce.originDir = scriptDir.clone();
                ce.originFile = keel::String::from(rpPath);
                state_.mFileCache.put(keel::String::from(name), keel::move(ce));
                eng_.bumpCallCacheEpoch();
                return nullptr;
            }
            continue;
        }

        // Build UserFunction from parsed FUNCTION_DEF. We
        // store under the QUALIFIED key (`name`) so multiple packages
        // can host functions with the same leaf without colliding.
        UserFunction func;
        func.name = keel::String::from(name);
        // Collect file-private local (sub)functions up front so BOTH the main
        // function and every subfunction resolve bare subfunction calls and
        // `@sub` handles to their file-qualified `"main>sub"` keys without
        // colliding across files or polluting the global function namespace.
        keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs;
        keel::Array<const ASTNode *> subFuncDefs;
        if (ast->type == NodeType::BLOCK) {
            for (const auto &c : ast->children) {
                if (!c || c->type != NodeType::FUNCTION_DEF || c.get() == funcDef)
                    continue;
                const keel::String &ln = c->strValue;
                if (ln.empty() || ln == name || ln == leafName || c->children.empty())
                    continue;
                if (!fileSubfuncs)
                    fileSubfuncs = keel::make_arc<keel::HashMap<keel::String, keel::String>>();
                if (fileSubfuncs->contains(ln))
                    continue;
                fileSubfuncs->put(ln.clone(), keel::format("{}>{}", name, ln));
                subFuncDefs.push_back(c.get());
            }
        }
        // If the main function header name differs from the file name, allow
        // self-calls using the header name inside the file too.
        if (!funcDef->strValue.empty() && funcDef->strValue != name) {
            if (!fileSubfuncs)
                fileSubfuncs = keel::make_arc<keel::HashMap<keel::String, keel::String>>();
            if (!fileSubfuncs->contains(funcDef->strValue))
                fileSubfuncs->put(funcDef->strValue.clone(), keel::String::from(name));
        }

        func.params = funcDef->paramNames.clone();
        func.returns = funcDef->returnNames.clone();
        func.body = keel::Arc<const ASTNode>(cloneNode(funcDef->children[0].get()));
        func.closureEnv = nullptr;
        func.originKnown = true;
        func.sourceFs = keel::String::from(rpFsName);
        func.sourceDir = scriptDir.clone();
        func.sourceFile = keel::String::from(rpPath);
        func.defLine = funcDef->line;
        func.defCol = funcDef->col;
        func.defEndLine = funcDef->endLine;
        func.fileSubfuncs = fileSubfuncs;

        // Register for VM dispatch (mirrors what execFunctionDef +
        // beginScript pre-compile pass do for in-script function defs).
        // Bind under the QUALIFIED name so two packages with the same
        // leaf (`+a/foo.m` and `+b/foo.m`) don't collide in
        // compiledFuncs_. registerFunctionAs also writes
        // engine_.funcReg_->userFuncs[qualified] — but we still set it
        // explicitly below so non-VM-backed calls work even when the
        // compiler is unavailable or rejects the chunk.
        auto srcArc = keel::make_arc<const keel::String>(keel::move(content));
        func.sourceCode = srcArc;

        if (eng_.compiler) {
            try {
                // Provenance rides along so anonymous functions compiled
                // inside the body capture THIS file (their origin frame
                // is not active yet at resolve-time compilation).
                eng_.compiler->registerFunctionAs(name, funcDef, rpFsName,
                                                  scriptDir, rpPath, fileSubfuncs, srcArc);
            } catch (const keel::Exception &) {
                // Defer compile errors (e.g. bare 'end') until actual invocation.
            }
        }
        eng_.funcs->state().userFuncs.put(keel::String::from(name), keel::make_arc<UserFunction>(keel::move(func)));
        if (eng_.codeReg)
            eng_.codeReg->stampOrigin(name, rpFsName, scriptDir, rpPath);

        // Cache stat metadata for mtime-based invalidation.
        MFileCacheEntry e;
        e.fullPath = cachePath.clone();
        if (auto st = rp.fs->stat(rp.path)) {
            e.mtime = st->mtime;
            e.mtimeNs = st->mtimeNs;
            e.fileSize = st->size;
        }
        e.sourceCode = srcArc;
        state_.mFileCache.put(keel::String::from(name), keel::move(e));
        eng_.bumpCallCacheEpoch();

        // Register each file-private subfunction under `"main>sub"`.
        for (const ASTNode *sf : subFuncDefs) {
            const keel::String &ln = sf->strValue;
            const keel::String subKey = keel::format("{}>{}", name, ln);
            if (eng_.compiler) {
                try {
                    eng_.compiler->registerFunctionAs(subKey, sf, rpFsName,
                                                      scriptDir, rpPath, fileSubfuncs, srcArc);
                } catch (const keel::Exception &) {
                    /* fallback still dispatches via userFuncs */
                }
            }
            UserFunction lf;
            lf.name         = subKey.clone();
            lf.params       = sf->paramNames.clone();
            lf.returns      = sf->returnNames.clone();
            lf.body         = keel::Arc<const ASTNode>(cloneNode(sf->children[0].get()));
            lf.closureEnv   = nullptr;
            lf.originKnown  = true;
            lf.sourceFs     = keel::String::from(rpFsName);
            lf.sourceDir    = scriptDir.clone();
            lf.sourceFile   = keel::String::from(rpPath);
            lf.defLine      = sf->line;
            lf.defCol       = sf->col;
            lf.defEndLine   = sf->endLine;
            lf.sourceCode   = srcArc;
            lf.fileSubfuncs = fileSubfuncs;
            eng_.funcs->state().userFuncs.put(subKey.clone(), keel::make_arc<UserFunction>(keel::move(lf)));
            if (eng_.codeReg)
                eng_.codeReg->stampOrigin(subKey, rpFsName, scriptDir, rpPath);
        }

        return eng_.funcs->lookupUserFunctionLocal(name);
    }
    state_.mFileMissCache.insert(keel::move(missKey));
    return nullptr;
}

} // namespace numkit
