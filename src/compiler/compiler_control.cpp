// src/compiler/compiler_control.cpp
// Block and control-flow statement compilation.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/utf8.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/stack_guard.hpp"
#include "vm/vm.hpp"
#include <numkit/core/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

keel::u16 Compiler::compileBlock(const ASTNode *node)
{
    // Release transient temps allocated during each statement so
    // subsequent statements can reuse those slots. Without this, a
    // long block (e.g. the heavy try-body in audio_cepstral) bumps
    // nextReg_ past the 256-slot bytecode limit; the old code silently
    // wrapped uint16_t and corrupted variable slot 0.
    //
    // Floor is max(entryNext, maxVarReg_):
    //   * entryNext preserves temps that the *parent* compileX
    //     allocated before invoking us (e.g. compileSwitch's
    //     switchReg/cmpReg live across case bodies).
    //   * maxVarReg_ preserves any *new* variable slot the statement
    //     introduced via varRegLookup or the canEliminate adopt-temp
    //     path in compileAssign.
    // Cached LOAD_CONST regs above the floor are released and must be
    // re-emitted by future statements; that's safe and cheap.
    //
    // CRITICAL: we must also emit runtime CLEAR_VAR for each released
    // slot. Otherwise the runtime register file keeps the previous
    // statement's value in that slot, and a subsequent varRegLookup
    // for an undefined variable will allocate the same slot and see
    // a stale value — ASSERT_DEF then passes incorrectly. (Nested
    // try/catch with undefined variables exposed this: the inner
    // catch's LOAD_CONST(1) at slot S survived after release, and a
    // following `r + undef` re-allocated S for `undef`, so ASSERT_DEF
    // saw R[S]=1 and never threw — turning the expected outer-catch
    // into a silent computation of `r + 1`.)
    const keel::i32 entryNext = nextReg_;
    keel::u16 last = 0;
    const bool keepForSsaTemps = !loopStack_.empty() && loopStack_.back().isForLoop
                                 && node->children.size() <= 16u;

    auto releaseTemps = [&]() {
        if (keepForSsaTemps && nextReg_ < 256) {
            constRegCache_.clear();
            scalarRegs_.reset();
            return;
        }
        const keel::i32 floor = entryNext > maxVarReg_ ? entryNext : maxVarReg_;
        if (nextReg_ > floor) {
            nextReg_ = floor;
            constRegCache_.clear();
            scalarRegs_.reset();
        }
    };

    auto countIdentInTree = [](const auto &self, const ASTNode *n, keel::StringRef target,
                               bool &hasDyn) -> keel::usize {
        if (!n) return 0u;
        keel::usize c = 0u;
        if (n->type == NodeType::IDENTIFIER) {
            if (n->strValue == target) ++c;
            if (n->strValue == "eval" || n->strValue == "evalin" || n->strValue == "assignin"
                || n->strValue == "who" || n->strValue == "whos" || n->strValue == "save"
                || n->strValue == "clear") {
                hasDyn = true;
            }
        } else if (n->type == NodeType::COMMAND_CALL) {
            hasDyn = true;
        }
        for (const auto &ch : n->children) c += self(self, ch.get(), target, hasDyn);
        for (const auto &br : n->branches) {
            c += self(self, br.cond.get(), target, hasDyn);
            c += self(self, br.body.get(), target, hasDyn);
        }
        if (n->elseBranch) c += self(self, n->elseBranch.get(), target, hasDyn);
        return c;
    };

    auto isSpecialVarBinding = [&](keel::StringRef nm) -> bool {
        if (upvalueRegs_.contains(nm) || allScopeUpvalueBoxRegs_.contains(nm)
            || nestedFuncInfo_.contains(nm))
            return true;
        for (const auto &g : chunk_.globalNames) if (g == nm) return true;
        for (const auto &p : chunk_.persistentNames) if (p == nm) return true;
        return false;
    };

    auto isParamOrReturn = [&](keel::StringRef nm) -> bool {
        for (const auto &p : chunk_.paramNames) if (p == nm) return true;
        for (const auto &r : chunk_.returnNames) if (r == nm) return true;
        return false;
    };

    for (keel::usize idx = 0u; idx < node->children.size(); ++idx) {
        // Multi-statement SSA paired transpose / permute elimination:
        //   t1     = X.'              | permute(X, p1);
        //   t2     = fn(..., t1, ...);
        //   dstVar = t2.'             | ipermute(t2, p1) | permute(t2, inv(p1));
        if (idx + 2u < node->children.size()) {
            const ASTNode *s0 = node->children[idx].get();
            const ASTNode *s1 = node->children[idx + 1u].get();
            const ASTNode *s2 = node->children[idx + 2u].get();
            if (s0 && s1 && s2
                && s0->type == NodeType::ASSIGN && s0->children.size() == 2 && s0->suppressOutput
                && s1->type == NodeType::ASSIGN && s1->children.size() == 2 && s1->suppressOutput
                && s2->type == NodeType::ASSIGN && s2->children.size() == 2
                && s0->children[0] && s0->children[0]->type == NodeType::IDENTIFIER
                && s1->children[0] && s1->children[0]->type == NodeType::IDENTIFIER
                && s2->children[0] && s2->children[0]->type == NodeType::IDENTIFIER
                && s1->children[1] && s1->children[1]->type == NodeType::CALL
                && s1->children[1]->children.size() >= 2
                && s1->children[1]->children.size() <= 16
                && s1->children[1]->children[0]
                && s1->children[1]->children[0]->type == NodeType::IDENTIFIER) {
                const keel::String &t1     = s0->children[0]->strValue;
                const keel::String &t2     = s1->children[0]->strValue;
                const keel::String &dstVar = s2->children[0]->strValue;
                const ASTNode      *r0     = s0->children[1].get();
                const ASTNode      *call1  = s1->children[1].get();
                const ASTNode      *r2     = s2->children[1].get();

                bool                             matchedKind = false;
                bool                             is2DTrans   = false;
                bool                             inConj      = false;
                bool                             outConj     = false;
                const ASTNode                   *rawSrcExpr  = nullptr;
                const ASTNode                   *inPermNode  = nullptr;
                const ASTNode                   *outPermNode = nullptr;
                keel::String                     outerPermFn;
                keel::SmallArray<keel::usize, 8> pIn;

                // Pattern A: 2-D transpose (`t1 = X.' | X'`, `dstVar = t2.' | t2'`).
                if (r0 && r0->type == NodeType::UNARY_OP && r0->children.size() == 1 && r0->children[0]
                    && (r0->strValue == ".'" || r0->strValue == "'")
                    && r2 && r2->type == NodeType::UNARY_OP && r2->children.size() == 1 && r2->children[0]
                    && (r2->strValue == ".'" || r2->strValue == "'")
                    && r2->children[0]->type == NodeType::IDENTIFIER
                    && r2->children[0]->strValue == t2
                    && !refsTopLevelEnd(r0->children[0].get())) {
                    matchedKind = true;
                    is2DTrans   = true;
                    inConj      = (r0->strValue == "'");
                    outConj     = (r2->strValue == "'");
                    rawSrcExpr  = r0->children[0].get();
                }
                // Pattern B: N-D permute (`t1 = permute(X, p1)`, `dstVar = ipermute(t2, p1) | permute(t2, p2)`).
                else if (r0 && r0->type == NodeType::CALL && r0->children.size() == 3
                         && r0->children[0] && r0->children[0]->type == NodeType::IDENTIFIER
                         && r0->children[0]->strValue == "permute"
                         && r2 && r2->type == NodeType::CALL && r2->children.size() == 3
                         && r2->children[0] && r2->children[0]->type == NodeType::IDENTIFIER
                         && (r2->children[0]->strValue == "ipermute"
                             || r2->children[0]->strValue == "permute")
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
                            rawSrcExpr  = r0->children[1].get();
                            inPermNode  = r0->children[2].get();
                            outPermNode = r2->children[2].get();
                            outerPermFn = r2->children[0]->strValue.clone();
                        }
                    }
                }

                if (matchedKind && rawSrcExpr != nullptr
                    && !isSpecialVarBinding(t1) && !isSpecialVarBinding(t2)
                    && !isSpecialVarBinding(dstVar)) {
                    const keel::String &fn    = call1->children[0]->strValue;
                    const keel::usize   nargs = call1->children.size() - 1u;
                    auto isShadowedName = [&](keel::StringRef nm) -> bool {
                        return varRegisters_.contains(nm) || upvalueRegs_.contains(nm)
                               || nestedFuncInfo_.contains(nm)
                               || (isTopLevel_ && !engine_.isReservedName(nm)
                                   && engine_.getVariable(nm) != nullptr);
                    };
                    const bool permShadowed =
                        !is2DTrans && (isShadowedName("permute") || isShadowedName(outerPermFn)
                                       || t1 == "permute" || t1 == outerPermFn);
                    const bool fnShadowed = isShadowedName(fn) || fn == t1;
                    const keel::StringRef fileSub = fnShadowed ? keel::StringRef{} : resolveFileSubfunc(fn);
                    const bool specialCmd =
                        (fn == "who" || fn == "whos" || fn == "clear" || fn == "eval"
                         || fn == "evalin" || fn == "assignin" || fn == "load");
                    const bool isFastBuiltin =
                        fileSub.empty() && resolveBuiltinId(fn, nargs) != FastBuiltinId::None;

                    keel::u16   t1Mask = 0u;
                    keel::usize t1ArgUses = 0u;
                    bool        argsClean = !permShadowed && !fnShadowed && !specialCmd && !isFastBuiltin;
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
                            if (countIdentInTree(countIdentInTree, arg, t1, dummyDyn) > 0u)
                                argsClean = false;
                        }
                    }

                    // Verify SSA liveness of `t1` and `t2`:
                    // Either in-place overwrite (`t1 == dstVar && t2 == dstVar`), OR inside a
                    // function (`!isTopLevel_ && chunkRootAst_ != nullptr && !mayClear_`) where
                    // `t1`/`t2` have zero occurrences outside `(s0, s1, s2)`!
                    bool livenessOk = false;
                    if (argsClean && t1ArgUses >= 1u) {
                        if (t1 == dstVar && t2 == dstVar) {
                            livenessOk = true;
                        } else if (!isTopLevel_ && chunkRootAst_ != nullptr && !mayClear_) {
                            bool hasDyn = false;
                            const keel::usize nT1 =
                                countIdentInTree(countIdentInTree, chunkRootAst_, t1, hasDyn);
                            const keel::usize nT2 =
                                countIdentInTree(countIdentInTree, chunkRootAst_, t2, hasDyn);
                            bool dummyDyn = false;
                            const keel::usize srcUsesT1 =
                                countIdentInTree(countIdentInTree, rawSrcExpr, t1, dummyDyn);
                            const keel::usize srcUsesT2 =
                                countIdentInTree(countIdentInTree, rawSrcExpr, t2, dummyDyn);
                            if (!hasDyn && srcUsesT1 == 0u && srcUsesT2 == 0u) {
                                bool t1Dead = (t1 == dstVar);
                                bool t2Dead = (t2 == dstVar);
                                if (t1 == t2 && t1 != dstVar) {
                                    if (!isParamOrReturn(t1) && nT1 == 3u + t1ArgUses) {
                                        t1Dead = true;
                                        t2Dead = true;
                                    }
                                } else {
                                    if (!t1Dead && !isParamOrReturn(t1) && nT1 == 1u + t1ArgUses)
                                        t1Dead = true;
                                    if (!t2Dead && !isParamOrReturn(t2) && nT2 == 2u)
                                        t2Dead = true;
                                }
                                livenessOk = t1Dead && t2Dead;
                            }
                        }
                    }

                    if (livenessOk) {
                        if (s0->line > 0) currentLoc_ = {s0->line, s0->col};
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
                        const keel::i32 funcIdx   = addStringConstant(callTarget);
                        const keel::usize tryPos  = currentPos();
                        emit(Instruction::make_abcdef(
                            OpCode::CALL_TRANSPOSED_TRY, resReg, argBase,
                            keel::as<keel::u16>(nargs), taggedIdx, t1Mask, 0));

                        if (is2DTrans) {
                            for (keel::usize k = 0u; k < nargs; ++k) {
                                if ((t1Mask & keel::as<keel::u16>(1u << k)) != 0u) {
                                    const keel::u16 rSlot = keel::as<keel::u16>(argBase + k);
                                    emitAB(inConj ? OpCode::CTRANSPOSE : OpCode::TRANSPOSE,
                                           rSlot, rSlot);
                                }
                            }
                            const keel::usize callIdx = chunk_.code.size();
                            emit(Instruction::make_abcde(
                                OpCode::CALL, resReg, argBase, keel::as<keel::u16>(nargs), funcIdx, 1u));
                            recordCallArgNames(call1, callIdx);
                            emitAB(outConj ? OpCode::CTRANSPOSE : OpCode::TRANSPOSE, resReg, resReg);
                        } else {
                            const keel::i32 permFnIdx  = addStringConstant("permute");
                            const keel::i32 outerFnIdx = addStringConstant(outerPermFn);
                            const keel::u16 permInReg  = compileNode(inPermNode);
                            for (keel::usize k = 0u; k < nargs; ++k) {
                                if ((t1Mask & keel::as<keel::u16>(1u << k)) != 0u) {
                                    const keel::u16 rSlot = keel::as<keel::u16>(argBase + k);
                                    const keel::u16 pBase = keel::as<keel::u16>(nextReg_);
                                    const keel::u16 p0    = tempReg();
                                    const keel::u16 p1    = tempReg();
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
                            const keel::u16 permOutReg =
                                (outerPermFn == "ipermute") ? permInReg : compileNode(outPermNode);
                            const keel::u16 oBase = keel::as<keel::u16>(nextReg_);
                            const keel::u16 o0    = tempReg();
                            const keel::u16 o1    = tempReg();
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
                        last = dstReg;
                        releaseTemps();
                        idx += 2u;
                        continue;
                    }
                }
            }
        }

        if (!isTopLevel_ && !inFusionFallback_ && chunkRootAst_ != nullptr && !mayClear_
            && engine_.fusionEnabled() && idx + 1u < node->children.size()) {
            auto countAstNodes = [](const auto &self, const ASTNode *n) -> keel::usize {
                if (!n) return 0u;
                keel::usize c = 1u;
                for (const auto &ch : n->children) c += self(self, ch.get());
                for (const auto &br : n->branches) {
                    c += self(self, br.cond.get());
                    c += self(self, br.body.get());
                }
                if (n->elseBranch) c += self(self, n->elseBranch.get());
                return c;
            };
            auto collectIdents = [](const auto &self, const ASTNode *n,
                                    keel::Array<keel::StringRef> &out) -> void {
                if (!n) return;
                if (n->type == NodeType::IDENTIFIER) {
                    out.push_back(n->strValue.as_ref());
                } else {
                    for (const auto &ch : n->children) self(self, ch.get(), out);
                }
            };
            struct SubstEntry {
                keel::String name;
                const ASTNode *ast = nullptr;
            };
            auto findSubst = [](const keel::Array<SubstEntry> &sub, keel::StringRef nm) noexcept -> const ASTNode * {
                for (const auto &e : sub) {
                    if (e.name == nm) return e.ast;
                }
                return nullptr;
            };
            auto setSubst = [](keel::Array<SubstEntry> &sub, const keel::String &nm, const ASTNode *ast) {
                for (auto &e : sub) {
                    if (e.name == nm) { e.ast = ast; return; }
                }
                sub.push_back(SubstEntry{nm.clone(), ast});
            };
            auto cloneSubst = [&](const auto &self, const ASTNode *n,
                                  const keel::Array<SubstEntry> &sub,
                                  keel::usize &budget) -> ASTNodePtr {
                if (!n || budget == 0u) return nullptr;
                --budget;
                if (n->type == NodeType::IDENTIFIER && !sub.empty()) {
                    if (const ASTNode *hit = findSubst(sub, n->strValue)) {
                        keel::Array<SubstEntry> emptySub;
                        return self(self, hit, emptySub, budget);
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
                    ASTNodePtr cc = self(self, ch.get(), sub, budget);
                    if (!cc) return nullptr;
                    copy->children.push_back(keel::move(cc));
                }
                return copy;
            };
            auto varUsedInSubstTree = [](const auto &self, const ASTNode *n,
                                         keel::StringRef var) -> bool {
                if (!n) return false;
                if (n->type == NodeType::IDENTIFIER && n->strValue == var) return true;
                for (const auto &ch : n->children) {
                    if (self(self, ch.get(), var)) return true;
                }
                return false;
            };

            auto isCoalesceSafeRhs = [](const ASTNode *n) -> bool {
                if (!n) return false;
                if (n->type == NodeType::BINARY_OP) return true;
                if (n->type == NodeType::UNARY_OP && n->strValue == "-") return true;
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
            };
            auto varUsedAsUnsafeBase = [](const auto &self, const ASTNode *n,
                                          keel::StringRef var) -> bool {
                if (!n) return false;
                if ((n->type == NodeType::FIELD_ACCESS || n->type == NodeType::DYNAMIC_FIELD_ACCESS
                     || n->type == NodeType::INDEX || n->type == NodeType::CELL_INDEX
                     || n->type == NodeType::CALL)
                    && !n->children.empty() && n->children[0]
                    && n->children[0]->type == NodeType::IDENTIFIER
                    && n->children[0]->strValue == var) {
                    return true;
                }
                for (const auto &ch : n->children) {
                    if (self(self, ch.get(), var)) return true;
                }
                for (const auto &br : n->branches) {
                    if (self(self, br.cond.get(), var) || self(self, br.body.get(), var))
                        return true;
                }
                if (n->elseBranch && self(self, n->elseBranch.get(), var))
                    return true;
                return false;
            };

            const ASTNode *sFirst = node->children[idx].get();
            if (sFirst && sFirst->type == NodeType::ASSIGN && sFirst->suppressOutput
                && sFirst->children.size() == 2 && sFirst->children[0]
                && sFirst->children[0]->type == NodeType::IDENTIFIER
                && isCoalesceSafeRhs(sFirst->children[1].get())) {
                keel::Array<SubstEntry> subst;
                keel::Array<ASTNodePtr> ownedFolded;
                keel::Array<keel::StringRef> elimVars;
                keel::Array<keel::String> taintedInputs;
                keel::usize bestEnd = 0u;
                ASTNodePtr bestSynthAssign;

                const keel::usize maxEnd = keel::min(node->children.size() - 1u, idx + 15u);
                for (keel::usize k = idx; k <= maxEnd; ++k) {
                    const ASTNode *sk = node->children[k].get();
                    if (!sk || sk->type != NodeType::ASSIGN || sk->children.size() != 2
                        || !sk->children[0] || sk->children[0]->type != NodeType::IDENTIFIER
                        || !sk->children[1] || refsTopLevelEnd(sk->children[1].get())
                        || !isCoalesceSafeRhs(sk->children[1].get())) {
                        break;
                    }
                    const keel::String &lhsName = sk->children[0]->strValue;
                    if (lhsName == "nargin" || lhsName == "nargout" || lhsName == "ans"
                        || isSpecialVarBinding(lhsName) || isParamOrReturn(lhsName)) {
                        if (k == idx || !isParamOrReturn(lhsName) || isSpecialVarBinding(lhsName))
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
                    ASTNodePtr foldedRhs = cloneSubst(cloneSubst, sk->children[1].get(), subst, budget);
                    if (!foldedRhs || countAstNodes(countAstNodes, foldedRhs.get()) > 280u)
                        break;
                    const ASTNode *keptFolded = foldedRhs.get();
                    ownedFolded.push_back(keel::move(foldedRhs));

                    if (k > idx) {
                        bool allDeadOutside = true;
                        for (keel::StringRef ev : elimVars) {
                            if (ev == lhsName && isParamOrReturn(lhsName)) {
                                allDeadOutside = false;
                                break;
                            }
                            bool hasDyn = false;
                            const keel::usize totalC =
                                countIdentInTree(countIdentInTree, chunkRootAst_, ev, hasDyn);
                            if (hasDyn) {
                                allDeadOutside = false;
                                break;
                            }
                            keel::usize winC = 0u;
                            bool dummyDyn = false;
                            for (keel::usize m = idx; m <= k; ++m)
                                winC += countIdentInTree(countIdentInTree, node->children[m].get(), ev, dummyDyn);
                            if (totalC != winC || winC < 2u) {
                                allDeadOutside = false;
                                break;
                            }
                            for (keel::usize m = idx + 1u; m <= k; ++m) {
                                if (varUsedAsUnsafeBase(varUsedAsUnsafeBase, node->children[m]->children[1].get(), ev)) {
                                    allDeadOutside = false;
                                    break;
                                }
                            }
                            if (!allDeadOutside) break;
                        }
                        bool chainConnected = allDeadOutside;
                        for (keel::usize m = idx; m < k && chainConnected; ++m) {
                            const ASTNode *sm = node->children[m].get();
                            const keel::String &vm = sm->children[0]->strValue;
                            bool reachesNext = false;
                            for (keel::usize n = m + 1u; n <= k; ++n) {
                                if (varUsedInSubstTree(varUsedInSubstTree, node->children[n]->children[1].get(), vm)) {
                                    reachesNext = true;
                                    break;
                                }
                            }
                            if (!reachesNext) chainConnected = false;
                        }
                        if (chainConnected && engine_.tryMatchTreeFusion(keptFolded)) {
                            keel::usize copyBudget = 320u;
                            keel::Array<SubstEntry> emptySub;
                            ASTNodePtr rhsCopy = cloneSubst(cloneSubst, keptFolded, emptySub, copyBudget);
                            if (rhsCopy) {
                                auto synth = keel::make_unique<ASTNode>();
                                synth->type = NodeType::ASSIGN;
                                synth->line = sk->line;
                                synth->col = sk->col;
                                synth->suppressOutput = sk->suppressOutput;
                                auto lhsClone = keel::make_unique<ASTNode>();
                                lhsClone->type = NodeType::IDENTIFIER;
                                lhsClone->line = sk->children[0]->line;
                                lhsClone->col = sk->children[0]->col;
                                lhsClone->strValue = lhsName.clone();
                                synth->children.push_back(keel::move(lhsClone));
                                synth->children.push_back(keel::move(rhsCopy));
                                bestEnd = k;
                                bestSynthAssign = keel::move(synth);
                            }
                        }
                    }

                    if (!sk->suppressOutput || isParamOrReturn(lhsName))
                        break;
                    setSubst(subst, lhsName, keptFolded);
                    bool alreadyInElim = false;
                    for (keel::StringRef ev : elimVars) {
                        if (ev == lhsName) { alreadyInElim = true; break; }
                    }
                    if (!alreadyInElim)
                        elimVars.push_back(lhsName.as_ref());
                    keel::Array<keel::StringRef> ids;
                    collectIdents(collectIdents, keptFolded, ids);
                    for (keel::StringRef id : ids)
                        taintedInputs.push_back(keel::String(id));
                }

                if (bestEnd > idx && bestSynthAssign) {
                    last = compileNode(bestSynthAssign.get());
                    releaseTemps();
                    idx = bestEnd;
                    continue;
                }
            }
        }

        last = compileNode(node->children[idx].get());
        releaseTemps();
    }
    return last;
}

// Phase 2: Control flow
// ============================================================

keel::u16 Compiler::compileIf(const ASTNode *node)
{
    constRegCache_.clear(); scalarRegs_.reset(); // branches may skip LOAD_CONST
    // branches: Array<ASTBranch{cond, body}>
    // elseBranch: optional else body
    //
    // Compiled as:
    //   eval cond1
    //   JMP_FALSE cond1 → L_next1
    //   body1
    //   JMP → L_end
    // L_next1:
    //   eval cond2
    //   JMP_FALSE cond2 → L_next2
    //   body2
    //   JMP → L_end
    // L_next2:
    //   else body
    // L_end:

    keel::Array<keel::usize> endJumps; // positions of JMP → L_end
    RegBitset savedDefined{definedRegs_.words.clone()};

    for (keel::usize i = 0; i < node->branches.size(); ++i) {
        const auto &branch = node->branches[i];

        // Clear cache: previous branch body may have been skipped
        constRegCache_.clear(); scalarRegs_.reset();
        definedRegs_.words = savedDefined.words.clone();
        // Compile condition (anchor branch control-flow opcodes on this branch's condition)
        if (branch.cond && branch.cond->line > 0) {
            currentLoc_ = {branch.cond->line, branch.cond->col};
        }
        keel::u16 condReg = compileNode(branch.cond.get());

        // JMP_FALSE to next branch (placeholder)
        keel::usize skipPos = currentPos();
        emitAD(OpCode::JMP_FALSE, condReg, 0);

        // Compile body
        compileNode(branch.body.get());

        // JMP to end (skip remaining branches) — unless this is the last branch with no else
        if (i < node->branches.size() - 1 || node->elseBranch) {
            endJumps.push_back(currentPos());
            emitD(OpCode::JMP, 0); // placeholder
        }

        // Patch the JMP_FALSE to jump here (next branch)
        patchJump(skipPos, currentPos() - skipPos);
    }

    // Compile else branch if present
    if (node->elseBranch) {
        constRegCache_.clear(); scalarRegs_.reset();
        definedRegs_.words = savedDefined.words.clone();
        compileNode(node->elseBranch.get());
    }

    // Emit NOP for the 'end' keyword so breakpoints on it fire
    keel::usize endNopPos = currentPos();
    if (node->endLine > 0) {
        currentLoc_ = {node->endLine, 1};
        emitNone(OpCode::NOP);
    }

    // Patch all end jumps to the NOP (all branches converge here)
    for (keel::usize pos : endJumps) {
        patchJump(pos, endNopPos - pos);
    }

    constRegCache_.clear(); scalarRegs_.reset(); // don't know which branch ran
    definedRegs_ = keel::move(savedDefined);
    return 0;
}

// ============================================================
// Switch/case
// ============================================================
keel::u16 Compiler::compileSwitch(const ASTNode *node)
{
    constRegCache_.clear(); scalarRegs_.reset();
    // AST: children[0] = switch expression
    //      branches = Array<ASTBranch{case_expr, case_body}>
    //      elseBranch = otherwise body (optional)
    //
    // Compiled as chain of EQ + JMP_FALSE (like if/elseif):
    //   eval switch_val → rSV
    //   eval case1_val → rCV
    //   EQ rCmp, rSV, rCV
    //   JMP_FALSE rCmp → L_next1
    //   body1
    //   JMP → L_end
    // L_next1:
    //   eval case2_val → rCV
    //   EQ rCmp, rSV, rCV
    //   JMP_FALSE rCmp → L_next2
    //   body2
    //   JMP → L_end
    // L_next2:
    //   otherwise body
    // L_end:

    // Compile switch expression
    keel::u16 switchReg = compileNode(node->children[0].get());

    // Temp register for comparison result
    keel::u16 cmpReg = tempReg();

    keel::Array<keel::usize> endJumps;
    RegBitset savedDefined{definedRegs_.words.clone()};

    for (keel::usize i = 0; i < node->branches.size(); ++i) {
        const auto &branch = node->branches[i];
        const auto &caseExpr = branch.cond;
        const auto &caseBody = branch.body;
        definedRegs_.words = savedDefined.words.clone();
        if (caseExpr && caseExpr->line > 0) {
            currentLoc_ = {caseExpr->line, caseExpr->col};
        }

        if (caseExpr->type == NodeType::CELL_LITERAL) {
            // Cell case {val1, val2, ...}: match if switchReg == any element
            // Get cell elements: may be wrapped in a BLOCK child
            const keel::Array<ASTNodePtr> *elements = &caseExpr->children;
            if (caseExpr->children.size() == 1 && caseExpr->children[0]->type == NodeType::BLOCK) {
                elements = &caseExpr->children[0]->children;
            }

            // Compile: cmpReg = (sv==el1) | (sv==el2) | ...
            keel::u16 tmpCmp = tempReg();
            // Start with false
            keel::i32 zeroIdx = addConstant(0.0);
            emitAD(OpCode::LOAD_CONST, cmpReg, zeroIdx);

            for (keel::usize ei = 0; ei < elements->size(); ++ei) {
                keel::u16 elReg = compileNode((*elements)[ei].get());
                Instruction swEq{};
                swEq.op = OpCode::EQ;
                swEq.a  = tmpCmp;
                swEq.b  = switchReg;
                swEq.c  = elReg;
                swEq.e  = 1u;
                emit(swEq);
                emitABC(OpCode::OR, cmpReg, cmpReg, tmpCmp);
            }
        } else {
            // Simple case: switch case value comparison (e=1 -> char/string strcmp, else ==)
            keel::u16 caseReg = compileNode(caseExpr.get());
            Instruction swEq{};
            swEq.op = OpCode::EQ;
            swEq.a  = cmpReg;
            swEq.b  = switchReg;
            swEq.c  = caseReg;
            swEq.e  = 1u;
            emit(swEq);
        }

        // JMP_FALSE to next case
        keel::usize skipPos = currentPos();
        emitAD(OpCode::JMP_FALSE, cmpReg, 0);

        // Compile case body
        compileNode(caseBody.get());

        // JMP to end
        if (i < node->branches.size() - 1 || node->elseBranch) {
            endJumps.push_back(currentPos());
            emitD(OpCode::JMP, 0);
        }

        // Patch JMP_FALSE
        patchJump(skipPos, currentPos() - skipPos);
    }

    // Compile otherwise
    if (node->elseBranch) {
        definedRegs_.words = savedDefined.words.clone();
        compileNode(node->elseBranch.get());
    }

    // Emit NOP for the 'end' keyword so breakpoints on it fire
    keel::usize endNopPos = currentPos();
    if (node->endLine > 0) {
        currentLoc_ = {node->endLine, 1};
        emitNone(OpCode::NOP);
    }

    // Patch end jumps
    for (keel::usize pos : endJumps) {
        patchJump(pos, endNopPos - pos);
    }

    definedRegs_ = keel::move(savedDefined);
    return 0;
}

} // namespace numkit
