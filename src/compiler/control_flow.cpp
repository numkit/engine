// src/compiler/control_flow.cpp
// Block dispatch and control-flow (if/elseif/else, switch/case/otherwise) lowering.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/array.h>
#include "compiler/chunk_compiler.hpp"
#include "compiler/internal.hpp"
#include "common/stack_guard.hpp"

namespace numkit {

keel::u16 ChunkCompiler::compileBlock(const ASTNode *node)
{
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

    for (keel::usize idx = 0u; idx < node->children.size(); ++idx) {
        if (tryCompilePairedTransformStmt(node, idx, last)) {
            releaseTemps();
            continue;
        }
        if (tryCompileCoalescedFusionStmt(node, idx, last)) {
            releaseTemps();
            continue;
        }
        last = compileNode(node->children[idx].get());
        releaseTemps();
    }
    return last;
}

keel::u16 ChunkCompiler::compileIf(const ASTNode *node)
{
    constRegCache_.clear();
    scalarRegs_.reset();

    keel::Array<keel::usize> endJumps;
    RegBitset savedDefined{definedRegs_.words.clone()};

    for (keel::usize i = 0; i < node->branches.size(); ++i) {
        const auto &branch = node->branches[i];

        constRegCache_.clear();
        scalarRegs_.reset();
        definedRegs_.words = savedDefined.words.clone();
        if (branch.cond && branch.cond->line > 0)
            currentLoc_ = {branch.cond->line, branch.cond->col};
        keel::u16 condReg = compileNode(branch.cond.get());

        keel::usize skipPos = currentPos();
        emitAD(OpCode::JMP_FALSE, condReg, 0);

        compileNode(branch.body.get());

        if (i < node->branches.size() - 1 || node->elseBranch) {
            endJumps.push_back(currentPos());
            emitD(OpCode::JMP, 0);
        }

        patchJump(skipPos, currentPos() - skipPos);
    }

    if (node->elseBranch) {
        constRegCache_.clear();
        scalarRegs_.reset();
        definedRegs_.words = savedDefined.words.clone();
        compileNode(node->elseBranch.get());
    }

    keel::usize endNopPos = currentPos();
    if (node->endLine > 0) {
        currentLoc_ = {node->endLine, 1};
        emitNone(OpCode::NOP);
    }

    for (keel::usize pos : endJumps)
        patchJump(pos, endNopPos - pos);

    constRegCache_.clear();
    scalarRegs_.reset();
    definedRegs_ = keel::move(savedDefined);
    return 0;
}

keel::u16 ChunkCompiler::compileSwitch(const ASTNode *node)
{
    constRegCache_.clear();
    scalarRegs_.reset();

    keel::u16 switchReg = compileNode(node->children[0].get());
    keel::u16 cmpReg = tempReg();

    keel::Array<keel::usize> endJumps;
    RegBitset savedDefined{definedRegs_.words.clone()};

    for (keel::usize i = 0; i < node->branches.size(); ++i) {
        const auto &branch = node->branches[i];
        const auto &caseExpr = branch.cond;
        const auto &caseBody = branch.body;
        definedRegs_.words = savedDefined.words.clone();
        if (caseExpr && caseExpr->line > 0)
            currentLoc_ = {caseExpr->line, caseExpr->col};

        if (caseExpr->type == NodeType::CELL_LITERAL) {
            const keel::Array<ASTNodePtr> *elements = &caseExpr->children;
            if (caseExpr->children.size() == 1 && caseExpr->children[0]->type == NodeType::BLOCK)
                elements = &caseExpr->children[0]->children;

            keel::u16 tmpCmp = tempReg();
            keel::i32 zeroIdx = addConstant(0.0);
            emitAD(OpCode::LOAD_CONST, cmpReg, zeroIdx);

            for (keel::usize ei = 0; ei < elements->size(); ++ei) {
                keel::u16 elReg = compileNode((*elements)[ei].get());
                Instruction swEq{};
                swEq.op = OpCode::EQ;
                swEq.a = tmpCmp;
                swEq.b = switchReg;
                swEq.c = elReg;
                swEq.e = 1u;
                emit(swEq);
                emitABC(OpCode::OR, cmpReg, cmpReg, tmpCmp);
            }
        } else {
            keel::u16 caseReg = compileNode(caseExpr.get());
            Instruction swEq{};
            swEq.op = OpCode::EQ;
            swEq.a = cmpReg;
            swEq.b = switchReg;
            swEq.c = caseReg;
            swEq.e = 1u;
            emit(swEq);
        }

        keel::usize skipPos = currentPos();
        emitAD(OpCode::JMP_FALSE, cmpReg, 0);

        compileNode(caseBody.get());

        if (i < node->branches.size() - 1 || node->elseBranch) {
            endJumps.push_back(currentPos());
            emitD(OpCode::JMP, 0);
        }

        patchJump(skipPos, currentPos() - skipPos);
    }

    if (node->elseBranch) {
        definedRegs_.words = savedDefined.words.clone();
        compileNode(node->elseBranch.get());
    }

    keel::usize endNopPos = currentPos();
    if (node->endLine > 0) {
        currentLoc_ = {node->endLine, 1};
        emitNone(OpCode::NOP);
    }

    for (keel::usize pos : endJumps)
        patchJump(pos, endNopPos - pos);

    definedRegs_ = keel::move(savedDefined);
    return 0;
}

} // namespace numkit
