// src/engine/class_system.hpp
//
// Classdef and legacy @class registry, member access enforcement, OOP dispatch,
// custom subsref/subsasgn chains, and handle lifecycle / cycle GC.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/small_array.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/sys/plugin.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class Environment;
struct ASTNode;
struct BytecodeChunk;
struct EngineImpl;
struct UserFunction;

enum class Access
{
    Public,
    Protected,
    Private,
    Immutable
};

struct PropInfo
{
    keel::String name;
    Value def;
    Access getAccess = Access::Public;
    Access setAccess = Access::Public;
    keel::String declClass;
    bool isConstant = false;
    bool isDependent = false;

    PropInfo clone(keel::Allocator *alloc = nullptr) const
    {
        return PropInfo{
            name.clone(alloc), def, getAccess, setAccess,
            declClass.clone(alloc), isConstant, isDependent,
        };
    }
};

struct MethodAccess
{
    Access level = Access::Public;
    keel::String declClass;

    MethodAccess clone(keel::Allocator *alloc = nullptr) const
    {
        return MethodAccess{level, declClass.clone(alloc)};
    }
};

struct StaticInfo
{
    keel::Arc<UserFunction> uf;
    Access access = Access::Public;
    keel::String declClass;

    StaticInfo clone(keel::Allocator *alloc = nullptr) const
    {
        return StaticInfo{uf, access, declClass.clone(alloc)};
    }
};

struct ClassDefDesc
{
    keel::String name;
    bool isHandle = false;
    keel::Array<PropInfo> props;
    bool anyNonPublicProp = false;
    keel::Arc<UserFunction> ctor;
    keel::HashMap<keel::String, keel::Arc<UserFunction>> methods;
    keel::HashMap<keel::String, keel::Arc<UserFunction>> getters;
    keel::HashMap<keel::String, keel::Arc<UserFunction>> setters;
    keel::HashMap<keel::String, StaticInfo> statics;
    keel::Array<keel::String> superclasses;
    keel::HashMap<keel::String, MethodAccess> methodAccess;
    Access ctorAccess = Access::Public;
    keel::String ctorDeclClass;
    bool isEnum = false;
    keel::Array<keel::String> abstractMethods;
    bool isAbstract = false;
    bool isSealed = false;
    keel::Array<keel::String> hiddenMembers;
};

struct ClassRegistryState
{
    static constexpr keel::usize kHandleGcThreshold = 1024;

    keel::HashMap<keel::String, keel::Arc<BuiltinClass>> classes;
    keel::HashMap<keel::String, keel::Arc<ClassDefDesc>> classDefs;
    keel::HashMap<keel::String, keel::Arc<const ASTNode>> classDefAst;
    bool suppressDependentCascade = false;
    keel::Array<keel::String> activePropAccessors;
    keel::Array<keel::String> builtinClassSourceTexts;

    ObjectState *liveHandleHead = nullptr;
    keel::Array<keel::Arc<ObjectState>> finalizerPool;
    keel::HashMap<const ObjectState *, keel::usize> finalizerIndex;
    keel::SmallArray<const ObjectState *, 8> deletingStates;
    keel::usize handleAllocsSinceGc = 0;
    bool inHandleGc = false;
    bool inTeardown = false;
    keel::i32 builtinBypassDepth = 0;

    void registerFinalizer(const keel::Arc<ObjectState> &st);
    void unregisterFinalizer(ObjectState *raw) noexcept;
};

class ClassSystem
{
public:
    explicit ClassSystem(EngineImpl &eng) noexcept : eng_(eng) {}

    EngineImpl &engine() noexcept { return eng_; }
    const EngineImpl &engine() const noexcept { return eng_; }
    ClassRegistryState &state() noexcept { return state_; }
    const ClassRegistryState &state() const noexcept { return state_; }

    void registerClass(BuiltinClass cls);
    bool registerClassIfAbsent(BuiltinClass cls);
    const BuiltinClass *findClass(keel::StringRef name) const;

