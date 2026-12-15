// src/compiler/compiler_fast_builtins.cpp
// Fast builtin resolution, element-wise fusion, paired permute, and command calls.
#include <keel/core.h>
#include <keel/number.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/stack_guard.hpp"
#include "vm/vm.hpp"
#include <numkit/core/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

// ============================================================
// Builtin ID resolution (compile-time)
// ============================================================

FastBuiltinId Compiler::resolveBuiltinId(keel::StringRef name, keel::usize nargs)
{
    if (nargs == 1) {
        if (name == "abs")   return FastBuiltinId::Abs;
        if (name == "floor") return FastBuiltinId::Floor;
        if (name == "ceil")  return FastBuiltinId::Ceil;
        if (name == "round") return FastBuiltinId::Round;
        if (name == "fix")   return FastBuiltinId::Fix;
        if (name == "sqrt")  return FastBuiltinId::Sqrt;
        if (name == "exp")   return FastBuiltinId::Exp;
        if (name == "log")   return FastBuiltinId::Log;
        if (name == "log2")  return FastBuiltinId::Log2;
        if (name == "log10") return FastBuiltinId::Log10;
        if (name == "sin")   return FastBuiltinId::Sin;
        if (name == "cos")   return FastBuiltinId::Cos;
        if (name == "tan")   return FastBuiltinId::Tan;
        if (name == "sign")  return FastBuiltinId::Sign;
        if (name == "isnan") return FastBuiltinId::IsNan;
        if (name == "isinf") return FastBuiltinId::IsInf;
    }
    if (nargs == 2) {
        if (name == "mod")   return FastBuiltinId::Mod;
        if (name == "rem")   return FastBuiltinId::Rem;
        if (name == "max")   return FastBuiltinId::Max;
        if (name == "min")   return FastBuiltinId::Min;
        if (name == "pow")   return FastBuiltinId::Pow;
        if (name == "atan2") return FastBuiltinId::Atan2;
    }
    return FastBuiltinId::None;
}

keel::u16 Compiler::compileFused(const ASTNode *node, keel::i32 ruleId,
                               keel::ArrayRef<const ASTNode *> operands)
{
    // 1. Compile the operand sub-exprs into a contiguous register block
    //    (same shape as call args) so the VM can read R[base..base+n).
    keel::Array<keel::u16> opRegs;
    opRegs.reserve(operands.size());
    for (const ASTNode *op : operands)
        opRegs.push_back(compileNode(op));
    const keel::u16 opBase = keel::as<keel::u16>(nextReg_);
    for (keel::u16 r : opRegs) {
        keel::u16 slot = tempReg();
        if (r != slot) emitAB(OpCode::MOVE, slot, r);
    }
    // 2. FUSE_EWISE with placeholder dst (a) and skip (e) — patched in step 4.
    emit(Instruction::make_abcde(OpCode::FUSE_EWISE, /*dst*/ 0, opBase,
                                 keel::as<keel::u16>(operands.size()),
                                 ruleId, /*skip*/ 0));
    const keel::usize fusePos = chunk_.code.size() - 1;
    const keel::usize spanStart = chunk_.code.size();
    // 3. Fallback = the normally compiled idiom (exact per-op semantics). The
    //    flag stops the nested compileCall from re-attempting fusion; reset is
    //    exception-safe (compileNode may throw RegisterExhaustionError).
    keel::u16 fbDst;
    {
        auto savedConstCache = constRegCache_.clone();
        RegBitset savedScalars{scalarRegs_.words.clone()};
        struct Guard {
            bool &f;
            keel::HashMap<const ASTNode *, keel::u16> &opMap;
            keel::HashMap<const ASTNode *, keel::u16> savedOpMap;
            Guard(bool &x, keel::HashMap<const ASTNode *, keel::u16> &m)
                : f(x), opMap(m), savedOpMap(m.clone())
            {
                f = true;
            }
            ~Guard()
            {
                f = false;
                opMap = keel::move(savedOpMap);
            }
        } guard(inFusionFallback_, fusedOperandRegs_);
        fusedOperandRegs_.clear();
        for (keel::usize i = 0; i < operands.size(); ++i)
            fusedOperandRegs_.put(operands[i], keel::as<keel::u16>(opBase + i));
        // Fall back to the node's OWN normal compile (the guard stops it from
        // re-attempting fusion, and fusedOperandRegs_ reuses the pre-evaluated
        // operand registers so side-effecting operands never evaluate twice).
        switch (node->type) {
            case NodeType::BINARY_OP: fbDst = compileBinaryOp(node); break;
            case NodeType::UNARY_OP:  fbDst = compileUnaryOp(node);  break;
            default:                  fbDst = compileCall(node);     break;
        }
        constRegCache_ = keel::move(savedConstCache);
        scalarRegs_ = keel::move(savedScalars);
    }
    // 4. Both paths write fbDst; on success FUSE_EWISE skips the fallback span.
    const keel::usize span = chunk_.code.size() - spanStart;
    if (span > 65534) {
        chunk_.code[fusePos] = Instruction::make_abc(OpCode::MOVE, fbDst, fbDst, 0);
        return fbDst;
    }
    chunk_.code[fusePos].a = fbDst;
    chunk_.code[fusePos].e = keel::as<keel::u16>(span);
    // Both paths write fbDst — FUSE_EWISE on success (then skips the span),
    // the fallback's last op on decline. Funnel through one explicit MOVE
    // (placed AFTER the skipped span, so it runs on both paths) into a fresh
    // result register. Without this, an enclosing assignment's MOVE-elimination
    // keys off the fallback's last instruction and never receives the
    // FUSE-success write, so the target variable is left unset.
    const keel::u16 res = tempReg();
    emitAB(OpCode::MOVE, res, fbDst);
    return res;
}

