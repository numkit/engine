// src/runtime/src/language/reflection.cpp
//
// Language runtime introspection, reflection, and OOP metadata.

#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/utf8.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/types.hpp>
#include <numkit/value/argcheck.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include "lang/lang_internal.hpp"

namespace numkit::lang {

namespace {

Value metaConcat(keel::ArrayRef<Value> v, keel::Allocator *mr)
{
    if (v.empty())
        return Value::Empty;
    return objects::concatN(v.data(), v.size(), Dims{v.size(), 1}, mr);
}

Value buildMetaProperty(const PropMeta &p, keel::Allocator *mr)
{
    auto *res = mr ? mr : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(res, res);
    st->props.put(keel::String::from("Name"), Value::fromString(p.name, mr));
    st->props.put(keel::String::from("GetAccess"), Value::fromString(p.getAccess, mr));
    st->props.put(keel::String::from("SetAccess"), Value::fromString(p.setAccess, mr));
    st->props.put(keel::String::from("Constant"), Value::logicalScalar(p.isConstant, mr));
    st->props.put(keel::String::from("Dependent"), Value::logicalScalar(p.isDependent, mr));
    return objects::create("meta.property", keel::move(st), /*isHandle=*/false, mr);
}

Value buildMetaMethod(const MethodMeta &m, keel::Allocator *mr)
{
    auto *res = mr ? mr : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(res, res);
    st->props.put(keel::String::from("Name"), Value::fromString(m.name, mr));
    st->props.put(keel::String::from("Static"), Value::logicalScalar(m.isStatic, mr));
    st->props.put(keel::String::from("Access"), Value::fromString(m.access, mr));
    st->props.put(keel::String::from("Abstract"), Value::logicalScalar(m.isAbstract, mr));
    return objects::create("meta.method", keel::move(st), /*isHandle=*/false, mr);
}

Value buildMetaClass(keel::StringRef cn, Engine &eng, keel::Allocator *mr)
{
    const BuiltinClass *cls = eng.findClass(cn);
    auto *res = mr ? mr : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(res, res);
    st->props.put(keel::String::from("Name"), Value::fromString(cn, mr));
    keel::Array<keel::String> sup;
    bool hasHandle = false;
    if (cls) {
        sup.reserve(cls->superclasses.size() + 1);
        for (const auto &s : cls->superclasses) {
            if (s == "handle")
                hasHandle = true;
            sup.push_back(s.clone());
        }
    }
    if (cls && cls->isHandle && !hasHandle)
        sup.push_back(keel::String::from("handle"));
    keel::Array<Value> supObjs;
    supObjs.reserve(sup.size());
    for (const auto &s : sup)
        supObjs.push_back(buildMetaClass(s, eng, mr)); // recurse over ancestors
    st->props.put(keel::String::from("SuperclassList"), metaConcat(supObjs, mr));
    keel::Array<Value> propObjs;
    if (cls) {
        propObjs.reserve(cls->propMeta.size());
        for (const auto &p : cls->propMeta)
            propObjs.push_back(buildMetaProperty(p, mr));
    }
    st->props.put(keel::String::from("PropertyList"), metaConcat(propObjs, mr));
    keel::Array<Value> methObjs;
    if (cls) {
        methObjs.reserve(cls->methodMeta.size());
        for (const auto &m : cls->methodMeta)
            methObjs.push_back(buildMetaMethod(m, mr));
    }
    st->props.put(keel::String::from("MethodList"), metaConcat(methObjs, mr));
    st->props.put(keel::String::from("Sealed"), Value::logicalScalar(cls && cls->isSealed, mr));
    st->props.put(keel::String::from("Abstract"), Value::logicalScalar(cls && cls->isAbstract, mr));
    return objects::create("meta.class", keel::move(st), /*isHandle=*/false, mr);
}

bool metaPropGet(const Value &self, keel::StringRef name, Value &out, CallContext &)
{
    const ObjectState *st = objects::stateConst(self);
    const Value *val = st->props.get(name);
    if (!val)
        return false;
    out = *val;
    return true;
}

void rt_functions(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                   CallContext &ctx)
{
    if (args.empty() || !args[0].isFuncHandle())
        throw numkit::Error("functions: argument must be a function handle");
    auto *mr = ctx.engine->allocator();
    auto s = structs::create(mr);
    const keel::StringRef name = fn_handle::nameRef(args[0]);
    const keel::StringRef src  = fn_handle::sourceRef(args[0]);
    const bool isAnon = !src.empty() || name.starts_with("__anon_");
    structs::fieldMut(s, "function") = Value::fromString(isAnon && !src.empty() ? src : name, mr);
    structs::fieldMut(s, "type")     = Value::fromString(isAnon ? "anonymous" : "simple", mr);
    structs::fieldMut(s, "file")     = Value::matrix(0u, 0u, ValueType::CHAR, mr);
    outs[0] = keel::move(s);
}

void rt_localfunctions(keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value> outs,
                        CallContext &ctx)
{
    outs[0] = cells::create(0, 1, ctx.engine->allocator());
}

void rt_class(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
               CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 1u, "class");
    argcheck::checkNargout(nargout, 1u, "class");
    outs[0] = Value::fromString(
        args[0].isObject() ? objects::classNameRef(args[0])
                           : keel::StringRef(mtypeName(args[0].type())),
        ctx.engine->allocator());
}

void rt_isa(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
             CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 2u, 2u, "isa");
    argcheck::checkNargout(nargout, 1u, "isa");
    const keel::StringRef target = args[1].asStringRef();
    const Value &x = args[0];
    bool result = false;
    if (x.isObject()) {
        const keel::StringRef cn = objects::classNameRef(x);
        result = (cn == target);
        const BuiltinClass *cls = ctx.engine->findClass(cn);
        if (!result && cls)
            for (const auto &s : cls->superclasses)
                if (s == target) {
                    result = true;
                    break;
                }
        if (!result && target == "handle" && cls && cls->isHandle)
            result = true;
    } else {
        const ValueType t = x.type();
        const keel::StringRef tn = keel::StringRef(mtypeName(t));
        const bool isFloat = (t == ValueType::DOUBLE || t == ValueType::SINGLE
                              || t == ValueType::COMPLEX || t == ValueType::COMPLEX_SINGLE);
        const bool isInt = (t == ValueType::INT8 || t == ValueType::INT16
                            || t == ValueType::INT32 || t == ValueType::INT64
                            || t == ValueType::UINT8 || t == ValueType::UINT16
                            || t == ValueType::UINT32 || t == ValueType::UINT64);
        if (tn == target)
            result = true;
        else if (target == "numeric")
            result = isFloat || isInt;
        else if (target == "float")
            result = isFloat;
        else if (target == "integer")
            result = isInt;
        else if (target == "MException")
            result = x.isStruct() && structs::hasField(x, "identifier")
                     && structs::hasField(x, "message") && structs::hasField(x, "stack");
    }
    outs[0] = Value::logicalScalar(result, ctx.engine->allocator());
}

