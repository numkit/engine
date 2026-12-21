// modules/numkit/src/engine/classdef_register.cpp
// classdef AST registration, inheritance merge, unregistration, and
// derived-class re-registration cascade.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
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

// Translate an attribute keyword to an Access level. `Immutable` is only
// meaningful for SetAccess. Friend-class access (`Access = ?Foo` / a `{?A,?B}`
// list) is NOT a silent downgrade here — the `?` is rejected at lex time, so
// such a class fails to load loudly and never reaches this function. The
// default below therefore only covers `public` and any access keyword we don't
// yet model, which fall back to Public (permissive, forward-compatible).
Access parseAccessLevel(keel::StringRef v)
{
    if (v == "private")
        return Access::Private;
    if (v == "protected")
        return Access::Protected;
    if (v == "immutable")
        return Access::Immutable;
    return Access::Public; // "public" + any not-yet-modeled keyword
}

// Resolve a properties/methods block's flattened attribute tokens
// (e.g. {"Access","private","SetAccess","immutable"}) into get/set levels.
// `Access` sets the default for both sides; `GetAccess` / `SetAccess`
// override their side. Returns false in `any` when every side stays public.
struct BlockAccess
{
    Access get = Access::Public;
    Access set = Access::Public;
    bool any = false;
};

const keel::String *findAttrValue(const keel::Array<keel::String> &attrs, keel::StringRef key)
{
    for (keel::usize i = 0; i + 1 < attrs.size(); ++i)
        if (attrs[i] == key)
            return &attrs[i + 1];
    return nullptr;
}

BlockAccess parseBlockAccess(const keel::Array<keel::String> &attrs)
{
    BlockAccess ba;
    // `Access` is the default for both sides; the specific `GetAccess` /
    // `SetAccess` always override it (order-independent, so resolve the
    // general first, then the specific).
    if (const keel::String *a = findAttrValue(attrs, "Access")) {
        Access lvl = parseAccessLevel(*a);
        ba.get = (lvl == Access::Immutable) ? Access::Public : lvl; // immutable is set-only
        ba.set = lvl;
    }
    if (const keel::String *g = findAttrValue(attrs, "GetAccess")) {
        Access lvl = parseAccessLevel(*g);
        ba.get = (lvl == Access::Immutable) ? Access::Public : lvl;
    }
    if (const keel::String *s = findAttrValue(attrs, "SetAccess"))
        ba.set = parseAccessLevel(*s);
    ba.any = ba.get != Access::Public || ba.set != Access::Public;
    return ba;
}

void forwardHandleBuiltinMethod(keel::StringRef fnName, Value &self, keel::ArrayRef<Value> args,
                                keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    const ExternalFunc *ef = eng.findExternal(fnName, ctx.env);
    if (!ef)
        throw numkit::Error(keel::format("Undefined function '{}'.", fnName).c_str());
    keel::Array<Value> fwd(args.size() + 1u);
    fwd[0] = self;
    for (keel::usize i = 0u; i < args.size(); ++i)
        fwd[i + 1u] = args[i];
    (*ef)(fwd.as_ref(), nargout, outs, ctx);
}

bool hasAttr(const ASTNode *n, keel::StringRef attr)
{
    for (const auto &s : n->classAttrs)
        if (s == attr)
            return true;
    return false;
}

} // namespace

// ── Engine classdef registration / unregistration / inheritance cascade ──

void ClassSystem::unregisterClassDef(keel::StringRef name)
{
    if (const auto *dp = state_.classDefs.get(name)) {
        const ClassDefDesc &desc = **dp;
        // Remove the `Name.member` qualified externals registered for Static
        // methods and Constant properties. registerFunctionImpl throws on a
        // duplicate full name, so these MUST be cleared before re-registration.
        auto &fstate = eng_.funcs->state();
        auto dropExternal = [&](keel::StringRef leaf) {
            keel::String full = keel::format("{}.{}", name, leaf);
            fstate.externalFuncs.remove(full);
            if (auto *vec = fstate.shortNameIndex.get(leaf)) {
                for (keel::usize i = vec->size(); i > 0; --i) {
                    if ((*vec)[i - 1] == full)
                        vec->remove_at(i - 1);
                }
                if (vec->empty())
                    fstate.shortNameIndex.remove(leaf);
            }
        };
        for (auto [sname, si] : desc.statics) {
            keel::unused(si);
            dropExternal(sname);
        }
        for (const auto &p : desc.props)
            if (p.isConstant)
                dropExternal(p.name);
        state_.classDefs.remove(name);
    }
    // Drop compiled method chunks ("Name>method") so rewritten bodies recompile
    // instead of serving the stale cache.
    if (eng_.codeReg)
        eng_.codeReg->eraseForClass(name);
    eng_.funcs->clearPersistentForFunc(name);
    // Source AST kept for derived-class re-merge — drop it too (the cascade in
    // reregisterDerivedClasses holds its own Arc across this erase).
    state_.classDefAst.remove(name);
    // Drop the registry class last: registerClass throws on a duplicate, so the
    // re-registration that follows depends on this entry being gone.
    state_.classes.remove(name);
    eng_.bumpCallCacheEpoch();
}

