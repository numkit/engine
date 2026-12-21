// src/compiler/stmt.cpp
// Statement, assignment, and multi-assignment compilation.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/utf8.h>
#include "compiler/chunk_compiler.hpp"
#include "compiler/internal.hpp"
#include "common/stack_guard.hpp"
#include <numkit/value/error.hpp>

namespace numkit {

// ============================================================
// Global / Persistent
// ============================================================
keel::u16 ChunkCompiler::compileGlobalPersistent(const ASTNode *node)
{
    const bool isGlobal = (node->type == NodeType::GLOBAL_STMT);
    if (!isGlobal && isTopLevel_) {
        keel::u16 msgReg = tempReg();
        keel::i32 msgIdx = addStringConstant(
            "persistent declarations are only allowed inside functions");
        emitAD(OpCode::LOAD_STRING, msgReg, msgIdx);
        emitA(OpCode::THROW, msgReg);
        return msgReg;
    }
    for (const auto &name : node->paramNames) {
        varRegWrite(name); // allocate register, mark as assigned
        if (isGlobal) {
            if (keel::find(chunk_.globalNames.begin(), chunk_.globalNames.end(), name)
                == chunk_.globalNames.end()) {
                chunk_.globalNames.push_back(name.clone());
            }
            chunk_.ownGlobalDecls.push_back(name.clone());
        } else {
            if (keel::find(chunk_.persistentNames.begin(), chunk_.persistentNames.end(), name)
                == chunk_.persistentNames.end()) {
                chunk_.persistentNames.push_back(name.clone());
            }
        }
    }
    return 0;
}

keel::u16 ChunkCompiler::compileExprStmt(const ASTNode *node)
{
    auto *child = node->children[0].get();

    // Expression statements are nargout=0 context for top-level calls —
    // functions should not produce output values (tic, figure, fprintf, etc.).
    // Non-call expressions (e.g. `1 + numel(dir(p))`) evaluate operands in
    // value context (nargout=1).
    const keel::u16 stmtNargout =
        node->captureResult
            ? 1
            : ((child->type == NodeType::CALL
                || child->type == NodeType::COMMAND_CALL
                || child->type == NodeType::IDENTIFIER)
                   ? 0
                   : 1);
    struct NargoutGuard
    {
        keel::u16 &ref;
        keel::u16 saved;
        NargoutGuard(keel::u16 &r, keel::u16 v)
            : ref(r)
            , saved(r)
        {
            ref = v;
        }
        ~NargoutGuard() { ref = saved; }
    } nargoutGuard(nargoutContext_, stmtNargout);

    // Reference display / ans rule:
    //   - A bare read of a user variable (`v` on a line by itself) displays
    //     using the variable's own name and does NOT overwrite `ans`.
    //   - Any other expression (`5+3`, `sin(0.5)`, `pi`, function call, …)
    //     stores its result into `ans` and displays with the label "ans".
    //   - Display happens only when the statement isn't suppressed by `;`;
    //     the `ans` store happens regardless.
    //
    // "User variable" is classified by storage location, not by varRegisters_
    // (preImport brings even built-ins into the chunk's register file now,
    // so we can't use that as the signal). Instead:
    //   - At top level, ask the base workspace directly: getLocal() returns
    //     non-null only for actual workspace locals, never for the
    //     inherited constantsEnv_ entries (pi, eps, …). A shadow
    //     (`pi = 5; pi`) therefore counts as a user variable.
    //   - Inside a function, varRegisters_ holds params + locals + preImport
    //     constants; exclude the reserved names so pi/nargin/… still hit
    //     the ans path.
    bool bareUserVar = false;
    keel::StringRef displayName;
    if (child->type == NodeType::IDENTIFIER) {
        const keel::String &name = child->strValue;
        if (isTopLevel_) {
            if (host_.hasWorkspaceLocalVar(name)) {
                const Value *local = host_.lookupWorkspaceVar(name);
                if (local && !local->isUnset() && !local->isDeleted())
                    bareUserVar = true; // empty `[]` is a defined value: `x=[]; x` shows x, not ans
            }
        } else {
            if ((varRegisters_.contains(name) || upvalueRegs_.contains(name))
                && !host_.isReservedName(name))
                bareUserVar = true;
        }
        if (bareUserVar)
            displayName = name.as_ref();
    }

    if (!bareUserVar && child->type == NodeType::IDENTIFIER) {
        const keel::String &name = child->strValue;
        bool isKnownVar = varRegisters_.contains(name) || upvalueRegs_.contains(name);

        // Also check workspaceEnv for variables from previous eval() calls
        if (!isKnownVar && isTopLevel_ && !host_.isReservedName(name)) {
            const Value *existing = host_.lookupWorkspaceVar(name);
            if (existing && !existing->isUnset() && !existing->isDeleted())
                isKnownVar = true;
        }

        if (!isKnownVar) {
            if (const NestedFuncInfo *nit = nestedFuncInfo_.get(name)) {
                keel::u16 argBase = keel::as<keel::u16>(nextReg_);
                for (const auto &uvName : nit->upvalueNames) {
                    keel::u16 slot = tempReg();
                    const keel::u16 *boxPtr = allScopeUpvalueBoxRegs_.get(uvName);
                    if (!boxPtr)
                        throw numkit::Error("Compiler: missing upvalue box register");
                    keel::u16 boxReg = *boxPtr;
                    if (boxReg != slot)
                        emitAB(OpCode::MOVE, slot, boxReg);
                }
                keel::u16 dst = tempReg();
                keel::i32 funcIdx = addStringConstant(nit->compiledName);
                emit(Instruction::make_abcde(OpCode::CALL, dst, argBase,
                                             keel::as<keel::u16>(nit->upvalueNames.size()),
                                             funcIdx, node->captureResult ? 1 : 0));
                if (node->captureResult)
                    return dst;
                if (!node->suppressOutput) {
                    keel::i32 nameIdx = addStringConstant("ans");
                    emitAD(OpCode::DISPLAY, dst, nameIdx);
                }
                keel::u16 ansReg = varRegWrite("ans");
                emitABC(OpCode::COLLAPSE, ansReg, dst, 1);
                emitUpvalStoreIfShared("ans", ansReg);
                return ansReg;
            }
            if (const keel::StringRef sub = resolveFileSubfunc(name);
                !sub.empty() && !mayInjectVars_) {
                keel::u16 argBase = nextReg_;
                keel::u16 dst = tempReg();
                keel::i32 funcIdx = addStringConstant(sub);
                emit(Instruction::make_abcde(OpCode::CALL, dst, argBase, 0,
                                             funcIdx, node->captureResult ? 1 : 0));
                if (node->captureResult)
                    return dst;
                if (!node->suppressOutput) {
                    keel::i32 nameIdx = addStringConstant("ans");
                    emitAD(OpCode::DISPLAY, dst, nameIdx);
                }
                keel::u16 ansReg = varRegWrite("ans");
                emitABC(OpCode::COLLAPSE, ansReg, dst, 1);
                emitUpvalStoreIfShared("ans", ansReg);
                return ansReg;
            }
        }

        bool knownCallable = !isKnownVar && !mayInjectVars_
            && (host_.isKnownLeafName(name) || host_.hasFunction(name));
        if (!isKnownVar && !mayInjectVars_ && !knownCallable) {
            // lookupUserFunction may register a script or classdef .m file as an
            // external callable while returning nullptr; re-check hasFunction after.
            if (host_.hasOrLoadUserFunctionInWorkspace(name)
                || host_.hasFunction(name)) {
                knownCallable = true;
            }
        }
        if (knownCallable) {
            // Workspace builtins inside functions -> opcodes (statement nargout=0 only)
            if (!isTopLevel_ && !node->captureResult) {
                if (name == "who") {
                    emitAB(OpCode::WHO, 0, 0);
                    return tempReg();
                }
                if (name == "whos") {
                    emitAB(OpCode::WHOS, 0, 0);
                    return tempReg();
                }
                if (name == "clear") {
                    for (auto [vname, reg] : varRegisters_) {
                        if (!host_.isReservedName(vname)) {
                            emitA(OpCode::CLEAR_VAR, reg);
                            emitUpvalStoreIfShared(vname, reg);
                        }
                    }
                    if (!mayInjectVars_)
                        return tempReg();
                }
                if (name == "exist") {
                    // exist (no args) — error, but let it go to CALL
                }
            } else if (name == "clear") {
                for (auto [vname, reg] : varRegisters_) {
                    if (!host_.isReservedName(vname)) {
                        emitA(OpCode::CLEAR_VAR, reg);
                        emitUpvalStoreIfShared(vname, reg);
                    }
                }
            }

            // Compile as zero-arg CALL (nargout=1 when result is captured by eval/evalin).
            keel::u16 argBase = nextReg_;
            keel::u16 dst = tempReg();
            keel::i32 funcIdx = addStringConstant(name);
            emit(Instruction::make_abcde(OpCode::CALL, dst, argBase, 0, funcIdx,
                                         node->captureResult ? 1 : 0));
            if (node->captureResult)
                return dst;

            // Anonymous call result -> bind to `ans` (preserving prior `ans` if void).
            if (!node->suppressOutput) {
                keel::i32 nameIdx = addStringConstant("ans");
                emitAD(OpCode::DISPLAY, dst, nameIdx);
            }
            keel::u16 ansReg = varRegWrite("ans");
            emitABC(OpCode::COLLAPSE, ansReg, dst, 1);
            emitUpvalStoreIfShared("ans", ansReg);
            return ansReg;
        }
    }

    if (!bareUserVar && !node->captureResult && child->type == NodeType::IDENTIFIER) {
        const ResolvedSymbol sym = resolveSymbol(child->strValue);
        if (sym.kind == ResolvedSymbol::Kind::Dynamic
            || (mayInjectVars_
                && (sym.kind == ResolvedSymbol::Kind::KnownFunc
                    || sym.kind == ResolvedSymbol::Kind::FileSubfunc))) {
            keel::u16 valReg = reserveRegs(2u);
            keel::u16 callReg = keel::as<keel::u16>(valReg + 1u);
            keel::i32 nameIdx = addStringConstant(child->strValue);
            emit(Instruction::make_abcde(OpCode::ASSERT_DEF, valReg,
                                         node->suppressOutput ? 0u : 1u, 2u, nameIdx, 0u));
            if (!node->suppressOutput) {
                keel::i32 ansIdx = addStringConstant("ans");
                emitAD(OpCode::DISPLAY, callReg, ansIdx);
            }
            keel::u16 ansReg = varRegWrite("ans");
            emitABC(OpCode::COLLAPSE, ansReg, callReg, 1u);
            emitUpvalStoreIfShared("ans", ansReg);
            emitABC(OpCode::COLLAPSE, valReg, callReg, 1u);
            return valReg;
        }
    }

    keel::u16 reg = compileNodeExpand(child);

    if (bareUserVar) {
        if (!node->suppressOutput) {
            keel::i32 nameIdx = addStringConstant(displayName);
            emitAD(OpCode::DISPLAY, reg, nameIdx);
        }
        return reg;
    }

    if (node->captureResult) {
        keel::u16 dst = tempReg();
        emitABC(OpCode::COLLAPSE, dst, reg, 1);
        return dst;
    }

    if (!node->suppressOutput) {
        keel::i32 nameIdx = addStringConstant("ans");
        emitAD(OpCode::DISPLAY, reg, nameIdx);
    }
    keel::u16 ansReg = varRegWrite("ans");
    emitABC(OpCode::COLLAPSE, ansReg, reg, 1);
    emitUpvalStoreIfShared("ans", ansReg);
    return ansReg;
}

keel::u16 ChunkCompiler::compileAssign(const ASTNode *node)
{
    auto *lhs = node->children[0].get();
    auto *rhs = node->children[1].get();

    if (lhs->type == NodeType::IDENTIFIER) {
        // ── Grow-by-one rewrite ─────────────────────────────────
        // `A = [A, x]` is the canonical incremental-build
        // pattern but compiles to a fresh O(N) HORZCAT every loop
        // iteration. Detect it and emit HORZCAT_APPEND instead, which
        // routes through Value::appendScalar (geometric capacity)
        // when the runtime shape allows — turning an O(N²) loop into
        // amortised O(N). Same observable shape semantics: the
        // HORZCAT_APPEND opcode falls back to a full two-element
        // horzcat when fast-path conditions don't hold.
        if (rhs->type == NodeType::MATRIX_LITERAL
            && rhs->children.size() == 1                            // single row
            && rhs->children[0]->children.size() == 2               // two elements
            && rhs->children[0]->children[0]->type == NodeType::IDENTIFIER
            && rhs->children[0]->children[0]->strValue == lhs->strValue
            && varRegisters_.contains(lhs->strValue)) {
            keel::u16 valReg = compileNode(rhs->children[0]->children[1].get());
            keel::u16 dst = varRegLookup(lhs->strValue);
            markAssigned(lhs->strValue);
            emitUpvalLoadRawIfShared(lhs->strValue, dst);
            emitAB(OpCode::HORZCAT_APPEND, dst, valReg);
            emitUpvalStoreIfShared(lhs->strValue, dst);
            scalarRegs_.reset(dst);  // result is no longer scalar
            if (!mayClear_)
                definedRegs_.set(dst);
            if (!node->suppressOutput) {
                keel::i32 nameIdx = addStringConstant(lhs->strValue);
                emitAD(OpCode::DISPLAY, dst, nameIdx);
            }
            return dst;
        }

        keel::u16 src = compileNode(rhs);

        // MOVE elimination: redirect last instruction to write directly to var register
        const keel::u16 *varPtr = varRegisters_.get(lhs->strValue);
        bool canEliminate = (src == nextReg_ - 1 && !chunk_.code.empty()
                             && chunk_.code.back().a == src);
        if (canEliminate) {
            OpCode lastOp = chunk_.code.back().op;
            // Only redirect arithmetic/builtin ops (not LOAD_CONST — constRegCache)
            canEliminate = (lastOp >= OpCode::ADD && lastOp <= OpCode::UPLUS)
                           || (lastOp >= OpCode::EMUL && lastOp <= OpCode::EPOW)
                           || (lastOp >= OpCode::ADD_SS && lastOp <= OpCode::NEG_S)
                           || (lastOp >= OpCode::MULADD && lastOp <= OpCode::EMULSUB)
                           || lastOp == OpCode::CALL_BUILTIN
                           || lastOp == OpCode::ROW_GET
                           || lastOp == OpCode::COL_GET;
        }

        // This node produces a write to lhs — track it for DebugWorkspace
        // regardless of which codegen path we take below.
        markAssigned(lhs->strValue);

        keel::u16 dst;
        if (canEliminate && !varPtr) {
            // First assignment: adopt temp register as the variable.
            // We MUST pin this slot in maxVarReg_ so the compileBlock
            // statement-boundary release does not later free a slot
            // that still holds the variable's value.
            varRegisters_.put(lhs->strValue.clone(), src);
            if (keel::as<keel::i32>(src) + 1 > maxVarReg_)
                maxVarReg_ = keel::as<keel::i32>(src) + 1;
            dst = src;
            // No instruction emitted, no reclaim needed — src IS the variable now
        } else if (canEliminate && varPtr) {
            // Existing variable: redirect last instruction to write to var register
            dst = *varPtr;
            chunk_.code.back().a = dst;
            nextReg_--;  // reclaim temp
            scalarRegs_.reset(src);
        } else {
            // Write site; assignedVars already updated via markAssigned()
            // above — hence the Lookup variant here.
            dst = varRegLookup(lhs->strValue);
            if (src != dst) {
                bool moveTemp = (keel::as<keel::i32>(src) >= maxVarReg_);
                if (moveTemp) {
                    for (auto [ck, cr] : constRegCache_) {
                        keel::unused(ck);
                        if (cr == src) { moveTemp = false; break; }
                    }
                }
                if (moveTemp)
                    emitABC(OpCode::MOVE, dst, src, 1);
                else
                    emitAB(OpCode::MOVE, dst, src);
            }
        }
        // Propagate scalar tracking through assignment
        if (scalarRegs_.test(src))
            scalarRegs_.set(dst);
        else
            scalarRegs_.reset(dst);
        if (!mayClear_)
            definedRegs_.set(dst);
        emitUpvalStoreIfShared(lhs->strValue, dst);

        // Display if no semicolon
        if (!node->suppressOutput) {
            keel::i32 nameIdx = addStringConstant(lhs->strValue);
            emitAD(OpCode::DISPLAY, dst, nameIdx);
        }
        return dst;
    }

    // Compound / non-identifier-rooted lvalue (`s.x(2)`, `d(i).a.b`,
    // `c{i}(2)`, `c{i}.f`, …) → general get/set write-back chain.
    if (needsGeneralLValuePath(lhs))
        return compileLValueStore(lhs, node->children[1].get(), -1, node->suppressOutput);

    if (lhs->type == NodeType::INDEX || lhs->type == NodeType::CALL) {
        return compileIndexAssign(node);
    }

    if (lhs->type == NodeType::FIELD_ACCESS) {
        return compileFieldAssign(node);
    }

    if (lhs->type == NodeType::DYNAMIC_FIELD_ACCESS) {
        // s.(expr) = val — child[0]=obj, child[1]=field name expr
        auto *objNode = lhs->children[0].get();
        if (objNode->type != NodeType::IDENTIFIER)
            throw numkit::Error("Compiler: dynamic field assign requires identifier target");
        keel::u16 obj = varRegWrite(objNode->strValue);
        emitUpvalLoadRawIfShared(objNode->strValue, obj);
        keel::u16 val = compileNode(node->children[1].get());
        keel::u16 nameReg = compileNode(lhs->children[1].get());
        emitABC(OpCode::FIELD_SET_DYN, obj, nameReg, val);
        emitUpvalStoreIfShared(objNode->strValue, obj);
        if (!mayClear_)
            definedRegs_.set(obj);
        if (!node->suppressOutput) {
            keel::i32 dispIdx = addStringConstant(objNode->strValue);
            emitAD(OpCode::DISPLAY, obj, dispIdx);
        }
        return obj;
    }

    if (lhs->type == NodeType::CELL_INDEX) {
        return compileCellAssign(node);
    }

    throw numkit::Error("Compiler: unsupported assignment target");
}

} // namespace numkit