void rt_isobject(keel::ArrayRef<Value> args, keel::usize nargout, keel::MutArrayRef<Value> outs,
                  CallContext &ctx)
{
    argcheck::checkNargin(args.size(), 1u, 1u, "isobject");
    argcheck::checkNargout(nargout, 1u, "isobject");
    const Value &x = args[0];
    const bool isMcos = x.isObject() || x.isString()
                        || (x.isStruct() && structs::hasField(x, "identifier")
                            && structs::hasField(x, "message") && structs::hasField(x, "stack"));
    outs[0] = Value::logicalScalar(isMcos, ctx.engine->allocator());
}

void rt_properties(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                    CallContext &ctx)
{
    if (args.empty())
        throw numkit::Error("properties requires an argument");
    const keel::StringRef cn = args[0].isObject() ? objects::classNameRef(args[0])
                                                  : args[0].asStringRef();
    const BuiltinClass *cls = ctx.engine->findClass(cn);
    if (cls && !cls->propMeta.empty()) {
        keel::Array<keel::String> pub;
        pub.reserve(cls->propMeta.size());
        for (const auto &pm : cls->propMeta)
            if (pm.getAccess == "public")
                pub.push_back(pm.name.clone());
        Value c = cells::create(pub.size(), 1, ctx.engine->allocator());
        for (keel::usize i = 0; i < pub.size(); ++i)
            cells::atMut(c, i) = Value::fromString(pub[i], ctx.engine->allocator());
        outs[0] = c;
        return;
    }
    const keel::usize n = cls ? cls->propNames.size() : 0;
    Value c = cells::create(n, 1, ctx.engine->allocator());
    for (keel::usize i = 0; i < n; ++i)
        cells::atMut(c, i) = Value::fromString(cls->propNames[i], ctx.engine->allocator());
    outs[0] = c;
}

