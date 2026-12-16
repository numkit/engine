// runtime/src/workspace.cpp
//
// Language-runtime workspace builtins, extracted verbatim from toolboxes/builtin's
// registerWorkspaceBuiltins into the runtime layer (L2, engine-coupled scripting
// runtime — NOT a math/io toolbox). Behaviour unchanged. registerWorkspaceRuntime
// is composed by installRuntimeLibrary (runtime.cpp).
//
// Cluster: clear / import / assignin / inputname / who / whos / exist / clearvars.
// (clc / which stay in toolboxes/builtin — path/meta, not workspace runtime.)
#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/regex.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "lang/lang_internal.hpp"
#include <numkit/value/error.hpp>

#include "engine/callback_builtin.hpp"
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/plugin_loader.hpp>
#include <numkit/sys/host_hooks.hpp>
#include <numkit/sys/vfs.hpp>          // FileStat (exist / who -file / whos -file)
#include <numkit/value/value.hpp>
#include <numkit/value/value_type.hpp> // mtypeName (whos)
#include <numkit/value/cell_ops.hpp>

namespace numkit::lang {

namespace {

void rt_clear(keel::ArrayRef<Value> args, keel::usize nargout,
               keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (nargout > 0u)
        throw numkit::Error("clear: too many output arguments", 0, 0, "clear", "", "numkit:clear:nargout");
    auto *env = ctx.env;
    EngineAccess::syncFrameToEnv(coreEngine(ctx), env);
    bool insideFunc = coreEngine(ctx).isInsideFunctionCall();

    if (args.empty()) {
        env->clearAll();
        if (!insideFunc) {
            coreEngine(ctx).reinstallConstants();
            EngineAccess::markClearAll(coreEngine(ctx));
        }
        EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
        outs[0] = Value();
        return;
    }

    keel::String first = args[0].isText()
                             ? args[0].toString()
                             : keel::String();

    if (first == "-regexp") {
        keel::Array<keel::regex::Regex> res;
        for (keel::usize i = 1; i < args.size(); ++i) {
            if (!args[i].isText()) continue;
            keel::String patStr = args[i].toString();
            auto compiled = keel::regex::Regex::compile(patStr);
            if (compiled.is_err()) {
                throw numkit::Error(
                    keel::format("clear -regexp: invalid pattern '{}' ({})",
                                 patStr,
                                 keel::regex::error_message(compiled.error().code)).c_str());
            }
            res.push_back(keel::move(compiled.value()));
        }
        auto applyTo = [&](Environment *e) {
            if (!e) return;
            keel::Array<keel::String> candidates = e->localNames();
            for (const auto &g : e->globalNames()) candidates.push_back(g.clone());
            for (const auto &p : e->persistentNames()) candidates.push_back(p.clone());
            for (const auto &n : candidates) {
                for (const auto &re : res) {
                    if (re.is_match(n)) {
                        e->remove(n);
                        break;
                    }
                }
            }
        };
        applyTo(env);
        EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
        if (!insideFunc && env != &coreEngine(ctx).workspaceEnv()) {
            applyTo(&coreEngine(ctx).workspaceEnv());
            EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), &coreEngine(ctx).workspaceEnv());
        }
        outs[0] = Value();
        return;
    }
    if (first == "global") {
        auto *gs = ctx.env->globalsEnv();
        if (args.size() == 1) {
            if (gs) gs->clearAll();
            env->clearAll();
            if (!insideFunc) EngineAccess::markClearAll(coreEngine(ctx));
        } else {
            for (keel::usize i = 1; i < args.size(); ++i) {
                if (args[i].isText()) {
                    keel::String gname = args[i].toString();
                    if (gs) gs->remove(gname);
                    env->remove(gname);
                }
            }
        }
        EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
        outs[0] = Value();
        return;
    }
    if (first == "import") {
        env->clearImports();
        outs[0] = Value();
        return;
    }

