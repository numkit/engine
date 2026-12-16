// src/common/opcode.hpp
//
// Low-level bytecode instruction encoding, opcodes, source positions, and
// scalar fast-path builtin IDs shared between Compiler and VM.
#pragma once

#include <keel/core.h>
#include <keel/ref.h>

namespace numkit {

enum class OpCode : keel::u8 {
    // ── Data movement ────────────────────────────────────────
    LOAD_CONST,   // dst, constIdx          R[dst] = constants[constIdx]
    LOAD_EMPTY,   // dst                    R[dst] = empty
    LOAD_STRING,  // dst, strIdx            R[dst] = strings[strIdx]
    MOVE,         // dst, src               R[dst] = R[src]
    COLLAPSE,     // dst, src               R[dst] = collapseCsl(R[src])
    LOAD_END,     // dst, arrReg, dim       R[dst] = size(R[arrReg], dim)
    COLON_ALL,    // dst                    R[dst] = <colon-all marker>

    // ── Arithmetic ───────────────────────────────────────────
    ADD,   // dst, a, b              R[dst] = R[a] + R[b]
    SUB,   // dst, a, b              R[dst] = R[a] - R[b]
    MUL,   // dst, a, b              R[dst] = R[a] * R[b]
    RDIV,  // dst, a, b              R[dst] = R[a] / R[b]
    LDIV,  // dst, a, b              R[dst] = R[a] \ R[b]
    POW,   // dst, a, b              R[dst] = R[a] ^ R[b]
    NEG,   // dst, src               R[dst] = -R[src]
    UPLUS, // dst, src               R[dst] = +R[src]

    // ── Element-wise arithmetic ──────────────────────────────
    EMUL,  // dst, a, b              R[dst] = R[a] .* R[b]
    ERDIV, // dst, a, b              R[dst] = R[a] ./ R[b]
    ELDIV, // dst, a, b              R[dst] = R[a] .\ R[b]
    EPOW,  // dst, a, b              R[dst] = R[a] .^ R[b]

    // ── Comparison ───────────────────────────────────────────
    EQ, // dst, a, b              R[dst] = R[a] == R[b]
    NE, // dst, a, b              R[dst] = R[a] ~= R[b]
    LT, // dst, a, b              R[dst] = R[a] < R[b]
    GT, // dst, a, b              R[dst] = R[a] > R[b]
    LE, // dst, a, b              R[dst] = R[a] <= R[b]
    GE, // dst, a, b              R[dst] = R[a] >= R[b]

    // ── Logical ──────────────────────────────────────────────
    AND,               // dst, a, b              R[dst] = R[a] & R[b]
    OR,                // dst, a, b              R[dst] = R[a] | R[b]
    NOT,               // dst, src               R[dst] = ~R[src]
    TO_LOGICAL_SCALAR, // dst, src               R[dst] = logicalScalar(R[src]) (for && / ||)

    // ── Control flow ─────────────────────────────────────────
    JMP,       // offset(int16)          unconditional jump
    JMP_TRUE,  // reg, offset(int16)     jump if R[reg] != 0
    JMP_FALSE, // reg, offset(int16)     jump if R[reg] == 0

    // ── For-loop ─────────────────────────────────────────────
    FOR_INIT,       // var, range, endOffset
    FOR_INIT_RANGE, // var, start, stop, endOffset, step
    FOR_NEXT,       // var, backOffset

    // ── Function calls ───────────────────────────────────────
    CALL,
    CALL_FLATTEN,
    CALL_TRANSPOSED_TRY,
    CALL_FLATTEN_MULTI,
    CALL_MULTI,
    CALL_MULTI_CSL,
    CSL_CELL_COUNT,
    CSL_FIELD_COUNT,
    CALL_BUILTIN,
    CALL_INDIRECT,
    CALL_INDIRECT_MULTI,
    CALL_INDIRECT_FLATTEN,
    FUSE_EWISE,

    // ── Array indexing ───────────────────────────────────────
    INDEX_GET,
    INDEX_GET_2D,
    ROW_GET,
    COL_GET,
    INDEX_GET_ND,
    INDEX_SET,
    INDEX_SET_2D,
    ROW_SET,
    COL_SET,
    SLICE2D_BINOP_SET,
    INDEX_SET_ND,
    INDEX_DELETE,
    INDEX_DELETE_2D,
    INDEX_DELETE_ND,

    // ── Struct field & OOP access ────────────────────────────
    FIELD_GET,
    FIELD_GET_OR_CREATE,
    FIELD_SET,
    FIELD_GET_DYN,
    FIELD_GET_OR_CREATE_DYN,
    FIELD_SET_DYN,
    STRUCT_ELEM_FIELD_SET,
    CALL_METHOD,
    CALL_METHOD_MULTI,
    CALL_SUPER_CTOR,
    CALL_SUPER_METHOD,
    STRUCT_ELEM_GET_OR_CREATE,
    STRUCT_ELEM_SET,
    LVAL_UNSHARE_FIELD,
    LVAL_UNSHARE_CELL,
    JMP_IF_NOT_CUSTOM_SUBS,
    OBJ_CHAIN_SUBS,