void rt_methods(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                 CallContext &ctx)
{
    if (args.empty())
        throw numkit::Error("methods requires an argument");
    const keel::StringRef cn = args[0].isObject() ? objects::classNameRef(args[0])
                                                  : args[0].asStringRef();
    const BuiltinClass *cls = ctx.engine->findClass(cn);
    keel::Array<keel::String> names;
    if (cls)
        for (auto [key, val] : cls->methods) {
            keel::unused(val);
            bool hid = false;
            for (const auto &h : cls->hidden) {
                if (h == key) { hid = true; break; }
            }
            if (!hid)
                names.push_back(key.clone());
        }
    keel::sort(names);
    Value c = cells::create(names.size(), 1, ctx.engine->allocator());
    for (keel::usize i = 0; i < names.size(); ++i)
        cells::atMut(c, i) = Value::fromString(names[i], ctx.engine->allocator());
    outs[0] = c;
}

void rt_isprop(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                CallContext &ctx)
{
    if (args.size() < 2)
        throw Error("isprop: requires (obj, name)", 0, 0, "isprop", "",
                    "numkit:isprop:nargin");
    const BuiltinClass *cls =
        args[0].isObject() ? ctx.engine->findClass(objects::classNameRef(args[0])) : nullptr;
    auto has = [&](keel::StringRef n) {
        if (args[0].isObject()) {
            bool attHandled = false;
            bool attRes = engineImpl(coreEngine(ctx)).session->queryAttachmentHasProperty(args[0], n, attHandled);
            if (attHandled) return attRes;
        }
        if (!cls) return false;
        for (const auto &p : cls->propNames)
            if (p == n) return true;
        return false;
    };
    if (args[1].isCell()) {
        const keel::usize n = args[1].numel();
        Value r = Value::matrix(args[1].dims().rows(), args[1].dims().cols(),
                                ValueType::LOGICAL, ctx.engine->allocator());
        for (keel::usize i = 0; i < n; ++i)
            r.logicalSpanMut().data()[i] = has(cells::at(args[1], i).asStringRef()) ? 1 : 0;
        outs[0] = r;
    } else {
        outs[0] = Value::logicalScalar(has(args[1].asStringRef()), ctx.engine->allocator());
    }
}

