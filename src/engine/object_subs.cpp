// modules/numkit/src/engine/object_subs.cpp
// Object subscript/slice/subsref/subsasgn dispatch, object-array slice store,
// property access, and property accessor/access-control helpers.
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"
#include "engine/runtime_utils.hpp"
#include "vm/vm.hpp"

namespace numkit {

const BytecodeChunk *ClassSystem::resolveSubsrefChunk(const Value &self, keel::ArrayRef<Value> idx,
                                                       keel::String &ownerClassOut,
                                                       keel::Array<Value> &argsOut)
{
    const keel::StringRef cn = objects::classNameRef(self);
    if (shouldBypassCustomSubs(cn))
        return nullptr;
    const BuiltinClass *cls = findClass(cn);
    if (!cls || !cls->subsref)
        return nullptr;
    const auto *mfp = cls->methodFns.get("subsref");
    if (!mfp)
        return nullptr; // builtin/native subsref (no UserFunction) -> slow path
    const BytecodeChunk *cc = ensureClassMethodChunk(**mfp);
    if (!cc)
        return nullptr;
    Value s = buildSubsStruct("()", idx, eng_.mr);
    argsOut.clear();
    argsOut.reserve(2);
    argsOut.push_back(self);          // subsref(obj, S)
    argsOut.push_back(keel::move(s));
    ownerClassOut.assign(cn);
    return cc;
}

const BytecodeChunk *ClassSystem::resolveSubsasgnChunk(const Value &self, keel::ArrayRef<Value> idxAndVal,
                                                        keel::String &ownerClassOut,
                                                        keel::Array<Value> &argsOut)
{
    const keel::StringRef cn = objects::classNameRef(self);
    if (shouldBypassCustomSubs(cn))
        return nullptr;
    const BuiltinClass *cls = findClass(cn);
    if (!cls || !cls->subsasgn)
        return nullptr;
    const auto *mfp = cls->methodFns.get("subsasgn");
    if (!mfp)
        return nullptr;
    const BytecodeChunk *cc = ensureClassMethodChunk(**mfp);
    if (!cc)
        return nullptr;
    // Hook convention: idxAndVal = [subscripts..., value] (value last).
    const keel::usize nsub = idxAndVal.empty() ? 0 : idxAndVal.size() - 1;
    Value s = buildSubsStruct("()", keel::ArrayRef<Value>(idxAndVal.data(), nsub), eng_.mr);
    argsOut.clear();
    argsOut.reserve(3);
    argsOut.push_back(self);          // subsasgn(obj, S, val)
    argsOut.push_back(keel::move(s));
    argsOut.push_back(nsub < idxAndVal.size() ? idxAndVal[nsub] : Value());
    ownerClassOut.assign(cn);
    return cc;
}

bool ClassSystem::tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                                   Value &out, Environment *env)
{
    ensureValidHandleObject(self);
    if (shouldBypassCustomSubs(objects::classNameRef(self)))
        return false;
    const BuiltinClass *cls = findClass(objects::classNameRef(self));
    if (!cls || !cls->subsref)
        return false;
    Value res[1];
    CallContext ctx{&eng_.facade, env};
    cls->subsref(self, args, nargout, keel::MutArrayRef<Value>(res, 1), ctx);
    out = keel::move(res[0]);
    return true;
}

bool ClassSystem::tryObjectSubsasgn(Value &self, keel::ArrayRef<Value> idxAndVal, Environment *env)
{
    ensureValidHandleObject(self);
    if (shouldBypassCustomSubs(objects::classNameRef(self)))
        return false;
    const BuiltinClass *cls = findClass(objects::classNameRef(self));
    if (!cls || !cls->subsasgn)
        return false;
    Value res[1];
    CallContext ctx{&eng_.facade, env};
    cls->subsasgn(self, idxAndVal, 0, keel::MutArrayRef<Value>(res, 1), ctx);
    return true;
}