    void registerClassDef(const ASTNode *classdef, keel::StringRef qualifiedName = "");
    void registerClassDefFrom(const ASTNode *classdef, keel::StringRef qualifiedName,
                              keel::StringRef fsName, keel::StringRef scriptDir,
                              keel::StringRef scriptFile);
    void registerClassDefImpl(const ASTNode *cd, keel::StringRef qualifiedName,
                              bool originKnown, keel::StringRef fsName,
                              keel::StringRef scriptDir, keel::StringRef scriptFile);
    void clearClassDefs();
    void unregisterClassDef(keel::StringRef name);
    void reregisterDerivedClasses(keel::StringRef base);
    void registerBuiltinClassSource(keel::StringRef src);
    void adoptBuiltinClassSource(keel::StringRef src);

    Value constructLegacyObject(const Value &s, keel::StringRef className);

    keel::String formatObjectDisplay(keel::StringRef name, const Value &obj) const;
    void displayObject(keel::StringRef name, const Value &obj);
    bool tryObjectBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs,
                           Environment *env, Value &out);
    bool tryObjectUnaryOp(keel::StringRef op, const Value &operand, Environment *env, Value &out);
    Value applyBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs);
    Value applyUnaryOp(keel::StringRef op, const Value &operand);
    const BytecodeChunk *resolveBinaryOpChunk(keel::StringRef op, const Value &lhs, const Value &rhs,
                                              keel::String &ownerClassOut);
    const BytecodeChunk *resolveUnaryOpChunk(keel::StringRef op, const Value &operand,
                                             keel::String &ownerClassOut);

    keel::Array<Value> invokeUserFunction(const UserFunction &uf, keel::ArrayRef<Value> args,
                                          keel::usize nout, bool isCtor = false,
                                          const Value *ctorSeed = nullptr);
    keel::Array<Value> invokeClassMethod(const UserFunction &uf, keel::ArrayRef<Value> args,
                                         keel::usize nout);
    Value invokeClassCtor(const UserFunction &ctor, const Value &seed, keel::ArrayRef<Value> args);
    Value evalConstExpr(const ASTNode *expr);
    const BytecodeChunk *ensureClassMethodChunk(const UserFunction &uf);

    Value superConstruct(keel::StringRef base, const Value &seed, keel::ArrayRef<Value> args);
    keel::Array<Value> superMethod(keel::StringRef base, keel::StringRef method,
                                   keel::ArrayRef<Value> args, keel::usize nout);
    keel::StringRef currentClassCtx() const;
    bool classCtxAllows(keel::StringRef declClass, bool privateOnly) const;
    bool classCtxInCtorOf(keel::StringRef declClass) const;
    void enforceCtorAccess(keel::StringRef className);
    void enforceMethodAccess(keel::StringRef className, keel::StringRef method);
    void enforcePropGetAccess(keel::StringRef className, keel::StringRef prop);
    void enforcePropSetAccess(keel::StringRef className, keel::StringRef prop);
    Value constructChecked(const BuiltinClass *cls, keel::ArrayRef<Value> args, CallContext &ctx);
    Value makeDefaultInstance(keel::StringRef className);
    const UserFunction *classCtor(keel::StringRef className) const;
    const UserFunction *classGetter(keel::StringRef className, keel::StringRef prop) const;
    const UserFunction *classSetter(keel::StringRef className, keel::StringRef prop) const;

    const BytecodeChunk *resolveSubsrefChunk(const Value &self, keel::ArrayRef<Value> idx,
                                             keel::String &ownerClassOut, keel::Array<Value> &argsOut);
    const BytecodeChunk *resolveSubsasgnChunk(const Value &self, keel::ArrayRef<Value> idxAndVal,
                                              keel::String &ownerClassOut, keel::Array<Value> &argsOut);
    const BytecodeChunk *resolveSubsStructChunk(const Value &self, const Value &S, bool isAssign,
                                                const Value &rhsVal, keel::String &ownerClassOut,
                                                keel::Array<Value> &argsOut);
    bool tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                          Value &out, Environment *env);
    bool tryObjectSubsasgn(Value &self, keel::ArrayRef<Value> idxAndVal, Environment *env);
    Value objectPropGet(const Value &obj, keel::StringRef name, Environment *env);
    void objectPropSet(Value &objSlot, keel::StringRef name, const Value &rhs, Environment *env);
    void objectElemPropSet(Value &objSlot, keel::usize linearIdx, keel::StringRef name,
                           const Value &rhs, Environment *env);
    bool tryObjectSubscriptAssign(keel::ArrayRef<Value> idxArgs, const Value &rhs,
                                  Environment *env, Value &out);
    bool prepareObjectArrayStore(Value &dst, const Value &rhs) const;
    void objectStoreSlice(Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim,
                          const Value &val, Environment *env);

    bool isPropAccessorActive(keel::StringRef accessorName) const;
    void pushPropAccessor(keel::StringRef accessorName);
    void popPropAccessor();
    bool shouldBypassCustomSubs(keel::StringRef className) const;
    void pushBuiltinBypass() noexcept { ++state_.builtinBypassDepth; }
    void popBuiltinBypass() noexcept { --state_.builtinBypassDepth; }

    keel::Array<Value> evalSubsrefChain(const Value &obj, const Value &S, keel::usize nout,
                                        bool bypassCustom, Environment *env);
    Value evalSubsasgnChain(Value obj, const Value &S, const Value &rhsVal,
                            bool bypassCustom, Environment *env);
    keel::usize evalNumArgsFromSubscript(const Value &obj, const Value &S, const Value &ctxArg,
                                         bool bypassCustom, Environment *env);

    Value makeOnCleanup(const Value &task);
    void deleteHandleObject(const Value &obj);
    Value isValidHandleObject(const Value &obj) const;
    bool hasPendingFinalizers() const noexcept { return !state_.inHandleGc && !state_.finalizerPool.empty(); }
    void drainUnreferencedFinalizers();
    keel::usize collectHandleCycles();
    void deleteSingleHandleState(const keel::Arc<ObjectState> &st);
    void teardownAllHandleStates();