bool Compiler::isFusionKnownIdent(const keel::String &name) const
{
    if (varRegisters_.contains(name) || upvalueRegs_.contains(name)
        || engine_.isReservedName(name))
        return true;
    if (isTopLevel_ && engine_.getVariable(name) != nullptr)
        return true;
    return false;
}

bool Compiler::isFusionPureSubtree(const ASTNode *op, keel::i32 depth) const
{
    if (!op || depth > 12)
        return depth <= 12;
    while (op && (op->type == NodeType::UNARY_OP || op->type == NodeType::FIELD_ACCESS)
           && !op->children.empty()) {
        op = op->children[0].get();
    }
    if (!op)
        return true;
    if (op->type == NodeType::IDENTIFIER)
        return isFusionKnownIdent(op->strValue);
    if (op->type == NodeType::MATRIX_LITERAL)
        return op->children.empty();
    if (op->type == NodeType::COLON_EXPR) {
        for (const auto &ch : op->children)
            if (!isFusionPureSubtree(ch.get(), depth + 1))
                return false;
        return true;
    }
    if (op->type == NodeType::BINARY_OP && op->children.size() == 2)
        return isFusionPureSubtree(op->children[0].get(), depth + 1)
            && isFusionPureSubtree(op->children[1].get(), depth + 1);
    if (op->type == NodeType::INDEX && !op->children.empty()) {
        const ASTNode *head = op->children[0].get();
        if (!head || head->type != NodeType::IDENTIFIER)
            return false;
        if (!varRegisters_.contains(head->strValue) && !upvalueRegs_.contains(head->strValue))
            return false;
        for (keel::usize k = 1; k < op->children.size(); ++k)
            if (!isFusionPureSubtree(op->children[k].get(), depth + 1))
                return false;
        return true;
    }
    if (op->type == NodeType::CALL && !op->children.empty()) {
        const ASTNode *head = op->children[0].get();
        if (op->children.size() == 2 && op->children[1]->type == NodeType::COLON_EXPR &&
            op->children[1]->children.empty())
            return isFusionPureSubtree(head, depth + 1);
        if (!head || head->type != NodeType::IDENTIFIER)
            return false;
        if (varRegisters_.contains(head->strValue) || upvalueRegs_.contains(head->strValue)) {
            for (keel::usize k = 1; k < op->children.size(); ++k)
                if (!isFusionPureSubtree(op->children[k].get(), depth + 1))
                    return false;
            return true;
        }
        if (isFusionKnownIdent(head->strValue) || !engine_.hasCallableName(head->strValue))
            return false;
        for (keel::usize k = 1; k < op->children.size(); ++k)
            if (!isFusionPureSubtree(op->children[k].get(), depth + 1))
                return false;
        return true;
    }
    return true;
}

