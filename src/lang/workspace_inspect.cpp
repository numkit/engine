// src/lang/workspace_inspect.cpp
//
// Workspace & MAT-file inspection builtins (`who`, `whos`).

#include <keel/algo.h>
#include <keel/arena.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/regex.h>
#include <keel/string.h>

#include "engine/engine_impl.hpp"
#include "common/environment.hpp"
#include "engine/eval_driver.hpp"
#include "lang/lang_internal.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/sys/host_hooks.hpp>
#include <numkit/sys/vfs.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/value_type.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::lang {

namespace {

keel::String globToRegexPattern(keel::StringRef glob, keel::Allocator *alloc)
{
    keel::String pat(alloc);
    pat.reserve(glob.size() * 2 + 4);
    pat.push_back('^');
    for (char ch : glob) {
        if (ch == '*') {
            pat.append(".*");
        } else if (ch == '?') {
            pat.push_back('.');
        } else {
            if (ch == '.' || ch == '+' || ch == '(' || ch == ')' || ch == '['
                || ch == ']' || ch == '{' || ch == '}' || ch == '^'
                || ch == '$' || ch == '|' || ch == '\\') {
                pat.push_back('\\');
            }
            pat.push_back(ch);
        }
    }
    pat.push_back('$');
    return pat;
}

keel::Array<keel::regex::Regex> compileNameFilters(keel::ArrayRef<Value> args,
                                                   keel::StringRef caller,
                                                   keel::Allocator *alloc)
{
    keel::Array<keel::regex::Regex> res(alloc);
    bool useRegexp = false;
    for (keel::usize i = 0; i < args.size(); ++i) {
        if (!args[i].isText()) continue;
        keel::String tok = args[i].toString();
        if (tok == "-regexp") {
            useRegexp = true;
            continue;
        }
        keel::String patStr = useRegexp ? keel::move(tok)
                                        : globToRegexPattern(tok.as_ref(), alloc);
        auto compiled = keel::regex::Regex::compile(patStr.as_ref());
        if (compiled.is_err()) {
            throw Error(keel::format("{}: invalid pattern '{}' ({})",
                                     caller, patStr,
                                     keel::regex::error_message(compiled.error().code)).c_str(),
                        0, 0, caller, "", keel::format_small<64>("numkit:{}:badPattern", caller));
        }
        res.push_back(keel::move(compiled.value()));
    }
    return res;
}

bool matchesCompiledFilters(keel::StringRef name,
                            keel::ArrayRef<keel::regex::Regex> filters)
{
    if (filters.empty())
        return true;
    for (const auto &re : filters) {
        if (re.is_match(name))
            return true;
    }
    return false;
}

void collectWorkspaceNames(Environment *env, keel::ArrayRef<Value> args,
                           keel::StringRef caller,
                           keel::Allocator *alloc, keel::Array<keel::String> &outNames)
{
    keel::HashSet<keel::String> uniqNames(alloc);
    auto isPseudo = [](keel::StringRef n) {
        return n == "nargin" || n == "nargout";
    };
    const auto filters = compileNameFilters(args, caller, alloc);
    auto consider = [&](keel::StringRef n) {
        if (!isPseudo(n) && matchesCompiledFilters(n, filters.as_ref()))
            uniqNames.insert(keel::String::from(n, alloc));
    };

    for (auto &n : env->localNames()) {
        const Value *lv = env->getLocal(n);
        if (!lv || lv->isUnset() || lv->isDeleted()) continue;
        consider(n.as_ref());
    }
    for (const auto &g : env->globalNames())
        if (env->get(g)) consider(g.as_ref());
    for (const auto &p : env->persistentNames())
        if (env->get(p)) consider(p.as_ref());

    outNames.reserve(uniqNames.size());
    for (const auto &n : uniqNames)
        outNames.push_back(n.clone(alloc));
    keel::sort(outNames);
}

struct WhosEntryView
{
    keel::String name;
    keel::Array<keel::usize> dims;
    keel::u64 bytes = 0;
    keel::String className;
    bool isGlobal = false;
    bool isSparse = false;
    bool isComplex = false;
    bool isPersistent = false;

