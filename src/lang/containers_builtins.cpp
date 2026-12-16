// src/lang/containers_builtins.cpp
//
// Builtin and class registration for cell, struct, dictionary, and containers.Map.

#include "lang/lang_internal.hpp"

#include <keel/core.h>
#include <keel/format.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/string.h>

#include <numkit/engine/engine.hpp>
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include <numkit/sys/bind.hpp>
#include <numkit/sys/plugin.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/containers.hpp>
#include <numkit/value/datatypes.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/text_format.hpp>
#include <numkit/value/cell_ops.hpp>

namespace numkit::lang {
namespace {

keel::Allocator *ctxAlloc(CallContext &ctx) noexcept
{
    return ctx.engine ? ctx.engine->allocator() : nullptr;
}

Value isfieldOp(const Value &s, const Value &f, keel::Allocator *mr) { return numkit::isfield(s, f, mr); }
Value rmfieldOp(const Value &s, const Value &f, keel::Allocator *mr) { return numkit::rmfield(s, f, mr); }

void fnCell(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, "cell");
    argcheck::checkNargout(nargout, 1u, "cell");
    if (!outs.empty()) outs[0] = numkit::cell(args, ctxAlloc(ctx));
}

void fnMat2cell(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2u, "mat2cell");
    argcheck::checkNargout(nargout, 1u, "mat2cell");
    if (!outs.empty()) outs[0] = numkit::mat2cell(args[0], args.slice(1u), ctxAlloc(ctx));
}

void fnDeal(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &)
{
    argcheck::checkNargin(args.size(), 1u, "deal");
    const keel::usize effOut = keel::max<keel::usize>(nargout, keel::usize{1u});
    if (args.size() != 1u && args.size() != effOut) {
        throw Error("deal: the number of outputs should match the number of inputs.",
                    0, 0, "deal", "", "numkit:deal:narginNargoutMismatch");
    }
    if (args.size() == 1u) {
        for (keel::usize i = 0u; i < nargout && i < outs.size(); ++i)
            outs[i] = args[0];
        return;
    }
    const keel::usize n = keel::min(nargout, args.size());
    for (keel::usize i = 0u; i < n && i < outs.size(); ++i)
        outs[i] = args[i];
}

namespace {

void dispCellRecursive(Engine &eng, const Value &c, keel::StringRef prefix)
{
    if (!c.isCell()) return;
    const keel::usize rows = c.dims().rows();
    const keel::usize cols = c.dims().cols();
    const bool isMat = (rows > 1u && cols > 1u) || (c.dims().ndim() > 2);
    if (c.isEmpty()) {
        eng.outputText(keel::format("{} = {{}}\n", prefix).as_ref());
        return;
    }
    for (keel::usize i = 0u; i < c.numel(); ++i) {
        const keel::String sub = isMat
            ? keel::format("{}{{{},{}}}", prefix, (i % rows) + 1u, (i / rows) + 1u)
            : keel::format("{}{{{}}}", prefix, i + 1u);
        const Value &elem = cells::at(c, i);
        if (elem.isCell() && !elem.isEmpty()) {
            dispCellRecursive(eng, elem, sub.as_ref());
        } else {
            eng.outputText(keel::format("{} =\n", sub).as_ref());
            keel::String disp = formatDisplay(elem, "", eng.displayFormat());
            disp.push_back('\n');
            eng.outputText(disp.as_ref());
        }
    }
}

} // namespace

void fnCelldisp(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value>, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 2u, "celldisp");
    argcheck::checkNargout(nargout, 0u, "celldisp");
    const Value &c = args[0];
    if (!c.isCell())
        throw Error("celldisp: input must be a cell", 0, 0, "celldisp", "", "numkit:celldisp:notCell");
    keel::String name;
    if (args.size() >= 2u) {
        if (!args[1].isText())
            throw Error("celldisp: second argument must be text", 0, 0, "celldisp", "", "numkit:celldisp:badName");
        name = args[1].toString();
    } else {
        name = engineImpl(coreEngine(ctx)).eval->currentBuiltinArgName(1u);
    }
    if (name.empty())
        name = keel::String::from("ans");
    if (ctx.engine)
        dispCellRecursive(coreEngine(ctx), c, name.as_ref());
}

void fnStruct(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargout(nargout, 1u, "struct");
    if (!outs.empty()) {
        outs[0] = args.empty() ? numkit::structure(ctxAlloc(ctx))
                               : numkit::structure(args, ctxAlloc(ctx));
    }
}

void fnGetfield(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2u, "getfield");
    argcheck::checkNargout(nargout, 1u, "getfield");
    if (!outs.empty()) outs[0] = numkit::getfieldChain(args[0], args.slice(1u), ctxAlloc(ctx));
}

void fnSetfield(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 3u, "setfield");
    argcheck::checkNargout(nargout, 1u, "setfield");
    if (!outs.empty()) outs[0] = numkit::setfieldChain(args[0], args.slice(1u), ctxAlloc(ctx));
}