void rt_ismethod(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                  CallContext &ctx)
{
    if (args.size() < 2)
        throw Error("ismethod: requires (obj, name)", 0, 0, "ismethod", "",
                    "numkit:ismethod:nargin");
    const keel::StringRef cn = args[0].isObject() ? objects::classNameRef(args[0])
                                                  : args[0].asStringRef();
    const BuiltinClass *cls = ctx.engine->findClass(cn);
    auto has = [&](keel::StringRef n) {
        return cls && cls->methods.contains(n);
    };
    if (args[1].isCell()) {
        const keel::usize n = args[1].numel();
        Value r = Value::matrix(args[1].dims().rows(), args[1].dims().cols(),
                                ValueType::LOGICAL, ctx.engine->allocator());
        for (keel::usize i = 0; i < n; ++i)
            r.logicalSpanMut().data()[i] = has(cells::at(args[1], i).asStringRef()) ? 1 : 0;
        outs[0] = r;
    } else {
        outs[0] = Value::logicalScalar(has(args[1].asStringRef()), ctx.engine->allocator());
    }
}

void rt_superclasses(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                      CallContext &ctx)
{
    if (args.empty())
        throw Error("superclasses: requires (obj or 'ClassName')", 0, 0,
                    "superclasses", "", "numkit:superclasses:nargin");
    const keel::StringRef cn = args[0].isObject() ? objects::classNameRef(args[0])
                                                  : args[0].asStringRef();
    const BuiltinClass *cls = ctx.engine->findClass(cn);
    keel::Array<keel::String> names;
    if (cls) {
        names.reserve(cls->superclasses.size() + 1);
        bool hasHandle = false;
        for (const auto &s : cls->superclasses) {
            if (s == "handle")
                hasHandle = true;
            names.push_back(s.clone());
        }
        if (cls->isHandle && !hasHandle)
            names.push_back(keel::String::from("handle"));
    }
    Value c = cells::create(names.size(), 1, ctx.engine->allocator());
    for (keel::usize i = 0; i < names.size(); ++i)
        cells::atMut(c, i) = Value::fromString(names[i], ctx.engine->allocator());
    outs[0] = c;
}

void rt_metaclass(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                   CallContext &ctx)
{
    if (args.empty())
        throw Error("metaclass: requires 1 argument", 0, 0, "metaclass", "",
                    "numkit:metaclass:nargin");
    auto *mr = ctx.engine->allocator();
    keel::StringRef cn;
    if (args[0].isObject()) {
        cn = objects::classNameRef(args[0]);
    } else if (args[0].isText()) {
        keel::StringRef cand = args[0].asStringRef();
        if (!ctx.engine->findClass(cand))
            keel::discard(engineImpl(coreEngine(ctx)).mfiles->lookupUserFunction(cand, ctx.env));
        if (ctx.engine->findClass(cand))
            cn = cand;
        else
            cn = mtypeName(args[0].type());
    } else {
        cn = mtypeName(args[0].type());
    }
    outs[0] = buildMetaClass(cn, coreEngine(ctx), mr);
}

void rt_metaClassFromName(keel::ArrayRef<Value> args, keel::usize,
                          keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (args.empty() || !args[0].isText())
        throw Error("meta.class.fromName: class name string required", 0, 0,
                    "meta.class.fromName", "", "numkit:meta:InvalidClassName");
    const keel::StringRef cand = args[0].asStringRef();
    if (!ctx.engine->findClass(cand))
        keel::discard(engineImpl(coreEngine(ctx)).mfiles->lookupUserFunction(cand, ctx.env));
    if (!ctx.engine->findClass(cand)) {
        outs[0] = objects::concatN(nullptr, 0, Dims{0, 0}, ctx.engine->allocator());
        return;
    }
    outs[0] = buildMetaClass(cand, coreEngine(ctx), ctx.engine->allocator());
}

void rt_nargin(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
               CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    if (args.empty()) {
        const keel::i64 n = engineImpl(eng).eval->currentFunctionNargin();
        if (n < 0)
            throw Error("nargin: not valid outside a function without arguments",
                        0, 0, "nargin", "", "numkit:nargin:outsideFunction");
        outs[0] = Value::scalar(keel::as<keel::f64>(n), ctx.engine->allocator());
        return;
    }
    if (args.size() != 1u)
        throw Error("nargin: requires 0 or 1 argument", 0, 0, "nargin", "",
                    "numkit:nargin:maxrhs");
    outs[0] = Value::scalar(keel::as<keel::f64>(engineImpl(eng).eval->queryFunctionArity(args[0], false)),
                            ctx.engine->allocator());
}

