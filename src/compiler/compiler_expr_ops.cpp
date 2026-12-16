// src/compiler/compiler_expr_ops.cpp
// Colon expressions, matrix/cell literals, indexed reads, and struct field access.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/format.h>
#include <keel/math.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/environment.hpp"
#include "engine/stack_guard.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

keel::u16 Compiler::compileColonExpr(const ASTNode *node)
{
    // No children = bare ":" (colon-all marker)
    if (node->children.empty()) {
        keel::u16 dst = tempReg();
        emitA(OpCode::COLON_ALL, dst);
        return dst;
    }

    // 2 children: start:stop
    if (node->children.size() == 2) {
        keel::u16 start = compileNode(node->children[0].get());
        keel::u16 stop = compileNode(node->children[1].get());
        keel::u16 dst = tempReg();
        emitABC(OpCode::COLON, dst, start, stop);
        return dst;
    }

    // 3 children: start:step:stop
    if (node->children.size() == 3) {
        keel::u16 start = compileNode(node->children[0].get());
        keel::u16 step = compileNode(node->children[1].get());
        keel::u16 stop = compileNode(node->children[2].get());
        keel::u16 dst = tempReg();
        // COLON3: dst, start, step, stop — need 4 regs
        // Use: a=dst, b=start, c=step, d is not suitable (int16), e=stop
        emit(Instruction::make_abcde(OpCode::COLON3, dst, start, step, 0, stop));
        return dst;
    }

    throw numkit::Error("Compiler: invalid colon expression");
}

