// src/compiler/compiler_index_assign.cpp
// Indexed, struct-field, cell, and general lvalue store compilation.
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

keel::u16 Compiler::compileIndexAssign(const ASTNode *node)
{
    return compileIndexStore(node->children[0].get(), node->children[1].get(),
                             -1, node->suppressOutput);
}

keel::u16 Compiler::compileIndexStore(const ASTNode *lhs, const ASTNode *rhs,
                                    keel::i32 inValReg, bool suppress)
{
    // lhs = CALL or INDEX node; rhs = RHS expr (used only when valReg < 0)

    // For CALL: children[0] = IDENTIFIER, children[1..] = indices
    // For INDEX: strValue = name, children = indices
    keel::StringRef name;
    keel::usize nargs;
    keel::usize argOffset;

    if (lhs->type == NodeType::CALL) {
        name = lhs->children[0]->strValue.as_ref();
        nargs = lhs->children.size() - 1;
        argOffset = 1;
    } else {
        name = lhs->strValue.as_ref();
        nargs = lhs->children.size();
        argOffset = 0;
    }

    keel::u16 arr = varRegWrite(name);
    emitUpvalLoadRawIfShared(name, arr);

    // ── Fused 2D stencil/slice binary store: dst(rd, cd) = A(ra, ca) op B(rb, cb) ──
    // Eliminates all 3 intermediate submatrix allocations + index-vector allocations
    // when all 6 subscripts are ':' or pure 2-arg 'lo:hi' ranges. Falls through to
    // the exact per-op sequence if any runtime guard declines.
    keel::usize sliceFusePos = keel::Limits<keel::usize>::kMax;
    if (inValReg < 0 && nargs >= 1 && nargs <= 4 && rhs && rhs->type == NodeType::BINARY_OP
        && rhs->children.size() == 2 && engine_.fusionEnabled()) {
        keel::i32 binOpKind = -1;
        if (rhs->strValue == "+")       binOpKind = 0;
        else if (rhs->strValue == "-")  binOpKind = 1;
        else if (rhs->strValue == ".*") binOpKind = 2;
        else if (rhs->strValue == "./") binOpKind = 3;

        auto isPureBoundExpr = [](const auto &self, const ASTNode *e) -> bool {
            if (!e) return false;
            switch (e->type) {
            case NodeType::NUMBER_LITERAL:
            case NodeType::BOOL_LITERAL:
            case NodeType::END_VAL:
                return true;
            case NodeType::IDENTIFIER:
                return true;
            case NodeType::UNARY_OP:
                return (e->strValue == "-" || e->strValue == "+")
                       && e->children.size() == 1 && self(self, e->children[0].get());
            case NodeType::BINARY_OP:
                return (e->strValue == "+" || e->strValue == "-" || e->strValue == "*")
                       && e->children.size() == 2
                       && self(self, e->children[0].get())
                       && self(self, e->children[1].get());
            default:
                return false;
            }
        };

        auto isPureUnitRange = [&](const ASTNode *sub) -> bool {
            if (!sub || sub->type != NodeType::COLON_EXPR)
                return false;
            if (sub->children.empty())
                return true;
            if (sub->children.size() == 2)
                return isPureBoundExpr(isPureBoundExpr, sub->children[0].get())
                       && isPureBoundExpr(isPureBoundExpr, sub->children[1].get());
            return false;
        };

        auto unpackNDRead = [&](const ASTNode *n, keel::StringRef &arrName,
                                const ASTNode **outSubs) -> bool {
            if (!n) return false;
            if (n->type == NodeType::CALL && n->children.size() == nargs + 1
                && n->children[0]->type == NodeType::IDENTIFIER) {
                arrName = n->children[0]->strValue.as_ref();
                for (keel::usize d = 0; d < nargs; ++d)
                    outSubs[d] = n->children[d + 1].get();
                return varRegisters_.contains(arrName);
            }
            if (n->type == NodeType::INDEX && n->children.size() == nargs) {
                arrName = n->strValue.as_ref();
                for (keel::usize d = 0; d < nargs; ++d)
                    outSubs[d] = n->children[d].get();
                return varRegisters_.contains(arrName);
            }
            return false;
        };

        keel::StringRef nameA, nameB;
        const ASTNode *subsA[4] = {};
        const ASTNode *subsB[4] = {};
        bool allUnit = (binOpKind >= 0)
                       && unpackNDRead(rhs->children[0].get(), nameA, subsA)
                       && unpackNDRead(rhs->children[1].get(), nameB, subsB);
        const ASTNode *subsD[4] = {};
        for (keel::usize d = 0; d < nargs && allUnit; ++d) {
            subsD[d] = lhs->children[argOffset + d].get();
            if (!isPureUnitRange(subsD[d]) || !isPureUnitRange(subsA[d]) || !isPureUnitRange(subsB[d]))
                allUnit = false;
        }
        if (allUnit) {
            keel::u16 regA = varRegRead(nameA);
            keel::u16 regB = varRegRead(nameB);
            const keel::usize nTotalSubs = 3 * nargs;
            const ASTNode *subs[12] = {};
            keel::u16 subArrs[12] = {};
            keel::u16 subDims[12] = {};
            for (keel::usize d = 0; d < nargs; ++d) {
                subs[d]             = subsD[d]; subArrs[d]             = arr;  subDims[d]             = keel::as<keel::u16>(d);
                subs[nargs + d]     = subsA[d]; subArrs[nargs + d]     = regA; subDims[nargs + d]     = keel::as<keel::u16>(d);
                subs[2 * nargs + d] = subsB[d]; subArrs[2 * nargs + d] = regB; subDims[2 * nargs + d] = keel::as<keel::u16>(d);
            }
            keel::u16 loRegs[12] = {};
            keel::u16 hiRegs[12] = {};
            keel::i32 colonMask = 0;

            for (keel::usize k = 0; k < nTotalSubs; ++k) {
                if (subs[k]->children.empty()) {
                    colonMask |= (1 << k);
                } else {
                    IndexContextGuard g(*this, subArrs[k], keel::as<keel::u16>(nargs));
                    g.setDim(subDims[k]);
                    loRegs[k] = compileNode(subs[k]->children[0].get());
                    hiRegs[k] = compileNode(subs[k]->children[1].get());
                }
            }

            keel::u16 opBase = nextReg_;
            for (keel::usize k = 0; k < 2 + 2 * nTotalSubs; ++k)
                keel::discard(tempReg());
            if (regA != opBase)
                emitAB(OpCode::MOVE, opBase, regA);
            if (regB != opBase + 1)
                emitAB(OpCode::MOVE, keel::as<keel::u16>(opBase + 1), regB);
            for (keel::usize k = 0; k < nTotalSubs; ++k) {
                if ((colonMask & (1 << k)) == 0) {
                    const keel::u16 slotLo = keel::as<keel::u16>(opBase + 2 + 2 * k);
                    const keel::u16 slotHi = keel::as<keel::u16>(opBase + 2 + 2 * k + 1);
                    if (loRegs[k] != slotLo)
                        emitAB(OpCode::MOVE, slotLo, loRegs[k]);
                    if (hiRegs[k] != slotHi)
                        emitAB(OpCode::MOVE, slotHi, hiRegs[k]);
                }
            }
            sliceFusePos = currentPos();
            const keel::u16 packedC = keel::as<keel::u16>((nargs << 4u) | keel::as<keel::usize>(binOpKind));
            emit(Instruction::make_abcde(OpCode::SLICE2D_BINOP_SET,
                                         arr, opBase, packedC,
                                         colonMask, 0));
        }
    }

    keel::u16 val = (inValReg >= 0) ? keel::as<keel::u16>(inValReg) : compileNode(rhs);

    {
        IndexContextGuard guard(*this, arr, keel::as<keel::u16>(nargs));

        if (nargs == 1) {
            keel::u16 idx = compileNode(lhs->children[argOffset].get());
            emitABC(OpCode::INDEX_SET, arr, idx, val);
        } else if (nargs == 2) {
            const ASTNode *arg0 = lhs->children[argOffset].get();
            const ASTNode *arg1 = lhs->children[argOffset + 1].get();
            const bool c0 = arg0 && arg0->type == NodeType::COLON_EXPR && arg0->children.empty();
            const bool c1 = arg1 && arg1->type == NodeType::COLON_EXPR && arg1->children.empty();
            if (!c0 && c1) {
                keel::u16 row = compileNode(arg0);
                emitABC(OpCode::ROW_SET, arr, row, val);
            } else if (c0 && !c1) {
                guard.setDim(1);
                keel::u16 col = compileNode(arg1);
                emitABC(OpCode::COL_SET, arr, col, val);
            } else {
                keel::u16 row = compileNode(arg0);
                guard.setDim(1);
                keel::u16 col = compileNode(arg1);
                emit(Instruction::make_abcde(OpCode::INDEX_SET_2D, arr, row, col, 0, val));
            }
        } else {
            // ND indexed assign (3D+)
            keel::Array<keel::u16> idxRegs;
            for (keel::usize i = 0; i < nargs; ++i) {
                idxRegs.push_back(compileNode(lhs->children[argOffset + i].get()));
                if (i + 1 < nargs)
                    guard.setDim(keel::as<keel::u16>(i + 1));
            }
            keel::u16 base = nextReg_;
            for (keel::usize i = 0; i < nargs; ++i) {
                keel::u16 slot = tempReg();
                if (idxRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, idxRegs[i]);
            }
            keel::u16 safeVal = tempReg();
            if (val != safeVal)
                emitAB(OpCode::MOVE, safeVal, val);
            emit(Instruction::make_abcde(OpCode::INDEX_SET_ND,
                                         arr,
                                         base,
                                         keel::as<keel::u16>(nargs),
                                         0,
                                         safeVal));
        }
    } // guard restores index context

    if (sliceFusePos != keel::Limits<keel::usize>::kMax) {
        const keel::usize skip = currentPos() - sliceFusePos - 1;
        if (skip <= 0xFFFFu) {
            chunk_.code[sliceFusePos].e = keel::as<keel::u16>(skip);
        } else {
            chunk_.code[sliceFusePos].op = OpCode::NOP;
        }
    }

    emitUpvalStoreIfShared(name, arr);
    if (!mayClear_)
        definedRegs_.set(arr);
    if (!suppress) {
        keel::i32 nameIdx = addStringConstant(name);
        emitAD(OpCode::DISPLAY, arr, nameIdx);
    }

    return arr;
}

