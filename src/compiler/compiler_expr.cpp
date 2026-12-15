// src/compiler/compiler_expr.cpp
// Value expressions, operators, literals, and indexed/field/cell reads.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/stack_guard.hpp"
#include "vm/vm.hpp"
#include <numkit/core/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

keel::u16 Compiler::compileNumber(const ASTNode *node)
{
    if (node->isIntLiteral) {
        Value v = Value::matrixUninit(1, 1, node->intLiteralType, engine_.allocator());
        const keel::u64 bits = node->intLiteralBits;
        switch (node->intLiteralType) {
        case ValueType::INT8:   *static_cast<keel::i8 *>(v.rawDataMut()) = keel::as<keel::i8>(keel::as<keel::u8>(bits)); break;
        case ValueType::UINT8:  *static_cast<keel::u8 *>(v.rawDataMut()) = keel::as<keel::u8>(bits); break;
        case ValueType::INT16:  *static_cast<keel::i16 *>(v.rawDataMut()) = keel::as<keel::i16>(keel::as<keel::u16>(bits)); break;
        case ValueType::UINT16: *static_cast<keel::u16 *>(v.rawDataMut()) = keel::as<keel::u16>(bits); break;
        case ValueType::INT32:  *static_cast<keel::i32 *>(v.rawDataMut()) = keel::as<keel::i32>(keel::as<keel::u32>(bits)); break;
        case ValueType::UINT32: *static_cast<keel::u32 *>(v.rawDataMut()) = keel::as<keel::u32>(bits); break;
        case ValueType::INT64:  *static_cast<keel::i64 *>(v.rawDataMut()) = keel::as<keel::i64>(bits); break;
        case ValueType::UINT64: *static_cast<keel::u64 *>(v.rawDataMut()) = bits; break;
        default: break;
        }
        keel::i32 idx = appendConstant(keel::move(v));
        keel::u16 dst = tempReg();
        emitAD(OpCode::LOAD_CONST, dst, idx);
        return dst;
    }

    keel::i32 idx = addConstant(node->numValue);
    if (const keel::u16 *pr = pinnedConstRegs_.get(idx)) {
        scalarRegs_.set(*pr);
        return *pr;
    }
    // Reuse register if this constant was already loaded
    if (const keel::u16 *cr = constRegCache_.get(idx)) {
        scalarRegs_.set(*cr);
        return *cr;
    }
    keel::u16 dst = tempReg();
    emitAD(OpCode::LOAD_CONST, dst, idx);
    constRegCache_.put(idx, dst);
    scalarRegs_.set(dst);
    return dst;
}

keel::u16 Compiler::compileString(const ASTNode *node)
{
    keel::u16 dst = tempReg();
    keel::i32 idx = addStringConstant(node->strValue);
    emitAD(OpCode::LOAD_STRING, dst, idx);
    return dst;
}

keel::u16 Compiler::compileBool(const ASTNode *node)
{
    keel::u16 dst = tempReg();
    // Store as logical (tag-based, no heap allocation) for islogical() correctness
    keel::i32 idx = appendConstant(Value::logicalScalar(node->boolValue, nullptr));
    emitAD(OpCode::LOAD_CONST, dst, idx);
    return dst;
}

keel::u16 Compiler::compileIdentifier(const ASTNode *node)
{
    return varRegRead(node->strValue);
}