Value ClassSystem::objectPropGet(const Value &obj, keel::StringRef name, Environment *env)
{
    if (!isDeletedHandleAllowedMethod(name))
        ensureValidHandleObject(obj);
    const keel::StringRef clsName = objects::classNameRef(obj);
    const BuiltinClass *cls = findClass(clsName);
    if (cls) {
        CallContext ctx{&eng_.facade, env};
        if (cls->propGet) {
            Value out;
            if (cls->propGet(obj, name, out, ctx))
                return out;
        }
        // Bare `obj.method` (no parens) invokes a zero-arg method.
        if (const auto *m = cls->methods.get(name)) {
            Value self = obj;
            Value outBuf[1];
            (*m)(self, keel::ArrayRef<Value>(nullptr, 0), 1,
                 keel::MutArrayRef<Value>(outBuf, 1), ctx);
            return outBuf[0];
        }
    }
    auto msg = keel::format("No appropriate property '{}' for class '{}'", name, clsName);
    throw numkit::Error(msg.c_str());
}

void ClassSystem::objectPropSet(Value &objSlot, keel::StringRef name,
                                const Value &rhs, Environment *env)
{
    ensureValidHandleObject(objSlot);
    const BuiltinClass *cls = findClass(objects::classNameRef(objSlot));
    if (cls && cls->propSet) {
        CallContext ctx{&eng_.facade, env};
        if (cls->propSet(objSlot, name, rhs, ctx))
            return;
    }
    auto msg = keel::format("Cannot set property '{}' on class '{}'",
                            name, objects::classNameRef(objSlot));
    throw numkit::Error(msg.c_str());
}

void ClassSystem::objectElemPropSet(Value &objSlot, keel::usize linearIdx, keel::StringRef name,
                                    const Value &rhs, Environment *env)
{
    if (linearIdx >= objects::count(objSlot))
        throw numkit::Error("Index exceeds object array bounds");
    Value elem = objects::subArray(objSlot, keel::ArrayRef<keel::usize>(&linearIdx, 1), eng_.mr);
    objectPropSet(elem, name, rhs, env);
    if (!objects::isHandle(objSlot))
        objects::assignLinear(objSlot, keel::ArrayRef<keel::usize>(&linearIdx, 1), elem, elem, eng_.mr);
}

bool ClassSystem::tryObjectSubscriptAssign(keel::ArrayRef<Value> idxArgs, const Value &rhs,
                                           Environment *env, Value &out)
{
    for (keel::usize i = 0; i < idxArgs.size(); ++i) {
        if (!idxArgs[i].isObject())
            continue;
        const BuiltinClass *cls = findClass(objects::classNameRef(idxArgs[i]));
        const ObjectMethod *m = cls ? cls->methods.get("__indexAssign") : nullptr;
        if (!m)
            continue;
        keel::Array<Value> callArgs;
        callArgs.reserve(idxArgs.size() + 1);
        callArgs.push_back(rhs);
        for (keel::usize j = 0; j < idxArgs.size(); ++j)
            callArgs.push_back(idxArgs[j]);
        Value self = idxArgs[i];
        Value res[1];
        CallContext ctx{&eng_.facade, env};
        (*m)(self, callArgs.as_ref(), 1, keel::MutArrayRef<Value>(res, 1), ctx);
        out = keel::move(res[0]);
        return true;
    }
    return false;
}

bool ClassSystem::prepareObjectArrayStore(Value &dst, const Value &rhs) const
{
    const bool canPromote =
        dst.isObject() && !rhs.isObject()
        && (rhs.isNumeric() || rhs.isLogical())
        && objects::stateConst(dst) && objects::stateConst(dst)->native
        && objects::stateConst(dst)->native->fromScalarDouble(0.0) != nullptr;
    if (!rhs.isObject() && !canPromote)
        return false;
    const BuiltinClass *rhsCls =
        rhs.isObject() ? findClass(objects::classNameRef(rhs)) : nullptr;
    if (!dst.isObject() && dst.isNumeric() && rhsCls
        && !rhsCls->heterogeneousGroup.empty()) {
        dst = Value();
    }
    if (!dst.isObject() && (dst.isUnset() || dst.isEmpty()))
        return true;
    if (canPromote)
        return true;
    if (dst.isObject() && rhs.isObject()) {
        if (objects::classNameRef(dst) == objects::classNameRef(rhs))
            return true;
        const BuiltinClass *dstCls = findClass(objects::classNameRef(dst));
        if (dstCls && rhsCls && !dstCls->heterogeneousGroup.empty()
            && dstCls->heterogeneousGroup == rhsCls->heterogeneousGroup) {
            return true;
        }
    }
    return false;
}