void MFileResolver::dropFileClassCtorExternal(keel::StringRef name)
{
    // resolveMFile registers a bare constructor external for a class loaded
    // from `Name.m`. Guard on mFileCache membership: only a file-loaded class
    // has this external, so we never erase a core builtin that merely shares a
    // name with an inline classdef.
    if (!state_.mFileCache.contains(name))
        return;
    auto &fstate = eng_.funcs->state();
    fstate.externalFuncs.remove(name);
    if (auto *vec = fstate.shortNameIndex.get(name)) {
        for (keel::usize i = vec->size(); i > 0; --i) {
            if ((*vec)[i - 1] == name)
                vec->remove_at(i - 1);
        }
        if (vec->empty())
            fstate.shortNameIndex.remove(name);
    }
    eng_.bumpCallCacheEpoch();
}

void ClassSystem::clearClassDefs()
{
    // Collect names first — unregisterClassDef mutates classDefs as it goes.
    // Built-in classes live in classes but NOT classDefs, so iterating
    // classDefs touches only user classes.
    keel::Array<keel::String> names;
    names.reserve(state_.classDefs.size());
    for (auto [k, v] : state_.classDefs) {
        keel::unused(v);
        names.push_back(k.clone());
    }
    for (const auto &name : names) {
        eng_.mfiles->dropFileClassCtorExternal(name); // enable file-class reload on next ref
        unregisterClassDef(name);
    }
    eng_.bumpCallCacheEpoch();
}

void ClassSystem::registerClassDef(const ASTNode *cd, keel::StringRef qualifiedName)
{
    // Inline classdef (script statement / eval'd source): the defining file
    // is whatever is executing now. Known-but-empty at the command window.
    UserFunction prov;
    eng_.session->captureScriptOrigin(prov);
    registerClassDefImpl(cd, qualifiedName, prov.originKnown,
                         prov.sourceFs, prov.sourceDir, prov.sourceFile);
}

void ClassSystem::registerClassDefFrom(const ASTNode *cd, keel::StringRef qualifiedName,
                                       keel::StringRef fsName, keel::StringRef scriptDir,
                                       keel::StringRef scriptFile)
{
    registerClassDefImpl(cd, qualifiedName, /*originKnown=*/true,
                         fsName, scriptDir, scriptFile);
}

