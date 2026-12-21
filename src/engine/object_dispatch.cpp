// modules/numkit/src/engine/object_dispatch.cpp
// Runtime object model dispatch: class registry lookup, display, operator
// dispatch, method/ctor invocation, super-calls, and method access control.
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
#include "common/code_registry.hpp"
#include "common/user_function.hpp"
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"

namespace numkit {

void ClassSystem::registerClass(BuiltinClass cls)
{
    if (state_.classes.contains(cls.name)) {
        auto msg = keel::format("ClassSystem::registerClass: duplicate class '{}'", cls.name);
        throw numkit::Error(msg.c_str());
    }
    keel::String key = cls.name.clone();
    state_.classes.put(keel::move(key), keel::make_arc<BuiltinClass>(keel::move(cls)));
    eng_.bumpCallCacheEpoch();
}

bool ClassSystem::registerClassIfAbsent(BuiltinClass cls)
{
    if (state_.classes.contains(cls.name))
        return false;
    keel::String key = cls.name.clone();
    state_.classes.put(keel::move(key), keel::make_arc<BuiltinClass>(keel::move(cls)));
    eng_.bumpCallCacheEpoch();
    return true;
}

const BuiltinClass *ClassSystem::findClass(keel::StringRef name) const
{
    if (const auto *entry = state_.classes.get(name))
        return entry->get();
    return nullptr;
}

keel::String ClassSystem::formatObjectDisplay(keel::StringRef name, const Value &obj) const
{
    const keel::StringRef clsName = objects::classNameRef(obj);
    const BuiltinClass *cls = findClass(clsName);
    keel::String body;
    const keel::usize n = objects::count(obj);
    if (cls && cls->dispText) {
        body = cls->dispText(obj);
    }
    if (body.empty()) {
        if (n == 1) {
            body = keel::format("  {}\n", clsName);
        } else {
            // Object array: "<rows>×<cols> <ClassName> array" + property list.
            const Dims &d = obj.dims();
            keel::String hdr = keel::format("  {}\xC3\x97{} {} array", d.rows(), d.cols(), clsName);
            if (cls && !cls->propNames.empty()) {
                hdr.append(" with properties:\n\n");
                for (const auto &p : cls->propNames)
                    keel::format_into(hdr, "    {}\n", p);
            } else {
                hdr.push_back('\n');
            }
            body = keel::move(hdr);
        }
    }
    if (name.empty())
        return body;
    return keel::format("{} =\n\n{}\n", name, body);
}

void ClassSystem::displayObject(keel::StringRef name, const Value &obj)
{
    const BuiltinClass *cls = findClass(objects::classNameRef(obj));
    // Custom disp/display only for a scalar object; arrays use the default.
    if (cls && objects::count(obj) == 1) {
        auto call = [&](const ObjectMethod &m) {
            Value self = obj;
            Value outBuf[1];
            CallContext ctx{&eng_.facade, &eng_.session->workspaceEnv()};
            m(self, keel::ArrayRef<Value>(nullptr, 0), /*nargout=*/0, keel::MutArrayRef<Value>(outBuf, 1), ctx);
        };
        // `display` owns the entire output (including any variable-name line).
        if (const auto *m = cls->methods.get("display")) {
            call(*m);
            return;
        }
        // `disp` owns the body; the default `display` prints the `name =`
        // header around it (only when shown as a named variable).
        if (const auto *m = cls->methods.get("disp")) {
            if (!name.empty())
                eng_.session->outputText(keel::format("{} =\n\n", name));
            call(*m);
            if (!name.empty())
                eng_.session->outputText("\n");
            return;
        }
    }
    eng_.session->outputText(formatObjectDisplay(name, obj));
}

bool ClassSystem::tryObjectBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs,
                                    Environment *env, Value &out)
{
    if (!lhs.isObject() && !rhs.isObject())
        return false;
    // The dominant object decides the class (first object operand wins —
    // v1 dispatch fidelity, see object_model.md §3).
    const Value &dom = lhs.isObject() ? lhs : rhs;
    const keel::StringRef clsName = objects::classNameRef(dom);
    const BuiltinClass *cls = findClass(clsName);
    if (const keel::StringRef mname = operatorMethodName(op); cls && !mname.empty()) {
        if (const auto *m = cls->ops.get(mname)) {
            Value self = dom;                 // class context for the hook
            Value operands[2] = {lhs, rhs};   // args in source order
            Value res[1];
            CallContext ctx{&eng_.facade, env};
            (*m)(self, keel::ArrayRef<Value>(operands, 2), 1, keel::MutArrayRef<Value>(res, 1), ctx);
            out = keel::move(res[0]);
            return true;
        }
    }
    auto msg = keel::format("Undefined operator '{}' for input arguments of type '{}'.", op, clsName);
    throw numkit::Error(msg.c_str());
}

