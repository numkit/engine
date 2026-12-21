// src/compiler/block_fusion.cpp
// Block-level SSA optimization passes: paired transpose/permute cancellation and
// multi-statement tree-fusion coalescing.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/format.h>
#include <keel/array.h>
#include "compiler/chunk_compiler.hpp"
#include "compiler/internal.hpp"

namespace numkit {

namespace {

keel::usize countIdentInAst(const ASTNode *n, keel::StringRef target, bool &hasDyn)
{
    if (!n)
        return 0u;
    keel::usize c = 0u;
    if (n->type == NodeType::IDENTIFIER) {
        if (n->strValue == target)
            ++c;
        if (n->strValue == "eval" || n->strValue == "evalin" || n->strValue == "assignin"
            || n->strValue == "who" || n->strValue == "whos" || n->strValue == "save"
            || n->strValue == "clear") {
            hasDyn = true;
        }
    } else if (n->type == NodeType::COMMAND_CALL) {
        hasDyn = true;
    }
    for (const auto &ch : n->children)
        c += countIdentInAst(ch.get(), target, hasDyn);
    for (const auto &br : n->branches) {
        c += countIdentInAst(br.cond.get(), target, hasDyn);
        c += countIdentInAst(br.body.get(), target, hasDyn);
    }
    if (n->elseBranch)
        c += countIdentInAst(n->elseBranch.get(), target, hasDyn);
    return c;
}

bool isNameParamOrReturn(const BytecodeChunk &chunk, keel::StringRef nm)
{
    for (const auto &p : chunk.paramNames)
        if (p == nm) return true;
    for (const auto &r : chunk.returnNames)
        if (r == nm) return true;
    return false;
}

keel::usize countAstNodesBounded(const ASTNode *n)
{
    if (!n)
        return 0u;
    keel::usize c = 1u;
    for (const auto &ch : n->children)
        c += countAstNodesBounded(ch.get());
    for (const auto &br : n->branches) {
        c += countAstNodesBounded(br.cond.get());
        c += countAstNodesBounded(br.body.get());
    }
    if (n->elseBranch)
        c += countAstNodesBounded(n->elseBranch.get());
    return c;
}

void collectIdentsFlat(const ASTNode *n, keel::Array<keel::StringRef> &out)
{
    if (!n)
        return;
    if (n->type == NodeType::IDENTIFIER)
        out.push_back(n->strValue.as_ref());
    else
        for (const auto &ch : n->children)
            collectIdentsFlat(ch.get(), out);
}

struct SubstEntry
{
    keel::String name;
    const ASTNode *ast = nullptr;
};

const ASTNode *findSubst(const keel::Array<SubstEntry> &sub, keel::StringRef nm) noexcept
{
    for (const auto &e : sub)
        if (e.name == nm) return e.ast;
    return nullptr;
}

void setSubst(keel::Array<SubstEntry> &sub, const keel::String &nm, const ASTNode *ast)
{
    for (auto &e : sub) {
        if (e.name == nm) {
            e.ast = ast;
            return;
        }
    }
    sub.push_back(SubstEntry{nm.clone(), ast});
}

ASTNodePtr cloneWithSubst(const ASTNode *n, const keel::Array<SubstEntry> &sub, keel::usize &budget)
{
    if (!n || budget == 0u)
        return nullptr;
    --budget;
    if (n->type == NodeType::IDENTIFIER && !sub.empty()) {
        if (const ASTNode *hit = findSubst(sub, n->strValue)) {
            keel::Array<SubstEntry> emptySub;
            return cloneWithSubst(hit, emptySub, budget);
        }
    }
    auto copy = keel::make_unique<ASTNode>();
    copy->type = n->type;
    copy->line = n->line;
    copy->col = n->col;
    copy->endLine = n->endLine;
    copy->endCol = n->endCol;
    copy->strValue = n->strValue.clone();
    copy->numValue = n->numValue;
    copy->isIntLiteral = n->isIntLiteral;
    copy->intLiteralType = n->intLiteralType;
    copy->intLiteralBits = n->intLiteralBits;
    copy->boolValue = n->boolValue;
    copy->suppressOutput = n->suppressOutput;
    copy->captureResult = n->captureResult;
    copy->condShortCircuit = n->condShortCircuit;
    copy->children.reserve(n->children.size());
    for (const auto &ch : n->children) {
        ASTNodePtr cc = cloneWithSubst(ch.get(), sub, budget);
        if (!cc)
            return nullptr;
        copy->children.push_back(keel::move(cc));
    }
    return copy;
}

bool varUsedInExprTree(const ASTNode *n, keel::StringRef var)
{
    if (!n)
        return false;
    if (n->type == NodeType::IDENTIFIER && n->strValue == var)
        return true;
    for (const auto &ch : n->children)
        if (varUsedInExprTree(ch.get(), var))
            return true;
    return false;
}

bool isCoalesceSafeRhs(const ASTNode *n)
{
    if (!n)
        return false;
    if (n->type == NodeType::BINARY_OP)
        return true;
    if (n->type == NodeType::UNARY_OP && n->strValue == "-")
        return true;
    if (n->type == NodeType::CALL && !n->children.empty() && n->children[0]
        && n->children[0]->type == NodeType::IDENTIFIER) {
        const auto &s = n->children[0]->strValue;
        return s == "sin" || s == "cos" || s == "exp" || s == "tanh"
            || s == "log" || s == "sqrt" || s == "abs" || s == "max"
            || s == "min" || s == "single" || s == "double"
            || s == "mod" || s == "rem" || s == "floor"
            || s == "ceil" || s == "round" || s == "fix"
            || s == "mean" || s == "sum";
    }
    return false;
}

bool varUsedAsUnsafeBase(const ASTNode *n, keel::StringRef var)
{
    if (!n)
        return false;
    if ((n->type == NodeType::FIELD_ACCESS || n->type == NodeType::DYNAMIC_FIELD_ACCESS
         || n->type == NodeType::INDEX || n->type == NodeType::CELL_INDEX
         || n->type == NodeType::CALL)
        && !n->children.empty() && n->children[0]
        && n->children[0]->type == NodeType::IDENTIFIER
        && n->children[0]->strValue == var) {
        return true;
    }
    for (const auto &ch : n->children)
        if (varUsedAsUnsafeBase(ch.get(), var))
            return true;
    for (const auto &br : n->branches)
        if (varUsedAsUnsafeBase(br.cond.get(), var) || varUsedAsUnsafeBase(br.body.get(), var))
            return true;
    return n->elseBranch && varUsedAsUnsafeBase(n->elseBranch.get(), var);
}

} // namespace

bool ChunkCompiler::tryCompilePairedTransformStmt(const ASTNode *block,
                                                  keel::usize &idx,
                                                  keel::u16 &lastReg)
{
    if (idx + 2u >= block->children.size() || host_.isDebugActive())
        return false;

    auto isSpecialVarBinding = [&](keel::StringRef nm) -> bool {
        if (upvalueRegs_.contains(nm) || allScopeUpvalueBoxRegs_.contains(nm)
            || nestedFuncInfo_.contains(nm))
            return true;
        for (const auto &g : chunk_.globalNames)
            if (g == nm) return true;
        for (const auto &p : chunk_.persistentNames)
            if (p == nm) return true;
        return false;
    };

    const ASTNode *s0 = block->children[idx].get();
    const ASTNode *s1 = block->children[idx + 1u].get();
    const ASTNode *s2 = block->children[idx + 2u].get();
    if (!s0 || !s1 || !s2
        || s0->type != NodeType::ASSIGN || s0->children.size() != 2 || !s0->suppressOutput
        || s1->type != NodeType::ASSIGN || s1->children.size() != 2 || !s1->suppressOutput
        || s2->type != NodeType::ASSIGN || s2->children.size() != 2
        || !s0->children[0] || s0->children[0]->type != NodeType::IDENTIFIER
        || !s1->children[0] || s1->children[0]->type != NodeType::IDENTIFIER
        || !s2->children[0] || s2->children[0]->type != NodeType::IDENTIFIER
        || !s1->children[1] || s1->children[1]->type != NodeType::CALL
        || s1->children[1]->children.size() < 2
        || s1->children[1]->children.size() > 16
        || !s1->children[1]->children[0]
        || s1->children[1]->children[0]->type != NodeType::IDENTIFIER) {
        return false;
    }

    const keel::String &t1 = s0->children[0]->strValue;
    const keel::String &t2 = s1->children[0]->strValue;
    const keel::String &dstVar = s2->children[0]->strValue;
    const ASTNode *r0 = s0->children[1].get();
    const ASTNode *call1 = s1->children[1].get();
    const ASTNode *r2 = s2->children[1].get();

    bool matchedKind = false;
    bool is2DTrans = false;
    bool inConj = false;
    bool outConj = false;
    const ASTNode *rawSrcExpr = nullptr;
    const ASTNode *inPermNode = nullptr;
    const ASTNode *outPermNode = nullptr;
    keel::String outerPermFn;
    keel::SmallArray<keel::usize, 8> pIn;

    if (r0 && r0->type == NodeType::UNARY_OP && r0->children.size() == 1 && r0->children[0]
        && (r0->strValue == ".'" || r0->strValue == "'")
        && r2 && r2->type == NodeType::UNARY_OP && r2->children.size() == 1 && r2->children[0]
        && (r2->strValue == ".'" || r2->strValue == "'")
        && r2->children[0]->type == NodeType::IDENTIFIER
        && r2->children[0]->strValue == t2
        && !refsTopLevelEnd(r0->children[0].get())) {
        matchedKind = true;
        is2DTrans = true;
        inConj = (r0->strValue == "'");
        outConj = (r2->strValue == "'");
        rawSrcExpr = r0->children[0].get();
    } else if (r0 && r0->type == NodeType::CALL && r0->children.size() == 3
               && r0->children[0] && r0->children[0]->type == NodeType::IDENTIFIER
               && r0->children[0]->strValue == "permute"
               && r2 && r2->type == NodeType::CALL && r2->children.size() == 3
               && r2->children[0] && r2->children[0]->type == NodeType::IDENTIFIER
               && (r2->children[0]->strValue == "ipermute" || r2->children[0]->strValue == "permute")
               && r2->children[1] && r2->children[1]->type == NodeType::IDENTIFIER
               && r2->children[1]->strValue == t2
               && !refsTopLevelEnd(r0->children[1].get())
               && !refsTopLevelEnd(r0->children[2].get())
               && !refsTopLevelEnd(r2->children[2].get())) {
        keel::SmallArray<keel::usize, 8> pOut;
        if (extractPermVec(r0->children[2].get(), pIn)
            && extractPermVec(r2->children[2].get(), pOut)
            && pIn.size() == pOut.size()) {
            bool cancels = true;
            if (r2->children[0]->strValue == "ipermute") {
                for (keel::usize i = 0u; i < pIn.size(); ++i)
                    if (pIn[i] != pOut[i]) cancels = false;
            } else {
                for (keel::usize i = 0u; i < pIn.size(); ++i)
                    if (pIn[pOut[i] - 1u] != i + 1u) cancels = false;
            }
            if (cancels) {
                matchedKind = true;
                rawSrcExpr = r0->children[1].get();
                inPermNode = r0->children[2].get();
                outPermNode = r2->children[2].get();
                outerPermFn = r2->children[0]->strValue.clone();
            }
        }
    }

    if (!matchedKind || rawSrcExpr == nullptr
        || isSpecialVarBinding(t1) || isSpecialVarBinding(t2) || isSpecialVarBinding(dstVar)) {
        return false;
    }

    const keel::String &fn = call1->children[0]->strValue;
    const keel::usize nargs = call1->children.size() - 1u;
    auto isShadowedName = [&](keel::StringRef nm) -> bool {
        return varRegisters_.contains(nm) || upvalueRegs_.contains(nm)
               || nestedFuncInfo_.contains(nm)
               || (isTopLevel_ && !host_.isReservedName(nm)
                   && host_.lookupWorkspaceVar(nm) != nullptr);
    };
    const bool permShadowed = !is2DTrans
                              && (isShadowedName("permute") || isShadowedName(outerPermFn)
                                  || t1 == "permute" || t1 == outerPermFn);
    const bool fnShadowed = isShadowedName(fn) || fn == t1;
    const keel::StringRef fileSub = fnShadowed ? keel::StringRef{} : resolveFileSubfunc(fn);
    const bool specialCmd = (fn == "who" || fn == "whos" || fn == "clear" || fn == "eval"
                             || fn == "evalin" || fn == "assignin" || fn == "load");
    const bool isFastBuiltin = fileSub.empty() && resolveBuiltinId(fn, nargs) != FastBuiltinId::None;

    keel::u16 t1Mask = 0u;
    keel::usize t1ArgUses = 0u;
    bool argsClean = !permShadowed && !fnShadowed && !specialCmd && !isFastBuiltin;
    for (keel::usize k = 0u; k < nargs && argsClean; ++k) {
        const ASTNode *arg = call1->children[k + 1u].get();
        if (!arg || arg->type == NodeType::CELL_INDEX || refsTopLevelEnd(arg)) {
            argsClean = false;
            break;
        }
        if (arg->type == NodeType::IDENTIFIER && arg->strValue == t1) {
            t1Mask |= keel::as<keel::u16>(1u << k);
            ++t1ArgUses;
        } else {
            bool dummyDyn = false;
            if (countIdentInAst(arg, t1, dummyDyn) > 0u)
                argsClean = false;
        }
    }

    bool livenessOk = false;
    if (argsClean && t1ArgUses >= 1u) {
        if (t1 == dstVar && t2 == dstVar) {
            livenessOk = true;
        } else if (!isTopLevel_ && chunkRootAst_ != nullptr && !mayClear_) {
            bool hasDyn = false;
            const keel::usize nT1 = countIdentInAst(chunkRootAst_, t1, hasDyn);
            const keel::usize nT2 = countIdentInAst(chunkRootAst_, t2, hasDyn);
            bool dummyDyn = false;
            const keel::usize srcUsesT1 = countIdentInAst(rawSrcExpr, t1, dummyDyn);
            const keel::usize srcUsesT2 = countIdentInAst(rawSrcExpr, t2, dummyDyn);
            if (!hasDyn && srcUsesT1 == 0u && srcUsesT2 == 0u) {
                bool t1Dead = (t1 == dstVar);
                bool t2Dead = (t2 == dstVar);
                if (t1 == t2 && t1 != dstVar) {
                    if (!isNameParamOrReturn(chunk_, t1) && nT1 == 3u + t1ArgUses) {
                        t1Dead = true;
                        t2Dead = true;
                    }
                } else {
                    if (!t1Dead && !isNameParamOrReturn(chunk_, t1) && nT1 == 1u + t1ArgUses)
                        t1Dead = true;
                    if (!t2Dead && !isNameParamOrReturn(chunk_, t2) && nT2 == 2u)
                        t2Dead = true;
                }
                livenessOk = t1Dead && t2Dead;
            }
        }
    }

    if (!livenessOk)
        return false;

    if (s0->line > 0)
        currentLoc_ = {s0->line, s0->col};
    const keel::u16 srcValReg = compileNode(rawSrcExpr);
    keel::Array<keel::u16> argRegs;
    argRegs.reserve(nargs);
    for (keel::usize k = 0u; k < nargs; ++k) {
        if ((t1Mask & keel::as<keel::u16>(1u << k)) != 0u)
            argRegs.push_back(srcValReg);
        else
            argRegs.push_back(compileNode(call1->children[k + 1u].get()));
    }
    const keel::u16 argBase = keel::as<keel::u16>(nextReg_);
    for (keel::usize k = 0u; k < nargs; ++k) {
        const keel::u16 slot = tempReg();
        if (argRegs[k] != slot)
            emitAB(OpCode::MOVE, slot, argRegs[k]);
    }
    const keel::u16 resReg = tempReg();
    const keel::StringRef callTarget = fileSub.empty() ? fn.as_ref() : fileSub;
    keel::String taggedName;
    if (is2DTrans) {
        taggedName = keel::format("{}#T", callTarget);
    } else {
        keel::String permDigits;
        for (keel::usize ax : pIn)
            permDigits.push_back(keel::as<char>('0' + ax));
        taggedName = keel::format("{}#P{}", callTarget, permDigits);
    }
    const keel::i32 taggedIdx = addStringConstant(taggedName);
    const keel::i32 funcIdx = addStringConstant(callTarget);
    const keel::usize tryPos = currentPos();
    emit(Instruction::make_abcdef(
        OpCode::CALL_TRANSPOSED_TRY, resReg, argBase,
        keel::as<keel::u16>(nargs), taggedIdx, t1Mask, 0));

    if (is2DTrans) {
        for (keel::usize k = 0u; k < nargs; ++k) {
            if ((t1Mask & keel::as<keel::u16>(1u << k)) != 0u) {
                const keel::u16 rSlot = keel::as<keel::u16>(argBase + k);
                emitAB(inConj ? OpCode::CTRANSPOSE : OpCode::TRANSPOSE, rSlot, rSlot);
            }
        }
        const keel::usize callIdx = chunk_.code.size();
        emit(Instruction::make_abcde(
            OpCode::CALL, resReg, argBase, keel::as<keel::u16>(nargs), funcIdx, 1u));
        recordCallArgNames(call1, callIdx);
        emitAB(outConj ? OpCode::CTRANSPOSE : OpCode::TRANSPOSE, resReg, resReg);
    } else {
        const keel::i32 permFnIdx = addStringConstant("permute");
        const keel::i32 outerFnIdx = addStringConstant(outerPermFn);
        const keel::u16 permInReg = compileNode(inPermNode);
        for (keel::usize k = 0u; k < nargs; ++k) {
            if ((t1Mask & keel::as<keel::u16>(1u << k)) != 0u) {
                const keel::u16 rSlot = keel::as<keel::u16>(argBase + k);
                const keel::u16 pBase = keel::as<keel::u16>(nextReg_);
                const keel::u16 p0 = tempReg();
                const keel::u16 p1 = tempReg();
                emitAB(OpCode::MOVE, p0, rSlot);
                emitAB(OpCode::MOVE, p1, permInReg);
                emit(Instruction::make_abcde(
                    OpCode::CALL, rSlot, pBase, 2u, permFnIdx, 1u));
            }
        }
        const keel::usize callIdx = chunk_.code.size();
        emit(Instruction::make_abcde(
            OpCode::CALL, resReg, argBase, keel::as<keel::u16>(nargs), funcIdx, 1u));
        recordCallArgNames(call1, callIdx);
        const keel::u16 permOutReg = (outerPermFn == "ipermute")
                                         ? permInReg
                                         : compileNode(outPermNode);
        const keel::u16 oBase = keel::as<keel::u16>(nextReg_);
        const keel::u16 o0 = tempReg();
        const keel::u16 o1 = tempReg();
        emitAB(OpCode::MOVE, o0, resReg);
        emitAB(OpCode::MOVE, o1, permOutReg);
        emit(Instruction::make_abcde(
            OpCode::CALL, resReg, oBase, 2u, outerFnIdx, 1u));
    }

    chunk_.code[tryPos].f = keel::as<keel::u16>(currentPos() - tryPos - 1u);

    markAssigned(dstVar);
    const keel::u16 dstReg = varRegLookup(dstVar);
    if (resReg != dstReg)
        emitAB(OpCode::MOVE, dstReg, resReg);
    scalarRegs_.reset(dstReg);
    if (!mayClear_)
        definedRegs_.set(dstReg);
    emitUpvalStoreIfShared(dstVar, dstReg);
    if (!s2->suppressOutput) {
        const keel::i32 nameIdx = addStringConstant(dstVar);
        emitAD(OpCode::DISPLAY, dstReg, nameIdx);
    }
    lastReg = dstReg;
    idx += 2u;
    chunk_.hasBlockFusion = true;
    return true;
}

bool ChunkCompiler::tryCompileCoalescedFusionStmt(const ASTNode *block,
                                                  keel::usize &idx,
                                                  keel::u16 &lastReg)
{
    if (isTopLevel_ || inFusionFallback_ || chunkRootAst_ == nullptr || mayClear_
        || !host_.fusionEnabled() || host_.isDebugActive()
        || idx + 1u >= block->children.size()) {
        return false;
    }

    auto isSpecialVarBinding = [&](keel::StringRef nm) -> bool {
        if (upvalueRegs_.contains(nm) || allScopeUpvalueBoxRegs_.contains(nm)
            || nestedFuncInfo_.contains(nm))
            return true;
        for (const auto &g : chunk_.globalNames)
            if (g == nm) return true;
        for (const auto &p : chunk_.persistentNames)
            if (p == nm) return true;
        return false;
    };

    const ASTNode *sFirst = block->children[idx].get();
    if (!sFirst || sFirst->type != NodeType::ASSIGN || !sFirst->suppressOutput
        || sFirst->children.size() != 2 || !sFirst->children[0]
        || sFirst->children[0]->type != NodeType::IDENTIFIER
        || !isCoalesceSafeRhs(sFirst->children[1].get())) {
        return false;
    }

    keel::Array<SubstEntry> subst;
    keel::Array<ASTNodePtr> ownedFolded;
    keel::Array<keel::StringRef> elimVars;
    keel::Array<keel::String> taintedInputs;
    keel::usize bestEnd = 0u;
    keel::usize bestFoldedIdx = 0u;
    keel::usize bestElimCount = 0u;

    const keel::usize maxEnd = keel::min(block->children.size() - 1u, idx + 15u);
    for (keel::usize k = idx; k <= maxEnd; ++k) {
        const ASTNode *sk = block->children[k].get();
        if (!sk || sk->type != NodeType::ASSIGN || sk->children.size() != 2
            || !sk->children[0] || sk->children[0]->type != NodeType::IDENTIFIER
            || !sk->children[1] || refsTopLevelEnd(sk->children[1].get())
            || !isCoalesceSafeRhs(sk->children[1].get())) {
            break;
        }
        const keel::String &lhsName = sk->children[0]->strValue;
        if (lhsName == "nargin" || lhsName == "nargout" || lhsName == "ans"
            || isSpecialVarBinding(lhsName) || isNameParamOrReturn(chunk_, lhsName)) {
            if (k == idx || !isNameParamOrReturn(chunk_, lhsName) || isSpecialVarBinding(lhsName))
                break;
        }
        bool overwritesPendingInput = false;
        for (const auto &ti : taintedInputs) {
            if (ti == lhsName && findSubst(subst, lhsName) == nullptr) {
                overwritesPendingInput = true;
                break;
            }
        }
        if (overwritesPendingInput)
            break;

        keel::usize budget = 320u;
        ASTNodePtr foldedRhs = cloneWithSubst(sk->children[1].get(), subst, budget);
        if (!foldedRhs || countAstNodesBounded(foldedRhs.get()) > 280u)
            break;
        const ASTNode *keptFolded = foldedRhs.get();
        ownedFolded.push_back(keel::move(foldedRhs));

        if (k > idx) {
            bool allDeadOutside = true;
            for (keel::StringRef ev : elimVars) {
                if (ev == lhsName && isNameParamOrReturn(chunk_, lhsName)) {
                    allDeadOutside = false;
                    break;
                }
                bool hasDyn = false;
                const keel::usize totalC = countIdentInAst(chunkRootAst_, ev, hasDyn);
                if (hasDyn) {
                    allDeadOutside = false;
                    break;
                }
                keel::usize winC = 0u;
                bool dummyDyn = false;
                for (keel::usize m = idx; m <= k; ++m)
                    winC += countIdentInAst(block->children[m].get(), ev, dummyDyn);
                if (totalC != winC || winC < 2u) {
                    allDeadOutside = false;
                    break;
                }
                for (keel::usize m = idx + 1u; m <= k; ++m) {
                    if (varUsedAsUnsafeBase(block->children[m]->children[1].get(), ev)) {
                        allDeadOutside = false;
                        break;
                    }
                }
                if (!allDeadOutside)
                    break;
            }
            bool chainConnected = allDeadOutside;
            for (keel::usize m = idx; m < k && chainConnected; ++m) {
                const ASTNode *sm = block->children[m].get();
                const keel::String &vm = sm->children[0]->strValue;
                bool reachesNext = false;
                for (keel::usize n = m + 1u; n <= k; ++n) {
                    if (varUsedInExprTree(block->children[n]->children[1].get(), vm)) {
                        reachesNext = true;
                        break;
                    }
                }
                if (!reachesNext)
                    chainConnected = false;
            }
            if (chainConnected && host_.tryMatchTreeFusion(keptFolded)) {
                bestEnd = k;
                bestFoldedIdx = ownedFolded.size() - 1u;
                bestElimCount = elimVars.size();
            }
        }

        if (!sk->suppressOutput || isNameParamOrReturn(chunk_, lhsName))
            break;
        setSubst(subst, lhsName, keptFolded);
        bool alreadyInElim = false;
        for (keel::StringRef ev : elimVars)
            if (ev == lhsName) { alreadyInElim = true; break; }
        if (!alreadyInElim)
            elimVars.push_back(lhsName.as_ref());
        keel::Array<keel::StringRef> ids;
        collectIdentsFlat(keptFolded, ids);
        for (keel::StringRef id : ids)
            taintedInputs.push_back(keel::String(id));
    }

    if (bestEnd > idx) {
        keel::SmallArray<const ASTNode *, 16> seq;
        for (keel::usize s = idx; s <= bestEnd; ++s)
            seq.push_back(block->children[s].get());
        const keel::String &finalVar = seq.back()->children[0]->strValue;
        if (tryCompileCoalescedFused(
                ownedFolded[bestFoldedIdx].get(),
                seq.data(), seq.size(), finalVar,
                keel::ArrayRef<keel::StringRef>(elimVars.data(), bestElimCount))) {
            if (const keel::u16 *r = varRegisters_.get(finalVar))
                lastReg = *r;
            idx = bestEnd;
            chunk_.hasBlockFusion = true;
            return true;
        }
    }
    return false;
}

} // namespace numkit