keel::u16 Compiler::compileMatrixLiteral(const ASTNode *node)
{
    // node->children = rows
    // Each row's children = elements

    if (node->children.empty()) {
        keel::u16 dst = tempReg();
        emitA(OpCode::LOAD_EMPTY, dst);
        return dst;
    }

    // Detect comma-separated-list elements: a FIELD_ACCESS or
    // DYNAMIC_FIELD_ACCESS on a struct-array base. We can't tell at
    // compile time whether the base is single or multi-element, so we
    // conservatively treat any FIELD_ACCESS-on-IDENTIFIER as a CSL
    // candidate when the row has more than one element. Single-struct
    // bases still produce one element (HORZCAT_APPEND_CSL of a 1-element
    // struct array yields a single-value horzcat — same as the regular
    // path).
    auto isCslCandidate = [](const ASTNode *elem) {
        return (elem->type == NodeType::FIELD_ACCESS && !elem->children.empty())
            || (elem->type == NodeType::DYNAMIC_FIELD_ACCESS && !elem->children.empty())
            // a cell brace-index: 1-D c{:} / c{vec} / c{i} or 2-D c{r,:} / c{:,j} (CSL)
            || (elem->type == NodeType::CELL_INDEX
                && (elem->children.size() == 2 || elem->children.size() == 3));
    };

    // Row compiler: compiles one row (a semicolon-separated line of the
    // literal) into a single register. Shared by the vertical
    // strategies below so both produce identical row semantics.
    constexpr keel::usize kLiteralBlockMax = 16;
    auto compileRow = [&](const ASTNode *row) -> keel::u16 {
        if (row->children.empty()) {
            keel::u16 dst = tempReg();
            emitA(OpCode::LOAD_EMPTY, dst);
            return dst;
        }

        // Single-element row: skip the HORZCAT path entirely UNLESS the
        // sole element is a CSL candidate — `[d.bytes]` may expand to
        // multiple values at runtime, so it has to go through the
        // append-CSL builder even though the AST has only one child.
        if (row->children.size() == 1 && !isCslCandidate(row->children[0].get())) {
            return compileNode(row->children[0].get());
        }

        bool hasCsl = false;
        for (auto &elem : row->children) {
            if (isCslCandidate(elem.get())) { hasCsl = true; break; }
        }

        if (hasCsl) {
            // Build dst incrementally. Seed as unset so leading logical/int/char elements
            // preserve their type instead of promoting against a synthetic 0x0 double.
            keel::u16 dst = tempReg();
            emitAB(OpCode::LOAD_EMPTY, dst, 1);
            for (auto &elem : row->children) {
                if (elem->type == NodeType::CELL_INDEX || elem->type == NodeType::DYNAMIC_FIELD_ACCESS) {
                    // cell CSL c{:} / c{vec} / c{idx} / c{r,:} or s.(f): compileNodeExpand
                    // preserves a CSL; HORZCAT_APPEND_FLATTEN appends all of a CSL or one
                    // of a non-CSL at runtime. See csl_first_class.md.
                    keel::u16 v = compileNodeExpand(elem.get());
                    emitAB(OpCode::HORZCAT_APPEND_FLATTEN, dst, v);
                } else if (elem->type == NodeType::FIELD_ACCESS && !elem->children.empty()) {
                    // struct-array field [s.field] or chained [s.sub.field]
                    keel::u16 baseReg = compileNode(elem->children[0].get());
                    keel::i32 nameIdx = addStringConstant(elem->strValue);
                    emit(Instruction::make_abcde(
                        OpCode::HORZCAT_APPEND_CSL, dst, baseReg, 0, nameIdx, 0));
                } else {
                    keel::u16 valReg = compileNode(elem.get());
                    emitAB(OpCode::HORZCAT_APPEND, dst, valReg);
                }
            }
            return dst;
        }

        // Multi-element row. Two compilation strategies:
        //
        // SMALL rows (≤ kLiteralBlockMax): compile each element, move
        // into a consecutive block, one HORZCAT — the single-opcode
        // vectorized fast path.
        //
        // LARGE rows: the ACCUMULATOR — seed dst with LOAD_EMPTY, then
        // HORZCAT_APPEND each element, releasing the element's temps
        // back to a mark after each append (the compileBlock
        // register-release pattern). Register usage is O(1) regardless
        // of the element count, so a literal of ANY size compiles
        // (bugs/closed/core/register-exhaustion-no-fallback — the
        // block path burned one register per element and died at 252).
        // Scalar appends hit the appendScalar fast path (amortised
        // O(1)); matrix-valued elements go through the generic
        // two-element horzcat (O(N²) total for exotic all-matrix
        // literals — documented, rare).
        if (row->children.size() > kLiteralBlockMax) {
            keel::u16 dst = tempReg();
            emitAB(OpCode::LOAD_EMPTY, dst, 1);
            const keel::i32 mark = nextReg_;
            for (auto &elem : row->children) {
                keel::u16 v = compileNode(elem.get());
                emitAB(OpCode::HORZCAT_APPEND, dst, v);
                const keel::i32 floor = mark > maxVarReg_ ? mark : maxVarReg_;
                if (nextReg_ > floor) {
                    nextReg_ = floor;
                    constRegCache_.clear();
                    scalarRegs_.reset();
                }
            }
            return dst;
        }

        // Multi-element row: compile each, move into consecutive block, HORZCAT
        keel::Array<keel::u16> elemRegs;
        for (auto &elem : row->children) {
            elemRegs.push_back(compileNode(elem.get()));
        }

        keel::u16 hBase = nextReg_;
        for (keel::usize i = 0; i < elemRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (elemRegs[i] != slot) {
                emitAB(OpCode::MOVE, slot, elemRegs[i]);
            }
        }

        keel::u16 dst = tempReg();
        emitABC(OpCode::HORZCAT, dst, hBase, keel::as<keel::u16>(elemRegs.size()));
        return dst;
    };

    const keel::usize rowCount = node->children.size();
    if (rowCount == 1)
        return compileRow(node->children[0].get());

    // MANY rows: vertical accumulator with mark/reset per row — each
    // row's temps are dead the moment VERTCAT_APPEND consumes them, so
    // a 1000-row column literal `[1;2;3;…]` compiles in O(1)
    // registers (the block path burned one per row).
    if (rowCount > kLiteralBlockMax) {
        keel::u16 dst = tempReg();
        emitA(OpCode::LOAD_EMPTY, dst);
        const keel::i32 mark = nextReg_;
        for (auto &row : node->children) {
            keel::u16 rr = compileRow(row.get());
            emitAB(OpCode::VERTCAT_APPEND, dst, rr);
            const keel::i32 floor = mark > maxVarReg_ ? mark : maxVarReg_;
            if (nextReg_ > floor) {
                nextReg_ = floor;
                constRegCache_.clear();
                scalarRegs_.reset();
            }
        }
        return dst;
    }

    // Few rows: compile each, move into consecutive block, VERTCAT
    keel::Array<keel::u16> rowRegs;
    for (auto &row : node->children)
        rowRegs.push_back(compileRow(row.get()));

    keel::u16 vBase = nextReg_;
    for (keel::usize i = 0; i < rowRegs.size(); ++i) {
        keel::u16 slot = tempReg();
        if (rowRegs[i] != slot) {
            emitAB(OpCode::MOVE, slot, rowRegs[i]);
        }
    }

    keel::u16 dst = tempReg();
    emitABC(OpCode::VERTCAT, dst, vBase, keel::as<keel::u16>(rowRegs.size()));
    return dst;
}