void ClassSystem::registerClassDefImpl(const ASTNode *cd, keel::StringRef qualifiedName,
                                       bool originKnown, keel::StringRef fsName,
                                       keel::StringRef scriptDir, keel::StringRef scriptFile)
{
    if (!cd || cd->type != NodeType::CLASSDEF_DEF || cd->strValue.empty())
        return;
    // Registry identity: the qualified name for a `+pkg/Name.m` class, else the
    // node's own (leaf == full for inline / unpackaged classes).
    const keel::String className = qualifiedName.empty()
                                       ? cd->strValue.clone()
                                       : keel::String::from(qualifiedName);
    // The in-source constructor / accessor names are always the LEAF (`Vec`,
    // never `geo.Vec`), so ctor detection compares against the leaf even though
    // the class is registered under its qualified name.
    keel::StringRef classLeaf = className.as_ref();
    if (const keel::usize dot = classLeaf.rfind('.'); dot != keel::kInvalidIndex)
        classLeaf = classLeaf.substr(dot + 1);

    if (findClass(className) != nullptr)
        unregisterClassDef(className);

    auto desc = keel::make_arc<ClassDefDesc>();
    desc->name = className.clone();
    for (const auto &super : cd->paramNames)
        if (super == "handle")
            desc->isHandle = true;
    desc->isSealed = hasAttr(cd, "Sealed");
    desc->isAbstract = hasAttr(cd, "Abstract");

    // 1. Collect own members from the classdef AST.
    keel::Array<keel::String> ownEvents;
    for (const auto &childPtr : cd->children) {
        const ASTNode *child = childPtr.get();
        if (child->type == NodeType::CLASSDEF_ENUM_MEMBER) {
            desc->isEnum = true; // members are instantiated after the class is built
            continue;
        }
        if (child->type == NodeType::CLASSDEF_EVENT) {
            if (keel::find(ownEvents.begin(), ownEvents.end(), child->strValue) == ownEvents.end())
                ownEvents.push_back(child->strValue.clone());
            continue;
        }
        if (child->type == NodeType::CLASSDEF_PROPERTY) {
            Value def = Value::Empty;
            if (!child->children.empty())
                def = evalConstExpr(child->children[0].get());
            BlockAccess ba = parseBlockAccess(child->classAttrs);
            desc->props.push_back(PropInfo{
                child->strValue.clone(), def, ba.get, ba.set, desc->name.clone(),
                hasAttr(child, "Constant"), hasAttr(child, "Dependent")});
            desc->anyNonPublicProp = desc->anyNonPublicProp || ba.any;
            if (hasAttr(child, "Hidden"))
                desc->hiddenMembers.push_back(child->strValue.clone());
        } else if (child->type == NodeType::FUNCTION_DEF) {
            if (hasAttr(child, "Abstract")) {
                desc->abstractMethods.push_back(child->strValue.clone());
                continue;
            }
            auto uf = keel::make_arc<UserFunction>();
            uf->name = keel::format("{}>{}", desc->name, child->strValue);
            uf->params = child->paramNames.clone();
            uf->returns = child->returnNames.clone();
            uf->body = keel::Arc<const ASTNode>(cloneNode(child->children[0].get()));
            uf->closureEnv = nullptr;
            uf->ownerClass = desc->name.clone();
            uf->originKnown = originKnown;
            uf->sourceFs = keel::String::from(fsName);
            uf->sourceDir = keel::String::from(scriptDir);
            uf->sourceFile = keel::String::from(scriptFile);
            uf->defLine = child->line;
            uf->defCol = child->col;
            uf->defEndLine = child->endLine;
            const keel::String &mn = child->strValue;
            if (mn.starts_with("get.")) {
                desc->getters.put(keel::String::from(mn.substr(4)), uf);
            } else if (mn.starts_with("set.")) {
                desc->setters.put(keel::String::from(mn.substr(4)), uf);
            } else if (hasAttr(child, "Static")) {
                BlockAccess ba = parseBlockAccess(child->classAttrs);
                Access slvl = (ba.set == Access::Immutable) ? Access::Public : ba.set;
                desc->statics.put(child->strValue.clone(), StaticInfo{uf, slvl, desc->name.clone()});
            } else if (child->strValue == classLeaf) {
                desc->ctor = uf;
                BlockAccess ba = parseBlockAccess(child->classAttrs);
                Access clvl = (ba.set == Access::Immutable) ? Access::Public : ba.set;
                if (clvl != Access::Public) {
                    desc->ctorAccess = clvl;
                    desc->ctorDeclClass = desc->name.clone();
                }
            } else {
                desc->methods.put(child->strValue.clone(), uf);
                BlockAccess ba = parseBlockAccess(child->classAttrs);
                Access lvl = (ba.set == Access::Immutable) ? Access::Public : ba.set;
                if (lvl != Access::Public)
                    desc->methodAccess.put(child->strValue.clone(), MethodAccess{lvl, desc->name.clone()});
                if (hasAttr(child, "Hidden"))
                    desc->hiddenMembers.push_back(child->strValue.clone());
            }
        }
    }

    // Method names declared by THIS class, captured before inheritance merge so
    // an inherited method-access entry never overrides a public derived override.
    keel::Array<keel::String> ownMethodNames;
    ownMethodNames.reserve(desc->methods.size());
    for (auto [mn, uf] : desc->methods) {
        keel::unused(uf);
        ownMethodNames.push_back(mn.clone());
    }

    // Pull in any file-based superclasses not yet loaded so inheritance is order-independent.
    for (const auto &superName : cd->paramNames)
        if (superName != "handle" && !state_.classDefs.contains(superName)
            && !findClass(superName))
            eng_.mfiles->resolveMFile(superName);

    // 2. Merge registered superclasses (base members first, derived overrides).
    for (const auto &superName : cd->paramNames) {
        if (superName == "handle")
            continue;
        const auto *bp = state_.classDefs.get(superName);
        if (!bp) {
            if (const BuiltinClass *bc = findClass(superName)) {
                if (bc->isSealed) {
                    auto msg = keel::format("Cannot subclass sealed class '{}'", superName);
                    throw numkit::Error(msg.c_str());
                }
                desc->isHandle = desc->isHandle || bc->isHandle;
                keel::Array<PropInfo> inherited;
                for (const auto &pn : bc->propNames) {
                    auto existing = keel::find_if(desc->props.begin(), desc->props.end(),
                                                  [&](const PropInfo &m) { return m.name == pn; });
                    if (existing == desc->props.end()) {
                        inherited.push_back(PropInfo{
                            pn.clone(), Value::Empty, Access::Public, Access::Public,
                            superName.clone(), false, false});
                    }
                }
                for (auto &dp : desc->props)
                    inherited.push_back(keel::move(dp));
                desc->props = keel::move(inherited);
            }
            continue;
        }
        const auto &base = *bp;
        if (base->isSealed) {
            auto msg = keel::format("Cannot subclass sealed class '{}'", superName);
            throw numkit::Error(msg.c_str());
        }
        desc->isHandle = desc->isHandle || base->isHandle;

        keel::Array<PropInfo> merged = base->props.clone();
        for (auto &dp : desc->props) {
            auto it = keel::find_if(merged.begin(), merged.end(),
                                    [&](const PropInfo &m) { return m.name == dp.name; });
            if (it != merged.end())
                *it = keel::move(dp);
            else
                merged.push_back(keel::move(dp));
        }
        desc->props = keel::move(merged);
        desc->anyNonPublicProp = desc->anyNonPublicProp || base->anyNonPublicProp;

        for (auto [mn, uf] : base->methods)
            if (!desc->methods.contains(mn))
                desc->methods.put(mn.clone(), uf);
        for (auto [pn, uf] : base->getters)
            if (!desc->getters.contains(pn))
                desc->getters.put(pn.clone(), uf);
        for (auto [pn, uf] : base->setters)
            if (!desc->setters.contains(pn))
                desc->setters.put(pn.clone(), uf);
        for (auto [sn, si] : base->statics)
            if (!desc->statics.contains(sn))
                desc->statics.put(sn.clone(), si.clone());
        for (const auto &am : base->abstractMethods)
            if (keel::find(desc->abstractMethods.begin(), desc->abstractMethods.end(), am)
                == desc->abstractMethods.end())
                desc->abstractMethods.push_back(am.clone());
        for (const auto &hm : base->hiddenMembers)
            if (keel::find(desc->hiddenMembers.begin(), desc->hiddenMembers.end(), hm)
                == desc->hiddenMembers.end())
                desc->hiddenMembers.push_back(hm.clone());
        for (auto [mn, ma] : base->methodAccess)
            if (keel::find(ownMethodNames.begin(), ownMethodNames.end(), mn)
                == ownMethodNames.end())
                desc->methodAccess.try_insert(mn.clone(), ma.clone());
        if (!desc->ctor) {
            desc->ctor = base->ctor;
            desc->ctorAccess = base->ctorAccess;
            desc->ctorDeclClass = base->ctorDeclClass.clone();
        }
    }

    // Transitive ancestry for isa() + abstractness check.
    for (const auto &superName : cd->paramNames) {
        if (superName == "handle")
            continue;
        desc->superclasses.push_back(superName.clone());
        if (const auto *bp = state_.classDefs.get(superName)) {
            for (const auto &a : (*bp)->superclasses)
                if (keel::find(desc->superclasses.begin(), desc->superclasses.end(), a)
                    == desc->superclasses.end())
                    desc->superclasses.push_back(a.clone());
        } else if (const BuiltinClass *bc = findClass(superName)) {
            for (const auto &a : bc->superclasses)
                if (keel::find(desc->superclasses.begin(), desc->superclasses.end(), a)
                    == desc->superclasses.end())
                    desc->superclasses.push_back(a.clone());
        }
    }
    for (const auto &am : desc->abstractMethods) {
        if (!desc->methods.contains(am)) {
            desc->isAbstract = true;
            break;
        }
    }
    state_.classDefs.put(desc->name.clone(), desc);

    // 3. Register `ClassName.member` qualified externals for Static methods and
    // Constant properties (own + inherited). Desc is immutable from here on.
    registerClassStaticAndConstExternals(*this, desc);

    // 4. Synthesize and register runtime BuiltinClass.
    BuiltinClass synthesized = synthesizeBuiltinClass(desc);
    for (const auto &superName : cd->paramNames) {
        if (superName == "handle")
            continue;
        if (const BuiltinClass *sc = findClass(superName)) {
            for (const auto &ev : sc->events) {
                if (keel::find(synthesized.events.begin(), synthesized.events.end(), ev)
                    == synthesized.events.end())
                    synthesized.events.push_back(ev.clone());
            }
        }
    }
    for (const auto &ev : ownEvents) {
        if (keel::find(synthesized.events.begin(), synthesized.events.end(), ev)
            == synthesized.events.end())
            synthesized.events.push_back(ev.clone());
    }
    if (synthesized.isHandle) {
        if (!synthesized.methods.contains("addlistener")) {
            synthesized.methods.put(keel::String::from("addlistener"),
                [](Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx) {
                    forwardHandleBuiltinMethod("addlistener", self, args, nargout, outs, ctx);
                });
        }
        if (!synthesized.methods.contains("notify")) {
            synthesized.methods.put(keel::String::from("notify"),
                [](Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx) {
                    forwardHandleBuiltinMethod("notify", self, args, nargout, outs, ctx);
                });
        }
    }
    registerClass(keel::move(synthesized));

    // 5. Instantiate enumeration members (`ClassName.Member`).
    if (desc->isEnum) {
        if (const BuiltinClass *ecls = findClass(desc->name)) {
            for (const auto &childPtr : cd->children) {
                const ASTNode *child = childPtr.get();
                if (child->type != NodeType::CLASSDEF_ENUM_MEMBER)
                    continue;
                keel::Array<Value> args;
                for (const auto &a : child->children)
                    args.push_back(evalConstExpr(a.get()));
                CallContext ctx{&eng_.facade, &eng_.session->workspaceEnv()};
                Value inst = ecls->construct(keel::ArrayRef<Value>(args.data(), args.size()), ctx);
                if (inst.isObject())
                    objects::stateMut(inst)->enumName = child->strValue.clone();
                auto instPtr = keel::make_arc<Value>(keel::move(inst));
                eng_.funcs->registerDynamicFunction(desc->name, child->strValue,
                                        [instPtr](keel::ArrayRef<Value>, keel::usize,
                                                  keel::MutArrayRef<Value> outs, CallContext &) {
                                            outs[0] = *instPtr;
                                        });
            }
        }
    }

    // 6. Store source AST and propagate to derived classes.
    state_.classDefAst.put(className.clone(), keel::Arc<const ASTNode>(cloneNode(cd)));
    if (!state_.suppressDependentCascade)
        reregisterDerivedClasses(className);
}