private:
    EngineImpl &eng_;
    ClassRegistryState state_;
};

BuiltinClass synthesizeBuiltinClass(const keel::Arc<ClassDefDesc> &desc);
void registerClassStaticAndConstExternals(ClassSystem &classes, const keel::Arc<ClassDefDesc> &desc);

struct OpMethod
{
    keel::StringRef token;
    keel::StringRef method;
    bool unary;
};

inline constexpr OpMethod kOpMethods[] = {
    {"+", "plus", false},      {"-", "minus", false},     {"*", "mtimes", false},
    {".*", "times", false},    {"/", "mrdivide", false},  {"./", "rdivide", false},
    {"\\", "mldivide", false}, {".\\", "ldivide", false}, {"^", "mpower", false},
    {".^", "power", false},    {"==", "eq", false},       {"~=", "ne", false},
    {"<", "lt", false},        {"<=", "le", false},       {">", "gt", false},
    {">=", "ge", false},       {"&", "and", false},       {"|", "or", false},
    {"-", "uminus", true},     {"+", "uplus", true},      {"~", "not", true},
    {"'", "ctranspose", true}, {".'", "transpose", true},
};

inline keel::StringRef operatorMethodName(keel::StringRef op)
{
    for (const auto &e : kOpMethods)
        if (!e.unary && op == e.token)
            return e.method;
    return {};
}

inline keel::StringRef unaryOperatorMethodName(keel::StringRef op)
{
    for (const auto &e : kOpMethods)
        if (e.unary && op == e.token)
            return e.method;
    return {};
}

inline bool isOperatorMethodName(keel::StringRef n)
{
    for (const auto &e : kOpMethods)
        if (n == e.method)
            return true;
    return false;
}

inline keel::StringRef accessWord(Access a)
{
    switch (a) {
    case Access::Private:   return "private";
    case Access::Protected: return "protected";
    case Access::Immutable: return "immutable";
    default:                return "public";
    }
}

inline const PropInfo *findProp(const ClassDefDesc &d, keel::StringRef name)
{
    for (const auto &p : d.props)
        if (p.name == name)
            return &p;
    return nullptr;
}

inline void enforceAccess(ClassSystem &classes, Access level, keel::StringRef declClass,
                          keel::StringRef kind, keel::StringRef name)
{
    if (level == Access::Public)
        return;
    if (level == Access::Immutable) {
        if (classes.classCtxInCtorOf(declClass))
            return;
        auto msg = keel::format(
            "Cannot set property '{}': it has immutable SetAccess (settable only in the {} constructor)",
            name, declClass);
        throw numkit::Error(msg.c_str());
    }
    if (classes.classCtxAllows(declClass, /*privateOnly=*/level == Access::Private))
        return;
    auto msg = keel::format("Cannot access {} '{}' of class '{}': it has {} access",
                            kind, name, declClass, accessWord(level));
    throw numkit::Error(msg.c_str());
}

} // namespace numkit
