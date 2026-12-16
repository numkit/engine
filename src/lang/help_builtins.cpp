// src/lang/help_builtins.cpp
//
// Help and introspection builtins (`help`, `doc`, `what`, `builtins`,
// `categories`, `inmem`) driven solely by runtime-registered help topics and
// active engine symbol tables.

#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <keel/hash_set.h>
#include <keel/string.h>

#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"
#include "engine/session_context.hpp"
#include "lang/lang_internal.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit::lang {

namespace {

keel::StringRef resolveTopicAlias(keel::StringRef query) noexcept
{
    if (query == "matrix" || query == "matrices") return "elmat";
    if (query == "str" || query == "strings" || query == "text") return "strfun";
    if (query == "math") return "elfun";
    if (query == "io" || query == "files") return "iofun";
    if (query == "dates" || query == "datetime") return "timefun";
    if (query == "tables") return "table";
    return query;
}

const DynamicHelpTopic *findTopic(const Engine &eng, keel::StringRef query)
{
    const keel::StringRef canonical = resolveTopicAlias(query);
    const auto &topics = engineImpl(eng).session->state().dynamicHelpTopics;
    for (const auto &t : topics) {
        if (t.category == query || t.category == canonical)
            return &t;
    }
    return nullptr;
}

const DynamicHelpItem *findTopicItem(const Engine &eng, keel::StringRef name,
                                     const DynamicHelpTopic **outTopic = nullptr)
{
    const auto &topics = engineImpl(eng).session->state().dynamicHelpTopics;
    for (const auto &t : topics) {
        for (const auto &it : t.items) {
            if (it.name == name) {
                if (outTopic) *outTopic = &t;
                return &it;
            }
        }
    }
    return nullptr;
}

keel::String formatAllTopics(const Engine &eng, keel::Allocator *alloc)
{
    keel::String out(alloc);
    out.append("Help topics:\n\n");
    const auto &topics = engineImpl(eng).session->state().dynamicHelpTopics;
    for (const auto &t : topics) {
        keel::format_into(out, "  {:<12} - {}\n", t.category, t.title);
    }
    if (topics.empty())
        out.append("  (no help topics registered)\n");
    out.append("\nUse help('<topic>') or help('<function>') for details.\n");
    return out;
}

keel::String formatTopicDetails(const DynamicHelpTopic &topic, keel::Allocator *alloc)
{
    keel::String out(alloc);
    keel::format_into(out, "{} - {}\n\n", topic.category, topic.title);
    for (const auto &it : topic.items) {
        keel::format_into(out, "  {:<18} {}\n", it.name, it.summary);
    }
    return out;
}

keel::String formatItemDetails(const DynamicHelpItem &item,
                               const DynamicHelpTopic *topic,
                               keel::Allocator *alloc)
{
    keel::String out(alloc);
    keel::format_into(out, " {}  {}\n", item.name, item.summary);
    if (!item.signature.empty())
        keel::format_into(out, "   Syntax: {}\n", item.signature);
    if (topic)
        keel::format_into(out, "   Topic:  {}\n", topic->category);
    return out;
}

keel::String helpTextForQuery(const Engine &eng, keel::StringRef query, keel::Allocator *alloc)
{
    if (query.empty())
        return formatAllTopics(eng, alloc);
    if (const DynamicHelpTopic *t = findTopic(eng, query))
        return formatTopicDetails(*t, alloc);
    const DynamicHelpTopic *owner = nullptr;
    if (const DynamicHelpItem *it = findTopicItem(eng, query, &owner))
        return formatItemDetails(*it, owner, alloc);
    if (engineImpl(eng).funcs->hasUserFunction(query))
        return keel::format(" {} is a user-defined function.\n", query);
    if (engineImpl(eng).funcs->hasExternalFunction(query))
        return keel::format(" {} is a built-in function.\n", query);
    return keel::format("'{}' not found. Type 'help' for a list of topics.\n", query);
}

void rt_help(keel::ArrayRef<Value> args, keel::usize nargout,
             keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    keel::String query(eng.allocator());
    if (!args.empty()) {
        if (!args[0].isText())
            throw Error("help: topic name must be a string",
                        0, 0, "help", "", "numkit:help:notString");
        query = args[0].toString();
    }
    keel::String txt = helpTextForQuery(eng, query.as_ref(), eng.allocator());
    if (nargout > 0) {
        outs[0] = Value::fromString(txt.as_ref(), eng.allocator());
    } else {
        eng.outputText(txt);
        outs[0] = Value();
    }
}

void rt_what(keel::ArrayRef<Value> args, keel::usize nargout,
             keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 0u, 1u, "what");
    argcheck::checkNargout(nargout, 1u, "what");
    Engine &eng = coreEngine(ctx);
    auto *mr = eng.allocator();

