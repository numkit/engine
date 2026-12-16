// modules/numkit/src/engine/classdef_methods.cpp
// classdef runtime hooks (property getters/setters, constructors, methods,
// operators, subsref/subsasgn, enum/handle defaults, reflection metadata,
// and BuiltinClass synthesis).
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/number.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "common/runtime_utils.hpp"

namespace numkit {

namespace {

// Attribute string for reflection (metaclass / meta.property / meta.method
// GetAccess/SetAccess/Access).
keel::StringRef accessName(Access a)
{
    switch (a) {
    case Access::Private:   return "private";
    case Access::Protected: return "protected";
    case Access::Immutable: return "immutable";
    default:                return "public";
    }
}

bool isMemberHidden(const ClassDefDesc &desc, keel::StringRef name)
{
    for (const auto &h : desc.hiddenMembers)
        if (h == name)
            return true;
    return false;
}

keel::StringRef leafOfMethodName(keel::StringRef qualified)
{
    const keel::usize sep = qualified.rfind('>');
    return (sep != keel::kInvalidIndex) ? qualified.substr(sep + 1) : qualified;
}

void copyCallResults(keel::ArrayRef<Value> results, keel::usize nout,
                     keel::MutArrayRef<Value> outs)
{
    const keel::usize writeN = keel::min(nout, results.size());
    for (keel::usize i = 0; i < writeN && i < outs.size(); ++i)
        outs[i] = results[i];
}

struct AccessorGuard
{
    ClassSystem &classes;
    AccessorGuard(ClassSystem &c, keel::StringRef accessorName)
        : classes(c)
    {
        classes.pushPropAccessor(accessorName);
    }
    ~AccessorGuard() { classes.popPropAccessor(); }
    AccessorGuard(const AccessorGuard &) = delete;
    AccessorGuard &operator=(const AccessorGuard &) = delete;
};

// ── Named runtime hooks backing synthesized BuiltinClass entries ─────────

bool classPropGet(const ClassDefDesc &desc, const Value &self, keel::StringRef nameRef,
                  Value &out, CallContext &ctx)
{
    ensureValidHandleObject(self);
    auto &impl = engineImpl(coreEngine(ctx));
    if (desc.anyNonPublicProp) {
        if (const PropInfo *pi = findProp(desc, nameRef);
            pi && pi->getAccess != Access::Public) {
            enforceAccess(*impl.classes, pi->getAccess, pi->declClass, "property", nameRef);
        }
    }
    if (const auto *gp = desc.getters.get(nameRef);
        gp && !impl.classes->isPropAccessorActive((*gp)->name)) {
        AccessorGuard guard(*impl.classes, (*gp)->name);
        auto r = impl.classes->invokeClassMethod(**gp, keel::ArrayRef<Value>(&self, 1), 1);
        out = r.empty() ? Value() : keel::move(r[0]);
        return true;
    }
    const auto *st = objects::stateConst(self);
    if (!st)
        return false;
    const Value *vp = st->props.get(nameRef);
    if (!vp)
        return false;
    out = *vp;
    return true;
}

bool classPropSet(const ClassDefDesc &desc, Value &self, keel::StringRef nameRef,
                  const Value &val, CallContext &ctx)
{
    ensureValidHandleObject(self);
    auto &impl = engineImpl(coreEngine(ctx));
    const PropInfo *pi = findProp(desc, nameRef);
    if (pi) {
        if (pi->isConstant) {
            auto msg = keel::format("Cannot set Constant property '{}' of class '{}'",
                                    nameRef, desc.name);
            throw numkit::Error(msg.c_str());
        }
        if (pi->setAccess != Access::Public)
            enforceAccess(*impl.classes, pi->setAccess, pi->declClass, "property", nameRef);
    } else if (!desc.setters.contains(nameRef)
               && keel::find(desc.superclasses.begin(), desc.superclasses.end(), "dynamicprops")
                      == desc.superclasses.end()) {
        auto msg = keel::format("No public property '{}' for class '{}'", nameRef, desc.name);
        throw numkit::Error(msg.c_str());
    }
    if (const auto *sp = desc.setters.get(nameRef);
        sp && !impl.classes->isPropAccessorActive((*sp)->name)) {
        AccessorGuard guard(*impl.classes, (*sp)->name);
        Value callArgs[2] = {self, val};
        auto r = impl.classes->invokeClassMethod(**sp, keel::ArrayRef<Value>(callArgs, 2), 1);
        if (!r.empty() && r[0].isObject())
            self = keel::move(r[0]);
        return true;
    }
    objects::stateMut(self)->props.put(keel::String::from(nameRef), val);
    return true;
}

Value classConstruct(const ClassDefDesc &desc, keel::ArrayRef<Value> args, CallContext &ctx)
{
    auto &impl = engineImpl(coreEngine(ctx));
    Value obj = impl.classes->makeDefaultInstance(desc.name);
    if (desc.ctor)
        obj = impl.classes->invokeClassCtor(*desc.ctor, obj, args);
    return obj;
}

void classInvokeMethod(const ClassDefDesc &desc, const UserFunction &uf,
                       Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                       keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    auto &impl = engineImpl(coreEngine(ctx));
    const keel::StringRef mname = leafOfMethodName(uf.name);
    if (!isDeletedHandleAllowedMethod(mname))
        ensureValidHandleObject(self);
    if (const auto *ma = desc.methodAccess.get(mname); ma && ma->level != Access::Public)
        enforceAccess(*impl.classes, ma->level, ma->declClass, "method", mname);
    keel::Array<Value> callArgs;
    callArgs.reserve(args.size() + 1);
    callArgs.push_back(self); // obj is the first parameter
    for (const auto &a : args)
        callArgs.push_back(a);
    const keel::usize nout = keel::max<keel::usize>(nargout, 1);
    auto results = impl.classes->invokeClassMethod(
        uf, keel::ArrayRef<Value>(callArgs.data(), callArgs.size()), nout);
    copyCallResults(results.as_ref(), nout, outs);
}

void classInvokeOp(const ClassDefDesc &desc, const UserFunction &uf,
                   Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    auto &impl = engineImpl(coreEngine(ctx));
    const keel::StringRef mname = leafOfMethodName(uf.name);
    if (const auto *ma = desc.methodAccess.get(mname); ma && ma->level != Access::Public)
        enforceAccess(*impl.classes, ma->level, ma->declClass, "method", mname);
    keel::Array<Value> callArgs;
    if (args.empty())
        callArgs.push_back(self); // unary: operand came as self
    else
        callArgs.append(args); // binary: [lhs, rhs]
    const keel::usize nout = keel::max<keel::usize>(nargout, 1);
    auto results = impl.classes->invokeClassMethod(
        uf, keel::ArrayRef<Value>(callArgs.data(), callArgs.size()), nout);
    copyCallResults(results.as_ref(), nout, outs);
}

void classInvokeStatic(const ClassDefDesc &desc, const UserFunction &uf,
                       keel::ArrayRef<Value> args, keel::usize nargout,
                       keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    auto &impl = engineImpl(coreEngine(ctx));
    const keel::StringRef sname = leafOfMethodName(uf.name);
    if (const auto *si = desc.statics.get(sname); si && si->access != Access::Public)
        enforceAccess(*impl.classes, si->access, si->declClass, "method", sname);
    const keel::usize nout = keel::max<keel::usize>(nargout, 1);
    auto results = impl.classes->invokeClassMethod(uf, args, nout);
    copyCallResults(results.as_ref(), nout, outs);
}

void classReadConstant(const ClassDefDesc &desc, keel::usize propIdx,
                       keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    const PropInfo &p = desc.props[propIdx];
    if (p.getAccess != Access::Public)
        enforceAccess(*engineImpl(coreEngine(ctx)).classes, p.getAccess, p.declClass, "property", p.name);
    outs[0] = p.def;
}

void classSubsref(const UserFunction &uf, Value &self, keel::ArrayRef<Value> args,
                  keel::usize nargout, keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    Value s = buildSubsStruct("()", args, ctx.engine->allocator());
    Value callArgs[2] = {self, s};
    const keel::usize nout = keel::max<keel::usize>(nargout, 1);
    auto results = engineImpl(coreEngine(ctx)).classes->invokeClassMethod(
        uf, keel::ArrayRef<Value>(callArgs, 2), nout);
    copyCallResults(results.as_ref(), nout, outs);
}

void classSubsasgn(const UserFunction &uf, Value &self, keel::ArrayRef<Value> args,
                   CallContext &ctx)
{
    // Hook convention: args = [subscripts..., value] (value last).
    const keel::usize nsub = args.empty() ? 0 : args.size() - 1;
    Value s = buildSubsStruct("()", keel::ArrayRef<Value>(args.data(), nsub),
                              ctx.engine->allocator());
    Value callArgs[3] = {self, s, nsub < args.size() ? args[nsub] : Value()};
    auto results = engineImpl(coreEngine(ctx)).classes->invokeClassMethod(
        uf, keel::ArrayRef<Value>(callArgs, 3), 1);
    // Value class: subsasgn returns the modified object -> write back.
    // Handle class: mutates shared state in place (write-back is harmless).
    if (!results.empty() && results[0].isObject())
        self = keel::move(results[0]);
}

keel::String classDispText(const ClassDefDesc &desc, const Value &self)
{
    if (objects::count(self) != 1)
        return keel::String{};
    const auto *st = objects::stateConst(self);
    if (desc.isHandle && st && st->deleted)
        return keel::format("  handle to deleted {}\n", desc.name);
    keel::String body = keel::format("  {} with properties:\n\n", desc.name);
    for (const auto &p : desc.props) {
        keel::format_into(body, "    {}", p.name);
        if (st) {
            if (const Value *vp = st->props.get(p.name);
                vp && vp->isScalar() && vp->type() == ValueType::DOUBLE) {
                char numBuf[64];
                keel::usize n = keel::format_f64_fixed(vp->toScalar(), 6, numBuf, sizeof(numBuf));
                if (n > 0) {
                    body.append(": ");
                    body.append(keel::StringRef(numBuf, n));
                }
            }
        }
        body.push_back('\n');
    }
    return body;
}

void enumEq(Value &, keel::ArrayRef<Value> args, keel::usize,
            keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    bool eq = false;
    if (args.size() == 2 && args[0].isObject() && args[1].isObject()
        && objects::classNameRef(args[0]) == objects::classNameRef(args[1])) {
        const auto *a = objects::stateConst(args[0]);
        const auto *b = objects::stateConst(args[1]);
        eq = a && b && !a->enumName.empty() && a->enumName == b->enumName;
    }
    outs[0] = Value::logicalScalar(eq, ctx.engine->allocator());
}

void enumNe(Value &self, keel::ArrayRef<Value> args, keel::usize no,
            keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    enumEq(self, args, no, outs, ctx);
    if (!outs.empty())
        outs[0] = Value::logicalScalar(!outs[0].toBool(), ctx.engine->allocator());
}

keel::String enumDispText(const Value &self)
{
    if (objects::count(self) != 1)
        return keel::String{};
    const auto *st = objects::stateConst(self);
    if (st && !st->enumName.empty())
        return keel::format("    {}\n", st->enumName);
    return keel::String{};
}

void handleDeleteMethod(Value &self, keel::ArrayRef<Value>, keel::usize,
                        keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    engineImpl(coreEngine(ctx)).classes->deleteHandleObject(self);
    if (!outs.empty())
        outs[0] = Value();
}

void handleIsValidMethod(Value &self, keel::ArrayRef<Value>, keel::usize,
                         keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (!outs.empty())
        outs[0] = engineImpl(coreEngine(ctx)).classes->isValidHandleObject(self);
}

Value evalHandleCompare(const Value &self, keel::ArrayRef<Value> args, bool negate,
                        keel::Allocator *mr)
{
    const Value &lhs = (args.size() >= 2) ? args[0] : self;
    const Value &rhs = (args.size() >= 2) ? args[1] : (args.size() == 1 ? args[0] : Value::Empty);
    if (!lhs.isObject() || !rhs.isObject()) {
        return Value::logicalScalar(negate, mr);
    }
    const keel::usize nl = objects::count(lhs);
    const keel::usize nr = objects::count(rhs);
    if (nl == 1 && nr == 1) {
        const bool same = (objects::stateConst(lhs) == objects::stateConst(rhs));
        return Value::logicalScalar(negate ? !same : same, mr);
    }
    if (nl == 0 || nr == 0) {
        const Dims &d = (nl == 0) ? lhs.dims() : rhs.dims();
        return Value::forDims(d, ValueType::LOGICAL, mr);
    }
    if (nl != 1 && nr != 1 && lhs.dims() != rhs.dims()) {
        throw numkit::Error("Matrix dimensions must agree.", 0, 0, "", "",
                            "numkit:dimagree");
    }
    const Dims &outDims = (nl >= nr) ? lhs.dims() : rhs.dims();
    const keel::usize total = outDims.numel();
    Value res = Value::forDims(outDims, ValueType::LOGICAL, mr);
    keel::u8 *out = res.logicalSpanMut().data();
    for (keel::usize i = 0; i < total; ++i) {
        const ObjectState *sa = objects::stateAt(lhs, nl == 1 ? 0 : i);
        const ObjectState *sb = objects::stateAt(rhs, nr == 1 ? 0 : i);
        const bool same = (sa == sb);
        out[i] = (negate ? !same : same) ? 1u : 0u;
    }
    return res;
}

void handleEq(Value &self, keel::ArrayRef<Value> args, keel::usize,
              keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (!outs.empty())
        outs[0] = evalHandleCompare(self, args, /*negate=*/false, ctx.engine->allocator());
}

void handleNe(Value &self, keel::ArrayRef<Value> args, keel::usize,
              keel::MutArrayRef<Value> outs, CallContext &ctx)
{
    if (!outs.empty())
        outs[0] = evalHandleCompare(self, args, /*negate=*/true, ctx.engine->allocator());
}

// Mirror merged classdef member attributes into BuiltinClass for reflection
// (metaclass / meta.property / meta.method). Hidden members are omitted.
void populateReflectionMeta(const ClassDefDesc &desc, BuiltinClass &cls)
{
    for (const auto &p : desc.props) {
        if (!isMemberHidden(desc, p.name)) {
            cls.propMeta.push_back({p.name.clone(),
                                    keel::String::from(accessName(p.getAccess)),
                                    keel::String::from(accessName(p.setAccess)),
                                    p.isConstant, p.isDependent});
        }
    }
    struct TmpMethodMeta
    {
        keel::StringRef access = "public";
        bool isStatic = false;
        bool isAbstract = false;
    };
    keel::HashMap<keel::String, TmpMethodMeta> mm; // dedup; sorted below for deterministic order
    for (auto [name, uf] : desc.methods) {
        keel::unused(uf);
        TmpMethodMeta m;
        if (const auto *ma = desc.methodAccess.get(name))
            m.access = accessName(ma->level);
        mm.put(name.clone(), m);
    }
    for (auto [name, si] : desc.statics) {
        TmpMethodMeta &m = mm.get_or_insert(name, TmpMethodMeta{});
        m.isStatic = true;
        m.access = accessName(si.access);
    }
    for (const auto &name : desc.abstractMethods) {
        TmpMethodMeta &m = mm.get_or_insert(name, TmpMethodMeta{});
        m.isAbstract = true;
    }
    for (auto [name, m] : mm) {
        if (!isMemberHidden(desc, name)) {
            MethodMeta meta;
            meta.name = name.clone();
            meta.access = keel::String::from(m.access);
            meta.isStatic = m.isStatic;
            meta.isAbstract = m.isAbstract;
            cls.methodMeta.push_back(keel::move(meta));
        }
    }
    keel::sort(cls.methodMeta.begin(), cls.methodMeta.end(),
               [](const MethodMeta &a, const MethodMeta &b) { return a.name < b.name; });
}

} // namespace

// Synthesize the runtime BuiltinClass from a finalized (immutable) ClassDefDesc.
// Every closure captures at most Arc<ClassDefDesc> + raw pointer (<= 24 bytes),
// fitting strictly inside keel::SmallFunction<..., 32> SBO with zero heap spill.
BuiltinClass synthesizeBuiltinClass(const keel::Arc<ClassDefDesc> &desc)
{
    BuiltinClass cls;
    cls.name = desc->name.clone();
    cls.isHandle = desc->isHandle;
    cls.isSealed = desc->isSealed;
    cls.isAbstract = desc->isAbstract;
    cls.hidden.reserve(desc->hiddenMembers.size());
    for (const auto &h : desc->hiddenMembers)
        cls.hidden.push_back(h.clone());
    cls.propNames.reserve(desc->props.size());
    for (const auto &p : desc->props)
        if (!isMemberHidden(*desc, p.name))
            cls.propNames.push_back(p.name.clone());
    cls.superclasses.reserve(desc->superclasses.size());
    for (const auto &s : desc->superclasses)
        cls.superclasses.push_back(s.clone());

    populateReflectionMeta(*desc, cls);

    cls.propGet = [desc](const Value &self, keel::StringRef nameRef, Value &out,
                         CallContext &ctx) -> bool {
        return classPropGet(*desc, self, nameRef, out, ctx);
    };
    cls.propSet = [desc](Value &self, keel::StringRef nameRef, const Value &val,
                         CallContext &ctx) -> bool {
        return classPropSet(*desc, self, nameRef, val, ctx);
    };
    cls.construct = [desc](keel::ArrayRef<Value> args, CallContext &ctx) -> Value {
        return classConstruct(*desc, args, ctx);
    };

    for (auto [mname, uf] : desc->methods) {
        if (desc->isHandle && mname == "delete") {
            cls.methods.put(keel::String::from("delete"), &handleDeleteMethod);
            continue;
        }
        cls.methodFns.put(mname.clone(), keel::Arc<const UserFunction>(uf));
        const UserFunction *ufPtr = uf.get();
        auto methodHook = [desc, ufPtr](Value &self, keel::ArrayRef<Value> args,
                                        keel::usize nargout, keel::MutArrayRef<Value> outs,
                                        CallContext &ctx) {
            classInvokeMethod(*desc, *ufPtr, self, args, nargout, outs, ctx);
        };
        static_assert(sizeof(methodHook) <= 32, "methodHook must fit in SmallFunction SBO");
        cls.methods.put(mname.clone(), keel::move(methodHook));

        if (isOperatorMethodName(mname)) {
            auto opHook = [desc, ufPtr](Value &self, keel::ArrayRef<Value> args,
                                        keel::usize nargout, keel::MutArrayRef<Value> outs,
                                        CallContext &ctx) {
                classInvokeOp(*desc, *ufPtr, self, args, nargout, outs, ctx);
            };
            static_assert(sizeof(opHook) <= 32, "opHook must fit in SmallFunction SBO");
            cls.ops.put(mname.clone(), keel::move(opHook));
        }
    }

    // Static methods may also be invoked on an instance (`obj.staticMethod(...)`);
    // dispatch without forwarding `self` so arity matches Static signature.
    for (auto [sname, si] : desc->statics) {
        if (cls.methods.contains(sname))
            continue;
        const UserFunction *ufPtr = si.uf.get();
        auto instStaticHook = [desc, ufPtr](Value &, keel::ArrayRef<Value> args,
                                            keel::usize nargout, keel::MutArrayRef<Value> outs,
                                            CallContext &ctx) {
            classInvokeStatic(*desc, *ufPtr, args, nargout, outs, ctx);
        };
        static_assert(sizeof(instStaticHook) <= 32, "instStaticHook must fit in SmallFunction SBO");
        cls.methods.put(sname.clone(), keel::move(instStaticHook));
    }

    if (desc->isHandle) {
        if (!cls.methods.contains("delete"))
            cls.methods.put(keel::String::from("delete"), &handleDeleteMethod);
        if (!cls.methods.contains("isvalid"))
            cls.methods.put(keel::String::from("isvalid"), &handleIsValidMethod);
        if (!cls.ops.contains("eq"))
            cls.ops.put(keel::String::from("eq"), &handleEq);
        if (!cls.ops.contains("ne"))
            cls.ops.put(keel::String::from("ne"), &handleNe);
        if (!cls.methods.contains("eq"))
            cls.methods.put(keel::String::from("eq"), &handleEq);
        if (!cls.methods.contains("ne"))
            cls.methods.put(keel::String::from("ne"), &handleNe);
    }

    if (const auto *ufp = desc->methods.get("subsref")) {
        auto uf = *ufp;
        cls.subsref = [uf](Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                           keel::MutArrayRef<Value> outs, CallContext &ctx) {
            classSubsref(*uf, self, args, nargout, outs, ctx);
        };
    }
    if (const auto *ufp = desc->methods.get("subsasgn")) {
        auto uf = *ufp;
        cls.subsasgn = [uf](Value &self, keel::ArrayRef<Value> args, keel::usize,
                            keel::MutArrayRef<Value>, CallContext &ctx) {
            classSubsasgn(*uf, self, args, ctx);
        };
    }

    cls.dispText = [desc](const Value &self) -> keel::String {
        return classDispText(*desc, self);
    };

    // Enumeration defaults: members compare by their member name and display as
    // that name unless the class defines its own eq / disp.
    if (desc->isEnum) {
        if (!cls.ops.contains("eq"))
            cls.ops.put(keel::String::from("eq"), &enumEq);
        if (!cls.ops.contains("ne"))
            cls.ops.put(keel::String::from("ne"), &enumNe);
        if (!desc->methods.contains("disp") && !desc->methods.contains("display"))
            cls.dispText = &enumDispText;
    }

    return cls;
}

void registerClassStaticAndConstExternals(ClassSystem &classes, const keel::Arc<ClassDefDesc> &desc)
{
    auto &funcs = *classes.engine().funcs;
    for (auto [sname, si] : desc->statics) {
        const UserFunction *ufPtr = si.uf.get();
        auto staticHook = [desc, ufPtr](keel::ArrayRef<Value> args, keel::usize nargout,
                                        keel::MutArrayRef<Value> outs, CallContext &ctx) {
            classInvokeStatic(*desc, *ufPtr, args, nargout, outs, ctx);
        };
        static_assert(sizeof(staticHook) <= 32, "staticHook must fit in SmallFunction SBO");
        funcs.registerDynamicFunction(desc->name, sname, keel::move(staticHook));
    }
    for (keel::usize propIdx = 0; propIdx < desc->props.size(); ++propIdx) {
        if (!desc->props[propIdx].isConstant)
            continue;
        auto constHook = [desc, propIdx](keel::ArrayRef<Value>, keel::usize,
                                         keel::MutArrayRef<Value> outs, CallContext &ctx) {
            classReadConstant(*desc, propIdx, outs, ctx);
        };
        static_assert(sizeof(constHook) <= 32, "constHook must fit in SmallFunction SBO");
        funcs.registerDynamicFunction(desc->name, desc->props[propIdx].name, keel::move(constHook));
    }
}

} // namespace numkit
