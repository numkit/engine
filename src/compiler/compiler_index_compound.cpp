// src/compiler/compiler_index_compound.cpp
// Cell assignment and general compound lvalue store chains.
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

namespace {

// One link of a flattened lvalue accessor chain (root → outermost).
struct LvAcc
{
    enum Kind { Field, DynField, Index, Cell } kind = Field;
    const ASTNode *node = nullptr; // the accessor AST node
    bool structElem = false;   // Index used as an intermediate container ⇒
                               // struct-array element (`d(i).field…`)
};

} // namespace

keel::u16 Compiler::compileCellAssign(const ASTNode *node)
{
    return compileCellStore(node->children[0].get(), node->children[1].get(),
                            -1, node->suppressOutput);
}

keel::u16 Compiler::compileCellStore(const ASTNode *lhs, const ASTNode *rhs,
                                   keel::i32 inValReg, bool suppress)
{
    // lhs = CELL_INDEX node; rhs = RHS expr (used only when inValReg < 0)
    auto *target = lhs->children[0].get();
    if (target->type != NodeType::IDENTIFIER)
        throw numkit::Error("Compiler: invalid cell assignment target");

    keel::u16 cell = varRegWrite(target->strValue);
    emitUpvalLoadRawIfShared(target->strValue, cell);
    keel::u16 val = (inValReg >= 0) ? keel::as<keel::u16>(inValReg) : compileNode(rhs);

    keel::usize nidx = lhs->children.size() - 1;
    if (nidx == 1) {
        IndexContextGuard guard(*this, cell, 1);
        keel::u16 idx = compileNode(lhs->children[1].get());
        emitABC(OpCode::CELL_SET, cell, idx, val);
    } else if (nidx == 2) {
        IndexContextGuard guard(*this, cell, 2);
        keel::u16 row = compileNode(lhs->children[1].get());
        guard.setDim(1);
        keel::u16 col = compileNode(lhs->children[2].get());
        emit(Instruction::make_abcde(OpCode::CELL_SET_2D, cell, row, col, 0, val));
    } else {
        // ND cell assign
        IndexContextGuard guard(*this, cell, keel::as<keel::u16>(nidx));
        keel::Array<keel::u16> idxRegs;
        for (keel::usize i = 0; i < nidx; ++i) {
            idxRegs.push_back(compileNode(lhs->children[1 + i].get()));
            if (i + 1 < nidx)
                guard.setDim(keel::as<keel::u16>(i + 1));
        }
        keel::u16 base = nextReg_;
        for (keel::usize i = 0; i < nidx; ++i) {
            keel::u16 slot = tempReg();
            if (idxRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, idxRegs[i]);
        }
        keel::u16 safeVal = tempReg();
        if (val != safeVal)
            emitAB(OpCode::MOVE, safeVal, val);
        emit(Instruction::make_abcde(OpCode::CELL_SET_ND,
                                     cell,
                                     base,
                                     keel::as<keel::u16>(nidx),
                                     0,
                                     safeVal));
    }

    emitUpvalStoreIfShared(target->strValue, cell);
    if (!mayClear_)
        definedRegs_.set(cell);
    if (!suppress) {
        keel::i32 nameIdx = addStringConstant(target->strValue);
        emitAD(OpCode::DISPLAY, cell, nameIdx);
    }

    return cell;
}

// Dispatch an already-materialised value register into any lvalue target.
// Used by compileMultiAssign for complex outputs (`[s.f, a(i)] = ...`).
void Compiler::compileStoreLValue(const ASTNode *target, keel::u16 valReg, bool suppress)
{
    if (target->type != NodeType::IDENTIFIER && needsGeneralLValuePath(target)) {
        compileLValueStore(target, nullptr, keel::as<keel::i32>(valReg), suppress);
        return;
    }
    switch (target->type) {
    case NodeType::IDENTIFIER: {
        keel::u16 dst = varRegWrite(target->strValue);
        if (dst != valReg)
            emitAB(OpCode::MOVE, dst, valReg);
        if (scalarRegs_.test(valReg))
            scalarRegs_.set(dst);
        else
            scalarRegs_.reset(dst);
        if (!mayClear_)
            definedRegs_.set(dst);
        emitUpvalStoreIfShared(target->strValue, dst);
        if (!suppress) {
            keel::i32 nameIdx = addStringConstant(target->strValue);
            emitAD(OpCode::DISPLAY, dst, nameIdx);
        }
        break;
    }
    case NodeType::CALL:
    case NodeType::INDEX:
        compileIndexStore(target, nullptr, valReg, suppress);
        break;
    case NodeType::FIELD_ACCESS:
        compileFieldStore(target, nullptr, valReg, suppress);
        break;
    case NodeType::CELL_INDEX:
        compileCellStore(target, nullptr, valReg, suppress);
        break;
    case NodeType::DYNAMIC_FIELD_ACCESS: {
        // s.(expr) = val
        auto *objNode = target->children[0].get();
        if (objNode->type != NodeType::IDENTIFIER)
            throw numkit::Error("Compiler: dynamic field assign requires identifier target");
        keel::u16 obj = varRegWrite(objNode->strValue);
        emitUpvalLoadRawIfShared(objNode->strValue, obj);
        keel::u16 nameReg = compileNode(target->children[1].get());
        emitABC(OpCode::FIELD_SET_DYN, obj, nameReg, valReg);
        emitUpvalStoreIfShared(objNode->strValue, obj);
        if (!mayClear_)
            definedRegs_.set(obj);
        if (!suppress) {
            keel::i32 dispIdx = addStringConstant(objNode->strValue);
            emitAD(OpCode::DISPLAY, obj, dispIdx);
        }
        break;
    }
    default:
        throw numkit::Error("Compiler: unsupported multi-assign target");
    }
}

