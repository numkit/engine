// include/numkit/engine/m_ast.hpp
#pragma once
#include <keel/array.h>
#include <keel/core.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/value/value_type.hpp>

namespace numkit {

enum class NodeType {
    NUMBER_LITERAL,
    IMAG_LITERAL,
    STRING_LITERAL,
    BOOL_LITERAL,
    IDENTIFIER,
    BINARY_OP,
    UNARY_OP,
    ASSIGN,
    MULTI_ASSIGN,
    INDEX,
    CELL_INDEX,
    FIELD_ACCESS,
    DYNAMIC_FIELD_ACCESS, // s.(expr) — field name from expression
    MATRIX_LITERAL,
    CELL_LITERAL,
    CALL,
    COLON_EXPR,
    IF_STMT,
    FOR_STMT,
    WHILE_STMT,
    BREAK_STMT,
    CONTINUE_STMT,
    RETURN_STMT,
    SWITCH_STMT,
    FUNCTION_DEF,
    // classdef. CLASSDEF_DEF: strValue = class name; paramNames =
    // superclass names (`< Base & ...`); children = a mix of
    // CLASSDEF_PROPERTY and FUNCTION_DEF (methods incl. the constructor).
    // CLASSDEF_PROPERTY: strValue = property name; children[0] = default
    // expression (absent → default []). See object_model.md.
    CLASSDEF_DEF,
    CLASSDEF_PROPERTY,
    // One `enumeration` member: strValue = member name; children = constructor
    // argument expressions (empty for a plain `Red`, present for `Monday(1)`).
    CLASSDEF_ENUM_MEMBER,
    CLASSDEF_EVENT,
    // Superclass-qualified reference `lhs@Base`: children[0] = lhs (the
    // object var in a constructor, or a method-name identifier in a method),
    // strValue = Base class name. Wrapped in a CALL for `lhs@Base(args)`.
    SUPERCLASS_REF,
    BLOCK,
    EXPR_STMT,
    END_VAL,
    ANON_FUNC,
    TRY_STMT,
    GLOBAL_STMT,
    PERSISTENT_STMT,
    DELETE_ASSIGN,
    COMMAND_CALL,
    DQSTRING_LITERAL,
    ARGUMENTS_BLOCK,
    ARG_DECL,
};

struct ASTNode;
using ASTNodePtr = keel::UniquePtr<ASTNode>;

struct ASTBranch
{
    ASTNodePtr cond;
    ASTNodePtr body;
};

struct ASTNode
{
    NodeType type;
    keel::i32 line = 0;
    keel::i32 col = 0;
    keel::i32 endLine = 0; // line of closing 'end' keyword (for loops, if, switch, etc.)
    // Position one past the last character of the statement's TEXTUAL
    // form (so e.g. for `a = 1;` endCol points to col after `;`).
    // Populated by the parser for simple statements via
    // consumeStmtTerminator() right when the trailing ';' / ',' token
    // is consumed. Stays 0 when no terminator was present — callers
    // (graph view) treat 0 as "slice to end of line".
    keel::i32 endCol  = 0;

    keel::String strValue;
    keel::f64 numValue = 0;
    bool isIntLiteral = false;
    ValueType intLiteralType = ValueType::DOUBLE;
    keel::u64 intLiteralBits = 0;
    bool boolValue = false;
    bool suppressOutput = false;
    bool captureResult = false;
    bool condShortCircuit = false;

    keel::Array<ASTNodePtr> children;
    keel::Array<keel::String> paramNames;
    keel::Array<keel::String> returnNames;
    // classdef only: attributes of the enclosing properties/methods block,
    // stored as flat tokens (e.g. {"Static"}, {"Constant"},
    // {"Access","private"}) on each CLASSDEF_PROPERTY / method FUNCTION_DEF.
    keel::Array<keel::String> classAttrs;

    // MULTI_ASSIGN only: one lvalue expression per output target when at
    // least one target is a complex lvalue (`s.f`, `a(i)`, `c{i}`, ...).
    // Empty when every target is a bare identifier or `~` (the common
    // case stays on the fast returnNames-only path). A nullptr entry
    // denotes an ignored `~` output. When non-empty, the size matches
    // returnNames and this is the authoritative target list.
    keel::Array<ASTNodePtr> lhsTargets;

    keel::Array<ASTBranch> branches;
    ASTNodePtr elseBranch;

    ASTNode()
        : type(NodeType::NUMBER_LITERAL)
    {}
    explicit ASTNode(NodeType t)
        : type(t)
    {}
};

ASTNodePtr makeNode(NodeType t);
ASTNodePtr makeNode(NodeType t, keel::i32 line, keel::i32 col);
ASTNodePtr cloneNode(const ASTNode *src);

// Walk a chain of FIELD_ACCESS nodes rooted at an IDENTIFIER and produce
// the dotted name (`pkg.sub.foo` for `pkg.sub.foo` or its enclosing CALL
// node's funcNode). Returns the empty string when the chain doesn't fit
// the qualified-name shape — caller falls through to other paths.
//
// On success, *rootIdent is set to the IDENTIFIER node at the chain root
// (callers need it for variable-shadow checks).
keel::String tryBuildQualifiedName(const ASTNode *node,
                                   const ASTNode **rootIdent = nullptr);

// If `ast` represents a function file (only FUNCTION_DEF top-level nodes) or
// a classdef file (top-level CLASSDEF_DEF with optional helper FUNCTION_DEFs),
// returns the primary entry symbol name (primary function or class name).
// Returns empty StringRef for scripts.
keel::StringRef primaryEntryPointOfAst(const ASTNode *ast) noexcept;

} // namespace numkit