    if (first == "*") {
        env->clearAll();
        if (!insideFunc) {
            coreEngine(ctx).reinstallConstants();
            EngineAccess::markClearAll(coreEngine(ctx));
        }
        EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
        coreEngine(ctx).collectHandleCycles();
    } else if (first == "all" || first == "classes") {
        if (insideFunc) {
            env->clearAll();
            EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
            coreEngine(ctx).collectHandleCycles();
        } else {
            env->clearAll();
            EngineAccess::clearAllPersistent(coreEngine(ctx));
            EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
            coreEngine(ctx).collectHandleCycles();
            EngineAccess::clearUserFunctions(coreEngine(ctx));
            EngineAccess::clearClassDefs(coreEngine(ctx));
            EngineAccess::reinstallBuiltinSources(coreEngine(ctx));
            coreEngine(ctx).notifyAttachmentsClearAll();
            coreEngine(ctx).reinstallConstants();
            EngineAccess::markClearAll(coreEngine(ctx));
        }
    } else if (first == "functions") {
        if (!insideFunc) {
            EngineAccess::clearAllPersistent(coreEngine(ctx));
            coreEngine(ctx).collectHandleCycles();
            EngineAccess::clearUserFunctions(coreEngine(ctx));
            EngineAccess::reinstallBuiltinSources(coreEngine(ctx));
        }
    } else {
        for (auto &a : args) {
            if (!a.isText()) continue;
            keel::String pat = a.toString();
            const bool isGlob = (pat.find('*') != keel::kInvalidIndex || pat.find('?') != keel::kInvalidIndex);
            if (isGlob) {
                keel::Array<keel::String> rm;
                for (const auto &n : env->localNames())
                    if (matchClearGlob(pat, n)) rm.push_back(n.clone());
                for (const auto &g : env->globalNames())
                    if (matchClearGlob(pat, g)) rm.push_back(g.clone());
                for (const auto &p : env->persistentNames())
                    if (matchClearGlob(pat, p)) rm.push_back(p.clone());
                for (const auto &vname : rm) {
                    env->remove(vname);
                    if (!insideFunc)
                        EngineAccess::clearPersistentForFunc(coreEngine(ctx), vname);
                }
            } else {
                env->remove(pat);
                if (!insideFunc)
                    EngineAccess::clearPersistentForFunc(coreEngine(ctx), pat);
            }
        }
        EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
        coreEngine(ctx).collectHandleCycles();
    }
    outs[0] = Value();
}

void rt_import(keel::ArrayRef<Value> args, keel::usize nargout,
               keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    auto fail = [](keel::StringRef msg) {
        throw numkit::Error(keel::format("import: {}", msg).c_str());
    };
    auto asString = [&](const Value &v, keel::usize i) -> keel::String {
        if (!v.isText())
            fail(keel::format("argument {} must be a string", i + 1));
        return v.toString();
    };
    auto parseSpec = [&](keel::StringRef spec, Import &imp) {
        if (spec.empty()) fail("empty import specifier");
        keel::usize pos = 0;
        while (pos < spec.size()) {
            keel::usize dot = spec.find('.', pos);
            keel::StringRef seg = (dot == keel::kInvalidIndex)
                                      ? spec.substr(pos)
                                      : spec.substr(pos, dot - pos);
            if (seg == "*") {
                if (dot != keel::kInvalidIndex)
                    fail(keel::format("'*' must be the last component in '{}'", spec));
                imp.wildcard = true;
                return;
            }
            if (seg.empty())
                fail(keel::format("empty path component in '{}'", spec));
            imp.path.push_back(keel::String::from(seg));
            if (dot == keel::kInvalidIndex) break;
            pos = dot + 1;
        }
        if (imp.path.empty()) fail(keel::format("missing path in '{}'", spec));
    };

    if (args.empty()) {
        auto *mr = ctx.engine->allocator();
        const auto &imps = ctx.env->activeImports();
        Value c = cells::create(imps.size(), 1u, mr);
        for (keel::usize i = 0u; i < imps.size(); ++i) {
            keel::String s;
            for (keel::usize k = 0u; k < imps[i].path.size(); ++k) {
                if (k > 0u) s.push_back('.');
                s.append(imps[i].path[k]);
            }
            if (imps[i].wildcard) {
                if (!s.empty()) s.push_back('.');
                s.push_back('*');
            }
            cells::atMut(c, i) = Value::fromString(s.as_ref(), mr);
        }
        outs[0] = keel::move(c);
        return;
    }
    if (nargout > 0u)
        throw Error("import: too many output arguments", 0, 0, "import", "", "numkit:import:nargout");

    if (args.size() == 3 && args[1].isText()
        && args[1].toString() == "as") {
        Import imp;
        keel::String s0 = asString(args[0], 0);
        parseSpec(s0, imp);
        if (imp.wildcard) fail("'as' alias is not allowed with wildcard import");
        imp.alias = asString(args[2], 2);
        if (imp.alias.empty()) fail("alias name must be non-empty");
        if (!EngineAccess::importTargetExists(coreEngine(ctx), imp))
            throw Error(keel::format("import: arguments to import must name existing packages, classes, or functions ('{}')", s0),
                        0, 0, "import", "", "numkit:import:notFound");
        ctx.env->pushImport(keel::move(imp));
        outs[0] = Value();
        return;
    }

    for (keel::usize i = 0; i < args.size(); ++i) {
        keel::String spec = asString(args[i], i);
        Import imp;
        parseSpec(spec, imp);
        if (!EngineAccess::importTargetExists(coreEngine(ctx), imp))
            throw Error(keel::format("import: arguments to import must name existing packages, classes, or functions ('{}')", spec),
                        0, 0, "import", "", "numkit:import:notFound");
        ctx.env->pushImport(keel::move(imp));
    }
    outs[0] = Value();
}

