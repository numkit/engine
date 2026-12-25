#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>

namespace numkit {

struct NkSpan
{
    keel::u32 line = 1u;
    keel::u32 col = 1u;
    keel::u32 offset = 0u;
    keel::u32 length = 0u;
};

struct NkType;
struct NkExpr;
struct NkStmt;

using NkTypePtr = keel::UniquePtr<NkType>;
using NkExprPtr = keel::UniquePtr<NkExpr>;
using NkStmtPtr = keel::UniquePtr<NkStmt>;

enum class NkTypeOrDimKind : keel::u8 { Type, IntDim, Wildcard };

struct NkTypeOrDim
{
    NkTypeOrDimKind kind = NkTypeOrDimKind::Type;
    NkSpan span;
    NkTypePtr typeArg;
    keel::u64 intDim = 0ULL;
};

struct NkTypeParam
{
    NkSpan span;
    keel::String name;
    bool hasDefault = false;
    NkTypeOrDim defaultVal;
};

struct NkFnTypeParam
{
    NkSpan span;
    keel::String name;
    NkTypePtr type;
};

enum class NkTypeKind : keel::u8 { Named, Fn, Ref, NoneType };

struct NkType
{
    NkTypeKind kind = NkTypeKind::Named;
    NkSpan span;
    keel::Array<keel::String> path;
    keel::Array<NkTypeOrDim> args;
    bool hasExplicitParams = false;
    keel::Array<NkFnTypeParam> fnParams;
    keel::Array<NkTypePtr> returnTypes;
    NkTypePtr innerType;
};

enum class NkMatchPatKind : keel::u8 {
    Wildcard,
    NoneLit,
    ShortVariant,
    Path,
    IntLit,
    StringLit,
    BoolLit,
};

struct NkMatchPatItem
{
    NkMatchPatKind kind = NkMatchPatKind::Wildcard;
    NkSpan span;
    keel::Array<keel::String> path;
    bool isNegative = false;
    keel::u64 intBits = 0ULL;
    keel::String strVal;
    bool boolVal = false;
};

struct NkStructFieldDecl
{
    NkSpan span;
    keel::String name;
    NkTypePtr type;
    NkExprPtr defaultExpr;
};

struct NkStructMethodDecl
{
    NkSpan span;
    keel::String name;
    keel::Array<NkTypeParam> typeParams;
    NkExprPtr fnLit;
};

struct NkEnumVariantDecl
{
    NkSpan span;
    keel::String name;
    bool hasExplicitValue = false;
    bool isNegative = false;
    keel::u64 magnitudeBits = 0ULL;
};

} // namespace numkit