keel::i32 Compiler::tryCompileFused(const ASTNode *node)
{
    if (inFusionFallback_ || !engine_.fusionEnabled() || nextReg_ >= 65000)
        return -1;
    // Guard variable-indexed CALL nodes (`x(x >= c)`): if `node` is `CALL(ident, ...)`
    // where `ident` is a known variable (not a builtin), ensure top-level workspace
    // variables do not hijack a same-named builtin function unless `ident` is a local/
    // upvalue register or no function with that name exists.
    if (node->type == NodeType::CALL && !node->children.empty()
        && node->children[0] && node->children[0]->type == NodeType::IDENTIFIER) {
        const keel::String &nm = node->children[0]->strValue;
        if (isFusionKnownIdent(nm) && !varRegisters_.contains(nm) && !upvalueRegs_.contains(nm)
            && (engine_.isKnownLeafName(nm) || engine_.hasFunction(nm))) {
            return -1;
        }
    }
    const auto &rules = engine_.fusionRules();
    for (keel::usize ri = 0; ri < rules.size(); ++ri) {
        auto operands = rules[ri].match(node);
        if (!operands)
            continue;
        bool allPure = true;
        for (const ASTNode *op : *operands) {
            if (!isFusionPureSubtree(op, 0)) {
                allPure = false;
                break;
            }
        }
        if (!allPure)
            return -1;
        return compileFused(node, keel::as<keel::i32>(ri), operands->as_ref());
    }
    if (auto tm = engine_.tryMatchTreeFusion(node)) {
        if (tm->planId >= 0 && tm->operands.size() <= 32u) {
            bool allPure = true;
            for (const ASTNode *op : tm->operands) {
                if (!isFusionPureSubtree(op, 0)) {
                    allPure = false;
                    break;
                }
            }
            if (allPure)
                return compileFused(node, -(tm->planId + 1), tm->operands.as_ref());
        }
    }
    return -1;
}

bool Compiler::tryCompileCoalescedFused(const ASTNode *foldedRhs,
                                        const ASTNode *const *stmts,
                                        keel::usize numStmts,
                                        const keel::String &dstVar,
                                        keel::ArrayRef<keel::StringRef> elimVars)
{
    if (inFusionFallback_ || !engine_.fusionEnabled() || nextReg_ >= 65000
        || numStmts < 2u || !stmts[numStmts - 1]->suppressOutput
        || upvalueRegs_.contains(dstVar))
        return false;
    auto tm = engine_.tryMatchTreeFusion(foldedRhs);
    if (!tm || tm->planId < 0 || tm->operands.size() > 32u)
        return false;
    for (const ASTNode *op : tm->operands) {
        if (!isFusionPureSubtree(op, 0))
            return false;
    }

    const keel::usize preStart = chunk_.code.size();
    const SourceLoc firstLoc{
        stmts[0]->line > 0 ? keel::as<keel::u16>(stmts[0]->line) : currentLoc_.line,
        stmts[0]->col > 0 ? keel::as<keel::u16>(stmts[0]->col) : currentLoc_.col};
    currentLoc_ = firstLoc;

    keel::Array<keel::u16> opRegs;
    opRegs.reserve(tm->operands.size());
    for (const ASTNode *op : tm->operands)
        opRegs.push_back(compileNode(op));
    const keel::u16 opBase = keel::as<keel::u16>(nextReg_);
    for (keel::u16 r : opRegs) {
        const keel::u16 slot = tempReg();
        if (r != slot) emitAB(OpCode::MOVE, slot, r);
    }

    markAssigned(dstVar);
    const keel::u16 dstReg = varRegLookup(dstVar);
    const keel::usize fusePos = chunk_.code.size();
    emit(Instruction::make_abcde(OpCode::FUSE_EWISE, dstReg, opBase,
                                 keel::as<keel::u16>(tm->operands.size()),
                                 -(tm->planId + 1), /*skip*/ 0));
    if (!mayClear_)
        definedRegs_.set(dstReg);
    emitUpvalStoreIfShared(dstVar, dstReg);

    for (keel::usize k = preStart; k <= fusePos && k < chunk_.sourceMap.size(); ++k)
        chunk_.sourceMap[k] = firstLoc;

    const keel::usize spanStart = chunk_.code.size();
    const keel::i32 fbEntry = nextReg_;
    {
        auto savedConstCache = constRegCache_.clone();
        RegBitset savedScalars{scalarRegs_.words.clone()};
        struct FlagGuard {
            bool &f;
            explicit FlagGuard(bool &x) : f(x) { f = true; }
            ~FlagGuard() { f = false; }
        } guard(inFusionFallback_);
        for (keel::usize s = 0u; s < numStmts; ++s) {
            compileNode(stmts[s]);
            const keel::i32 floor = (fbEntry > maxVarReg_) ? fbEntry : maxVarReg_;
            if (nextReg_ > floor) {
                nextReg_ = floor;
                constRegCache_.clear();
                scalarRegs_.reset();
            }
        }
        constRegCache_ = keel::move(savedConstCache);
        scalarRegs_ = keel::move(savedScalars);
    }

    const keel::usize span = chunk_.code.size() - spanStart;
    if (span > 65534) {
        chunk_.code[fusePos] = Instruction::make_abc(OpCode::NOP, 0, 0, 0);
    } else {
        chunk_.code[fusePos].e = keel::as<keel::u16>(span);
    }
    scalarRegs_.reset(dstReg);
    for (keel::StringRef ev : elimVars) {
        if (const keel::u16 *er = varRegisters_.get(ev)) {
            scalarRegs_.reset(*er);
            definedRegs_.reset(*er);
        }
    }
    return true;
}