void ClassSystem::objectStoreSlice(Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim,
                                    const Value &val, Environment *env)
{
    const keel::StringRef clsName = dst.isObject() ? objects::classNameRef(dst) : objects::classNameRef(val);
    const BuiltinClass *cls = findClass(clsName);
    Value coercedVal = val;
    if (dst.isObject() && !val.isObject() && cls && cls->construct) {
        const ObjectState *st = objects::stateConst(dst);
        if (st && st->native && st->native->fromScalarDouble(0.0) != nullptr) {
            CallContext ctx{&eng_.facade, env};
            Value argBuf[1] = {val};
            coercedVal = cls->construct(keel::ArrayRef<Value>(argBuf, 1), ctx);
        }
    }
    Value fill; // default element for grown gaps
    if (cls && cls->heterogeneousGroup == "graphics") {
        if (const BuiltinClass *ph = findClass("matlab.graphics.GraphicsPlaceholder"); ph && ph->construct) {
            CallContext ctx{&eng_.facade, env};
            fill = ph->construct(keel::ArrayRef<Value>(nullptr, 0), ctx);
        }
    } else if (cls && cls->construct) {
        CallContext ctx{&eng_.facade, env};
        fill = cls->construct(keel::ArrayRef<Value>(nullptr, 0), ctx);
    }
    if (perDim.size() == 1)
        objects::assignLinear(dst, perDim[0], coercedVal, fill, eng_.mr);
    else
        objects::assignND(dst, perDim, coercedVal, fill, eng_.mr);
}

const UserFunction *ClassSystem::classGetter(keel::StringRef className,
                                             keel::StringRef prop) const
{
    const auto *dp = state_.classDefs.get(className);
    if (!dp)
        return nullptr;
    const auto *gp = (*dp)->getters.get(prop);
    if (!gp)
        return nullptr;
    if (isPropAccessorActive((*gp)->name))
        return nullptr;
    return gp->get();
}

const UserFunction *ClassSystem::classSetter(keel::StringRef className,
                                             keel::StringRef prop) const
{
    const auto *dp = state_.classDefs.get(className);
    if (!dp)
        return nullptr;
    const auto *sp = (*dp)->setters.get(prop);
    if (!sp)
        return nullptr;
    if (isPropAccessorActive((*sp)->name))
        return nullptr;
    return sp->get();
}

bool ClassSystem::isPropAccessorActive(keel::StringRef accessorName) const
{
    for (const auto &a : state_.activePropAccessors)
        if (a == accessorName)
            return true;
    if (eng_.vm && eng_.vm->hasActiveFrameNamed(accessorName))
        return true;
    return false;
}

void ClassSystem::pushPropAccessor(keel::StringRef accessorName)
{
    state_.activePropAccessors.push_back(keel::String::from(accessorName));
}

void ClassSystem::popPropAccessor()
{
    if (!state_.activePropAccessors.empty())
        state_.activePropAccessors.pop_back();
}

void ClassSystem::enforcePropGetAccess(keel::StringRef className, keel::StringRef prop)
{
    const auto *dp = state_.classDefs.get(className);
    if (!dp || !(*dp)->anyNonPublicProp)
        return;
    if (const PropInfo *pi = findProp(**dp, prop); pi && pi->getAccess != Access::Public)
        enforceAccess(*this, pi->getAccess, pi->declClass, "property", prop);
}

void ClassSystem::enforcePropSetAccess(keel::StringRef className, keel::StringRef prop)
{
    const auto *dp = state_.classDefs.get(className);
    if (!dp)
        return;
    const ClassDefDesc &desc = **dp;
    const PropInfo *pi = findProp(desc, prop);
    if (pi) {
        if (pi->isConstant) {
            auto msg = keel::format("Cannot set Constant property '{}' of class '{}'",
                                    prop, className);
            throw numkit::Error(msg.c_str());
        }
        if (pi->setAccess != Access::Public)
            enforceAccess(*this, pi->setAccess, pi->declClass, "property", prop);
    } else if (!desc.setters.contains(prop)
               && keel::find(desc.superclasses.begin(), desc.superclasses.end(), "dynamicprops")
                      == desc.superclasses.end()) {
        auto msg = keel::format("No public property '{}' for class '{}'", prop, className);
        throw numkit::Error(msg.c_str());
    }
}

} // namespace numkit
