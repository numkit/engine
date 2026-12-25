#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include <numkit/engine/nk_types_ast.hpp>

namespace numkit {

using NkTypeId = keel::u32;
using NkSymbolId = keel::u32;
using NkModuleId = keel::u32;
inline constexpr keel::u32 kNkInvalidId = 0xFFFFFFFFu;

enum class NkShapeDimKind : keel::u8 { Dynamic, Fixed, Param };
struct NkShapeDim
{
    NkShapeDimKind kind = NkShapeDimKind::Dynamic;
    keel::i64 fixedVal = -1;
    keel::u32 paramIdx = 0u;
    [[nodiscard]] bool operator==(const NkShapeDim &o) const noexcept
    {
        return kind == o.kind && fixedVal == o.fixedVal && paramIdx == o.paramIdx;
    }
    [[nodiscard]] bool operator!=(const NkShapeDim &o) const noexcept { return !(*this == o); }
};

enum class NkSemTypeKind : keel::u8 {
    Invalid, Void, Never, Any, NoneType, Bool, Str,
    I8, I16, I32, I64, U8, U16, U32, U64, F32, F64, C32, C64,
    ErrorStruct, Mat, List, Dict, Range, Iter, Opt, Ref, Box, Fn,
    Struct, Enum, ModuleNs, TypeParam, ExtHandle,
};

inline constexpr NkTypeId kNkTypeInvalid = 0u;
inline constexpr NkTypeId kNkTypeVoid = 1u;
inline constexpr NkTypeId kNkTypeNever = 2u;
inline constexpr NkTypeId kNkTypeAny = 3u;
inline constexpr NkTypeId kNkTypeNone = 4u;
inline constexpr NkTypeId kNkTypeBool = 5u;
inline constexpr NkTypeId kNkTypeStr = 6u;
inline constexpr NkTypeId kNkTypeI8 = 7u;
inline constexpr NkTypeId kNkTypeI16 = 8u;
inline constexpr NkTypeId kNkTypeI32 = 9u;
inline constexpr NkTypeId kNkTypeI64 = 10u;
inline constexpr NkTypeId kNkTypeU8 = 11u;
inline constexpr NkTypeId kNkTypeU16 = 12u;
inline constexpr NkTypeId kNkTypeU32 = 13u;
inline constexpr NkTypeId kNkTypeU64 = 14u;
inline constexpr NkTypeId kNkTypeF32 = 15u;
inline constexpr NkTypeId kNkTypeF64 = 16u;
inline constexpr NkTypeId kNkTypeC32 = 17u;
inline constexpr NkTypeId kNkTypeC64 = 18u;
inline constexpr NkTypeId kNkTypeErrorStruct = 19u;

struct NkSemFnParam
{
    keel::String name;
    NkTypeId type = kNkTypeInvalid;
    bool hasDefault = false;
};

struct NkSemStructField
{
    keel::String name;
    NkTypeId type = kNkTypeInvalid;
    bool hasDefault = false;
    bool isCallbackField = false;
};

struct NkSemStructMethod
{
    keel::String name;
    NkSymbolId methodSymId = kNkInvalidId;
    NkTypeId fnType = kNkTypeInvalid;
    bool takesSelf = false;
    bool takesSelfRef = false;
    bool isGeneric = false;
};

struct NkSemStructInfo
{
    NkModuleId moduleId = kNkInvalidId;
    keel::u32 defStmtIdx = kNkInvalidId;
    bool isPub = false;
    keel::String name;
    keel::Array<NkTypeId> typeArgs;
    keel::Array<NkShapeDim> dimArgs;
    keel::Array<NkSemStructField> fields;
    keel::Array<NkSemStructMethod> methods;
    bool isGenericTemplate = false;
    keel::u32 templateSymId = kNkInvalidId;
};

struct NkSemEnumVariant
{
    keel::String name;
    keel::i64 signedVal = 0;
    keel::u64 unsignedBits = 0ULL;
};

struct NkSemEnumInfo
{
    NkModuleId moduleId = kNkInvalidId;
    keel::u32 defStmtIdx = kNkInvalidId;
    bool isPub = false;
    keel::String name;
    NkTypeId underlyingIntType = kNkTypeI32;
    keel::Array<NkSemEnumVariant> variants;
};

struct NkSemType
{
    NkSemTypeKind kind = NkSemTypeKind::Invalid;
    NkTypeId elemType = kNkTypeInvalid;
    NkTypeId valType = kNkTypeInvalid;
    keel::SmallArray<NkShapeDim, 4> dims;
    bool isDynamicFn = false;
    bool isDynamicRef = false;
    keel::Array<NkSemFnParam> fnParams;
    keel::SmallArray<NkTypeId, 2> returnTypes;
    NkModuleId moduleId = kNkInvalidId;
    keel::u32 defIdx = kNkInvalidId;
    keel::u32 paramIdx = 0u;
    bool isDimParam = false;
    keel::String handleTag;
    keel::Array<NkTypeId> typeArgs;
};

class NkTypePool
{
public:
    NkTypePool();
    [[nodiscard]] NkTypeId makeMat(NkTypeId elem, keel::ArrayRef<NkShapeDim> dims);
    [[nodiscard]] NkTypeId makeList(NkTypeId elem);
    [[nodiscard]] NkTypeId makeDict(NkTypeId key, NkTypeId val);
    [[nodiscard]] NkTypeId makeRange(NkTypeId elem);
    [[nodiscard]] NkTypeId makeIter(NkTypeId elem);
    [[nodiscard]] NkTypeId makeOpt(NkTypeId inner);
    [[nodiscard]] NkTypeId makeRef(NkTypeId inner, bool isDynamic = false);
    [[nodiscard]] NkTypeId makeBox(NkTypeId inner);
    [[nodiscard]] NkTypeId makeFn(keel::ArrayRef<NkSemFnParam> params,
                                  keel::ArrayRef<NkTypeId> rets, bool isDynamic = false);
    [[nodiscard]] NkTypeId makeModuleNs(NkModuleId modId);
    [[nodiscard]] NkTypeId makeTypeParam(keel::u32 paramIdx, bool isDim = false);
    [[nodiscard]] NkTypeId makeExtHandle(keel::StringRef tag, keel::ArrayRef<NkTypeId> args = {});
    [[nodiscard]] NkTypeId registerStruct(NkSemStructInfo &&info);
    [[nodiscard]] NkTypeId registerEnum(NkSemEnumInfo &&info);
    [[nodiscard]] NkTypeId lookupStruct(NkModuleId modId, keel::StringRef name,
                                        keel::ArrayRef<NkTypeId> typeArgs = {},
                                        keel::ArrayRef<NkShapeDim> dimArgs = {}) const noexcept;
    [[nodiscard]] const NkSemType &get(NkTypeId id) const noexcept;
    [[nodiscard]] NkSemStructInfo &structInfoMut(keel::u32 idx) noexcept { return structs_[idx]; }
    [[nodiscard]] const NkSemStructInfo &structInfo(keel::u32 idx) const noexcept { return structs_[idx]; }
    [[nodiscard]] const NkSemEnumInfo &enumInfo(keel::u32 idx) const noexcept { return enums_[idx]; }
    [[nodiscard]] keel::usize typeCount() const noexcept { return types_.size(); }
    [[nodiscard]] keel::String format(NkTypeId id) const;
    [[nodiscard]] bool isSignedInt(NkTypeId id) const noexcept;
    [[nodiscard]] bool isUnsignedInt(NkTypeId id) const noexcept;
    [[nodiscard]] bool isInt(NkTypeId id) const noexcept;
    [[nodiscard]] bool isFloat(NkTypeId id) const noexcept;
    [[nodiscard]] bool isComplex(NkTypeId id) const noexcept;
    [[nodiscard]] bool isNumeric(NkTypeId id) const noexcept;
    [[nodiscard]] bool isScalar(NkTypeId id) const noexcept;
    [[nodiscard]] bool isHashableKey(NkTypeId id) const noexcept;
    [[nodiscard]] bool isSendable(NkTypeId id) const noexcept;
    [[nodiscard]] bool isJsonSerializable(NkTypeId id) const noexcept;
    [[nodiscard]] bool isBinPod(NkTypeId id) const noexcept;
    [[nodiscard]] bool isCAbiCompatible(NkTypeId id) const noexcept;
    [[nodiscard]] bool supportsEquality(NkTypeId id) const noexcept;
    [[nodiscard]] keel::u32 byteWidthOfScalar(NkTypeId id) const noexcept;
    [[nodiscard]] bool containsRefOrBoxOrFn(NkTypeId id, bool &hasRef, bool &hasBox, bool &hasFn) const noexcept;

private:
    [[nodiscard]] NkTypeId intern(NkSemType &&ty, keel::u64 h);
    keel::Array<NkSemType> types_;
    keel::Array<NkSemStructInfo> structs_;
    keel::Array<NkSemEnumInfo> enums_;
    keel::HashMap<keel::u64, keel::SmallArray<NkTypeId, 2>> internBuckets_;
};

} // namespace numkit