keel::u16 Compiler::compileBinaryOp(const ASTNode *node)
{
    const keel::String &op = node->strValue;

    // Condition-context `&` / `|`: short-circuits using if/while truthiness
    // (`all(lhs(:))` / `~isempty`), allowing matrix/empty operands without
    // triggering TO_LOGICAL_SCALAR scalarity restrictions.
    if (node->condShortCircuit && (op == "&" || op == "|")) {
        keel::u16 dst = tempReg();
        keel::u16 left = compileNode(node->children[0].get());
        keel::usize scJumpPos = currentPos();
        emitAD(op == "&" ? OpCode::JMP_FALSE : OpCode::JMP_TRUE, left, 0);

        keel::HashMap<keel::i32, keel::u16> savedConsts = keel::move(constRegCache_);
        constRegCache_.clear();
        RegBitset savedScalars{scalarRegs_.words.clone()};
        RegBitset savedDefined{definedRegs_.words.clone()};
        keel::u16 right = compileNode(node->children[1].get());
        emitABC(op == "&" ? OpCode::AND : OpCode::OR, dst, left, right);
        keel::usize endJumpPos = currentPos();
        emitD(OpCode::JMP, 0);

        patchJump(scJumpPos, keel::as<keel::i32>(currentPos()) - keel::as<keel::i32>(scJumpPos));
        keel::i32 scIdx = appendConstant(Value::logicalScalar(op == "|", engine_.allocator()));
        emitAD(OpCode::LOAD_CONST, dst, scIdx);
        patchJump(endJumpPos, keel::as<keel::i32>(currentPos()) - keel::as<keel::i32>(endJumpPos));

        constRegCache_ = keel::move(savedConsts);
        scalarRegs_ = keel::move(savedScalars);
        scalarRegs_.reset(dst);
        definedRegs_ = keel::move(savedDefined);
        return dst;
    }

    // Short-circuit: && and || need special handling
    // (right operand should not be evaluated if left decides result)
    if (op == "&&" || op == "||") {
        keel::u16 dst = tempReg();
        keel::u16 left = compileNode(node->children[0].get());
        emitAB(OpCode::TO_LOGICAL_SCALAR, dst, left);
        keel::usize jumpPos = currentPos();
        emitAD(op == "&&" ? OpCode::JMP_FALSE : OpCode::JMP_TRUE, dst, 0); // placeholder
        // The right operand is conditionally executed: whatever it
        // loads into the const cache is only valid when the jump was
        // NOT taken, so its cache entries must not survive past the
        // merge. Save/restore via move — the right operand compiles
        // against an empty cache (it may emit a duplicate LOAD_CONST,
        // always safe) instead of paying an O(n) map copy per
        // short-circuit op (PVS V836).
        keel::HashMap<keel::i32, keel::u16> savedConsts = keel::move(constRegCache_);
        constRegCache_.clear();
        RegBitset savedScalars{scalarRegs_.words.clone()};
        RegBitset savedDefined{definedRegs_.words.clone()};
        keel::u16 right = compileNode(node->children[1].get());
        emitAB(OpCode::TO_LOGICAL_SCALAR, dst, right);
        patchJump(jumpPos, keel::as<keel::i32>(currentPos()) - keel::as<keel::i32>(jumpPos));
        constRegCache_ = keel::move(savedConsts);
        scalarRegs_ = keel::move(savedScalars);
        scalarRegs_.reset(dst);
        definedRegs_ = keel::move(savedDefined);
        return dst;
    }

    // Element-wise fusion fast path: a binary-rooted idiom (affine `a.*x+b`, …)
    // emits FUSE_EWISE + the normally compiled op as fallback. After the
    // short-circuit ops (never fusable); a matched node has an array operand so
    // it can't constant-fold, so checking here vs. below is equivalent.
    if (keel::i32 r = tryCompileFused(node); r >= 0) return keel::as<keel::u16>(r);

    // Constant folding: both operands are double number literals → compute at compile time
    if (node->children[0]->type == NodeType::NUMBER_LITERAL
        && node->children[1]->type == NodeType::NUMBER_LITERAL
        && !node->children[0]->isIntLiteral
        && !node->children[1]->isIntLiteral) {
        keel::f64 lv = node->children[0]->numValue;
        keel::f64 rv = node->children[1]->numValue;
        keel::f64 result;
        bool folded = true;
        if (op == "+")       result = lv + rv;
        else if (op == "-")  result = lv - rv;
        else if (op == "*")  result = lv * rv;
        else if (op == "/")  result = lv / rv;
        // negative base ^ non-integer exp is complex in the reference engine — don't
        // constant-fold to a real NaN; let it run through power() at runtime.
        else if (op == "^")  { if (lv < 0.0 && rv != keel::floor(rv)) folded = false; else result = keel::pow(lv, rv); }
        else if (op == ".*") result = lv * rv;
        else if (op == "./") result = lv / rv;
        else if (op == ".^") { if (lv < 0.0 && rv != keel::floor(rv)) folded = false; else result = keel::pow(lv, rv); }
        else folded = false;
        if (folded) {
            keel::i32 idx = addConstant(result);
            if (const keel::u16 *pr = pinnedConstRegs_.get(idx)) {
                scalarRegs_.set(*pr);
                return *pr;
            }
            if (const keel::u16 *cr = constRegCache_.get(idx)) {
                scalarRegs_.set(*cr);
                return *cr;
            }
            keel::u16 dst = tempReg();
            emitAD(OpCode::LOAD_CONST, dst, idx);
            constRegCache_.put(idx, dst);
            scalarRegs_.set(dst);
            return dst;
        }
    }

    // ── Left-assoc chain spine ────────────────────────────────────
    // `((a+b)+c)+d` recursed one compileBinaryOp level per term; a
    // ~1000-term chain overflows Debug stacks before StackGuard can
    // fire (Release frames happen to fit). Compile the spine
    // iteratively: collect the levels down to the base, then fold
    // upward — the temp-allocation order is identical to the recursive
    // post-order, so codegen is unchanged. Per-level pre-passes:
    // const-fold can't match (a spine level's left is a BINARY_OP, not
    // a literal); fusion idioms need a product-shaped left operand,
    // never a +/- chain, so skipping the per-level fusion check costs
    // nothing today (and fusion is an optimization, never semantics);
    // MULADD fires per level with the accumulated left.
    // (bugs/closed/core/debug-compiler-overflow-crash.md)
    auto unwrapMulTrans = [&](const ASTNode *sub, keel::u8 &outTr) -> const ASTNode * {
        outTr = 0u;
        if (sub && sub->type == NodeType::UNARY_OP && sub->children.size() == 1
            && sub->children[0] && !fusedOperandRegs_.contains(sub)) {
            if (sub->strValue == ".'") {
                outTr = 1u;
                return sub->children[0].get();
            }
            if (sub->strValue == "'") {
                outTr = 2u;
                return sub->children[0].get();
            }
        }
        return sub;
    };

    if (node->children[0]->type == NodeType::BINARY_OP) {
        keel::Array<const ASTNode *> levels;
        const ASTNode *n = node;
        while (n->type == NodeType::BINARY_OP && n->children.size() == 2
               && n->strValue != "&&" && n->strValue != "||"
               && (n == node || !fusedOperandRegs_.contains(n))) {
            levels.push_back(n);
            n = n->children[0].get();
        }
        keel::u8 pendingTransA = 0u;
        const ASTNode *leafNode = (!levels.empty() && levels.back()->strValue == "*")
            ? unwrapMulTrans(n, pendingTransA)
            : n;
        keel::u16 acc = compileNode(leafNode);
        for (keel::usize li = levels.size(); li > 0; --li) {
            const ASTNode *lv = levels[li - 1];
            const keel::String &lOp = lv->strValue;
            const ASTNode *rhs = lv->children[1].get();
            const keel::u8 curTransA = pendingTransA;
            pendingTransA = 0u;
            if ((lOp == "*" || lOp == ".*") && li >= 2) {
                const ASTNode *nextLv = levels[li - 2];
                const ASTNode *nextRhs = nextLv->children[1].get();
                const bool nextRhsIsProd = nextRhs->type == NodeType::BINARY_OP
                                           && (nextRhs->strValue == "*" || nextRhs->strValue == ".*");
                if (nextLv->strValue == "+" && !nextRhsIsProd) {
                    keel::u8 transB = 0u;
                    const ASTNode *rhsMul = (lOp == "*") ? unwrapMulTrans(rhs, transB) : rhs;
                    keel::u16 mulB = compileNode(rhsMul);
                    keel::u16 addend = compileNode(nextRhs);
                    keel::u16 dst = tempReg();
                    OpCode fop = (lOp == ".*") ? OpCode::EMULADD : OpCode::MULADD;
                    const keel::i32 trFlags = (lOp == "*") ? keel::as<keel::i32>(curTransA | (transB << 2u)) : 0;
                    emit(Instruction::make_abcde(fop, dst, addend, acc, trFlags, mulB));
                    if (trFlags == 0 && scalarRegs_.test(addend) && scalarRegs_.test(acc) && scalarRegs_.test(mulB))
                        scalarRegs_.set(dst);
                    acc = dst;
                    --li;
                    continue;
                }
            }
            if ((lOp == "+" || lOp == "-") && rhs->type == NodeType::BINARY_OP
                && (rhs->strValue == "*" || rhs->strValue == ".*")
                && !fusedOperandRegs_.contains(rhs)) {
                acc = emitFusedMulAdd(lOp == "+", rhs, acc);
                continue;
            }
            if (lOp == "*") {
                keel::u8 transB = 0u;
                const ASTNode *rhsUnwrapped = unwrapMulTrans(rhs, transB);
                keel::u16 right = compileNode(rhsUnwrapped);
                if (curTransA != 0u || transB != 0u) {
                    keel::u16 dst = tempReg();
                    emit(Instruction::make_abcde(OpCode::MUL, dst, acc, right, 0,
                                                 keel::as<keel::u16>(curTransA | (transB << 2u))));
                    acc = dst;
                    continue;
                }
                acc = emitPlainBinary(lOp, acc, right);
                continue;
            }
            keel::u16 right = compileNode(rhs);
            acc = emitPlainBinary(lOp, acc, right);
        }
        return acc;
    }

    // Fused multiply-add/sub (loop opt #2): `acc ± a*b` (the rhs is a product)
    // → one MULADD/MULSUB opcode instead of MUL into a temp + ADD/SUB. Collapses
    // MAC chains (filters / polynomials / dot products). The VM keeps a two-step
    // double evaluation, so the result is bit-identical to the unfused form;
    // non-scalar operands fall back to the matching product + sum/diff. Runs
    // after const-fold + vector fusion (tryCompileFused), so those win first.
    if (op == "+" || op == "-") {
        const ASTNode *rhs = node->children[1].get();
        if (rhs->type == NodeType::BINARY_OP
            && (rhs->strValue == "*" || rhs->strValue == ".*")
            && !fusedOperandRegs_.contains(rhs))
            return emitFusedMulAdd(op == "+", rhs, compileNode(node->children[0].get()));
        if (op == "+") {
            const ASTNode *lhsChild = node->children[0].get();
            if (lhsChild->type == NodeType::BINARY_OP
                && (lhsChild->strValue == "*" || lhsChild->strValue == ".*")
                && !fusedOperandRegs_.contains(lhsChild)) {
                // Preserve strict left-to-right operand evaluation order: mulA, mulB, then acc.
                const bool ewise = (lhsChild->strValue == ".*");
                keel::u8 transA = 0u, transB = 0u;
                const ASTNode *aNode = ewise ? lhsChild->children[0].get()
                                             : unwrapMulTrans(lhsChild->children[0].get(), transA);
                const ASTNode *bNode = ewise ? lhsChild->children[1].get()
                                             : unwrapMulTrans(lhsChild->children[1].get(), transB);
                keel::u16 mulA = compileNode(aNode);
                keel::u16 mulB = compileNode(bNode);
                keel::u16 acc  = compileNode(rhs);
                keel::u16 dst  = tempReg();
                OpCode fop = ewise ? OpCode::EMULADD : OpCode::MULADD;
                const keel::i32 trFlags = ewise ? 0 : keel::as<keel::i32>(transA | (transB << 2u));
                emit(Instruction::make_abcde(fop, dst, acc, mulA, trFlags, mulB));
                if (trFlags == 0 && scalarRegs_.test(acc) && scalarRegs_.test(mulA) && scalarRegs_.test(mulB))
                    scalarRegs_.set(dst);
                return dst;
            }
        }
    }

    if (op == "*") {
        keel::u8 transA = 0u, transB = 0u;
        const ASTNode *lhsUnwrapped = unwrapMulTrans(node->children[0].get(), transA);
        const ASTNode *rhsUnwrapped = unwrapMulTrans(node->children[1].get(), transB);
        if (transA != 0u || transB != 0u) {
            keel::u16 left = compileNode(lhsUnwrapped);
            keel::u16 right = compileNode(rhsUnwrapped);
            keel::u16 dst = tempReg();
            emit(Instruction::make_abcde(OpCode::MUL, dst, left, right, 0,
                                         keel::as<keel::u16>(transA | (transB << 2u))));
            return dst;
        }
    }

    keel::u16 left = compileNode(node->children[0].get());
    keel::u16 right = compileNode(node->children[1].get());
    return emitPlainBinary(op, left, right);
}