bool ClassSystem::tryObjectUnaryOp(keel::StringRef op, const Value &operand,
                                   Environment *env, Value &out)
{
    if (!operand.isObject())
        return false;
    const keel::StringRef clsName = objects::classNameRef(operand);
    const BuiltinClass *cls = findClass(clsName);
    if (const keel::StringRef mname = unaryOperatorMethodName(op); cls && !mname.empty()) {
        if (const auto *m = cls->ops.get(mname)) {
            Value self = operand;
            Value res[1];
            CallContext ctx{&eng_.facade, env};
            (*m)(self, keel::ArrayRef<Value>(nullptr, 0), 1, keel::MutArrayRef<Value>(res, 1), ctx);
            out = keel::move(res[0]);
            return true;
        }
    }
    // Transpose has a builtin array meaning for any object array (reorder
    // elements), so with no class override fall through to the registered
    // builtin transpose instead of erroring. Other unary operators
    // (uminus/uplus/not) are overload-only -> undefined without one.
    if (op == "'" || op == ".'")
        return false;
    auto msg = keel::format("Undefined operator '{}' for input arguments of type '{}'.", op, clsName);
    throw numkit::Error(msg.c_str());
}

Value ClassSystem::applyBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs)
{
    // Object overloading first (env=nullptr: an embedding-initiated call has no
    // caller environment; a numeric operand short-circuits
    // tryObjectBinaryOp before env is ever read).
    if (lhs.isObject() || rhs.isObject()) {
        Value out;
        if (tryObjectBinaryOp(op, lhs, rhs, /*env=*/nullptr, out))
            return out;
    }
    if (const auto *fn = eng_.session->state().binaryOpFns.get(op); fn && *fn)
        return (*fn)(lhs, rhs, eng_.mr);
    auto msg = keel::format("Undefined binary operator: {}", op);
    throw numkit::Error(msg.c_str());
}

Value ClassSystem::applyUnaryOp(keel::StringRef op, const Value &operand)
{
    if (operand.isObject()) {
        Value out;
        if (tryObjectUnaryOp(op, operand, /*env=*/nullptr, out))
            return out;  // (returns false for ' / .': fall through to builtin transpose)
    }
    if (const auto *fn = eng_.session->state().unaryOpFns.get(op); fn && *fn)
        return (*fn)(operand, eng_.mr);
    auto msg = keel::format("Undefined unary operator: {}", op);
    throw numkit::Error(msg.c_str());
}

const BytecodeChunk *ClassSystem::resolveBinaryOpChunk(keel::StringRef op, const Value &lhs,
                                                        const Value &rhs, keel::String &ownerClassOut)
{
    if (!lhs.isObject() && !rhs.isObject())
        return nullptr; // numeric fast path
    const Value &dom = lhs.isObject() ? lhs : rhs; // first object operand wins
    const keel::StringRef cn = objects::classNameRef(dom);
    const BuiltinClass *cls = findClass(cn);
    const keel::StringRef mname = operatorMethodName(op);
    if (!cls || mname.empty())
        return nullptr;
    // methodFns holds user-defined operator methods (real UserFunctions);
    // synthetic enum eq/ne live only in `ops` (no UserFunction) -> not found
    // here -> caller's slow path handles them. Same membership as `ops` for
    // genuine overloads.
    const auto *mfp = cls->methodFns.get(mname);
    if (!mfp)
        return nullptr;
    const BytecodeChunk *cc = ensureClassMethodChunk(**mfp);
    if (!cc)
        return nullptr; // uncompilable body -> slow path (callReentrant)
    enforceMethodAccess(cn, mname);
    ownerClassOut.assign(cn);
    return cc;
}