keel::u16 Compiler::compileIndexExpr(const ASTNode *node)
{
    // For CALL nodes: children[0] = base identifier, children[1..] = index args
    // For INDEX nodes: strValue = name, children = index args

    keel::StringRef name;
    keel::usize nargs;
    keel::usize argOffset; // first index arg in children[]

    if (node->type == NodeType::CALL) {
        name = node->children[0]->strValue.as_ref();
        nargs = node->children.size() - 1;
        argOffset = 1;
    } else {
        name = node->strValue.as_ref();
        nargs = node->children.size();
        argOffset = 0;
    }

    keel::u16 arr = varRegRead(name);

    if (nargs == 1) {
        IndexContextGuard guard(*this, arr, 1);
        keel::u16 idx = compileNode(node->children[argOffset].get());
        keel::u16 dst = tempReg();
        emitABC(OpCode::INDEX_GET, dst, arr, idx);
        return dst;
    }

    if (nargs == 2) {
        const ASTNode *arg0 = node->children[argOffset].get();
        const ASTNode *arg1 = node->children[argOffset + 1].get();
        const bool c0 = arg0 && arg0->type == NodeType::COLON_EXPR && arg0->children.empty();
        const bool c1 = arg1 && arg1->type == NodeType::COLON_EXPR && arg1->children.empty();
        IndexContextGuard guard(*this, arr, 2);
        if (!c0 && c1) {
            keel::u16 row = compileNode(arg0);
            keel::u16 dst = tempReg();
            emitABC(OpCode::ROW_GET, dst, arr, row);
            return dst;
        }
        if (c0 && !c1) {
            guard.setDim(1);
            keel::u16 col = compileNode(arg1);
            keel::u16 dst = tempReg();
            emitABC(OpCode::COL_GET, dst, arr, col);
            return dst;
        }
        keel::u16 row = compileNode(arg0);
        guard.setDim(1);
        keel::u16 col = compileNode(arg1);
        keel::u16 dst = tempReg();
        emit(Instruction::make_abcde(OpCode::INDEX_GET_2D, dst, arr, row, 0, col));
        return dst;
    }

    // ND indexing (3D+): compile indices into consecutive registers
    {
        IndexContextGuard guard(*this, arr, keel::as<keel::u16>(nargs));
        keel::Array<keel::u16> idxRegs;
        for (keel::usize i = 0; i < nargs; ++i) {
            idxRegs.push_back(compileNode(node->children[argOffset + i].get()));
            if (i + 1 < nargs)
                guard.setDim(keel::as<keel::u16>(i + 1));
        }
        keel::u16 base = nextReg_;
        for (keel::usize i = 0; i < nargs; ++i) {
            keel::u16 slot = tempReg();
            if (idxRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, idxRegs[i]);
        }
        keel::u16 dst = tempReg();
        emit(Instruction::make_abcde(OpCode::INDEX_GET_ND,
                                     dst,
                                     arr,
                                     base,
                                     0,
                                     keel::as<keel::u16>(nargs)));
        return dst;
    }
}

// ============================================================
// Struct field access and assignment
// ============================================================