void rt_assignin(keel::ArrayRef<Value> args, keel::usize,
                  keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.size() != 3)
        throw numkit::Error("assignin: requires 3 arguments (workspace, name, value)");
    auto isScalarText = [](const Value &v) {
        return v.isChar() || (v.isString() && v.isScalar());
    };
    if (!isScalarText(args[0]))
        throw numkit::Error("assignin: workspace must be 'base' or 'caller'");
    if (!isScalarText(args[1]))
        throw numkit::Error("assignin: name must be a string");
    keel::String where = args[0].toString();
    keel::String name = args[1].toString();
    if (!isvarname(name.as_ref()) || name.size() > 63u)
        throw Error(keel::format("assignin: invalid variable name '{}'", name).c_str(),
                    0, 0, "assignin", "", "numkit:assignin:invalidVarName");
    if (where == "base") {
        coreEngine(ctx).assignInBase(name, args[2]);
    } else if (where == "caller") {
        if (coreEngine(ctx).callerDepth() < 1)
            throw numkit::Error(
                "assignin: 'caller' is not valid in the base workspace");
        ctx.engine->assignToCaller(1, name, args[2]);
    } else {
        throw numkit::Error(
            keel::format("assignin: workspace must be 'base' or 'caller', got '{}'", where).c_str());
    }
    outs[0] = Value();
}

void rt_inputname(keel::ArrayRef<Value> args, keel::usize,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.size() != 1)
        throw numkit::Error("inputname: requires one argument (k)");
    keel::f64 kd = args[0].toScalar();
    keel::i32 k = keel::as<keel::i32>(kd);
    if (keel::as<keel::f64>(k) != kd || k < 1)
        throw numkit::Error("inputname: k must be a positive integer");
    keel::String name = coreEngine(ctx).inputName(k);
    outs[0] = name.empty()
                  ? Value::matrix(0, 0, ValueType::CHAR, ctx.engine->allocator())
                  : Value::fromString(name, ctx.engine->allocator());
}

