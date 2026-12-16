// src/compiler/compiler_control_loops.cpp
// Try/catch and loop (while, for, break, continue) statement compilation.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/utf8.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/stack_guard.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

// ============================================================
// Try/catch
// ============================================================
keel::u16 Compiler::compileTryCatch(const ASTNode *node)
{
    constRegCache_.clear(); scalarRegs_.reset();
    // AST: children[0] = try body
    //      children[1] = catch body (optional)
    //      strValue = catch variable name (e.g. "e")
    //
    // Compiled as:
    //   TRY_BEGIN catchOffset, exReg
    //   ... try body ...
    //   TRY_END
    //   JMP → L_end
    // L_catch:
    //   ... catch body ...
    // L_end:

    RegBitset savedDefined{definedRegs_.words.clone()};

    // Register for exception variable (if named)
    keel::u16 exReg = 0;
    if (!node->strValue.empty()) {
        exReg = varRegWrite(node->strValue);
    } else {
        exReg = tempReg();
    }

    // TRY_BEGIN: d = catchOffset (placeholder), a = exReg
    keel::usize tryBeginPos = currentPos();
    emitAD(OpCode::TRY_BEGIN, exReg, 0);

    // Compile try body (track activeTryDepth_ so break/continue inside try pop TRY_END)
    {
        struct TryDepthGuard {
            keel::i32 &depth;
            explicit TryDepthGuard(keel::i32 &d) : depth(d) { ++depth; }
            ~TryDepthGuard() { --depth; }
        } tryDepthGuard(activeTryDepth_);
        compileNode(node->children[0].get());
    }

    // TRY_END
    emitA(OpCode::TRY_END, 0);

    // JMP past catch body
    keel::usize endJmpPos = currentPos();
    emitD(OpCode::JMP, 0);

    // Patch TRY_BEGIN to jump here on exception
    patchJump(tryBeginPos, currentPos() - tryBeginPos);

    // Compile catch body
    definedRegs_.words = savedDefined.words.clone();
    if (!node->strValue.empty()) {
        if (!mayClear_)
            definedRegs_.set(exReg);
        emitUpvalStoreIfShared(node->strValue, exReg);
    }
    if (node->children.size() > 1) {
        compileNode(node->children[1].get());
    }
    definedRegs_ = keel::move(savedDefined);

    // Emit NOP for the 'end' keyword so breakpoints on it fire
    keel::usize endNopPos = currentPos();
    if (node->endLine > 0) {
        currentLoc_ = {node->endLine, 1};
        emitNone(OpCode::NOP);
    }

    // Patch JMP to end (land on NOP)
    patchJump(endJmpPos, endNopPos - endJmpPos);

    return 0;
}

keel::u16 Compiler::compileWhile(const ASTNode *node)
{
    constRegCache_.clear(); scalarRegs_.reset();
    // children[0] = condition, children[1] = body
    //
    // L_start:
    //   eval condition
    //   JMP_FALSE → L_end
    //   body
    //   JMP → L_start
    // L_end:

    loopStack_.push_back(LoopContext{{}, {}, false, activeTryDepth_});

    keel::usize loopStart = currentPos();

    // Compile condition
    const keel::i32 condMark = nextReg_;
    keel::u16 condReg = compileNode(node->children[0].get());

    // JMP_FALSE to end (placeholder)
    keel::usize exitPos = currentPos();
    emitAD(OpCode::JMP_FALSE, condReg, 0);

    const keel::i32 condFloor = condMark > maxVarReg_ ? condMark : maxVarReg_;
    if (nextReg_ > condFloor)
        nextReg_ = condFloor;

    // Compile body
    RegBitset savedDefined{definedRegs_.words.clone()};
    compileNode(node->children[1].get());
    definedRegs_ = keel::move(savedDefined);

    // Patch continue targets → jump to loopStart (re-evaluate condition)
    for (keel::usize pos : loopStack_.back().continuePatches) {
        patchJump(pos, loopStart - pos);
    }

    // Emit source location for the 'end' keyword so breakpoints on it fire
    if (node->endLine > 0)
        currentLoc_ = {node->endLine, 1};

    // JMP back to start
    emitD(OpCode::JMP, keel::as<keel::i32>(loopStart) - keel::as<keel::i32>(currentPos()));

    // Patch JMP_FALSE exit
    patchJump(exitPos, currentPos() - exitPos);

    // Patch break targets → jump to here (after loop)
    for (keel::usize pos : loopStack_.back().breakPatches) {
        patchJump(pos, currentPos() - pos);
    }

    loopStack_.pop_back();
    constRegCache_.clear(); scalarRegs_.reset(); // body constants may not have executed
    return 0;
}

keel::u16 Compiler::compileBreak(const ASTNode * /*node*/)
{
    if (loopStack_.empty())
        throw numkit::Error("Compiler: break outside of loop");

    keel::i32 triesToPop = activeTryDepth_ - loopStack_.back().tryDepthAtEntry;
    for (keel::i32 i = 0; i < triesToPop; ++i)
        emitA(OpCode::TRY_END, 0);

    if (loopStack_.back().isForLoop) {
        emitA(OpCode::NOP, 1);
    }

    loopStack_.back().breakPatches.push_back(currentPos());
    emitD(OpCode::JMP, 0);
    return 0;
}

