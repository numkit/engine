#pragma once

#include <numkit/engine/nk_types_ast.hpp>

namespace numkit {

enum class NkUnaryOp : keel::u8 {
    Neg, Pos, Not, Borrow, Deref, TransposeConj, TransposeNonConj,
};

enum class NkBinaryOp : keel::u8 {
    Add, Sub, Mul, Div, LeftDiv, ElemMul, ElemDiv, Pow, ElemPow,
    Eq, Ne, Lt, Le, Gt, Ge, ElemAnd, ElemOr, ShortAnd, ShortOr,
};

enum class NkCompoundOp : keel::u8 {
    AddEq, SubEq, MulEq, DivEq, ElemMulEq, ElemDivEq, ElemPowEq, AndEq, OrEq,
};

struct NkExprListMeta
{
    bool hasAmbiguousGeneric = false;
    keel::u32 listStartToken = 0u;
    keel::u32 listEndToken = 0u;
};

struct NkCallArg
{
    NkSpan span;
    keel::String name;
    NkExprPtr value;
};

struct NkCallArgRow
{
    keel::Array<NkCallArg> args;
    NkExprListMeta meta;
};

struct NkMatRow
{
    keel::Array<NkExprPtr> elems;
    NkExprListMeta meta;
};

struct NkBlock
{
    NkSpan span;
    keel::Array<NkStmtPtr> stmts;
    NkExprPtr trailingExpr;
};

struct NkIfBranch
{
    NkSpan span;
    NkExprPtr cond;
    NkBlock body;
};

struct NkMatchArm
{
    NkSpan span;
    bool isWildcard = false;
    keel::Array<NkMatchPatItem> items;
    NkBlock body;
};

struct NkParam
{
    NkSpan span;
    keel::String name;
    NkTypePtr type;
    NkExprPtr defaultExpr;
};

enum class NkExprKind : keel::u8 {
    IntLit, FloatLit, ImagLit, StringLit, BoolLit, NoneLit, EndSentinel, ColonAll,
    Ident, ShortEnumLit, StructLit, Unary, Binary, Range, FieldAccess,
    Call, Index, MatLit, FnLit, IfExpr, MatchExpr, TryExpr, ErrorExpr,
};

struct NkExpr
{
    NkExprKind kind = NkExprKind::ErrorExpr;
    NkSpan span;
    keel::u64 intBits = 0ULL;
    keel::f64 floatVal = 0.0;
    bool boolVal = false;
    keel::String strVal;
    NkUnaryOp unaryOp = NkUnaryOp::Neg;
    NkBinaryOp binaryOp = NkBinaryOp::Add;
    bool isBroadcast = false;
    bool hasTableSemicolon = false;
    bool hasElse = false;
    bool hasAmbiguousGeneric = false;
    keel::u32 genericLtToken = 0u;
    keel::Array<NkTypeOrDim> typeArgs;
    NkExprPtr lhs;
    NkExprPtr rhs;
    NkExprPtr mid;
    keel::Array<NkCallArg> structFields;
    keel::Array<NkCallArgRow> argRows;
    keel::Array<NkExprPtr> indices;
    NkExprListMeta listMeta;
    keel::Array<NkMatRow> matRows;
    keel::Array<NkParam> params;
    keel::Array<NkTypePtr> returnTypes;
    NkBlock body;
    keel::Array<NkIfBranch> ifBranches;
    NkBlock elseBody;
    keel::Array<NkMatchArm> matchArms;
    keel::String catchVar;
};

enum class NkAssignTargetKind : keel::u8 { TypedVar, Discard, LValue };

struct NkAssignTarget
{
    NkAssignTargetKind kind = NkAssignTargetKind::Discard;
    NkSpan span;
    keel::String varName;
    NkTypePtr varType;
    NkExprPtr lvalue;
};

enum class NkStmtKind : keel::u8 {
    Empty, Use, StructDef, EnumDef, FnDef, TypeAlias, AssignOrAlias, PubConst,
    VarDecl, DeclOrRange, Assign, CompoundAssign, If, Match, For, While, Try,
    Defer, Return, Break, Continue, CallWithBlock, Expr,
};

struct NkStmt
{
    NkStmtKind kind = NkStmtKind::Empty;
    NkSpan span;
    bool isPub = false;
    bool isLocal = false;
    bool isBlock = false;
    keel::String name;
    keel::String var2;
    keel::String usePath;
    keel::Array<keel::String> useMemberPath;
    keel::Array<NkTypeParam> typeParams;
    NkTypePtr typeAnn;
    NkTypePtr enumBaseType;
    keel::Array<NkStructFieldDecl> structFields;
    keel::Array<NkStructMethodDecl> structMethods;
    keel::Array<NkEnumVariantDecl> enumVariants;
    keel::Array<NkAssignTarget> targets;
    keel::Array<NkExprPtr> exprs;
    NkExprListMeta listMeta;
    NkCompoundOp compoundOp = NkCompoundOp::AddEq;
    NkExprPtr expr;
    NkExprPtr iterExpr;
    keel::Array<NkIfBranch> ifBranches;
    NkBlock block;
    NkBlock elseBlock;
    keel::Array<NkMatchArm> matchArms;
    keel::String catchVar;
};

struct NkModule
{
    keel::Array<NkStmtPtr> items;
};

} // namespace numkit