    auto toCellCol = [mr](keel::Array<keel::String> &items) {
        keel::sort(items.begin(), items.end());
        Value c = cells::create(items.size(), 1u, mr);
        for (keel::usize i = 0; i < items.size(); ++i)
            cells::atMut(c, i) = Value::fromString(items[i].as_ref(), mr);
        return c;
    };

    keel::String dirPath(mr);
    if (args.empty()) {
        dirPath = eng.cwd().empty() ? keel::String::from(".", mr) : eng.cwd().clone(mr);
    } else {
        if (!args[0].isText())
            throw Error("what: argument must be text", 0, 0, "what", "", "numkit:what:badArg");
        dirPath = args[0].toString();
    }

    keel::String resolvedDir = dirPath.clone(mr);
    if (!keel::fs_is_dir(resolvedDir.as_ref())) {
        auto rp = eng.resolvePath(dirPath.as_ref());
        if (!rp.path.empty() && keel::fs_is_dir(rp.path.as_ref()))
            resolvedDir = rp.path.clone(mr);
    }

    if (keel::fs_is_dir(resolvedDir.as_ref())) {
        keel::Array<keel::String> mFiles(mr), matFiles(mr), clsDirs(mr), pkgDirs(mr);
        keel::discard(keel::fs_read_dir(resolvedDir.as_ref(), [&](const keel::DirEntry &de) -> bool {
            if (de.is_dir) {
                if (de.name.starts_with("@") && de.name.size() > 1u)
                    clsDirs.push_back(keel::String::from(de.name.substr(1u), mr));
                else if (de.name.starts_with("+") && de.name.size() > 1u)
                    pkgDirs.push_back(keel::String::from(de.name.substr(1u), mr));
            } else if (de.is_file) {
                if (de.name.ends_with(".m"))
                    mFiles.push_back(keel::String::from(de.name, mr));
                else if (de.name.ends_with(".mat"))
                    matFiles.push_back(keel::String::from(de.name, mr));
            }
            return true;
        }));
        if (nargout > 0u) {
            Value st = structs::create(mr);
            structs::fieldMut(st, "path") = Value::fromString(resolvedDir.as_ref(), mr);
            structs::fieldMut(st, "m") = toCellCol(mFiles);
            structs::fieldMut(st, "mat") = toCellCol(matFiles);
            structs::fieldMut(st, "classes") = toCellCol(clsDirs);
            structs::fieldMut(st, "packages") = toCellCol(pkgDirs);
            outs[0] = keel::move(st);
        } else {
            keel::String out(mr);
            keel::format_into(out, "Files in {}:\n", resolvedDir);
            for (const auto &fn : mFiles) keel::format_into(out, "  {}\n", fn);
            eng.outputText(out);
            outs[0] = Value();
        }
        return;
    }

    const keel::String topic = args.empty() ? keel::String::from("lang", mr) : dirPath.clone(mr);
    const DynamicHelpTopic *t = findTopic(eng, topic.as_ref());

