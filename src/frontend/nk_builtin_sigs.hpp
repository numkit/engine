#pragma once

#include <keel/core.h>
#include <keel/string.h>
#include <numkit/engine/nk_sema.hpp>

namespace numkit {

enum class NkBuiltinKind : keel::u8 {
    ElemMathUnary,
    ElemMathBinary,
    IntMathBinary,
    BitUnary,
    BitBinary,
    MatFactory,
    MatReduction,
    MatPred,
    MatShape,
    ControlFlow,
    TypeIntrinsic,
    IoPrint,
    Fmt,
    ErrorFn,
    AssertFn,
    IterFactory,
    SwapElems,
    GenericBuiltin,
    ModuleFn,
};

struct NkBuiltinParamSpec
{
    keel::StringRef name;
    bool optional = false;
    bool isRef = false;
    bool isCallback = false;
    bool isScalarOnly = false;
    bool variadicRest = false;
    NkTypeId fixedType = kNkTypeInvalid;
};

struct NkBuiltinFnSpec
{
    keel::StringRef name;
    NkBuiltinKind kind = NkBuiltinKind::ModuleFn;
    bool isPure = false;
    bool isVariadic = false;
    bool acceptsNamedOpts = false;
    bool returnsNever = false;
    bool returnsVoid = false;
    bool returnsMulti = false;
    keel::i32 minArgs = 0;
    keel::i32 maxArgs = -1; // -1 = unlimited
    NkTypeId fixedRet = kNkTypeInvalid;
    NkTypeId fixedRet2 = kNkTypeInvalid;
    bool isTrailingBlockContainer = false;
    bool isGenericTypeCtor = false;
    keel::u32 genericParamCount = 0u;
    keel::StringRef paramNames[8];
    keel::u8 paramCount = 0u;
};

struct NkBuiltinConstSpec
{
    keel::StringRef name;
    NkTypeId type = kNkTypeF64;
    keel::f64 val = 0.0;
};

struct NkStdMethodSpec
{
    keel::StringRef name;
    bool takesSelf = true;
    bool takesSelfRef = false;
    bool isPure = true;
    keel::i32 minArgs = 0;
    keel::i32 maxArgs = -1;
    NkTypeId fixedRet = kNkTypeInvalid;
    bool acceptsNamedOpts = false;
    bool isTrailingBlock = false;
    keel::StringRef paramNames[8];
    keel::u8 paramCount = 0u;
};

[[nodiscard]] bool isNkBuiltinTypeName(keel::StringRef name) noexcept;
[[nodiscard]] NkTypeId lookupNkBuiltinScalarType(keel::StringRef name) noexcept;
[[nodiscard]] const NkBuiltinConstSpec *findNkPreludeConst(keel::StringRef name) noexcept;
[[nodiscard]] const NkBuiltinFnSpec *findNkPreludeFn(keel::StringRef name) noexcept;
[[nodiscard]] bool isNkStdModuleName(keel::StringRef name) noexcept;
[[nodiscard]] const NkBuiltinFnSpec *findNkStdModuleFn(keel::StringRef modName, keel::StringRef fnName) noexcept;
[[nodiscard]] bool isNkStdModuleType(keel::StringRef modName, keel::StringRef typeName) noexcept;
[[nodiscard]] const NkBuiltinConstSpec *findNkStdModuleConst(keel::StringRef modName, keel::StringRef name) noexcept;
[[nodiscard]] const NkStdMethodSpec *findNkCoreMethod(NkSemTypeKind ownerKind, keel::StringRef methodName,
                                                      bool isStatic = false) noexcept;
[[nodiscard]] const NkStdMethodSpec *findNkHandleMethod(keel::StringRef handleTag, keel::StringRef methodName) noexcept;

} // namespace numkit