keel::u16 Compiler::compileFieldAccess(const ASTNode *node)
{
    // Bare qualified access `Pkg.member` / `ClassName.Const`: when the root
    // identifier is not a known variable, resolve as a 0-arg qualified call
    // (mirrors compileCall's qualified path) so namespace constants and
    // classdef Constant properties read without parentheses.
    {
        const ASTNode *root = nullptr;
        keel::String qualified = tryBuildQualifiedName(node, &root);
        if (!qualified.empty() && root) {
            const keel::String &rootName = root->strValue;
            const bool isLocalVar = varRegisters_.contains(rootName)
                                    || upvalueRegs_.contains(rootName);
            const bool isWsVar = isTopLevel_ && engine_.workspaceEnv().getLocal(rootName) != nullptr;
            if (!isLocalVar && !isWsVar) {
                // Split into dotted segments. Normally the whole name is one
                // qualified reference (`pkg.sub.fn`, `Class.Const`). But when
                // the full name is NOT registered yet a proper prefix IS
                // (e.g. an enum member `Weekday.Monday`), that prefix is a
                // VALUE and the trailing segments are field accesses on it
                // (`Weekday.Monday.num` → (Weekday.Monday).num). If nothing is
                // registered, keep the single CALL — the runtime resolves it
                // (an m-file qualified name loaded lazily).
                keel::Array<keel::StringRef> segs;
                for (keel::usize s = 0, e; s < qualified.size(); s = e + 1) {
                    e = qualified.find('.', s);
                    if (e == keel::kInvalidIndex)
                        e = qualified.size();
                    segs.push_back(qualified.substr(s, e - s));
                }
                auto join = [&](keel::usize n) {
                    keel::String r = keel::String::from(segs[0]);
                    for (keel::usize i = 1; i < n; ++i) {
                        r.push_back('.');
                        r.append(segs[i]);
                    }
                    return r;
                };
                keel::usize prefixLen = segs.size(); // default: the whole name
                if (segs.size() >= 3 && !engine_.hasExternalFunction(qualified))
                    for (keel::usize k = segs.size() - 1; k >= 2; --k)
                        if (engine_.hasExternalFunction(join(k))) {
                            prefixLen = k;
                            break;
                        }
                // Reference `gcf.Number`: NOTHING dotted is registered, but
                // the HEAD is a callable function name → the expression
                // is a 0-arg call of the head with field reads on the
                // result (matching reference behavior). Class heads
                // are excluded: classdef Static/Constant members register
                // the full dotted name (caught above), and an
                // unregistered drift must not silently construct an
                // instance. Package-like heads (`pkg.sub.fn` m-files,
                // lazily resolved at runtime) are not callable names
                // either — they keep the qualified CALL below.
                // (bugs/closed/lang/dotted-rvalue-on-call-result.md)
                if (prefixLen == segs.size()
                    && !engine_.hasExternalFunction(qualified)
                    && !engine_.findClass(segs[0])
                    && !engine_.classCtor(segs[0])
                    && engine_.hasCallableName(segs[0])) {
                    keel::u16 hd = tempReg();
                    keel::u16 argBase = nextReg_;
                    keel::i32 funcIdx = addStringConstant(segs[0]);
                    emit(Instruction::make_abcde(OpCode::CALL, hd, argBase, 0,
                                                 funcIdx, 0));
                    for (keel::usize i = 1; i < segs.size(); ++i) {
                        keel::u16 nd = tempReg();
                        keel::i32 nameIdx = addStringConstant(segs[i]);
                        emitABC(OpCode::FIELD_GET, nd, hd, 0);
                        chunk_.code.back().d = nameIdx;
                        hd = nd;
                    }
                    return hd;
                }
                keel::u16 dst = tempReg();
                keel::u16 argBase = nextReg_;
                keel::i32 funcIdx = addStringConstant(join(prefixLen));
                emit(Instruction::make_abcde(OpCode::CALL, dst, argBase, 0, funcIdx, 0));
                // Trailing segments (if the prefix was a value) → field reads.
                for (keel::usize i = prefixLen; i < segs.size(); ++i) {
                    keel::u16 nd = tempReg();
                    keel::i32 nameIdx = addStringConstant(segs[i]);
                    emitABC(OpCode::FIELD_GET, nd, dst, 0);
                    chunk_.code.back().d = nameIdx;
                    dst = nd;
                }
                return dst;
            }
        }
    }
    // node->children[0] = object expression
    // node->strValue = field name
    keel::u16 obj = compileNode(node->children[0].get());
    keel::u16 dst = tempReg();
    keel::i32 nameIdx = addStringConstant(node->strValue);
    emitABC(OpCode::FIELD_GET, dst, obj, 0);
    // Store nameIdx in d field
    chunk_.code.back().d = nameIdx;
    return dst;
}

// ============================================================
// Cell operations
// ============================================================