    WhosEntryView clone(keel::Allocator *alloc = nullptr) const
    {
        return WhosEntryView{
            name.clone(alloc),
            dims.clone(alloc),
            bytes,
            className.clone(alloc),
            isGlobal,
            isSparse,
            isComplex,
            isPersistent,
        };
    }
};

keel::Array<sys::MatVarInfo> inspectFilteredMatVars(keel::ArrayRef<Value> args,
                                                     keel::StringRef caller,
                                                     keel::StringRef errId,
                                                     CallContext &ctx)
{
    if (args.size() < 2 || !args[1].isText())
        throw Error(keel::format("{} -file requires a filename", caller).c_str(),
                    0, 0, caller, "", errId);
    const keel::String fname = args[1].toString();
    auto rp = ctx.engine->resolvePath(fname);
    if (!rp.fs || !rp.fs->exists(rp.path))
        throw Error(keel::format("{}: file not found: '{}'", caller, fname).c_str(),
                    0, 0, caller, "", errId);
    auto inspector = ctx.engine->matFileInspector();
    if (!inspector) {
        keel::String id = keel::format("numkit:{}:noMatInspector", caller);
        throw Error(keel::format("{}: MAT-file inspection requires the io module to be loaded", caller).c_str(),
                    0, 0, caller, "", id);
    }
    auto *mr = ctx.engine->allocator();
    keel::Array<sys::MatVarInfo> allVars(mr);
    if (!inspector(rp, allVars, mr)) {
        throw Error(keel::format("{}: unable to read MAT-file '{}'", caller, fname).c_str(),
                    0, 0, caller, "", errId);
    }
    keel::Array<sys::MatVarInfo> filtered(mr);
    keel::ArrayRef<Value> filterArgs = (args.size() > 2u)
        ? keel::ArrayRef<Value>(args.data() + 2, args.size() - 2u)
        : keel::ArrayRef<Value>{};
    const auto filters = compileNameFilters(filterArgs, caller, mr);
    for (const auto &v : allVars) {
        if (matchesCompiledFilters(v.name.as_ref(), filters.as_ref()))
            filtered.push_back(v.clone(mr));
    }
    return filtered;
}

Value buildWhosStructArray(keel::ArrayRef<WhosEntryView> entries, keel::Allocator *mr)
{
    Value sa = structs::createArray(entries.size(), 1, mr);
    for (keel::usize idx = 0; idx < entries.size(); ++idx) {
        const auto &e = entries[idx];
        const keel::usize nd = e.dims.size() >= 2 ? e.dims.size() : 2u;
        Value sz = Value::matrix(1, nd, ValueType::DOUBLE, mr);
        if (e.dims.empty()) {
            sz.dataMut<keel::f64>()[0] = 0.0;
            sz.dataMut<keel::f64>()[1] = 0.0;
        } else if (e.dims.size() == 1) {
            sz.dataMut<keel::f64>()[0] = 1.0;
            sz.dataMut<keel::f64>()[1] = keel::as<keel::f64>(e.dims[0]);
        } else {
            for (keel::usize k = 0; k < e.dims.size(); ++k)
                sz.dataMut<keel::f64>()[k] = keel::as<keel::f64>(e.dims[k]);
        }
        Value nest = structs::create(mr);
        structs::fieldMut(nest, "function") = Value::fromString("", mr);
        structs::fieldMut(nest, "level") = Value::scalar(0.0, mr);
        structs::setField(sa, idx, "name", Value::fromString(e.name.as_ref(), mr));
        structs::setField(sa, idx, "size", keel::move(sz));
        structs::setField(sa, idx, "bytes", Value::scalar(keel::as<keel::f64>(e.bytes), mr));
        structs::setField(sa, idx, "class", Value::fromString(e.className.as_ref(), mr));
        structs::setField(sa, idx, "global", Value::logicalScalar(e.isGlobal, mr));
        structs::setField(sa, idx, "sparse", Value::logicalScalar(e.isSparse, mr));
        structs::setField(sa, idx, "complex", Value::logicalScalar(e.isComplex, mr));
        structs::setField(sa, idx, "nesting", keel::move(nest));
        structs::setField(sa, idx, "persistent", Value::logicalScalar(e.isPersistent, mr));
    }
    return sa;
}

keel::String formatWhosTable(keel::ArrayRef<WhosEntryView> entries, keel::Allocator *alloc)
{
    keel::String out(alloc);
    if (entries.empty())
        return out;
    out.append("  Name      Size             Bytes  Class     Attributes\n\n");
    for (const auto &e : entries) {
        keel::String sizeStr(alloc);
        if (e.dims.empty()) {
            sizeStr.assign("0x0");
        } else if (e.dims.size() == 1) {
            keel::format_into(sizeStr, "1x{}", e.dims[0]);
        } else {
            for (keel::usize k = 0; k < e.dims.size(); ++k) {
                if (k > 0) sizeStr.push_back('x');
                keel::format_into(sizeStr, "{}", e.dims[k]);
            }
        }
        keel::String bytesStr = keel::format("{}", e.bytes);
        keel::StringRef attrStr;
        if (e.isGlobal) attrStr = "global";
        else if (e.isPersistent) attrStr = "persistent";

        out.append("  ");
        out.append(e.name);
        for (keel::usize i = e.name.size(); i < 10; ++i) out.push_back(' ');
        out.append(sizeStr);
        for (keel::usize i = sizeStr.size(); i < 17; ++i) out.push_back(' ');
        for (keel::usize i = bytesStr.size(); i < 5; ++i) out.push_back(' ');
        out.append(bytesStr);
        out.append("  ");
        out.append(e.className);
        for (keel::usize i = e.className.size(); i < 10; ++i) out.push_back(' ');
        out.append(attrStr);
        out.push_back('\n');
    }
    out.push_back('\n');
    return out;
}

void rt_who(keel::ArrayRef<Value> args, keel::usize nargout,
            keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargout(nargout, 1u, "who");
    auto *env = ctx.env;
    engineImpl(coreEngine(ctx)).eval->syncFrameToEnv(env);

    if (!args.empty() && args[0].isText() && args[0].toString() == "-file") {
        auto vars = inspectFilteredMatVars(args, "who", "numkit:who:badFile", ctx);
        if (nargout > 0) {
            auto *mr = ctx.engine->allocator();
            Value c = cells::create(vars.size(), 1, mr);
            for (keel::usize i = 0; i < vars.size(); ++i)
                cells::atMut(c, i) = Value::fromString(vars[i].name.as_ref(), mr);
            outs[0] = keel::move(c);
            return;
        }
        keel::String out(ctx.engine->allocator());
        if (!vars.empty()) {
            out.append("\nYour variables are:\n\n");
            for (const auto &v : vars) {
                out.append(v.name);
                out.append("  ");
            }
            out.append("\n\n");
        }
        coreEngine(ctx).outputText(out);
        outs[0] = Value();
        return;
    }

    keel::ArenaTemp scratch = keel::get_scratch(ctx.engine->allocator());
    keel::Array<keel::String> names(scratch.allocator());
    collectWorkspaceNames(env, args, "who", scratch.allocator(), names);

    if (nargout > 0) {
        auto *mr = ctx.engine->allocator();
        Value c = cells::create(names.size(), 1, mr);
        for (keel::usize i = 0; i < names.size(); ++i)
            cells::atMut(c, i) = Value::fromString(names[i], mr);
        outs[0] = keel::move(c);
        return;
    }

    keel::String out(scratch.allocator());
    if (!names.empty()) {
        out.append("\nYour variables are:\n\n");
        for (const auto &n : names) {
            out.append(n);
            out.append("  ");
        }
        out.append("\n\n");
    }
    coreEngine(ctx).outputText(out);
    outs[0] = Value();
}

void rt_whos(keel::ArrayRef<Value> args, keel::usize nargout,
             keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargout(nargout, 1u, "whos");
    auto *env = ctx.env;
    engineImpl(coreEngine(ctx)).eval->syncFrameToEnv(env);

    if (!args.empty() && args[0].isText() && args[0].toString() == "-file") {
        auto *mr = ctx.engine->allocator();
        auto vars = inspectFilteredMatVars(args, "whos", "numkit:whos:badFile", ctx);
        keel::Array<WhosEntryView> entries(mr);
        entries.reserve(vars.size());
        for (const auto &v : vars) {
            const keel::i32 nd = keel::max(2, v.dims.ndim());
            keel::Array<keel::usize> dims(mr);
            dims.reserve(keel::as<keel::usize>(nd));
            for (keel::i32 k = 0; k < nd; ++k)
                dims.push_back(v.dims.dim(k));
            entries.push_back(WhosEntryView{
                v.name.clone(mr),
                keel::move(dims),
                keel::as<keel::u64>(v.bytes),
                keel::String::from(mtypeName(v.type), mr),
                false,
                false,
                v.isComplex,
                false,
            });
        }
        if (nargout > 0) {
            outs[0] = buildWhosStructArray(entries.as_ref(), mr);
        } else {
            coreEngine(ctx).outputText(formatWhosTable(entries.as_ref(), mr));
            outs[0] = Value();
        }
        return;
    }

    keel::ArenaTemp scratch = keel::get_scratch(ctx.engine->allocator());
    keel::Array<keel::String> names(scratch.allocator());
    collectWorkspaceNames(env, args, "who", scratch.allocator(), names);

    keel::Array<WhosEntryView> entries(scratch.allocator());
    entries.reserve(names.size());
    for (const auto &n : names) {
        if (auto *val = env->get(n)) {
            const auto &d = val->dims();
            const keel::i32 nd = keel::max(2, d.ndim());
            keel::Array<keel::usize> dims(scratch.allocator());
            dims.reserve(keel::as<keel::usize>(nd));
            for (keel::i32 k = 0; k < nd; ++k)
                dims.push_back(d.dim(k));
            entries.push_back(WhosEntryView{
                n.clone(scratch.allocator()),
                keel::move(dims),
                keel::as<keel::u64>(val->deepBytes()),
                keel::String::from(mtypeName(val->type()), scratch.allocator()),
                env->isGlobal(n),
                val->isSparse(),
                val->isComplex(),
                env->isPersistent(n),
            });
        }
    }

    if (nargout > 0) {
        outs[0] = buildWhosStructArray(entries.as_ref(), ctx.engine->allocator());
        return;
    }

    coreEngine(ctx).outputText(formatWhosTable(entries.as_ref(), scratch.allocator()));
    outs[0] = Value();
}

} // namespace

void registerWorkspaceInspectRuntime(Engine &engine)
{
    engine.registerFunction("who",  &rt_who);
    engine.registerFunction("whos", &rt_whos);
}

} // namespace numkit::lang