// Fused multiply-add/sub helper: `acc ± a*b` where `rhs` is the product
// node — compiles its operands and emits one MULADD/MULSUB opcode.
keel::u16 Compiler::emitFusedMulAdd(bool isPlus, const ASTNode *rhs, keel::u16 acc)
{
    const bool ewise = (rhs->strValue == ".*");
    keel::u8 transA = 0u, transB = 0u;
    auto unwrapSub = [&](const ASTNode *sub, keel::u8 &outTr) -> const ASTNode * {
        outTr = 0u;
        if (!ewise && sub && sub->type == NodeType::UNARY_OP && sub->children.size() == 1
            && sub->children[0] && !fusedOperandRegs_.contains(sub)) {
            if (sub->strValue == ".'") { outTr = 1u; return sub->children[0].get(); }
            if (sub->strValue == "'")  { outTr = 2u; return sub->children[0].get(); }
        }
        return sub;
    };
    const ASTNode *aNode = unwrapSub(rhs->children[0].get(), transA);
    const ASTNode *bNode = unwrapSub(rhs->children[1].get(), transB);
    keel::u16 mulA = compileNode(aNode);
    keel::u16 mulB = compileNode(bNode);
    keel::u16 dst  = tempReg();
    OpCode fop = isPlus ? (ewise ? OpCode::EMULADD : OpCode::MULADD)
                        : (ewise ? OpCode::EMULSUB : OpCode::MULSUB);
    const keel::i32 trFlags = ewise ? 0 : keel::as<keel::i32>(transA | (transB << 2u));
    emit(Instruction::make_abcde(fop, dst, acc, mulA, trFlags, mulB));
    if (trFlags == 0 && scalarRegs_.test(acc) && scalarRegs_.test(mulA) && scalarRegs_.test(mulB))
        scalarRegs_.set(dst);
    return dst;
}

