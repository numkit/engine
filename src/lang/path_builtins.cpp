// src/lang/path_builtins.cpp
//
// Search-path and symbol-location builtins (which, addpath, rmpath, path, rehash).

#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/ref.h>
#include <keel/string.h>

#include "common/environment.hpp"
#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "lang/lang_internal.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/string_ops.hpp>
#include <numkit/value/value.hpp>

namespace numkit::lang {

namespace {

void builtin_which(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                   CallContext &ctx)
{
    if (args.empty())
        throw numkit::Error("which requires a name argument");
    auto *mr = ctx.engine->allocator();
    keel::String qname = args[0].isText() ? args[0].toString() : keel::String(mr);
    keel::StringRef baseName = qname.as_ref();
    if (baseName.size() > 2 && baseName.ends_with(".m"))
        baseName = baseName.substr(0, baseName.size() - 2);
    auto *env = ctx.env;

    keel::String res(mr);
    bool isFound = true;
    if (env->getLocal(baseName)
        || (env->isGlobal(baseName) && env->globalsEnv()
            && env->globalsEnv()->get(baseName)))
        res.assign("variable");
    else if (engineImpl(coreEngine(ctx)).funcs->hasUserFunction(baseName))
        res = keel::format("{} is a user-defined function.", baseName);
    else if (engineImpl(coreEngine(ctx)).funcs->hasExternalFunction(baseName))
        res = keel::format("built-in ({})", baseName);
    else {
        auto *ext = ctx.engine->findExternal(baseName, env);
        if (ext) {
            auto qualified = engineImpl(coreEngine(ctx)).mfiles->bareNameSource(baseName);
            if (qualified.empty())
                res = keel::format("built-in ({})", baseName);
            else
                res.assign(qualified);
        } else {
            bool found = false;
            const bool hasNonMExt = (qname.find('.') != keel::kInvalidIndex && qname.as_ref() == baseName);
            const keel::String candName = hasNonMExt ? qname.clone(mr) : keel::format("{}.m", baseName);
            try {
                auto rp = ctx.engine->resolvePath(candName);
                if (rp.fs && rp.fs->exists(rp.path)) {
                    res.assign(rp.path);
                    found = true;
                }
            } catch (...) {}
            if (!found) {
                for (const auto &dir : coreEngine(ctx).path()) {
                    keel::String p = dir.clone(mr);
                    if (!p.empty() && p.back() != '/' && p.back() != '\\') p.push_back('/');
                    p.append(candName);
                    try {
                        auto rp = ctx.engine->resolvePath(p);
                        if (rp.fs && rp.fs->exists(rp.path)) {
                            res.assign(rp.path);
                            found = true;
                            break;
                        }
                    } catch (...) {}
                }
            }
            if (!found) {
                isFound = false;
                res = keel::format("'{}' not found.", qname);
            }
        }
    }

    if (nargout == 0) {
        res.push_back('\n');
        coreEngine(ctx).outputText(res);
        outs[0] = Value();
    } else {
        outs[0] = Value::fromString(isFound ? res.as_ref() : keel::StringRef(""), mr);
    }
}

bool isPathOptionFlag(keel::StringRef s) noexcept
{
    return s.equals_ignore_ascii_case("-begin")
        || s.equals_ignore_ascii_case("-end")
        || s.equals_ignore_ascii_case("-frozen");
}

keel::String formatSearchPathString(const Engine &eng, keel::Allocator *mr)
{
    const auto &paths = eng.path();
    keel::String out(mr);
    for (keel::usize i = 0u; i < paths.size(); ++i) {
        if (i > 0u) out.push_back(';');
        out.append(paths[i]);
    }
    return out;
}

void extractPathTextArgs(const Value &v, keel::Array<keel::String> &out,
                         keel::StringRef fnName, keel::StringRef errId)
{
    if (v.isChar()) {
        out.push_back(v.isEmpty() ? keel::String{} : v.toString());
        return;
    }
    if (v.type() == ValueType::STRING) {
        for (keel::usize i = 0u; i < v.numel(); ++i)
            out.push_back(keel::String::from(strings::elemRef(v, i)));
        return;
    }
    if (v.isCell()) {
        for (keel::usize i = 0u; i < v.numel(); ++i) {
            const Value &elem = cells::at(v, i);
            if (!elem.isText()) {
                throw Error(
                    "Input arguments must be character vectors, string arrays, or cell arrays of character vectors.",
                    0, 0, fnName, "", errId);
            }
            out.push_back(elem.toString());
        }
        return;
    }
    throw Error(
        "Input arguments must be character vectors, string arrays, or cell arrays of character vectors.",
        0, 0, fnName, "", errId);
}

void splitPathSegments(keel::StringRef raw, keel::Array<keel::StringRef> &out)
{
    if (raw.empty()) {
        out.push_back(raw);
        return;
    }
    keel::usize start = 0u;
    while (start <= raw.size()) {
        const keel::usize pos = raw.find(';', start);
        const keel::StringRef part = (pos == keel::kInvalidIndex)
            ? raw.substr(start)
            : raw.substr(start, pos - start);
        if (!part.empty())
            out.push_back(part);
        if (pos == keel::kInvalidIndex)
            break;
        start = pos + 1u;
    }
}

void builtin_addpath(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                     CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, keel::Limits<keel::usize>::kMax, "addpath");
    argcheck::checkNargout(nargout, 1u, "addpath");
    Engine &eng = coreEngine(ctx);
    auto *mr = ctx.engine->allocator();
    const keel::String oldPath = (nargout > 0u) ? formatSearchPathString(eng, mr) : keel::String(mr);