void fnOrderfields(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 2u, "orderfields");
    argcheck::checkNargout(nargout, 2u, "orderfields");
    const keel::usize want = keel::min(keel::max(nargout, keel::usize{1u}), outs.size());
    const Value orderArg = (args.size() >= 2u) ? args[1] : Value{};
    numkit::orderfields(args[0], orderArg, keel::MutArrayRef<Value>(outs.data(), want), ctxAlloc(ctx));
}

void fnLookup(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2u, 4u, "lookup");
    argcheck::checkNargout(nargout, 1u, "lookup");
    Value fallback;
    if (args.size() == 3u) {
        fallback = args[2];
    } else if (args.size() == 4u) {
        if (!args[2].isText() || !args[2].asStringRef().equals_ignore_ascii_case("FallbackValue"))
            throw Error("lookup: expected 'FallbackValue' option", 0, 0, "lookup", "", "numkit:lookup:badOption");
        fallback = args[3];
    }
    if (!outs.empty()) outs[0] = containers::lookup(args[0], args[1], fallback, ctxAlloc(ctx));
}

keel::StringRef dictKeyTypeName(const Value &self)
{
    const Value ks = containers::keys(self);
    return (ks.type() == ValueType::DOUBLE) ? keel::StringRef("double") : keel::StringRef("string");
}

keel::StringRef mapKeyTypeName(const Value &self)
{
    if (containers::count(self) == 0u)
        return "char";
    const Value ks = containers::keys(self);
    return (ks.isCell() && ks.numel() > 0u && cells::at(ks, 0u).type() == ValueType::DOUBLE)
               ? keel::StringRef("double")
               : keel::StringRef("char");
}

keel::StringRef containerValTypeName(const Value &self)
{
    if (!containers::isconfigured(self).toBool() || containers::count(self) == 0u)
        return "any";
    const Value vs = containers::values(self);
    if (vs.type() == ValueType::DOUBLE)
        return "double";
    if (vs.isCell() && vs.numel() > 0u)
        return mtypeName(cells::at(vs, vs.numel() - 1u).type());
    return "any";
}