void rt_nargout(keel::ArrayRef<Value> args, keel::usize, keel::MutArrayRef<Value> outs,
                CallContext &ctx)
{
    Engine &eng = coreEngine(ctx);
    if (args.empty()) {
        const keel::i64 n = engineImpl(eng).eval->currentFunctionNargout();
        if (n < 0)
            throw Error("nargout: not valid outside a function without arguments",
                        0, 0, "nargout", "", "numkit:nargout:outsideFunction");
        outs[0] = Value::scalar(keel::as<keel::f64>(n), ctx.engine->allocator());
        return;
    }
    if (args.size() != 1u)
        throw Error("nargout: requires 0 or 1 argument", 0, 0, "nargout", "",
                    "numkit:nargout:maxrhs");
    outs[0] = Value::scalar(keel::as<keel::f64>(engineImpl(eng).eval->queryFunctionArity(args[0], true)),
                            ctx.engine->allocator());
}

void rt_namelengthmax(keel::ArrayRef<Value> args, keel::usize nargout,
                      keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (!args.empty())
        throw Error("namelengthmax: too many input arguments", 0, 0,
                    "namelengthmax", "", "numkit:namelengthmax:maxrhs");
    if (nargout > 1u)
        throw Error("namelengthmax: too many output arguments", 0, 0,
                    "namelengthmax", "", "numkit:namelengthmax:maxlhs");
    outs[0] = Value::scalar(2048.0, ctx.engine->allocator());
}

struct RegEntry {
    keel::StringRef name;
    void (*fn)(keel::ArrayRef<Value>, keel::usize, keel::MutArrayRef<Value>, CallContext &);
};

constexpr RegEntry kReflectionFns[] = {
    {"functions", &rt_functions},
    {"localfunctions", &rt_localfunctions},
    {"class", &rt_class},
    {"isa", &rt_isa},
    {"isobject", &rt_isobject},
    {"properties", &rt_properties},
    {"methods", &rt_methods},
    {"isprop", &rt_isprop},
    {"ismethod", &rt_ismethod},
    {"superclasses", &rt_superclasses},
    {"metaclass", &rt_metaclass},
    {"nargin", &rt_nargin},
    {"nargout", &rt_nargout},
    {"namelengthmax", &rt_namelengthmax},
};

} // namespace