keel::u16 Compiler::compileCellLiteral(const ASTNode *node)
{
    if (node->children.empty()) {
        keel::u16 dst = tempReg();
        emitABC(OpCode::CELL_LITERAL, dst, 0, 0);
        return dst;
    }

    // Each child is a row (BLOCK node). Same structure as matrix literals.
    // {a, b; c, d} → 2 BLOCK children: BLOCK(a,b) and BLOCK(c,d) → 2x2 cell
    // {a, b, c}    → 1 BLOCK child: BLOCK(a,b,c) → 1x3 cell

    // Compile each row into a cell row
    keel::Array<keel::u16> rowRegs;
    for (auto &row : node->children) {
        if (row->children.empty()) {
            keel::u16 dst = tempReg();
            emitABC(OpCode::CELL_LITERAL, dst, 0, 0);
            rowRegs.push_back(dst);
            continue;
        }

        // CSL row: any cell brace-index element c{sub} may expand to a comma-separated
        // list whose count is runtime-variable, so the row can't go through the fixed-
        // count CELL_LITERAL. First-class build: compile each element with
        // compileNodeExpand (preserving a CSL -- CELL_GET produces one for a multi-select,
        // including a variable subscript), then CELL_APPEND_FLATTEN, which appends all of
        // a CSL or one of a non-CSL at runtime. Handles {c{:}} / {c{vec}} / {c{idx}}
        // (variable) / {0, c{:}, 9} uniformly. A row with no brace index keeps the fast
        // fixed-count path below. See dev-docs/memory/csl_first_class.md.
        bool hasBraceIndex = false;
        for (auto &elem : row->children)
            if (elem->type == NodeType::CELL_INDEX
                || elem->type == NodeType::FIELD_ACCESS
                || elem->type == NodeType::DYNAMIC_FIELD_ACCESS) {
                hasBraceIndex = true;
                break;
            }
        if (hasBraceIndex) {
            keel::u16 acc = tempReg();
            emitABC(OpCode::CELL_LITERAL, acc, 0, 0);  // seed an empty 1x0 cell
            for (auto &elem : row->children) {
                keel::u16 v = compileNodeExpand(elem.get());  // preserve a CSL
                emitAB(OpCode::CELL_APPEND_FLATTEN, acc, v);
            }
            rowRegs.push_back(acc);
            continue;
        }

        // Compile row elements into consecutive registers → CELL_LITERAL
        keel::Array<keel::u16> elemRegs;
        for (auto &elem : row->children)
            elemRegs.push_back(compileNode(elem.get()));

        keel::u16 base = nextReg_;
        for (keel::usize i = 0; i < elemRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (elemRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, elemRegs[i]);
        }

        keel::u16 dst = tempReg();
        emitABC(OpCode::CELL_LITERAL, dst, base, keel::as<keel::u16>(elemRegs.size()));
        rowRegs.push_back(dst);
    }

    if (rowRegs.size() == 1)
        return rowRegs[0];

    // Multiple rows: vertcat the cell rows
    keel::u16 vBase = nextReg_;
    for (keel::usize i = 0; i < rowRegs.size(); ++i) {
        keel::u16 slot = tempReg();
        if (rowRegs[i] != slot)
            emitAB(OpCode::MOVE, slot, rowRegs[i]);
    }

    keel::u16 dst = tempReg();
    emitABC(OpCode::VERTCAT, dst, vBase, keel::as<keel::u16>(rowRegs.size()));
    return dst;
}

keel::u16 Compiler::compileCellIndex(const ASTNode *node)
{
    // node->children[0] = cell variable
    // node->children[1..] = indices
    keel::u16 cell = compileNode(node->children[0].get());
    keel::usize nidx = node->children.size() - 1;

    if (nidx == 1) {
        IndexContextGuard guard(*this, cell, 1);
        keel::u16 idx = compileNode(node->children[1].get());
        keel::u16 dst = tempReg();
        emitABC(OpCode::CELL_GET, dst, cell, idx);
        return dst;
    }
    if (nidx == 2) {
        IndexContextGuard guard(*this, cell, 2);
        keel::u16 row = compileNode(node->children[1].get());
        guard.setDim(1);
        keel::u16 col = compileNode(node->children[2].get());
        keel::u16 dst = tempReg();
        emit(Instruction::make_abcde(OpCode::CELL_GET_2D, dst, cell, row, 0, col));
        return dst;
    }
    // ND cell indexing (3D+): use CELL_GET_ND — returns content, not sub-cell
    {
        IndexContextGuard guard(*this, cell, keel::as<keel::u16>(nidx));
        keel::Array<keel::u16> idxRegs;
        for (keel::usize i = 0; i < nidx; ++i) {
            idxRegs.push_back(compileNode(node->children[1 + i].get()));
            if (i + 1 < nidx)
                guard.setDim(keel::as<keel::u16>(i + 1));
        }
        keel::u16 base = nextReg_;
        for (keel::usize i = 0; i < nidx; ++i) {
            keel::u16 slot = tempReg();
            if (idxRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, idxRegs[i]);
        }
        keel::u16 dst = tempReg();
        emit(Instruction::make_abcde(OpCode::CELL_GET_ND,
                                     dst,
                                     cell,
                                     base,
                                     0,
                                     keel::as<keel::u16>(nidx)));
        return dst;
    }
}

} // namespace numkit