bool Compiler::needsGeneralLValuePath(const ASTNode *lhs) const
{
    switch (lhs->type) {
    case NodeType::INDEX:
        return false; // `name(idx)` — root-level, simple
    // index-assign: simple iff the indexed object is a bare identifier
    case NodeType::CALL:
    case NodeType::CELL_INDEX:
    case NodeType::DYNAMIC_FIELD_ACCESS:
        return lhs->children[0]->type != NodeType::IDENTIFIER;
    case NodeType::FIELD_ACCESS: {
        const ASTNode *cur = lhs;
        keel::i32 fieldChainLen = 0;
        while (cur->type == NodeType::FIELD_ACCESS) {
            ++fieldChainLen;
            cur = cur->children[0].get();
        }
        if (cur->type == NodeType::IDENTIFIER)
            return false; // a.b.c — compileFieldStore handles nested fields
        if (cur->type == NodeType::CALL && fieldChainLen == 1
            && cur->children.size() == 2 // exactly one subscript
            && cur->children[0]->type == NodeType::IDENTIFIER)
            return false; // d(i).field — struct-elem fast branch (1-D only)
        return true;
    }
    default:
        return false;
    }
}


keel::u16 Compiler::compileLValueStore(const ASTNode *lhs, const ASTNode *rhsNode,
                                     keel::i32 inValReg, bool suppress)
{
    if (lhs != skipSubsasgnChainLhs_) {
        keel::u16 chainRoot = 0;
        if (tryCompileChainedSubsasgn(lhs, rhsNode, inValReg, suppress, chainRoot))
            return chainRoot;
    }

    // ── Flatten the accessor chain (root → outermost) ──
    keel::Array<LvAcc> acc;
    const ASTNode *cur = lhs;
    for (;;) {
        if (cur->type == NodeType::FIELD_ACCESS)
            acc.push_back({LvAcc::Field, cur, false});
        else if (cur->type == NodeType::DYNAMIC_FIELD_ACCESS)
            acc.push_back({LvAcc::DynField, cur, false});
        else if (cur->type == NodeType::CALL)
            acc.push_back({LvAcc::Index, cur, false});
        else if (cur->type == NodeType::CELL_INDEX)
            acc.push_back({LvAcc::Cell, cur, false});
        else
            break;
        cur = cur->children[0].get();
    }
    if (cur->type != NodeType::IDENTIFIER)
        throw numkit::Error("Compiler: unsupported lvalue root");
    keel::reverse(acc.begin(), acc.end());
    const keel::usize n = acc.size();
    // A paren-index that is NOT the final accessor indexes into a
    // struct array to reach an element used as a container for the rest
    // of the chain (`d(i).a.b`).
    for (keel::usize k = 0; k + 1 < n; ++k)
        if (acc[k].kind == LvAcc::Index)
            acc[k].structElem = true;

    // Value to store (multi-assign output register, or compile the RHS).
    keel::u16 val = (inValReg >= 0) ? keel::as<keel::u16>(inValReg) : compileNode(rhsNode);

    keel::u16 rootReg = varRegWrite(cur->strValue);
    emitUpvalLoadRawIfShared(cur->strValue, rootReg);

    // regs[k] = container that accessor k applies to (regs[0] = root).
    keel::Array<keel::u16> regs;
    regs.resize(n + 1, 0);
    regs[0] = rootReg;
    // Per-accessor subscripts packed into a consecutive register block
    // [idxBase, idxBase+idxN) (for the (base, nargs) opcodes), or a
    // dynamic-field-name register. Computed once in the forward pass and
    // reused for write-back so `end` / side-effecting subscripts evaluate
    // exactly once.
    keel::Array<keel::u16> idxBase, idxN, nameReg;
    idxBase.resize(n, 0);
    idxN.resize(n, 0);
    nameReg.resize(n, 0);

    auto compileIdxArgs = [&](keel::usize k) {
        const ASTNode *node = acc[k].node;
        keel::usize nargs = node->children.size() - 1; // children[0] is the object
        keel::Array<keel::u16> tmp;
        {
            IndexContextGuard guard(*this, regs[k], keel::as<keel::u16>(nargs));
            for (keel::usize a = 0; a < nargs; ++a) {
                if (a > 0)
                    guard.setDim(keel::as<keel::u16>(a));
                tmp.push_back(compileNode(node->children[a + 1].get()));
            }
        }
        idxN[k] = keel::as<keel::u16>(nargs);
        if (nargs == 1) {
            idxBase[k] = tmp[0]; // single subscript is trivially "consecutive"
        } else {
            keel::u16 base = nextReg_;
            for (keel::usize a = 0; a < nargs; ++a) {
                keel::u16 slot = tempReg();
                if (tmp[a] != slot)
                    emitAB(OpCode::MOVE, slot, tmp[a]);
            }
            idxBase[k] = base;
        }
    };

    // ── Forward pass: compute subscripts and load intermediate containers ──
    for (keel::usize k = 0; k < n; ++k) {
        if (acc[k].kind == LvAcc::DynField)
            nameReg[k] = compileNode(acc[k].node->children[1].get());
        else if (acc[k].kind != LvAcc::Field)
            compileIdxArgs(k);

        if (k + 1 < n) {
            keel::u16 dst = tempReg();
            switch (acc[k].kind) {
            case LvAcc::Field: {
                keel::i32 nameIdx = addStringConstant(acc[k].node->strValue);
                emitABC(OpCode::FIELD_GET_OR_CREATE, dst, regs[k], 0);
                chunk_.code.back().d = nameIdx;
                break;
            }
            case LvAcc::DynField:
                emitABC(OpCode::FIELD_GET_OR_CREATE_DYN, dst, regs[k], nameReg[k]);
                break;
            case LvAcc::Index: // intermediate ⇒ struct-array element (any rank)
                emit(Instruction::make_abcde(OpCode::STRUCT_ELEM_GET_OR_CREATE,
                                             dst, regs[k], idxBase[k], 0, idxN[k]));
                break;
            case LvAcc::Cell:
                emit(Instruction::make_abcde(OpCode::CELL_GET_OR_CREATE,
                                             dst, regs[k], idxBase[k], 0, idxN[k]));
                break;
            }
            regs[k + 1] = dst;
        }
    }

    // emitSet: apply accessor k as a SET on regs[k] with `value`.
    auto emitSet = [&](keel::usize k, keel::u16 value) {
        const keel::u16 b = idxBase[k], na = idxN[k];
        switch (acc[k].kind) {
        case LvAcc::Field: {
            keel::i32 nameIdx = addStringConstant(acc[k].node->strValue);
            emitABC(OpCode::FIELD_SET, regs[k], value, 0);
            chunk_.code.back().d = nameIdx;
            break;
        }
        case LvAcc::DynField:
            emitABC(OpCode::FIELD_SET_DYN, regs[k], nameReg[k], value);
            break;
        case LvAcc::Cell:
            if (na == 1)
                emitABC(OpCode::CELL_SET, regs[k], b, value);
            else if (na == 2)
                emit(Instruction::make_abcde(OpCode::CELL_SET_2D, regs[k],
                                             b, b + 1, 0, value));
            else
                emit(Instruction::make_abcde(OpCode::CELL_SET_ND, regs[k],
                                             b, na, 0, value));
            break;
        case LvAcc::Index:
            if (acc[k].structElem) {
                emit(Instruction::make_abcde(OpCode::STRUCT_ELEM_SET, regs[k],
                                             b, na, 0, value));
            } else if (na == 1) {
                emitABC(OpCode::INDEX_SET, regs[k], b, value);
            } else if (na == 2) {
                emit(Instruction::make_abcde(OpCode::INDEX_SET_2D, regs[k],
                                             b, b + 1, 0, value));
            } else {
                emit(Instruction::make_abcde(OpCode::INDEX_SET_ND, regs[k],
                                             b, na, 0, value));
            }
            break;
        }
    };

    // ── Unshare non-aliased intermediate containers before mutating regs[n-1] ──
    for (keel::usize k = 0; k + 1 < n; ++k) {
        switch (acc[k].kind) {
        case LvAcc::Field: {
            keel::i32 nameIdx = addStringConstant(acc[k].node->strValue);
            emitABC(OpCode::LVAL_UNSHARE_FIELD, regs[k + 1], regs[k], 0);
            chunk_.code.back().d = nameIdx;
            break;
        }
        case LvAcc::DynField:
            emit(Instruction::make_abcde(OpCode::LVAL_UNSHARE_FIELD, regs[k + 1],
                                         regs[k], 1, 0, nameReg[k]));
            break;
        case LvAcc::Cell:
            emit(Instruction::make_abcde(OpCode::LVAL_UNSHARE_CELL, regs[k + 1],
                                         regs[k], idxBase[k], 0, idxN[k]));
            break;
        case LvAcc::Index:
            break;
        }
    }

    // ── Final write on the deepest container, then write-back up. ──
    emitSet(n - 1, val);
    for (keel::usize k = n - 1; k-- > 0;)
        emitSet(k, regs[k + 1]);

    emitUpvalStoreIfShared(cur->strValue, rootReg);
    if (!mayClear_)
        definedRegs_.set(rootReg);
    if (!suppress) {
        keel::i32 nameIdx = addStringConstant(cur->strValue);
        emitAD(OpCode::DISPLAY, rootReg, nameIdx);
    }
    return rootReg;
}

} // namespace numkit