    // ── Cell array access ────────────────────────────────────
    CELL_GET,
    CELL_GET_OR_CREATE,
    CELL_SET,
    CELL_GET_2D,
    CELL_SET_2D,
    CELL_GET_MULTI,
    CELL_GET_MULTI_2D,
    CELL_GET_ND,
    CELL_SET_ND,
    CELL_APPEND_FLATTEN,

    // ── Transpose ────────────────────────────────────────────
    CTRANSPOSE,
    TRANSPOSE,

    // ── Literals / construction ──────────────────────────────
    COLON,
    COLON3,
    HORZCAT,
    HORZCAT_APPEND,
    HORZCAT_APPEND_CSL,
    HORZCAT_APPEND_FLATTEN,
    VERTCAT,
    VERTCAT_APPEND,
    MATRIX_BUILD,
    CELL_LITERAL,

    // ── Display ──────────────────────────────────────────────
    DISPLAY,

    // ── Return / flow signals ────────────────────────────────
    RET,
    RET_MULTI,
    RET_EMPTY,
    RET_VARARGOUT,
    BREAK,
    CONTINUE,

    // ── Error handling ───────────────────────────────────────
    TRY_BEGIN,
    TRY_END,
    THROW,

    // ── Scope ────────────────────────────────────────────────
    GLOBAL_DECL,
    PERSISTENT_DECL,
    CLOSURE_MAKE,
    UPVAL_NEW,
    UPVAL_LOAD,
    UPVAL_STORE,
    CLEAR_VAR,
    CLEAR_DYN,
    EXIST_VAR,
    WHO,
    WHOS,

    // ── Utility ──────────────────────────────────────────────
    NOP,
    ASSERT_DEF,

    // ── Scalar-specialized (double-scalar operands) ──────────
    ADD_SS,
    SUB_SS,
    MUL_SS,
    RDIV_SS,
    POW_SS,
    NEG_S,

    // ── Fused multiply-add/sub ───────────────────────────────
    MULADD,
    MULSUB,
    EMULADD,
    EMULSUB,

    // ── End marker ───────────────────────────────────────────
    HALT,
};

inline constexpr keel::u16 kInvalidReg = 0xFFFF;

struct Instruction
{
    OpCode op = OpCode::HALT;
    keel::u8 pad = 0;
    keel::u16 a = 0;
    keel::u16 b = 0;
    keel::u16 c = 0;
    keel::u16 e = 0;
    keel::u16 f = 0;
    keel::i32 d = 0;

    Instruction() = default;

    static Instruction make_abcdef(OpCode op, keel::u16 a, keel::u16 b, keel::u16 c,
                                   keel::i32 d, keel::u16 e, keel::u16 f)
    { Instruction i; i.op = op; i.a = a; i.b = b; i.c = c; i.d = d; i.e = e; i.f = f; return i; }
    static Instruction make_abcde(OpCode op, keel::u16 a, keel::u16 b, keel::u16 c, keel::i32 d, keel::u16 e)
    { Instruction i; i.op = op; i.a = a; i.b = b; i.c = c; i.d = d; i.e = e; return i; }
    static Instruction make_abc(OpCode op, keel::u16 a, keel::u16 b, keel::u16 c)
    { Instruction i; i.op = op; i.a = a; i.b = b; i.c = c; return i; }
    static Instruction make_abd(OpCode op, keel::u16 a, keel::u16 b, keel::i32 d)
    { Instruction i; i.op = op; i.a = a; i.b = b; i.d = d; return i; }
    static Instruction make_ad(OpCode op, keel::u16 a, keel::i32 d)
    { Instruction i; i.op = op; i.a = a; i.d = d; return i; }
    static Instruction make_a(OpCode op, keel::u16 a)
    { Instruction i; i.op = op; i.a = a; return i; }
    static Instruction make_d(OpCode op, keel::i32 d)
    { Instruction i; i.op = op; i.d = d; return i; }
    static Instruction make_none(OpCode op)
    { Instruction i; i.op = op; return i; }
};

static_assert(sizeof(Instruction) == 16, "Instruction must be 16 bytes");

struct SourceLoc
{
    keel::i32 line = 0;
    keel::i32 col = 0;
};

enum class FastBuiltinId : keel::i8
{
    None  = -1,
    Abs   = 0,  Floor = 1,  Ceil  = 2,  Round = 3,
    Fix   = 4,  Sqrt  = 5,  Exp   = 6,  Log   = 7,
    Log2  = 8,  Log10 = 9,  Sin   = 10, Cos   = 11,
    Tan   = 12, Sign  = 13, IsNan = 14, IsInf = 15,
    Mod   = 20, Rem   = 21, Max   = 22, Min   = 23,
    Pow   = 24, Atan2 = 25,
};

[[nodiscard]] constexpr bool isUnaryFastBuiltin(FastBuiltinId id) noexcept
{
    const keel::i8 v = keel::to_underlying(id);
    return v >= keel::to_underlying(FastBuiltinId::Abs)
        && v <= keel::to_underlying(FastBuiltinId::IsInf);
}

[[nodiscard]] keel::StringRef fastBuiltinName(FastBuiltinId id) noexcept;

} // namespace numkit