void registerDictionaryAndMapClasses(PluginContext &ctx)
{
    keel::Allocator *clsAlloc = ctx.allocator();
    auto put = [clsAlloc](BuiltinClass &cls, keel::StringRef name, ObjectMethod fn) {
        cls.methods.put(keel::String::from(name, clsAlloc), keel::move(fn));
    };
    auto subsrefFn = [](Value &s, keel::ArrayRef<Value> a, keel::usize, keel::MutArrayRef<Value> o, CallContext &) {
        if (a.empty()) throw Error("key subscript required");
        if (!o.empty()) o[0] = containers::get(s, a[0]);
    };
    auto subsasgnFn = [](Value &s, keel::ArrayRef<Value> a, keel::usize, keel::MutArrayRef<Value>, CallContext &) {
        if (a.size() < 2u) throw Error("key and value required for assignment");
        containers::set(s, a[0], a[a.size() - 1u]);
    };
    auto mKeys = [](Value &s, keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
        if (!o.empty()) o[0] = containers::keys(s, ctxAlloc(c));
    };
    auto mVals = [](Value &s, keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
        if (!o.empty()) o[0] = containers::values(s, ctxAlloc(c));
    };
    auto mIsKey = [](Value &s, keel::ArrayRef<Value> a, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
        if (a.empty()) throw Error("isKey: key required");
        if (!o.empty()) o[0] = containers::isKey(s, a[0], ctxAlloc(c));
    };
    auto mCount = [](Value &s, keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
        if (!o.empty()) o[0] = containers::numEntries(s, ctxAlloc(c));
    };
    auto mRemove = [](Value &s, keel::ArrayRef<Value> a, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
        if (a.empty()) throw Error("remove: key required");
        Value r = containers::remove(s, a[0], ctxAlloc(c));
        if (!o.empty()) o[0] = keel::move(r);
    };

    if (!ctx.findClass("dictionary")) {
        BuiltinClass dict;
        dict.name = keel::String::from("dictionary", clsAlloc);
        dict.isHandle = false;
        dict.construct = [](keel::ArrayRef<Value> a, CallContext &c) -> Value {
            return (a.size() >= 2u) ? containers::makeDictionary(a[0], a[1], ctxAlloc(c))
                                    : containers::makeDictionary(ctxAlloc(c));
        };
        dict.subsref = subsrefFn;
        dict.subsasgn = subsasgnFn;
        put(dict, "numEntries", mCount);
        put(dict, "isKey", mIsKey);
        put(dict, "keys", mKeys);
        put(dict, "values", mVals);
        put(dict, "remove", mRemove);
        put(dict, "entries", [](Value &s, keel::ArrayRef<Value> a, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
            if (!o.empty()) o[0] = containers::entries(s, a.empty() ? Value{} : a[0], ctxAlloc(c));
        });
        put(dict, "insert", [](Value &s, keel::ArrayRef<Value> a, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
            if (a.size() < 2u) throw Error("dictionary.insert: key and value required");
            if (!o.empty()) o[0] = containers::insert(s, a[0], a[1], ctxAlloc(c));
        });
        put(dict, "lookup", [](Value &s, keel::ArrayRef<Value> a, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
            if (a.empty()) throw Error("dictionary.lookup: key required");
            if (!o.empty()) o[0] = containers::lookup(s, a[0], a.size() >= 3u ? a[2] : Value{}, ctxAlloc(c));
        });
        auto mCfg = [](Value &s, keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> o, CallContext &c) {
            if (!o.empty()) o[0] = containers::isconfigured(s, ctxAlloc(c));
        };
        put(dict, "isConfigured", mCfg);
        put(dict, "isconfigured", mCfg);
        dict.dispText = [](const Value &self) -> keel::String {
            return keel::format("  dictionary ({} --> {}) with {} entries:\n",
                                dictKeyTypeName(self), containerValTypeName(self), containers::count(self));
        };
        ctx.registerClass(keel::move(dict));
    }

    if (!ctx.findClass("containers.Map")) {
        BuiltinClass cm;
        cm.name = keel::String::from("containers.Map", clsAlloc);
        cm.isHandle = true;
        for (const keel::StringRef pn : {"Count", "KeyType", "ValueType"})
            cm.propNames.push_back(keel::String::from(pn, clsAlloc));
        cm.construct = [](keel::ArrayRef<Value> args, CallContext &cctx) -> Value {
            return containers::makeContainersMap(args, ctxAlloc(cctx));
        };
        cm.subsref = subsrefFn;
        cm.subsasgn = subsasgnFn;
        put(cm, "keys", mKeys);
        put(cm, "values", mVals);
        put(cm, "isKey", mIsKey);
        put(cm, "length", mCount);
        put(cm, "remove", mRemove);
        cm.propGet = [](const Value &self, keel::StringRef name, Value &out, CallContext &c) -> bool {
            keel::Allocator *mr = ctxAlloc(c);
            if (name == "Count") {
                out = Value::scalar(keel::as<keel::f64>(containers::count(self)), mr);
                return true;
            }
            if (name == "KeyType") {
                out = Value::fromString(mapKeyTypeName(self), mr);
                return true;
            }
            if (name == "ValueType") {
                out = Value::fromString(containerValTypeName(self), mr);
                return true;
            }
            return false;
        };
        cm.dispText = [](const Value &self) -> keel::String {
            return keel::format("  Map with properties:\n\n        Count: {}\n      KeyType: {}\n    ValueType: {}\n",
                                containers::count(self), mapKeyTypeName(self), containerValTypeName(self));
        };
        ctx.registerClass(keel::move(cm));
    }
}

} // namespace

void registerContainerBuiltins(PluginContext &ctx)
{
    static constexpr BuiltinEntry kCellStructEntries[] = {
        {"cell",        &fnCell},
        sys::entryN<"num2cell", 1u, 2u, &numkit::num2cell>(),
        sys::entry<"cell2mat", &numkit::cell2mat>(),
        {"mat2cell",    &fnMat2cell},
        sys::entry<"iscellstr", &numkit::iscellstr>(),
        sys::entry<"cellstr", &numkit::cellstr>(),
        {"deal",        &fnDeal},
        {"celldisp",    &fnCelldisp},
        {"struct",      &fnStruct},
        sys::entry<"fieldnames", &numkit::fieldnames>(),
        sys::entry<"isfield", &isfieldOp>(),
        sys::entry<"rmfield", &rmfieldOp>(),
        {"getfield",    &fnGetfield},
        {"setfield",    &fnSetfield},
        {"orderfields", &fnOrderfields},
        sys::entry<"struct2cell", &numkit::struct2cell>(),
        sys::entryN<"cell2struct", 2u, 3u, &numkit::cell2struct>(),
    };
    ctx.registerFunctions("", keel::ArrayRef<BuiltinEntry>(kCellStructEntries));

    registerDictionaryAndMapClasses(ctx);

    static constexpr BuiltinEntry kDictMapEntries[] = {
        sys::entry<"numEntries", &containers::numEntries>(),
        sys::entry<"isconfigured", &containers::isconfigured>(),
        sys::entry<"isConfigured", &containers::isconfigured>(),
        sys::entryN<"entries", 1u, 2u, &containers::entries>(),
        sys::entry<"keys", &containers::keys>(),
        sys::entry<"values", &containers::values>(),
        sys::entry<"isKey", &containers::isKey>(),
        sys::entry<"insert", &containers::insert>(),
        sys::entry<"remove", &containers::remove>(),
        {"lookup", &fnLookup},
    };
    ctx.registerFunctions("", keel::ArrayRef<BuiltinEntry>(kDictMapEntries));
}

} // namespace numkit::lang