void registerReflectionRuntime(Engine &engine)
{
    // ── meta.class / meta.property / meta.method / onCleanup ───────
    {
        BuiltinClass mp;
        mp.name = keel::String::from("meta.property");
        for (const keel::StringRef pn : {"Name", "GetAccess", "SetAccess", "Constant", "Dependent"})
            mp.propNames.push_back(keel::String::from(pn));
        mp.propGet = &metaPropGet;
        engine.registerClass(keel::move(mp));

        BuiltinClass mm;
        mm.name = keel::String::from("meta.method");
        for (const keel::StringRef pn : {"Name", "Static", "Access", "Abstract"})
            mm.propNames.push_back(keel::String::from(pn));
        mm.propGet = &metaPropGet;
        engine.registerClass(keel::move(mm));

        BuiltinClass mc;
        mc.name = keel::String::from("meta.class");
        for (const keel::StringRef pn : {"Name", "SuperclassList", "PropertyList", "MethodList",
                               "Sealed", "Abstract"})
            mc.propNames.push_back(keel::String::from(pn));
        mc.propGet = &metaPropGet;
        auto metaEqImpl = [](const Value &lhs, const Value &rhs, bool negate, keel::Allocator *mr) -> Value {
            if (!lhs.isObject() || !rhs.isObject()
                || objects::classNameRef(lhs) != "meta.class"
                || objects::classNameRef(rhs) != "meta.class")
                return Value::logicalScalar(negate, mr);
            auto metaName = [](const Value &v, keel::usize i) -> keel::StringRef {
                const ObjectState *st = objects::stateAt(v, i);
                const Value *np = st ? st->props.get("Name") : nullptr;
                return (np && np->isText()) ? np->asStringRef() : keel::StringRef{};
            };
            const keel::usize nl = objects::count(lhs);
            const keel::usize nr = objects::count(rhs);
            if (nl == 1u && nr == 1u) {
                const bool same = metaName(lhs, 0u) == metaName(rhs, 0u);
                return Value::logicalScalar(negate ? !same : same, mr);
            }
            const Dims &outDims = (nl >= nr) ? lhs.dims() : rhs.dims();
            Value res = Value::forDims(outDims, ValueType::LOGICAL, mr);
            keel::u8 *out = res.logicalSpanMut().data();
            for (keel::usize i = 0u; i < outDims.numel(); ++i) {
                const bool same = metaName(lhs, nl == 1u ? 0u : i) == metaName(rhs, nr == 1u ? 0u : i);
                out[i] = (negate ? !same : same) ? 1u : 0u;
            }
            return res;
        };
        auto mcEq = [metaEqImpl](Value &self, keel::ArrayRef<Value> a, keel::usize,
                                 keel::MutArrayRef<Value> o, CallContext &c) {
            const Value &lhs = a.size() >= 2u ? a[0] : self;
            const Value &rhs = a.size() >= 2u ? a[1] : (a.size() == 1u ? a[0] : Value::Empty);
            if (!o.empty()) o[0] = metaEqImpl(lhs, rhs, false, c.engine->allocator());
        };
        auto mcNe = [metaEqImpl](Value &self, keel::ArrayRef<Value> a, keel::usize,
                                 keel::MutArrayRef<Value> o, CallContext &c) {
            const Value &lhs = a.size() >= 2u ? a[0] : self;
            const Value &rhs = a.size() >= 2u ? a[1] : (a.size() == 1u ? a[0] : Value::Empty);
            if (!o.empty()) o[0] = metaEqImpl(lhs, rhs, true, c.engine->allocator());
        };
        mc.ops.put(keel::String::from("eq"), mcEq);
        mc.ops.put(keel::String::from("ne"), mcNe);
        mc.methods.put(keel::String::from("eq"), mcEq);
        mc.methods.put(keel::String::from("ne"), mcNe);
        engine.registerClass(keel::move(mc));
        engine.registerFunction("meta.class", "fromName", &rt_metaClassFromName);

        BuiltinClass oc;
        oc.name = keel::String::from("onCleanup");
        oc.isHandle = true;
        oc.propNames.push_back(keel::String::from("task"));
        oc.propGet = &metaPropGet;
        oc.construct = [](keel::ArrayRef<Value> args, CallContext &ctx) -> Value {
            if (args.size() != 1u || !args[0].isFuncHandle())
                throw Error("onCleanup: argument must be a function handle",
                            0, 0, "onCleanup", "", "numkit:onCleanup:InvalidArgument");
            return engineImpl(coreEngine(ctx)).classes->makeOnCleanup(args[0]);
        };
        oc.methods.put(keel::String::from("delete"),
                       [](Value &self, keel::ArrayRef<Value>, keel::usize,
                          keel::MutArrayRef<Value>, CallContext &ctx) {
                           const ObjectState *st = objects::stateConst(self);
                           if (!st) return;
                           if (const Value *task = st->props.get("task");
                               task && task->isFuncHandle()) {
                               keel::discard(ctx.engine->callFunctionHandleMulti(*task, {}, 0));
                           }
                       });
        engine.registerClass(keel::move(oc));
    }

    for (const auto &entry : kReflectionFns)
        engine.registerFunction(entry.name, entry.fn);
}

} // namespace numkit::lang