keel::u16 Compiler::compileFieldAssign(const ASTNode *node)
{
    return compileFieldStore(node->children[0].get(), node->children[1].get(),
                             -1, node->suppressOutput);
}

keel::u16 Compiler::compileFieldStore(const ASTNode *lhs, const ASTNode *rhs,
                                    keel::i32 inValReg, bool suppress)
{
    // lhs = FIELD_ACCESS node; rhs = RHS expr (used only when valReg < 0)

    // Collect the field chain: s.a.b → ["b", "a"] (outermost first)
    // Walk from outermost FIELD_ACCESS inward to find root IDENTIFIER
    keel::Array<keel::StringRef> fieldChain;
    const ASTNode *cur = lhs;
    while (cur->type == NodeType::FIELD_ACCESS) {
        fieldChain.push_back(cur->strValue.as_ref());
        cur = cur->children[0].get();
    }

    // Struct-array element write: `d(i).field = v`. The root is a CALL
    // node with a single index. Emit STRUCT_ELEM_FIELD_SET — handles
    // auto-grow on out-of-range index. Multi-level chains (`d(i).a.b = v`)
    // are routed through compileLValueStore via needsGeneralLValuePath;
    // any remaining non-identifier root is rejected below.
    if (cur->type == NodeType::CALL && fieldChain.size() == 1
        && cur->children.size() == 2
        && cur->children[0]->type == NodeType::IDENTIFIER) {
        const keel::String &rootName = cur->children[0]->strValue;
        keel::u16 rootReg = varRegWrite(rootName);
        emitUpvalLoadRawIfShared(rootName, rootReg);
        keel::u16 idxReg;
        {
            IndexContextGuard guard(*this, rootReg, 1);
            idxReg = compileNode(cur->children[1].get());
        }
        keel::u16 valReg = (inValReg >= 0) ? keel::as<keel::u16>(inValReg)
                                          : compileNode(rhs);
        keel::i32 nameIdx = addStringConstant(fieldChain[0]);
        emit(Instruction::make_abcde(OpCode::STRUCT_ELEM_FIELD_SET,
                                     rootReg, idxReg, valReg, nameIdx, 0));
        emitUpvalStoreIfShared(rootName, rootReg);
        if (!mayClear_)
            definedRegs_.set(rootReg);
        if (!suppress) {
            keel::i32 dispIdx = addStringConstant(rootName);
            emitAD(OpCode::DISPLAY, rootReg, dispIdx);
        }
        return rootReg;
    }

    if (cur->type != NodeType::IDENTIFIER)
        throw numkit::Error("Compiler: invalid nested field assign target");

    // fieldChain is in reverse: ["b", "a"] for s.a.b
    // Root variable
    keel::u16 rootReg = varRegWrite(cur->strValue);
    emitUpvalLoadRawIfShared(cur->strValue, rootReg);
    keel::u16 val = (inValReg >= 0) ? keel::as<keel::u16>(inValReg) : compileNode(rhs);

    if (fieldChain.size() == 1) {
        // Simple: s.x = val
        keel::i32 nameIdx = addStringConstant(fieldChain[0]);
        emitABC(OpCode::FIELD_SET, rootReg, val, 0);
        chunk_.code.back().d = nameIdx;
    } else {
        // Nested: s.a.b = val  →  fieldChain = ["b", "a"]
        // Step 1: FIELD_GET chain from root to second-to-last
        //   intermediates[0] = s (rootReg)
        //   intermediates[1] = FIELD_GET s."a" → t1
        //   For s.a.b.c: intermediates[2] = FIELD_GET t1."b" → t2
        keel::Array<keel::u16> intermediates;
        intermediates.push_back(rootReg);

        // Walk from deepest to shallowest: fieldChain reversed = ["a", "b"]
        for (keel::usize i = fieldChain.size() - 1; i >= 1; --i) {
            keel::u16 src = intermediates.back();
            keel::u16 dst = tempReg();
            keel::i32 nameIdx = addStringConstant(fieldChain[i]);
            emitABC(OpCode::FIELD_GET_OR_CREATE, dst, src, 0);
            chunk_.code.back().d = nameIdx;
            intermediates.push_back(dst);
        }

        // Unshare non-aliased parent containers before mutating the deepest
        // struct so nested field updates do not trigger O(N) COW clones.
        for (keel::usize idx = 0; idx + 1 < intermediates.size(); ++idx) {
            keel::usize fi = fieldChain.size() - 1 - idx;
            keel::i32 nameIdx = addStringConstant(fieldChain[fi]);
            emitABC(OpCode::LVAL_UNSHARE_FIELD, intermediates[idx + 1], intermediates[idx], 0);
            chunk_.code.back().d = nameIdx;
        }

        // Step 2: FIELD_SET on the deepest intermediate
        keel::u16 deepest = intermediates.back();
        keel::i32 leafIdx = addStringConstant(fieldChain[0]);
        emitABC(OpCode::FIELD_SET, deepest, val, 0);
        chunk_.code.back().d = leafIdx;

        // Step 3: Write back chain (reverse order)
        for (keel::usize i = intermediates.size() - 1; i >= 1; --i) {
            keel::u16 child = intermediates[i];
            keel::u16 parent = intermediates[i - 1];
            // fieldChain index: fieldChain[intermediates.size() - i]
            keel::usize fi = fieldChain.size() - i;
            keel::i32 nameIdx = addStringConstant(fieldChain[fi]);
            emitABC(OpCode::FIELD_SET, parent, child, 0);
            chunk_.code.back().d = nameIdx;
        }
    }

    emitUpvalStoreIfShared(cur->strValue, rootReg);
    if (!mayClear_)
        definedRegs_.set(rootReg);
    if (!suppress) {
        keel::i32 dispIdx = addStringConstant(cur->strValue);
        emitAD(OpCode::DISPLAY, rootReg, dispIdx);
    }

    return rootReg;
}

} // namespace numkit