// The plain (unfused, unfolded) binary-op tail: opcode selection over
// already-compiled operand registers, emit, scalar-result tracking.
keel::u16 Compiler::emitPlainBinary(keel::StringRef op, keel::u16 left, keel::u16 right)
{
    keel::u16 dst = tempReg();
    bool bothScalar = scalarRegs_.test(left) && scalarRegs_.test(right);

    OpCode opcode;
    if (op == "+")
        opcode = bothScalar ? OpCode::ADD_SS : OpCode::ADD;
    else if (op == "-")
        opcode = bothScalar ? OpCode::SUB_SS : OpCode::SUB;
    else if (op == "*")
        opcode = bothScalar ? OpCode::MUL_SS : OpCode::MUL;
    else if (op == "/")
        opcode = bothScalar ? OpCode::RDIV_SS : OpCode::RDIV;
    else if (op == "\\")
        opcode = OpCode::LDIV;
    else if (op == "^")
        opcode = bothScalar ? OpCode::POW_SS : OpCode::POW;
    else if (op == ".*")
        opcode = bothScalar ? OpCode::MUL_SS : OpCode::EMUL;
    else if (op == "./")
        opcode = bothScalar ? OpCode::RDIV_SS : OpCode::ERDIV;
    else if (op == ".\\")
        opcode = OpCode::ELDIV;
    else if (op == ".^")
        opcode = bothScalar ? OpCode::POW_SS : OpCode::EPOW;
    else if (op == "==")
        opcode = OpCode::EQ;
    else if (op == "~=")
        opcode = OpCode::NE;
    else if (op == "<")
        opcode = OpCode::LT;
    else if (op == ">")
        opcode = OpCode::GT;
    else if (op == "<=")
        opcode = OpCode::LE;
    else if (op == ">=")
        opcode = OpCode::GE;
    else if (op == "&")
        opcode = OpCode::AND;
    else if (op == "|")
        opcode = OpCode::OR;
    else
        throw numkit::Error(
            keel::format("Compiler: unsupported binary operator '{}'", op).c_str());

    emitABC(opcode, dst, left, right);
    // Scalar-specialized ops produce scalar results
    if (bothScalar && (opcode == OpCode::ADD_SS || opcode == OpCode::SUB_SS
                       || opcode == OpCode::MUL_SS || opcode == OpCode::RDIV_SS
                       || opcode == OpCode::POW_SS))
        scalarRegs_.set(dst);
    return dst;
}