keel::u16 Compiler::compileContinue(const ASTNode * /*node*/)
{
    if (loopStack_.empty())
        throw numkit::Error("Compiler: continue outside of loop");
    keel::i32 triesToPop = activeTryDepth_ - loopStack_.back().tryDepthAtEntry;
    for (keel::i32 i = 0; i < triesToPop; ++i)
        emitA(OpCode::TRY_END, 0);
    loopStack_.back().continuePatches.push_back(currentPos());
    emitD(OpCode::JMP, 0);
    return 0;
}

keel::u16 Compiler::compileFor(const ASTNode *node)
{
    // node->strValue = loop variable name
    // children[0] = range expression
    // children[1] = body
    //
    // Compiled as:
    //   eval range → rangeReg
    //   FOR_INIT varReg, rangeReg, endOffset(placeholder)
    // L_body:
    //   body
    // L_continue:
    //   FOR_NEXT varReg, backOffset  (jumps to L_body or falls through)
    // L_end:

    // Fast path: `for v = a:b` and `for v = a:s:b` — emit FOR_INIT_RANGE
    // directly so the colon range never gets materialised. Saves an
    // 8N-byte heap allocation for the common `for i = 1:N` numeric loop.
    // Bare ":" (no children) is the colon-all marker; falls through to
    // the general path.
    const ASTNode *rangeNode = node->children[0].get();
    const bool isColonRange = rangeNode->type == NodeType::COLON_EXPR
                              && (rangeNode->children.size() == 2
                                  || rangeNode->children.size() == 3);

    // Compile range expression(s) FIRST — they emit LOAD_CONST etc.
    // Then capture forInitPos so the patchJump after the body targets
    // the FOR_INIT[_RANGE] instruction itself, not whatever range
    // emission ended up first in the bytecode.
    keel::u16 startReg = 0, stopReg = 0, stepReg = kInvalidReg, rangeReg = 0;
    if (isColonRange) {
        startReg = compileNode(rangeNode->children[0].get());
        if (rangeNode->children.size() == 2) {
            stopReg = compileNode(rangeNode->children[1].get());
            stepReg = kInvalidReg;  // sentinel: implicit step=1
        } else {
            stepReg = compileNode(rangeNode->children[1].get());
            stopReg = compileNode(rangeNode->children[2].get());
        }
    } else {
        rangeReg = compileNode(rangeNode);
    }
    keel::u16 vReg = varRegWrite(node->strValue);
    loopStack_.push_back(LoopContext{{}, {}, true, activeTryDepth_});

    keel::usize forInitPos = currentPos();
    if (isColonRange) {
        // FOR_INIT_RANGE: a=vReg, b=start, c=stop, d=endOffset, e=step (or 0xFF)
        emit(Instruction::make_abcde(OpCode::FOR_INIT_RANGE,
                                     vReg, startReg, stopReg, 0, stepReg));
        scalarRegs_.set(vReg);
    } else {
        // FOR_INIT: a=varReg, b=rangeReg, d=endOffset(placeholder)
        emit(Instruction::make_abd(OpCode::FOR_INIT, vReg, rangeReg, 0));
        if (rangeNode->type == NodeType::COLON_EXPR)
            scalarRegs_.set(vReg);
    }

    keel::usize bodyStart = currentPos();
    emitUpvalStoreIfShared(node->strValue, vReg);

    // Compile body
    RegBitset savedDefined{definedRegs_.words.clone()};
    if (!mayClear_)
        definedRegs_.set(vReg);
    compileNode(node->children[1].get());
    definedRegs_ = keel::move(savedDefined);

    // Patch continue targets -> jump to FOR_NEXT
    keel::usize forNextPos = currentPos();
    for (keel::usize pos : loopStack_.back().continuePatches) {
        patchJump(pos, forNextPos - pos);
    }

    // Emit source location for the 'end' keyword so breakpoints on it fire
    if (node->endLine > 0)
        currentLoc_ = {node->endLine, 1};

    emitAD(OpCode::FOR_NEXT, vReg, 0);
    chunk_.code.back().d =
        keel::as<keel::i32>(bodyStart) - keel::as<keel::i32>(currentPos() - 1);

    // Patch FOR_INIT endOffset -> jump past FOR_NEXT
    patchJump(forInitPos, currentPos() - forInitPos);
    emitUpvalStoreIfShared(node->strValue, vReg);

    // Patch break targets → jump to here (after loop)
    for (keel::usize pos : loopStack_.back().breakPatches) {
        patchJump(pos, currentPos() - pos);
    }

    loopStack_.pop_back();
    constRegCache_.clear(); scalarRegs_.reset(); // body constants may not have executed (empty range)
    return 0;
}

} // namespace numkit