const BytecodeChunk *ClassSystem::resolveUnaryOpChunk(keel::StringRef op, const Value &operand,
                                                       keel::String &ownerClassOut)
{
    if (!operand.isObject())
        return nullptr;
    const keel::StringRef cn = objects::classNameRef(operand);
    const BuiltinClass *cls = findClass(cn);
    const keel::StringRef mname = unaryOperatorMethodName(op);
    if (!cls || mname.empty())
        return nullptr;
    const auto *mfp = cls->methodFns.get(mname);
    if (!mfp)
        return nullptr; // no override -> slow path (transpose->builtin, else throw)
    const BytecodeChunk *cc = ensureClassMethodChunk(**mfp);
    if (!cc)
        return nullptr;
    enforceMethodAccess(cn, mname);
    ownerClassOut.assign(cn);
    return cc;
}

keel::Array<Value> ClassSystem::invokeUserFunction(const UserFunction &uf,
                                                    keel::ArrayRef<Value> args,
                                                    keel::usize nout,
                                                    bool isCtor,
                                                    const Value *ctorSeed)
{
    const keel::usize effNout = keel::max<keel::usize>(nout, 1);
    if (!eng_.vm)
        throw numkit::Error("VM backend is unavailable");
    const BytecodeChunk *cc = ensureClassMethodChunk(uf);
    if (!cc) {
        auto msg = keel::format("Failed to compile function '{}'", uf.name);
        throw numkit::Error(msg.c_str());
    }
    return eng_.vm->callReentrant(*cc, args, effNout, uf.ownerClass, isCtor, ctorSeed);
}

keel::Array<Value> ClassSystem::invokeClassMethod(const UserFunction &uf, keel::ArrayRef<Value> args,
                                                  keel::usize nout)
{
    return invokeUserFunction(uf, args, keel::max<keel::usize>(nout, 1), /*isCtor=*/false);
}

Value ClassSystem::invokeClassCtor(const UserFunction &ctor, const Value &seed,
                                   keel::ArrayRef<Value> args)
{
    auto r = invokeUserFunction(ctor, args, 1, /*isCtor=*/true, &seed);
    return r.empty() ? seed : keel::move(r[0]);
}

Value ClassSystem::evalConstExpr(const ASTNode *expr)
{
    if (!expr)
        return Value::Empty;
    if (!eng_.compiler || !eng_.vm)
        throw numkit::Error("evalConstExpr: VM backend is unavailable");
    ASTNode fn(NodeType::FUNCTION_DEF);
    fn.strValue.assign("__const_expr__");
    fn.returnNames.push_back(keel::String::from("__result__"));
    auto bodyBlock = keel::make_unique<ASTNode>(NodeType::BLOCK);
    auto assignNode = keel::make_unique<ASTNode>(NodeType::ASSIGN);
    assignNode->suppressOutput = true;
    auto resultId = keel::make_unique<ASTNode>(NodeType::IDENTIFIER);
    resultId->strValue.assign("__result__");
    assignNode->children.push_back(keel::move(resultId));
    assignNode->children.push_back(cloneNode(expr));
    bodyBlock->children.push_back(keel::move(assignNode));
    fn.children.push_back(keel::move(bodyBlock));
    BytecodeChunk chunk = eng_.compiler->compileFunction(&fn);
    auto r = eng_.vm->callReentrant(chunk, keel::ArrayRef<Value>{}, 1);
    return r.empty() ? Value::Empty : keel::move(r[0]);
}

const BytecodeChunk *ClassSystem::ensureClassMethodChunk(const UserFunction &uf)
{
    if (!eng_.compiler)
        return nullptr;
    const BytecodeChunk *prev = eng_.codeReg ? eng_.codeReg->find(uf.name) : nullptr;
    const BytecodeChunk *cur = eng_.compiler->ensureClassMethodCompiled(uf);
    if (cur && cur != prev)
        eng_.bumpCallCacheEpoch();
    return cur;
}

void ClassSystem::enforceMethodAccess(keel::StringRef className, keel::StringRef method)
{
    const auto *dp = state_.classDefs.get(className);
    if (!dp)
        return;
    if (const auto *ma = (*dp)->methodAccess.get(method))
        enforceAccess(*this, ma->level, ma->declClass, "method", method);
}

Value ClassSystem::superConstruct(keel::StringRef base, const Value &seed,
                                  keel::ArrayRef<Value> args)
{
    const auto *dp = state_.classDefs.get(base);
    if (!dp) {
        auto msg = keel::format("superclass '{}' is not a classdef", base);
        throw numkit::Error(msg.c_str());
    }
    const auto &desc = *dp;
    // A base with no explicit constructor contributes only its default
    // property values, which are already present on `seed` — nothing to run.
    if (!desc->ctor)
        return seed;
    return invokeClassCtor(*desc->ctor, seed, args);
}

