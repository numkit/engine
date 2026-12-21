// modules/numkit/src/engine/legacy_at_class.cpp
// Pre-classdef @ClassName folder discovery, method synthesis, and 2-arg class(s, name).
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/io.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/struct_ops.hpp>
#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "common/runtime_utils.hpp"
#include "engine/session_context.hpp"

namespace numkit {

namespace {

bool isLegacyOpName(keel::StringRef name) noexcept
{
    return name == "plus" || name == "minus" || name == "times" || name == "mtimes"
        || name == "rdivide" || name == "mrdivide" || name == "ldivide" || name == "mldivide"
        || name == "power" || name == "mpower" || name == "uminus" || name == "uplus"
        || name == "eq" || name == "ne" || name == "lt" || name == "gt"
        || name == "le" || name == "ge" || name == "and" || name == "or"
        || name == "not" || name == "transpose" || name == "ctranspose" || name == "colon";
}

keel::String stripBom(keel::String src)
{
    if (src.size() >= 3u
        && keel::as<keel::u8>(src[0]) == 0xEFu
        && keel::as<keel::u8>(src[1]) == 0xBBu
        && keel::as<keel::u8>(src[2]) == 0xBFu) {
        return keel::String::from(src.substr(3u));
    }
    return src;
}

keel::usize findLastSep(keel::StringRef s) noexcept
{
    for (keel::usize i = s.size(); i > 0u; --i) {
        if (s[i - 1u] == '/' || s[i - 1u] == '\\')
            return i - 1u;
    }
    return keel::kInvalidIndex;
}

keel::Arc<UserFunction> parseAtMethodBody(keel::UniquePtr<ASTNode> ast,
                                          keel::StringRef fsName,
                                          keel::StringRef atDir,
                                          keel::StringRef filePath,
                                          keel::StringRef className,
                                          keel::StringRef methodName,
                                          keel::Array<keel::Arc<UserFunction>> &subfuncsOut)
{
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
    keel::String fullKey = keel::format("{}>{}", className, methodName);
    auto subMap = keel::make_arc<keel::HashMap<keel::String, keel::String>>();
    for (keel::usize i = 1u; i < fns.size(); ++i) {
        const ASTNode *sf = fns[i];
        keel::String subKey = keel::format("{}>{}", fullKey, sf->strValue);
        subMap->put(sf->strValue.clone(), subKey.clone());
        auto suf = keel::make_arc<UserFunction>();
        suf->name = keel::move(subKey);
        suf->params = sf->paramNames.clone();
        suf->returns = sf->returnNames.clone();
        suf->body = keel::Arc<const ASTNode>(cloneNode(sf->children[0].get()));
        suf->ownerClass = keel::String::from(className);
        suf->originKnown = true;
        suf->sourceFs = keel::String::from(fsName);
        suf->sourceDir = keel::String::from(atDir);
        suf->sourceFile = keel::String::from(filePath);
        suf->defLine = sf->line;
        suf->defCol = sf->col;
        suf->defEndLine = sf->endLine;
        suf->fileSubfuncs = subMap;
        subfuncsOut.push_back(keel::move(suf));
    }

    auto uf = keel::make_arc<UserFunction>();
    uf->name = keel::move(fullKey);
    uf->params = mainFd->paramNames.clone();
    uf->returns = mainFd->returnNames.clone();
    uf->body = keel::Arc<const ASTNode>(cloneNode(mainFd->children[0].get()));
    uf->ownerClass = keel::String::from(className);
    uf->originKnown = true;
    uf->sourceFs = keel::String::from(fsName);
    uf->sourceDir = keel::String::from(atDir);
    uf->sourceFile = keel::String::from(filePath);
    uf->defLine = mainFd->line;
    uf->defCol = mainFd->col;
    uf->defEndLine = mainFd->endLine;
    uf->fileSubfuncs = subMap;
    return uf;
}

bool legacyPropGet(const Value &self, keel::StringRef name, Value &out, CallContext &)
{
    const ObjectState *st = objects::stateConst(self);
    if (!st)
        return false;
    const Value *vp = st->props.get(name);
    if (!vp)
        return false;
    out = *vp;
    return true;
}

bool legacyPropSet(Value &self, keel::StringRef name, const Value &val, CallContext &)
{
    ObjectState *st = objects::stateMut(self);
    if (!st)
        return false;
    st->props.put(keel::String::from(name, st->props.allocator()), val);
    return true;
}

void invokeLegacyMethod(const UserFunction &uf, Value &self, keel::ArrayRef<Value> args,
                        keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    keel::Array<Value> callArgs;
    callArgs.reserve(args.size() + 1u);
    callArgs.push_back(self);
    for (const auto &a : args)
        callArgs.push_back(a);
    const keel::usize nout = keel::max<keel::usize>(nargout, 1u);
    auto r = engineImpl(coreEngine(ctx)).classes->invokeClassMethod(uf, callArgs.as_ref(), nout);
    for (keel::usize i = 0u; i < r.size() && i < nout && i < outs.size(); ++i)
        outs[i] = keel::move(r[i]);
}

void invokeLegacyOp(const UserFunction &uf, Value &self, keel::ArrayRef<Value> args,
                    keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    keel::Array<Value> callArgs;
    if (args.empty()) {
        callArgs.push_back(self);
    } else {
        for (const auto &a : args)
            callArgs.push_back(a);
    }
    const keel::usize nout = keel::max<keel::usize>(nargout, 1u);
    auto r = engineImpl(coreEngine(ctx)).classes->invokeClassMethod(uf, callArgs.as_ref(), nout);
    for (keel::usize i = 0u; i < r.size() && i < nout && i < outs.size(); ++i)
        outs[i] = keel::move(r[i]);
}

} // namespace

const UserFunction *MFileResolver::resolveAtFolderClass(keel::StringRef name)
{
    const keel::String *curDir = eng_.session->currentScriptDir();
    keel::StringRef curDirRef = curDir ? curDir->as_ref() : keel::StringRef{};
    keel::String missKey = keel::format("ATCLS\n{}\n{}", curDirRef, name);
    if (state_.mFileMissCache.contains(missKey))
        return nullptr;

    if (const BuiltinClass *existing = eng_.classes->findClass(name)) {
        if (const auto *cf = existing->methodFns.get("__at_ctor__"))
            return cf->get();
        return nullptr;
    }

    keel::String actualCwd = eng_.session->fsContext().cwd().clone();
    if (actualCwd.empty()) {
        if (auto *nfs = eng_.session->findVirtualFS("native"))
            actualCwd = nfs->cwd();
    }
    keel::Array<keel::StringRef> searchDirs;
    searchDirs.reserve(state_.mPath.size() + 2u);
    if (!curDirRef.empty())
        searchDirs.push_back(curDirRef);
    if (!actualCwd.empty() && actualCwd.as_ref() != curDirRef)
        searchDirs.push_back(actualCwd.as_ref());
    for (const auto &p : state_.mPath)
        searchDirs.push_back(p.as_ref());

    keel::String leafName = keel::String::from(name);
    keel::String nsPrefix;
    {
        keel::usize dot = name.find('.');
        if (dot != keel::kInvalidIndex) {
            keel::StringRef tail = name;
            while ((dot = tail.find('.')) != keel::kInvalidIndex) {
                nsPrefix.push_back('+');
                nsPrefix.append(tail.substr(0u, dot));
                nsPrefix.push_back('/');
                tail = tail.substr(dot + 1u);
            }
            leafName.assign(tail);
        }
    }

    for (keel::StringRef dir : searchDirs) {
        keel::String ctorPath = keel::String::from(dir);
        if (!ctorPath.empty() && ctorPath.back() != '/' && ctorPath.back() != '\\')
            ctorPath.push_back('/');
        keel::format_into(ctorPath, "{}@{}/{}.m", nsPrefix, leafName, leafName);

        FsContext::ResolvedPath rp;
        try {
            rp = eng_.session->resolvePath(ctorPath);
        } catch (const keel::Exception &) {
            continue;
        }
        if (!rp.fs || !rp.fs->exists(rp.path))
            continue;

        keel::StringRef rpPath = rp.path.as_ref();
        const keel::usize slash = findLastSep(rpPath);
        keel::StringRef atDir = (slash == keel::kInvalidIndex)
                                    ? keel::StringRef(".")
                                    : rpPath.substr(0u, slash);
        auto entries = rp.fs->listDir(atDir);
        keel::String wantCtor = keel::format("{}.m", leafName);
        if (!entries.empty()) {
            bool exactFound = false;
            for (const auto &ent : entries) {
                if (ent.name.as_ref() == wantCtor) {
                    exactFound = true;
                    break;
                }
            }
            if (!exactFound)
                continue;
        }

        const keel::String rpFsName = rp.fs->name();
        const keel::usize parentSlash = findLastSep(atDir);
        keel::StringRef hostDir = (parentSlash == keel::kInvalidIndex)
                                      ? keel::StringRef(".")
                                      : atDir.substr(0u, parentSlash);
        auto loadMethodFile = [&](keel::StringRef filePath, keel::StringRef methodName) -> keel::Arc<UserFunction> {
            keel::String rawContent;
            try {
                rawContent = rp.fs->readFile(filePath);
            } catch (const keel::Exception &) {
                return nullptr;
            }
            auto ast = eng_.eval->parseCode(stripBom(keel::move(rawContent)));
            keel::Array<keel::Arc<UserFunction>> subfuncs;
            auto uf = parseAtMethodBody(keel::move(ast), rpFsName, hostDir, filePath,
                                        name, methodName, subfuncs);
            for (auto &suf : subfuncs) {
                keel::String skey = suf->name.clone();
                eng_.funcs->putUserFunction(keel::move(skey), keel::move(suf));
            }
            return uf;
        };

        auto ctorUf = loadMethodFile(rpPath, leafName);
        if (!ctorUf)
            return nullptr;

        BuiltinClass cls;
        cls.name = keel::String::from(name);
        cls.isHandle = false;
        cls.propGet = &legacyPropGet;
        cls.propSet = &legacyPropSet;

        const UserFunction *ctorRaw = ctorUf.get();
        cls.methodFns.put(keel::String::from("__at_ctor__"), ctorUf);
        cls.construct = [ctorRaw](keel::ArrayRef<Value> args, CallContext &ctx) -> Value {
            auto r = engineImpl(coreEngine(ctx)).classes->invokeClassMethod(*ctorRaw, args, 1u);
            return r.empty() ? Value() : keel::move(r[0]);
        };

        for (const auto &ent : entries) {
            if (ent.isDirectory || ent.name.as_ref() == wantCtor || !ent.name.ends_with(".m"))
                continue;
            keel::StringRef mname = ent.name.substr(0u, ent.name.size() - 2u);
            keel::String mpath = keel::format("{}/{}", atDir, ent.name);
            auto muf = loadMethodFile(mpath, mname);
            if (!muf)
                continue;
            const UserFunction *mraw = muf.get();
            cls.methodFns.put(keel::String::from(mname), muf);
            cls.methods.put(keel::String::from(mname),
                            [mraw](Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                                   keel::MutArrayRef<Value> outs, CallContext &ctx) {
                                invokeLegacyMethod(*mraw, self, args, nargout, outs, ctx);
                            });
            if (isLegacyOpName(mname)) {
                cls.ops.put(keel::String::from(mname),
                            [mraw](Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                                   keel::MutArrayRef<Value> outs, CallContext &ctx) {
                                invokeLegacyOp(*mraw, self, args, nargout, outs, ctx);
                            });
            }
        }

        if (const auto *ufp = cls.methodFns.get("subsref")) {
            const UserFunction *sraw = ufp->get();
            cls.subsref = [sraw](Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                                 keel::MutArrayRef<Value> outs, CallContext &ctx) {
                Value s = buildSubsStruct("()", args, ctx.engine->allocator());
                Value callArgs[2] = {self, s};
                const keel::usize nout = keel::max<keel::usize>(nargout, 1u);
                auto r = engineImpl(coreEngine(ctx)).classes->invokeClassMethod(
                    *sraw, keel::ArrayRef<Value>(callArgs, 2u), nout);
                for (keel::usize i = 0u; i < r.size() && i < nout && i < outs.size(); ++i)
                    outs[i] = keel::move(r[i]);
            };
        }
        if (const auto *ufp = cls.methodFns.get("subsasgn")) {
            const UserFunction *sraw = ufp->get();
            cls.subsasgn = [sraw](Value &self, keel::ArrayRef<Value> args, keel::usize,
                                  keel::MutArrayRef<Value>, CallContext &ctx) {
                const keel::usize nsub = args.empty() ? 0u : args.size() - 1u;
                Value s = buildSubsStruct("()", keel::ArrayRef<Value>(args.data(), nsub),
                                          ctx.engine->allocator());
                Value callArgs[3] = {self, s, nsub < args.size() ? args[nsub] : Value()};
                auto r = engineImpl(coreEngine(ctx)).classes->invokeClassMethod(
                    *sraw, keel::ArrayRef<Value>(callArgs, 3u), 1u);
                if (!r.empty() && r[0].isObject())
                    self = keel::move(r[0]);
            };
        }

        eng_.classes->registerClassIfAbsent(keel::move(cls));
        return ctorRaw;
    }

    state_.mFileMissCache.insert(keel::move(missKey));
    return nullptr;
}

Value ClassSystem::constructLegacyObject(const Value &s, keel::StringRef className)
{
    if (!s.isStruct())
        throw Error("class: first argument in 2-argument form must be a struct.",
                    0, 0, "class", "", "numkit:class:InvalidStruct");

    if (!findClass(className))
        keel::discard(eng_.mfiles->resolveAtFolderClass(className));

    auto makeOne = [&](const keel::HashMap<keel::String, Value> &fields) {
        auto st = keel::make_arc_in<ObjectState>(eng_.mr, eng_.mr);
        st->className = keel::String::from(className, eng_.mr);
        for (const auto &entry : fields)
            st->props.put(entry.key.clone(eng_.mr), entry.value);
        return st;
    };

    if (!structs::isArray(s) && s.numel() == 1u) {
        auto st = keel::make_arc_in<ObjectState>(eng_.mr, eng_.mr);
        st->className = keel::String::from(className, eng_.mr);
        const auto names = structs::fieldNamesInOrder(s, eng_.mr);
        for (const auto &fn : names)
            st->props.put(fn.clone(eng_.mr), structs::field(s, fn));
        return objects::create(className, keel::move(st), /*isHandle=*/false, eng_.mr);
    }

    const keel::usize total = s.numel();
    keel::Array<keel::Arc<ObjectState>> states;
    states.reserve(total);
    for (keel::usize i = 0u; i < total; ++i)
        states.push_back(makeOne(structs::arrayElem(s, i)));
    return objects::createArray(className, s.dims(), keel::move(states), /*isHandle=*/false, eng_.mr);
}

} // namespace numkit