// Paired N-D permute/ipermute elimination (`ipermute(f(permute(V, p), ...), p)` or
// `permute(f(permute(V, p1), ...), p2)` where `p2 == inv(p1)`): emits optimistic
// `CALL_TRANSPOSED_TRY` with `#P<digits>` so Tier-2 JIT executes `f` directly along
// physical axis `p1(1)` with unit-stride AVX2 strips and zero permute allocations,
// falling back seamlessly to exact `permute -> CALL -> ipermute` otherwise.
keel::i32 Compiler::tryCompilePairedPermuteCall(const ASTNode *node, keel::u16 callNargout)
{
    if (callNargout <= 1 && !inFusionFallback_ && node->children.size() == 3
        && node->children[0]->type == NodeType::IDENTIFIER
        && (node->children[0]->strValue == "ipermute" || node->children[0]->strValue == "permute")) {
        const keel::String &outerFn = node->children[0]->strValue;
        auto isShadowedVar = [&](keel::StringRef nm) -> bool {
            return varRegisters_.contains(nm) || upvalueRegs_.contains(nm)
                   || nestedFuncInfo_.contains(nm)
                   || (isTopLevel_ && !engine_.isReservedName(nm)
                       && engine_.getVariable(nm) != nullptr);
        };
        const ASTNode *innerCall = node->children[1].get();
        keel::SmallArray<keel::usize, 8> pOut;
        if (!isShadowedVar(outerFn) && !isShadowedVar("permute")
            && innerCall && innerCall->type == NodeType::CALL
            && innerCall->children.size() >= 2 && innerCall->children.size() <= 16
            && innerCall->children[0] && innerCall->children[0]->type == NodeType::IDENTIFIER
            && !refsTopLevelEnd(node->children[2].get())
            && extractPermVec(node->children[2].get(), pOut)) {
            const keel::String   &fn      = innerCall->children[0]->strValue;
            const keel::usize     nargs   = innerCall->children.size() - 1u;
            const bool            fnIsVar = isShadowedVar(fn);
            const keel::StringRef fileSub = fnIsVar ? keel::StringRef{} : resolveFileSubfunc(fn);
            const bool specialCmd =
                (fn == "who" || fn == "whos" || fn == "clear" || fn == "eval"
                 || fn == "evalin" || fn == "assignin" || fn == "load");
            const bool isFastBuiltin =
                fileSub.empty() && resolveBuiltinId(fn, nargs) != FastBuiltinId::None;
            if (!fnIsVar && !specialCmd && !isFastBuiltin) {
                bool argsOk = true;
                keel::u16 permMask = 0u;
                keel::usize numPermuted = 0u;
                keel::SmallArray<keel::usize, 8> pInCommon;
                const ASTNode *firstInPermNode = nullptr;
                for (keel::usize k = 0u; k < nargs; ++k) {
                    const ASTNode *arg = innerCall->children[k + 1u].get();
                    if (!arg || arg->type == NodeType::CELL_INDEX || refsTopLevelEnd(arg)) {
                        argsOk = false;
                        break;
                    }
                    if (arg->type == NodeType::CALL && arg->children.size() == 3
                        && arg->children[0] && arg->children[0]->type == NodeType::IDENTIFIER
                        && arg->children[0]->strValue == "permute"
                        && !refsTopLevelEnd(arg->children[1].get())
                        && !refsTopLevelEnd(arg->children[2].get())) {
                        keel::SmallArray<keel::usize, 8> pIn;
                        if (extractPermVec(arg->children[2].get(), pIn) && pIn.size() == pOut.size()) {
                            bool cancels = true;
                            if (outerFn == "ipermute") {
                                for (keel::usize i = 0u; i < pIn.size(); ++i)
                                    if (pIn[i] != pOut[i]) cancels = false;
                            } else {
                                for (keel::usize i = 0u; i < pIn.size(); ++i)
                                    if (pIn[pOut[i] - 1u] != i + 1u) cancels = false;
                            }
                            if (cancels) {
                                if (pInCommon.empty()) {
                                    pInCommon       = keel::move(pIn);
                                    firstInPermNode = arg->children[2].get();
                                } else {
                                    for (keel::usize i = 0u; i < pIn.size(); ++i)
                                        if (pIn[i] != pInCommon[i]) cancels = false;
                                }
                                if (cancels) {
                                    permMask |= keel::as<keel::u16>(1u << k);
                                    ++numPermuted;
                                }
                            }
                        }
                    }
                }
                if (argsOk && numPermuted >= 1u && firstInPermNode != nullptr) {
                    keel::Array<keel::u16> argRegs;
                    argRegs.reserve(nargs);
                    for (keel::usize k = 0u; k < nargs; ++k) {
                        const ASTNode *arg = innerCall->children[k + 1u].get();
                        if ((permMask & keel::as<keel::u16>(1u << k)) != 0u)
                            argRegs.push_back(compileNode(arg->children[1].get()));
                        else
                            argRegs.push_back(compileNode(arg));
                    }
                    const keel::u16 argBase = keel::as<keel::u16>(nextReg_);
                    for (keel::usize k = 0u; k < nargs; ++k) {
                        const keel::u16 slot = tempReg();
                        if (argRegs[k] != slot)
                            emitAB(OpCode::MOVE, slot, argRegs[k]);
                    }
                    const keel::u16 dst = tempReg();
                    keel::String permDigits;
                    for (keel::usize ax : pInCommon)
                        permDigits.push_back(keel::as<char>('0' + ax));
                    const keel::StringRef callTarget = fileSub.empty() ? fn.as_ref() : fileSub;
                    const keel::String    taggedName = keel::format("{}#P{}", callTarget, permDigits);
                    const keel::i32 taggedIdx  = addStringConstant(taggedName);
                    const keel::i32 funcIdx    = addStringConstant(callTarget);
                    const keel::i32 permFnIdx  = addStringConstant("permute");
                    const keel::i32 outerFnIdx = addStringConstant(outerFn);

                    const keel::usize tryPos = currentPos();
                    emit(Instruction::make_abcdef(
                        OpCode::CALL_TRANSPOSED_TRY, dst, argBase,
                        keel::as<keel::u16>(nargs), taggedIdx, permMask, 0));

                    const keel::u16 permInVecReg = compileNode(firstInPermNode);
                    for (keel::usize k = 0u; k < nargs; ++k) {
                        if ((permMask & keel::as<keel::u16>(1u << k)) != 0u) {
                            const keel::u16 rSlot = keel::as<keel::u16>(argBase + k);
                            const keel::u16 pBase = keel::as<keel::u16>(nextReg_);
                            const keel::u16 p0    = tempReg();
                            const keel::u16 p1    = tempReg();
                            emitAB(OpCode::MOVE, p0, rSlot);
                            emitAB(OpCode::MOVE, p1, permInVecReg);
                            emit(Instruction::make_abcde(OpCode::CALL, rSlot, pBase, 2u, permFnIdx, 1u));
                        }
                    }
                    const keel::usize callIdx = chunk_.code.size();
                    emit(Instruction::make_abcde(
                        OpCode::CALL, dst, argBase, keel::as<keel::u16>(nargs), funcIdx, 1u));
                    recordCallArgNames(innerCall, callIdx);

                    const keel::u16 permOutVecReg = (outerFn == "ipermute")
                                                        ? permInVecReg
                                                        : compileNode(node->children[2].get());
                    const keel::u16 oBase = keel::as<keel::u16>(nextReg_);
                    const keel::u16 o0    = tempReg();
                    const keel::u16 o1    = tempReg();
                    emitAB(OpCode::MOVE, o0, dst);
                    emitAB(OpCode::MOVE, o1, permOutVecReg);
                    emit(Instruction::make_abcde(OpCode::CALL, dst, oBase, 2u, outerFnIdx, 1u));

                    chunk_.code[tryPos].f = keel::as<keel::u16>(currentPos() - tryPos - 1u);
                    return keel::as<keel::i32>(dst);
                }
            }
        }
    }
    return -1;
}

} // namespace numkit