    SearchPathPos pos = SearchPathPos::Begin;
    keel::usize endArgCount = args.size();
    if (args.size() >= 2u && (args.back().isNumeric() || args.back().isLogical())) {
        if (args.back().numel() != 1u) {
            throw Error(
                "Option argument must be '-begin', '-end', '-frozen', 0, or 1.",
                0, 0, "addpath", "", "MATLAB:addpath:InvalidInput");
        }
        const keel::f64 flag = args.back().toScalar();
        if (flag == 1.0) {
            pos = SearchPathPos::End;
        } else if (flag == 0.0) {
            pos = SearchPathPos::Begin;
        } else {
            throw Error(
                "Option argument must be '-begin', '-end', '-frozen', 0, or 1.",
                0, 0, "addpath", "", "MATLAB:addpath:InvalidInput");
        }
        endArgCount = args.size() - 1u;
    }

    keel::Array<keel::String> dirItems;
    for (keel::usize ai = 0u; ai < endArgCount; ++ai) {
        const Value &a = args[ai];
        if (a.isText() && a.numel() > 0u && a.isChar()) {
            const keel::String s = a.toString();
            if (isPathOptionFlag(s.as_ref())) {
                if (s.equals_ignore_ascii_case("-end")) pos = SearchPathPos::End;
                else if (s.equals_ignore_ascii_case("-begin")) pos = SearchPathPos::Begin;
                continue;
            }
        } else if (a.type() == ValueType::STRING && a.numel() == 1u) {
            const keel::StringRef sr = strings::elemRef(a, 0u);
            if (isPathOptionFlag(sr)) {
                if (sr.equals_ignore_ascii_case("-end")) pos = SearchPathPos::End;
                else if (sr.equals_ignore_ascii_case("-begin")) pos = SearchPathPos::Begin;
                continue;
            }
        }
        extractPathTextArgs(a, dirItems, "addpath", "MATLAB:addpath:InvalidInput");
    }

    MFileResolver &mfiles = *engineImpl(eng).mfiles;
    keel::usize frontIdx = 0u;
    keel::Array<keel::StringRef> parts;
    for (keel::usize i = 0u; i < dirItems.size(); ++i) {
        parts.clear();
        splitPathSegments(dirItems[i].as_ref(), parts);
        for (const keel::StringRef part : parts) {
            if (isPathOptionFlag(part))
                continue;
            if (!mfiles.addValidatedDirectory(part, pos, &frontIdx)) {
                emitWarning(
                    eng,
                    "MATLAB:mpath:nameNonexistentOrNotADirectory",
                    keel::format("Name is nonexistent or not a directory: {}", part));
            }
        }
    }