void rt_exist(keel::ArrayRef<Value> args, keel::usize,
              keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.empty())
        throw numkit::Error("exist requires a name argument");
    keel::String varName = args[0].toString();
    auto *env = ctx.env;
    EngineAccess::syncFrameToEnv(coreEngine(ctx), env);

    keel::String typeFilter;
    if (args.size() >= 2 && args[1].isText())
        typeFilter = args[1].toString();

    if (typeFilter == "class") {
        auto isBuiltinValueClass = [](keel::StringRef s) noexcept -> bool {
            static constexpr keel::StringRef kNames[] = {
                "double", "single", "logical", "char", "string", "cell", "struct",
                "int8", "uint8", "int16", "uint16", "int32", "uint32", "int64", "uint64",
                "function_handle"
            };
            for (keel::StringRef k : kNames) {
                if (s == k) return true;
            }
            return false;
        };
        bool found = isBuiltinValueClass(varName) || (ctx.engine->findClass(varName) != nullptr);
        if (!found) {
            keel::discard(EngineAccess::lookupUserFunction(coreEngine(ctx), varName, env));
            found = (ctx.engine->findClass(varName) != nullptr);
        }
        const keel::f64 c = found ? 8.0 : 0.0;
        outs[0] = Value::scalar(c, ctx.engine->allocator());
        return;
    }

    auto vfsExists = [&](keel::StringRef p) -> bool {
        try {
            auto rp = ctx.engine->resolvePath(p);
            return rp.fs && rp.fs->exists(rp.path);
        } catch (...) { return false; }
    };
    auto vfsIsDir = [&](keel::StringRef p) -> bool {
        try {
            auto rp = ctx.engine->resolvePath(p);
            if (!rp.fs) return false;
            auto st = rp.fs->stat(rp.path);
            return st && st->kind == FileStat::Kind::Directory;
        } catch (...) { return false; }
    };

    keel::f64 code = 0;
    bool isVar = (env->getLocal(varName) != nullptr);
    if (!isVar && env->isGlobal(varName)) {
        auto *gs = env->globalsEnv();
        isVar = (gs && gs->get(varName) != nullptr);
    }
    if (!isVar && env->isPersistent(varName)) {
        isVar = (env->get(varName) != nullptr);
    }
    bool isCls = (ctx.engine->findClass(varName) != nullptr);
    bool isFunc = coreEngine(ctx).hasFunction(varName);
    bool isToolboxFunc = !isFunc && (ctx.engine->findExternal(varName, env) != nullptr);

    auto findMFile = [&]() -> bool {
        for (const auto &dir : coreEngine(ctx).path()) {
            keel::String p = dir.clone();
            if (!p.empty() && p.back() != '/' && p.back() != '\\')
                p.push_back('/');
            p.append(varName);
            p.append(".m");
            if (vfsExists(p)) return true;
        }
        return false;
    };

    if (typeFilter.empty()) {
        if (isVar)                   code = 1;
        else if (isCls)              code = 8;
        else if (isFunc)             code = 5;
        else if (isToolboxFunc)      code = 2;
        else if (vfsExists(varName)) code = 2;
        else if (findMFile())        code = 2;
    } else if (typeFilter == "var") {
        if (isVar) code = 1;
    } else if (typeFilter == "builtin") {
        if (coreEngine(ctx).hasExternalFunction(varName)) code = 5;
    } else if (typeFilter == "file") {
        if (isToolboxFunc)           code = 2;
        else if (vfsExists(varName)) code = 2;
        else if (findMFile())        code = 2;
    } else if (typeFilter == "dir") {
        if (vfsIsDir(varName))       code = 7;
    } else if (args.size() >= 2) {
        throw Error(keel::format("exist: unknown searchType '{}'", typeFilter),
                    0, 0, "exist", "", "numkit:exist:badOptValue");
    }

    outs[0] = Value::scalar(code, ctx.engine->allocator());
}

void rt_clearvars(keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (nargout > 0u)
        throw numkit::Error("clearvars: too many output arguments", 0, 0, "clearvars", "", "numkit:clearvars:nargout");
    auto *env = ctx.env;
    EngineAccess::syncFrameToEnv(coreEngine(ctx), env);

    keel::Array<keel::String> candidates = env->localNames();
    for (const auto &p : env->persistentNames())
        candidates.push_back(p.clone());

    if (args.empty()) {
        for (const auto &n : candidates) env->remove(n);
        EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
        outs[0] = Value();
        return;
    }
    bool exceptMode = false;
    bool regexpMode = false;
    keel::Array<keel::String> pats;
    for (keel::usize i = 0; i < args.size(); ++i) {
        if (!args[i].isText()) continue;
        keel::String s = args[i].toString();
        if (s == "-except") { exceptMode = true; continue; }
        if (s == "-regexp") { regexpMode = true; continue; }
        pats.push_back(keel::move(s));
    }

    if (regexpMode) {
        keel::Array<keel::regex::Regex> res;
        for (const auto &patStr : pats) {
            auto compiled = keel::regex::Regex::compile(patStr);
            if (compiled.is_err()) {
                throw numkit::Error(
                    keel::format("clearvars -regexp: invalid pattern '{}' ({})",
                                 patStr,
                                 keel::regex::error_message(compiled.error().code)).c_str());
            }
            res.push_back(keel::move(compiled.value()));
        }
        for (const auto &n : candidates) {
            bool hit = false;
            for (const auto &re : res) {
                if (re.is_match(n)) { hit = true; break; }
            }
            if (exceptMode ? !hit : hit) env->remove(n);
        }
    } else {
        for (const auto &n : candidates) {
            bool hit = false;
            for (const auto &pat : pats) {
                if (matchClearGlob(pat, n)) { hit = true; break; }
            }
            if (exceptMode ? !hit : hit) env->remove(n);
        }
    }
    EngineAccess::syncEnvRemovalsToFrame(coreEngine(ctx), env);
    outs[0] = Value();
}

} // namespace

void registerWorkspaceRuntime(Engine &engine)
{
    engine.registerFunction("clear",     &rt_clear);
    engine.registerFunction("import",    &rt_import);
    engine.registerFunction("assignin",  &rt_assignin);
    engine.registerFunction("inputname", &rt_inputname);
    engine.registerFunction("exist",     &rt_exist);
    engine.registerFunction("clearvars", &rt_clearvars);
}

} // namespace numkit::lang