keel::u16 Compiler::compileUnaryOp(const ASTNode *node)
{
    const keel::String &op = node->strValue;

    // Constant folding: -<number> → load negated constant directly
    if (op == "-" && node->children[0]->type == NodeType::NUMBER_LITERAL
        && !node->children[0]->isIntLiteral) {
        keel::i32 idx = addConstant(-node->children[0]->numValue);
        if (const keel::u16 *cr = constRegCache_.get(idx)) {
            scalarRegs_.set(*cr);
            return *cr;
        }
        keel::u16 dst = tempReg();
        emitAD(OpCode::LOAD_CONST, dst, idx);
        constRegCache_.put(idx, dst);
        scalarRegs_.set(dst);
        return dst;
    }

    // Paired-transpose JIT fast-path: `(f(args...)).'` / `(f(args...))'` where >= 1
    // argument is `X.'` / `X'`. Evaluates untransposed arguments once, attempts zero-
    // transpose unit-stride native JIT dispatch (`CALL_TRANSPOSED_TRY`), and falls
    // back seamlessly to in-place `TRANSPOSE + CALL + TRANSPOSE` when declined.
    if ((op == ".'" || op == "'") && !mayInjectVars_ && !node->children.empty()
        && node->children[0] && node->children[0]->type == NodeType::CALL) {
        const ASTNode *callNode = node->children[0].get();
        if (callNode->children.size() >= 2 && callNode->children.size() <= 16
            && callNode->children[0] && callNode->children[0]->type == NodeType::IDENTIFIER) {
            const keel::String &fn = callNode->children[0]->strValue;
            const keel::usize nargs = callNode->children.size() - 1;
            const bool calleeIsVar =
                varRegisters_.contains(fn) || upvalueRegs_.contains(fn)
                || nestedFuncInfo_.contains(fn)
                || (isTopLevel_ && !engine_.isReservedName(fn)
                    && engine_.getVariable(fn) != nullptr);
            const keel::StringRef fileSub = calleeIsVar ? keel::StringRef{} : resolveFileSubfunc(fn);
            const bool specialCmd =
                (fn == "who" || fn == "whos" || fn == "clear" || fn == "eval"
                 || fn == "evalin" || fn == "assignin" || fn == "load");
            const bool isFastBuiltin =
                fileSub.empty() && resolveBuiltinId(fn, nargs) != FastBuiltinId::None;
            if (!calleeIsVar && !specialCmd && !isFastBuiltin) {
                bool argsOk = true;
                keel::u16 transMask = 0;
                keel::u16 ctransMask = 0;
                keel::usize numTransposed = 0;
                for (keel::usize k = 0; k < nargs; ++k) {
                    const ASTNode *arg = callNode->children[k + 1].get();
                    if (!arg || arg->type == NodeType::CELL_INDEX || refsTopLevelEnd(arg)) {
                        argsOk = false;
                        break;
                    }
                    if (arg->type == NodeType::UNARY_OP && arg->children.size() == 1
                        && arg->children[0]
                        && (arg->strValue == ".'" || arg->strValue == "'")) {
                        transMask |= keel::as<keel::u16>(1u << k);
                        if (arg->strValue == "'")
                            ctransMask |= keel::as<keel::u16>(1u << k);
                        ++numTransposed;
                    }
                }
                if (argsOk && numTransposed >= 1) {
                    keel::Array<keel::u16> argRegs;
                    argRegs.reserve(nargs);
                    for (keel::usize k = 0; k < nargs; ++k) {
                        const ASTNode *arg = callNode->children[k + 1].get();
                        if ((transMask & keel::as<keel::u16>(1u << k)) != 0)
                            argRegs.push_back(compileNode(arg->children[0].get()));
                        else
                            argRegs.push_back(compileNode(arg));
                    }
                    const keel::u16 argBase = nextReg_;
                    for (keel::usize k = 0; k < nargs; ++k) {
                        const keel::u16 slot = tempReg();
                        if (argRegs[k] != slot)
                            emitAB(OpCode::MOVE, slot, argRegs[k]);
                    }
                    const keel::u16 dst = tempReg();
                    const keel::StringRef callTarget = fileSub.empty() ? fn.as_ref() : fileSub;
                    const keel::String    taggedName = keel::format("{}#T", callTarget);
                    const keel::i32 taggedIdx = addStringConstant(taggedName);
                    const keel::i32 funcIdx   = addStringConstant(callTarget);
                    emit(Instruction::make_abcdef(
                        OpCode::CALL_TRANSPOSED_TRY, dst, argBase,
                        keel::as<keel::u16>(nargs), taggedIdx, transMask,
                        keel::as<keel::u16>(numTransposed + 2)));
                    for (keel::usize k = 0; k < nargs; ++k) {
                        if ((transMask & keel::as<keel::u16>(1u << k)) != 0) {
                            const keel::u16 rSlot = keel::as<keel::u16>(argBase + k);
                            emitAB((ctransMask & keel::as<keel::u16>(1u << k))
                                       ? OpCode::CTRANSPOSE
                                       : OpCode::TRANSPOSE,
                                   rSlot, rSlot);
                        }
                    }
                    const keel::usize callIdx = chunk_.code.size();
                    emit(Instruction::make_abcde(
                        OpCode::CALL, dst, argBase, keel::as<keel::u16>(nargs), funcIdx, 1));
                    recordCallArgNames(callNode, callIdx);
                    emitAB(op == "'" ? OpCode::CTRANSPOSE : OpCode::TRANSPOSE, dst, dst);
                    return dst;
                }
            }
        }
    }

    keel::u16 src = compileNode(node->children[0].get());
    keel::u16 dst = tempReg();

    if (op == "-") {
        if (scalarRegs_.test(src)) {
            emitAB(OpCode::NEG_S, dst, src);
            scalarRegs_.set(dst);
        } else {
            emitAB(OpCode::NEG, dst, src);
        }
    } else if (op == "+")
        emitAB(OpCode::UPLUS, dst, src);
    else if (op == "~")
        emitAB(OpCode::NOT, dst, src);
    else if (op == "'")
        emitAB(OpCode::CTRANSPOSE, dst, src);
    else if (op == ".'")
        emitAB(OpCode::TRANSPOSE, dst, src);
    else
        throw numkit::Error(
            keel::format("Compiler: unsupported unary operator '{}'", op).c_str());

    return dst;
}

} // namespace numkit
