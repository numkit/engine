#pragma once

#include <numkit/engine/nk_lexer.hpp>
#include <numkit/engine/nk_sema_types.hpp>

namespace numkit {

enum class NkConstKind : keel::u8 { None, Bool, Int, UInt, Float, Complex, Str, EnumVal };
struct NkConstVal
{
    NkConstKind kind = NkConstKind::None;
    bool isAdaptableInt = false;
    bool isAdaptableFloat = false;
    bool isAdaptableComplex = false;
    bool boolVal = false;
    keel::i64 i64Val = 0;
    keel::u64 u64Bits = 0ULL;
    keel::f64 f64Real = 0.0;
    keel::f64 f64Imag = 0.0;
    keel::String strVal;
    NkTypeId enumType = kNkTypeInvalid;
};

enum class NkSymbolKind : keel::u8 {
    ModuleImport, StructType, EnumType, TypeAlias, ModuleFn, ModuleConst,
    ScriptVar, LocalVar, LocalFn, Param, ForVar, CatchVar,
    BuiltinFn, BuiltinConst, BuiltinType,
};
struct NkSymbol
{
    NkSymbolId id = kNkInvalidId;
    NkSymbolKind kind = NkSymbolKind::LocalVar;
    bool isPub = false;
    bool isMutable = false;
    bool isPure = false;
    bool wasAssignOrAlias = false;
    bool isUsed = false;
    bool isImmutableRecFn = false;
    bool isAliasToValue = false;
    keel::String name;
    NkSpan span;
    NkTypeId type = kNkTypeInvalid;
    NkModuleId targetModuleId = kNkInvalidId;
    keel::u32 declStmtIdx = kNkInvalidId;
    NkConstVal constVal;
};

enum class NkIndexMode : keel::u8 { None, Scalar, Slice, Dynamic };
enum class NkBorrowSlotKind : keel::u8 {
    Direct, PinContainerElem, WriteBackOptField, WriteBackStrMat, WriteBackDynamicRef,
};
struct NkResolvedExprInfo
{
    NkTypeId type = kNkTypeInvalid;
    keel::SmallArray<NkTypeId, 2> multiTypes;
    NkSymbolId resolvedSym = kNkInvalidId;
    keel::u32 monomorphId = kNkInvalidId;
    NkIndexMode indexMode = NkIndexMode::None;
    NkBorrowSlotKind borrowSlot = NkBorrowSlotKind::Direct;
    bool isLValue = false;
    bool staticIsaKnown = false;
    bool staticIsaResult = false;
    keel::u64 unpackedArgMask = 0ULL;
    NkConstVal constVal;
};

struct NkMonomorphInst
{
    keel::u32 instId = kNkInvalidId;
    NkModuleId originModuleId = kNkInvalidId;
    NkSymbolId originSymId = kNkInvalidId;
    keel::u32 originMethodIdx = kNkInvalidId;
    NkTypeId ownerStructType = kNkTypeInvalid;
    bool bodyResolved = false;
    keel::String mangledName;
    keel::Array<NkTypeId> typeArgs;
    keel::Array<NkShapeDim> dimArgs;
    NkTypeId concreteFnType = kNkTypeInvalid;
    keel::HashMap<keel::u64, NkResolvedExprInfo> exprInfo;

    [[nodiscard]] const NkResolvedExprInfo *findExpr(const NkExpr *e) const noexcept
    {
        if (!e) return nullptr;
        return exprInfo.get(keel::as<keel::u64>(reinterpret_cast<keel::usize>(e)));
    }
};

} // namespace numkit
