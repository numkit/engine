// modules/numkit/src/engine/private_mfile.cpp
// Directory-scoped `private/<name>.m` lookup visible only to callers in parent directory.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/io.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include "common/user_function.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"

namespace numkit {

namespace {

keel::String normalizeDirKey(keel::StringRef dir)
{
    keel::String s = keel::String::from(dir);
    for (keel::usize i = 0u; i < s.size(); ++i)
        if (s[i] == '\\')
            s[i] = '/';
    while (s.size() > 1u && s.back() == '/')
        s.pop_back();
    return s;
}

keel::String stripUtf8Bom(keel::String src)
{
    if (src.size() >= 3u
        && keel::as<keel::u8>(src[0]) == 0xEFu
        && keel::as<keel::u8>(src[1]) == 0xBBu
        && keel::as<keel::u8>(src[2]) == 0xBFu) {
        return keel::String::from(src.substr(3u));
    }
    return src;
}

keel::usize lastSepPos(keel::StringRef s) noexcept
{
    for (keel::usize i = s.size(); i > 0u; --i) {
        if (s[i - 1u] == '/' || s[i - 1u] == '\\')
            return i - 1u;
    }
    return keel::kInvalidIndex;
}

} // namespace

const UserFunction *MFileResolver::resolvePrivateMFile(keel::StringRef name)
{
    const keel::String *curDirPtr = eng_.session->currentScriptDir();
    if (!curDirPtr || curDirPtr->empty())
        return nullptr;

    keel::String normDir = normalizeDirKey(*curDirPtr);
    keel::String privKey = keel::format("{}#priv>{}", normDir, name);
    keel::String missKey = keel::format("PRIV\n{}\n{}", normDir, name);

    if (state_.mFileMissCache.contains(missKey))
        return nullptr;

    keel::String privPath = keel::format("{}/private/{}.m", normDir, name);
    FsContext::ResolvedPath rp;
    try {
        rp = eng_.session->resolvePath(privPath);
    } catch (const keel::Exception &) {
        state_.mFileMissCache.insert(keel::move(missKey));
        return nullptr;
    }
    if (!rp.fs || !rp.fs->exists(rp.path)) {
        state_.mFileMissCache.insert(keel::move(missKey));
        return nullptr;
    }

    // Exact filename check on case-insensitive filesystems.
    keel::StringRef rpPath = rp.path.as_ref();
    const keel::usize slash = lastSepPos(rpPath);
    keel::StringRef parentDir = (slash == keel::kInvalidIndex)
                                    ? keel::StringRef(".")
                                    : rpPath.substr(0u, slash);
    {
        keel::String wantFile = keel::format("{}.m", name);
        auto entries = rp.fs->listDir(parentDir);
        if (!entries.empty()) {
            bool exactFound = false;
            for (const auto &ent : entries) {
                if (ent.name.as_ref() == wantFile) {
                    exactFound = true;
                    break;
                }
            }
            if (!exactFound) {
                state_.mFileMissCache.insert(keel::move(missKey));
                return nullptr;
            }
        }
    }

    const keel::String rpFsName = rp.fs->name();
    keel::String cachePath = (rpFsName != "native")
        ? keel::format("{}:{}", rpFsName, rpPath)
        : keel::String::from(rpPath);

    if (const auto *ce = state_.mFileCache.get(privKey);
        ce && (ce->fullPath == cachePath || ce->fullPath == privPath)) {
        auto st = rp.fs->stat(rp.path);
        const bool haveCached = (ce->mtime != 0 || ce->mtimeNs != 0);
        const bool haveCur = st.has_value() && (st->mtime != 0 || st->mtimeNs != 0);
        if (haveCached && haveCur) {
            const bool sameMtime = (ce->mtimeNs != 0 && st->mtimeNs != 0)
                ? (st->mtimeNs == ce->mtimeNs)
                : (st->mtime == ce->mtime);
            const bool sameSize = (ce->fileSize < 0) || (st->size == ce->fileSize);
            if (sameMtime && sameSize) {
                if (const auto *uf = eng_.funcs->lookupUserFunctionLocal(privKey))
                    return uf;
            }
        }
    }

    keel::String rawContent;
    try {
        rawContent = rp.fs->readFile(rp.path);
    } catch (const keel::Exception &) {
        return nullptr;
    }
    keel::String content = stripUtf8Bom(keel::move(rawContent));
    auto ast = eng_.eval->parseCode(content);
    if (!ast)
        return nullptr;

    keel::Array<const ASTNode *> fns;
    if (ast->type == NodeType::FUNCTION_DEF) {
        fns.push_back(ast.get());
    } else if (ast->type == NodeType::BLOCK) {
        for (const auto &c : ast->children)
            if (c && c->type == NodeType::FUNCTION_DEF)
                fns.push_back(c.get());
    }
    if (fns.empty())
        return nullptr;

    const ASTNode *mainFd = fns[0];
    auto subMap = keel::make_arc<keel::HashMap<keel::String, keel::String>>();
    for (keel::usize i = 1u; i < fns.size(); ++i) {
        const ASTNode *sf = fns[i];
        keel::String subKey = keel::format("{}>{}", privKey, sf->strValue);
        subMap->put(sf->strValue.clone(), subKey.clone());
        auto suf = keel::make_arc<UserFunction>();
        suf->name = subKey.clone();
        suf->params = sf->paramNames.clone();
        suf->returns = sf->returnNames.clone();
        suf->body = keel::Arc<const ASTNode>(cloneNode(sf->children[0].get()));
        suf->originKnown = true;
        suf->sourceFs = rpFsName.clone();
        suf->sourceDir = keel::String::from(parentDir);
        suf->sourceFile = keel::String::from(rpPath);
        suf->defLine = sf->line;
        suf->defCol = sf->col;
        suf->defEndLine = sf->endLine;
        suf->fileSubfuncs = subMap;
        eng_.funcs->putUserFunction(keel::move(subKey), keel::move(suf));
    }

    auto uf = keel::make_arc<UserFunction>();
    uf->name = privKey.clone();
    uf->params = mainFd->paramNames.clone();
    uf->returns = mainFd->returnNames.clone();
    uf->body = keel::Arc<const ASTNode>(cloneNode(mainFd->children[0].get()));
    uf->originKnown = true;
    uf->sourceFs = rpFsName.clone();
    uf->sourceDir = keel::String::from(parentDir);
    uf->sourceFile = keel::String::from(rpPath);
    uf->defLine = mainFd->line;
    uf->defCol = mainFd->col;
    uf->defEndLine = mainFd->endLine;
    uf->fileSubfuncs = subMap;

    const UserFunction *raw = uf.get();
    eng_.funcs->putUserFunction(privKey.clone(), keel::move(uf));

    MFileCacheEntry entry;
    entry.fullPath = keel::move(cachePath);
    if (auto st = rp.fs->stat(rp.path)) {
        entry.mtime = st->mtime;
        entry.mtimeNs = st->mtimeNs;
        entry.fileSize = st->size;
    }
    state_.mFileCache.put(keel::move(privKey), keel::move(entry));
    eng_.bumpCallCacheEpoch();
    return raw;
}

} // namespace numkit