    outs[0] = (nargout > 0u) ? Value::fromString(oldPath.as_ref(), mr) : Value();
}

void builtin_rmpath(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                    CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, keel::Limits<keel::usize>::kMax, "rmpath");
    argcheck::checkNargout(nargout, 1u, "rmpath");
    Engine &eng = coreEngine(ctx);
    auto *mr = ctx.engine->allocator();
    const keel::String oldPath = (nargout > 0u) ? formatSearchPathString(eng, mr) : keel::String(mr);

    keel::Array<keel::String> dirItems;
    for (const auto &a : args)
        extractPathTextArgs(a, dirItems, "rmpath", "MATLAB:rmpath:InvalidInput");

    MFileResolver &mfiles = *engineImpl(eng).mfiles;
    keel::Array<keel::StringRef> parts;
    for (keel::usize i = 0u; i < dirItems.size(); ++i) {
        parts.clear();
        splitPathSegments(dirItems[i].as_ref(), parts);
        for (const keel::StringRef part : parts) {
            if (!mfiles.rmValidatedDirectory(part)) {
                emitWarning(
                    eng,
                    "MATLAB:rmpath:DirNotFound",
                    keel::format("\"{}\" not found in path.", part));
            }
        }
    }

    outs[0] = (nargout > 0u) ? Value::fromString(oldPath.as_ref(), mr) : Value();
}

void builtin_path(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                  CallContext &ctx)
{
    argcheck::checkNargout(nargout, 1u, "path");
    Engine &eng = coreEngine(ctx);
    auto *mr = ctx.engine->allocator();
    if (args.empty()) {
        const auto &paths = eng.path();
        if (nargout == 0u) {
            keel::String out(mr);
            for (const auto &p : paths) {
                out.append(p);
                out.push_back('\n');
            }
            eng.outputText(out);
            outs[0] = Value();
        } else {
            outs[0] = Value::fromString(formatSearchPathString(eng, mr).as_ref(), mr);
        }
        return;
    }

    const keel::String oldPath = (nargout > 0u) ? formatSearchPathString(eng, mr) : keel::String(mr);
    keel::Array<keel::String> dirItems;
    for (const auto &a : args)
        extractPathTextArgs(a, dirItems, "path", "MATLAB:path:InvalidInput");

    auto current = eng.path().clone(mr);
    for (const auto &p : current) eng.rmPath(p);

    MFileResolver &mfiles = *engineImpl(eng).mfiles;
    keel::Array<keel::StringRef> parts;
    for (keel::usize i = 0u; i < dirItems.size(); ++i) {
        if (dirItems[i].empty())
            continue;
        parts.clear();
        splitPathSegments(dirItems[i].as_ref(), parts);
        for (const keel::StringRef part : parts) {
            if (!mfiles.addValidatedDirectory(part, SearchPathPos::End)) {
                emitWarning(
                    eng,
                    "MATLAB:mpath:nameNonexistentOrNotADirectory",
                    keel::format("Name is nonexistent or not a directory: {}", part));
            }
        }
    }

    outs[0] = (nargout > 0u) ? Value::fromString(oldPath.as_ref(), mr) : Value();
}

void builtin_rehash(keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> outs,
                    CallContext &ctx)
{
    coreEngine(ctx).rehashMFiles();
    outs[0] = Value();
}

} // namespace

void registerSearchPathBuiltins(Engine &engine)
{
    engine.registerFunction("which",   &builtin_which);
    engine.registerFunction("addpath", &builtin_addpath);
    engine.registerFunction("rmpath",  &builtin_rmpath);
    engine.registerFunction("path",    &builtin_path);
    engine.registerFunction("rehash",  &builtin_rehash);
}

} // namespace numkit::lang