keel::Array<Value> ClassSystem::superMethod(keel::StringRef base, keel::StringRef method,
                                            keel::ArrayRef<Value> args, keel::usize nout)
{
    const auto *dp = state_.classDefs.get(base);
    if (!dp) {
        auto msg = keel::format("superclass '{}' is not a classdef", base);
        throw numkit::Error(msg.c_str());
    }
    const auto &desc = *dp;
    const auto *mp = desc->methods.get(method);
    if (!mp) {
        auto msg = keel::format("superclass '{}' has no method '{}'", base, method);
        throw numkit::Error(msg.c_str());
    }
    // Enforce the base method's access from the calling context (the current
    // top frame is the subclass method making the super-call): a `protected`
    // base method is reachable from a subclass, a `private` one is not.
    if (const auto *ma = desc->methodAccess.get(method))
        enforceAccess(*this, ma->level, ma->declClass, "method", method);
    return invokeClassMethod(**mp, args, nout);
}

// The class whose method/constructor is currently executing on the VM's top
// method frame (empty == script scope).
keel::StringRef ClassSystem::currentClassCtx() const
{
    return eng_.vm ? eng_.vm->currentMethodClass() : keel::StringRef{};
}

bool ClassSystem::classCtxAllows(keel::StringRef declClass, bool privateOnly) const
{
    const keel::StringRef ctx = currentClassCtx();
    if (ctx.empty())
        return false; // script scope — only public members are reachable
    if (ctx == declClass)
        return true; // the declaring class itself (covers private + protected)
    if (privateOnly)
        return false;
    // protected: the running class must be a subclass of the declaring class.
    const auto *dp = state_.classDefs.get(ctx);
    if (!dp)
        return false;
    const auto &sc = (*dp)->superclasses;
    return keel::find(sc.begin(), sc.end(), declClass) != sc.end();
}

bool ClassSystem::classCtxInCtorOf(keel::StringRef declClass) const
{
    return eng_.vm && eng_.vm->currentMethodIsCtor() && eng_.vm->currentMethodClass() == declClass;
}

void ClassSystem::enforceCtorAccess(keel::StringRef className)
{
    const auto *dp = state_.classDefs.get(className);
    if (dp && (*dp)->ctorAccess != Access::Public) {
        const Access lvl = (*dp)->ctorAccess;
        if (!classCtxAllows((*dp)->ctorDeclClass, /*privateOnly=*/lvl == Access::Private)) {
            auto msg = keel::format("Cannot call the {} constructor of '{}' from outside the class",
                                    accessWord(lvl), className);
            throw numkit::Error(msg.c_str());
        }
    }
}

Value ClassSystem::constructChecked(const BuiltinClass *cls, keel::ArrayRef<Value> args, CallContext &ctx)
{
    enforceCtorAccess(cls->name);
    return cls->construct(args, ctx);
}

Value ClassSystem::makeDefaultInstance(keel::StringRef className)
{
    const auto *dp = state_.classDefs.get(className);
    if (!dp) {
        auto msg = keel::format("'{}' is not a classdef", className);
        throw numkit::Error(msg.c_str());
    }
    const auto &desc = *dp;
    if (desc->isAbstract) {
        auto msg = keel::format("Cannot instantiate abstract class '{}' (unimplemented abstract method)",
                                className);
        throw numkit::Error(msg.c_str());
    }
    if (desc->isHandle && !state_.inHandleGc) {
        if (++state_.handleAllocsSinceGc >= ClassRegistryState::kHandleGcThreshold)
            collectHandleCycles();
    }
    auto st = keel::make_arc_in<ObjectState>(eng_.mr, eng_.mr);
    st->className = desc->name.clone(eng_.mr);
    for (const auto &p : desc->props)
        st->props.put(p.name.clone(), p.def);
    if (desc->isHandle) {
        st->linkToRegistry(state_.liveHandleHead);
        if (desc->methods.contains("delete"))
            state_.registerFinalizer(st);
    }
    return objects::create(desc->name, st, desc->isHandle, eng_.mr);
}

const UserFunction *ClassSystem::classCtor(keel::StringRef className) const
{
    const auto *dp = state_.classDefs.get(className);
    if (!dp || !(*dp)->ctor)
        return nullptr;
    return (*dp)->ctor.get();
}

} // namespace numkit