    keel::Array<keel::String> funcs(mr);
    if (t) {
        funcs.reserve(t->items.size());
        for (const auto &it : t->items)
            funcs.push_back(it.name.clone(mr));
    }
    if (nargout > 0) {
        Value st = structs::create(mr);
        structs::fieldMut(st, "path") = Value::fromString(t ? t->category.as_ref() : topic.as_ref(), mr);
        structs::fieldMut(st, "m") = toCellCol(funcs);
        structs::fieldMut(st, "mat") = cells::create(0, 1u, mr);
        structs::fieldMut(st, "classes") = cells::create(0, 1u, mr);
        structs::fieldMut(st, "packages") = cells::create(0, 1u, mr);
        outs[0] = keel::move(st);
        return;
    }

    keel::String out(mr);
    keel::format_into(out, "Functions in {}:\n", t ? t->category.as_ref() : topic.as_ref());
    for (const auto &fn : funcs)
        keel::format_into(out, "  {}\n", fn);
    eng.outputText(out);
    outs[0] = Value();
}

void rt_builtins(keel::ArrayRef<Value> args, keel::usize,
                 keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto *mr = eng.allocator();
    keel::Array<keel::String> names(mr);
    if (args.empty() || (args[0].isText() && args[0].toString().empty())) {
        keel::HashSet<keel::String> seen(mr);
        for (const auto &t : engineImpl(eng).session->state().dynamicHelpTopics) {
            for (const auto &it : t.items)
                seen.insert(it.name.clone(mr));
        }
        for (const auto &fn : engineImpl(eng).funcs->externalFunctionNames(mr))
            seen.insert(fn.clone(mr));
        names.reserve(seen.size());
        for (const auto &s : seen)
            names.push_back(s.clone(mr));
        keel::sort(names);
    } else if (args[0].isText()) {
        if (const DynamicHelpTopic *t = findTopic(eng, args[0].toString().as_ref())) {
            names.reserve(t->items.size());
            for (const auto &it : t->items)
                names.push_back(it.name.clone(mr));
        }
    }
    Value cellOut = cells::create(names.size(), 1u, mr);
    for (keel::usize i = 0; i < names.size(); ++i)
        cells::atMut(cellOut, i) = Value::fromString(names[i].as_ref(), mr);
    outs[0] = keel::move(cellOut);
}

void rt_categories(keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    if (!args.empty()) {
        if (args[0].isObject() && objects::classNameRef(args[0]) == "categorical") {
            if (const BuiltinClass *cls = eng.findClass("categorical")) {
                if (const ObjectMethod *m = cls->methods.get(keel::StringRef("categories"))) {
                    Value selfCopy = args[0];
                    (*m)(selfCopy, args.slice(1u), nargout, outs, ctx);
                    return;
                }
            }
        }
        throw Error("categories: input must be a categorical array",
                    0, 0, "categories", "", "numkit:categories:invalidInput");
    }
    auto *mr = eng.allocator();
    const auto &topics = engineImpl(eng).session->state().dynamicHelpTopics;
    Value cellOut = cells::create(topics.size(), 1u, mr);
    for (keel::usize i = 0; i < topics.size(); ++i)
        cells::atMut(cellOut, i) = Value::fromString(topics[i].category.as_ref(), mr);
    outs[0] = keel::move(cellOut);
}

void rt_inmem(keel::ArrayRef<Value>, keel::usize nargout,
              keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    auto *mr = eng.allocator();
    keel::Array<keel::String> fns = engineImpl(eng).funcs->userFunctionNames(mr);
    Value cellM = cells::create(fns.size(), 1u, mr);
    for (keel::usize i = 0; i < fns.size(); ++i)
        cells::atMut(cellM, i) = Value::fromString(fns[i].as_ref(), mr);
    if (nargout >= 2)
        outs[1] = cells::create(0u, 1u, mr);
    if (nargout >= 3)
        outs[2] = cells::create(0u, 1u, mr);
    outs[0] = keel::move(cellM);
}

} // namespace

void registerHelpBuiltins(Engine &engine)
{
    engine.registerFunction("help",       &rt_help);
    engine.registerFunction("doc",        &rt_help);
    engine.registerFunction("what",       &rt_what);
    engine.registerFunction("builtins",   &rt_builtins);
    engine.registerFunction("categories", &rt_categories);
    engine.registerFunction("inmem",      &rt_inmem);
}

} // namespace numkit::lang