void ClassSystem::reregisterDerivedClasses(keel::StringRef base)
{
    keel::Array<keel::String> deps;
    for (auto [name, desc] : state_.classDefs) {
        if (name == base)
            continue;
        if (keel::find(desc->superclasses.begin(), desc->superclasses.end(), base)
            != desc->superclasses.end())
            deps.push_back(name.clone());
    }
    if (deps.empty())
        return;
    // Parent-first: ascending transitive-ancestor count is a valid topological order.
    keel::sort(deps.begin(), deps.end(), [&](const keel::String &a, const keel::String &b) {
        return (*state_.classDefs.get(a))->superclasses.size()
             < (*state_.classDefs.get(b))->superclasses.size();
    });
    struct CascadeGuard
    {
        bool &flag;
        bool prev;
        explicit CascadeGuard(bool &f) : flag(f), prev(f) { flag = true; }
        ~CascadeGuard() { flag = prev; }
        CascadeGuard(const CascadeGuard &) = delete;
        CascadeGuard &operator=(const CascadeGuard &) = delete;
    } guard(state_.suppressDependentCascade);
    for (const auto &name : deps) {
        const auto *astPtr = state_.classDefAst.get(name);
        if (!astPtr || !*astPtr)
            continue;
        keel::Arc<const ASTNode> ast = *astPtr;
        registerClassDef(ast.get(), name);
    }
}

} // namespace numkit
