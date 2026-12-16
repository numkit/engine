// src/compiler/compiler_stmt_assign.cpp
// Multi-output assignment compilation.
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

keel::u16 Compiler::compileMultiAssign(const ASTNode *node)
{
    // [a, b, c] = func(args)  OR  [a, b] = c{idx}
    // node->returnNames = ["a", "b", "c"]  (~ means ignore)
    // node->children[0] = CALL or CELL_INDEX node
    //
    // Complex-target form ([s.f, a(i), c{j}] = ...) carries an
    // lhsTargets entry per output (nullptr = `~`); outputs are routed
    // through compileStoreLValue instead of a bare var-register write.
    auto *rhsNode = node->children[0].get();
    keel::usize nout = node->returnNames.size();
    const bool complex = !node->lhsTargets.empty();
    if (rhsNode && rhsNode->line > 0) {
        currentLoc_ = {rhsNode->line, rhsNode->col};
    }

    // Superclass multi-output call `[a,b] = method@Base(obj)` is handled below
    // (after the distribute lambda is in scope) via compileSuperCall.

    // Allocate destination registers for outputs (simple path only; the
    // complex path materialises outputs at outBase then stores them).
    keel::Array<keel::u16> outRegs;
    if (!complex) {
        for (const auto &name : node->returnNames) {
            if (name == "~")
                outRegs.push_back(tempReg()); // throwaway
            else
                outRegs.push_back(varRegWrite(name));
        }
    }

    // `[x] = <expr>` where the RHS is neither a CALL nor a cell CSL is a
    // single-value bracketed assignment (reference semantics: `[X] = Y` ≡ `X = Y`). The
    // multi-output codegen below assumes the RHS is a CALL and reads
    // callNode->children[0], so a literal/expression RHS would index past the
    // node's children — an out-of-bounds read (access violation). Handle it
    // here as a single assignment to the lone target; >1 targets with a
    // single-valued RHS is "too many outputs".
    if (rhsNode->type != NodeType::CELL_INDEX
        && rhsNode->type != NodeType::CALL) {
        if (nout > 1)
            throw numkit::Error(
                "Compiler: too many output arguments for single-valued "
                "right-hand side");
        keel::u16 src = compileNode(rhsNode);
        // Complex single target (`[s.f] = 5`, `[a(i)] = x`): route the
        // value through the general lvalue store.
        if (complex) {
            if (!node->lhsTargets.empty() && node->lhsTargets[0])
                compileStoreLValue(node->lhsTargets[0].get(), src,
                                   node->suppressOutput);
            return src;
        }
        keel::u16 dst = outRegs.empty() ? src : outRegs[0];
        if (!outRegs.empty() && dst != src)
            emitAB(OpCode::MOVE, dst, src);
        if (scalarRegs_.test(src)) scalarRegs_.set(dst);
        else scalarRegs_.reset(dst);
        if (!mayClear_ && !node->returnNames.empty() && node->returnNames[0] != "~")
            definedRegs_.set(dst);
        if (!node->returnNames.empty() && node->returnNames[0] != "~")
            emitUpvalStoreIfShared(node->returnNames[0], dst);
        if (!node->suppressOutput && !node->returnNames.empty()
            && node->returnNames[0] != "~") {
            keel::i32 nameIdx = addStringConstant(node->returnNames[0]);
            emitAD(OpCode::DISPLAY, dst, nameIdx);
        }
        return dst;
    }

    // Distribute the nout outputs sitting at [outBase, outBase+nout) into
    // their destinations and emit displays. Shared by both RHS shapes.
    auto distribute = [&](keel::u16 outBase) {
        if (complex) {
            for (keel::usize i = 0; i < nout; ++i) {
                const ASTNode *t = node->lhsTargets[i].get();
                if (t)
                    compileStoreLValue(t, outBase + keel::as<keel::u16>(i),
                                       node->suppressOutput);
            }
            return;
        }
        for (keel::usize i = 0; i < nout; ++i) {
            if (outRegs[i] != outBase + i)
                emitAB(OpCode::MOVE, outRegs[i], outBase + keel::as<keel::u16>(i));
            if (i < node->returnNames.size() && node->returnNames[i] != "~") {
                if (!mayClear_)
                    definedRegs_.set(outRegs[i]);
                emitUpvalStoreIfShared(node->returnNames[i], outRegs[i]);
            }
        }
        if (!node->suppressOutput) {
            for (keel::usize i = 0; i < node->returnNames.size(); ++i)
                if (node->returnNames[i] != "~") {
                    keel::i32 nameIdx = addStringConstant(node->returnNames[i]);
                    emitAD(OpCode::DISPLAY, outRegs[i], nameIdx);
                }
        }
    };

    // Cell CSL: [a, b] = c{idx}  (1-D)  or  [a, b] = c{r, cols}  (2-D).
    if (rhsNode->type == NodeType::CELL_INDEX) {
        keel::usize  nidx    = rhsNode->children.size() - 1;
        keel::u16 cellReg = compileNode(rhsNode->children[0].get());

        if (nidx == 2) {
            // 2-D subscript [a,b]=c{r,:} / c{:,j}: resolveIndices per dim + sub2ind.
            // Guard so `end` binds to the cell rows (dim 0) / cols (dim 1).
            IndexContextGuard guard(*this, cellReg, 2);
            keel::u16 rowReg = compileNode(rhsNode->children[1].get());
            guard.setDim(1);
            keel::u16 colReg = compileNode(rhsNode->children[2].get());
            keel::u16 outBase = reserveRegs(nout);
            emit(Instruction::make_abcde(OpCode::CELL_GET_MULTI_2D,
                                         outBase, cellReg, rowReg, colReg,
                                         keel::as<keel::u16>(nout)));
            distribute(outBase);
            if (complex)
                return nout ? outBase : 0;
            return outRegs.empty() ? 0 : outRegs[0];
        }
        if (nidx != 1)  // 3-D+ cell CSL multi-assign is unsupported.
            throw numkit::Error(
                keel::format("Cell CSL with {} indices not supported", nidx).c_str());

        // 1-D subscript [a,b]=c{:} / c{vec}. Guard so `end` binds to the cell numel.
        IndexContextGuard guard(*this, cellReg, 1);
        keel::u16 idxReg = compileNode(rhsNode->children[1].get());

        keel::u16 outBase = reserveRegs(nout);

        emit(Instruction::make_abcde(OpCode::CELL_GET_MULTI,
                                     outBase, cellReg, idxReg, 0,
                                     keel::as<keel::u16>(nout)));

        distribute(outBase);
        if (complex)
            return nout ? outBase : 0;
        return outRegs.empty() ? 0 : outRegs[0];
    }

    auto *callNode = rhsNode;

    // Superclass multi-output method call: [a,b] = method@Base(obj, …).
    // Compiled into the method/ctor chunk so the body runs on the VM (P2).
    if (callNode->children[0]->type == NodeType::SUPERCLASS_REF) {
        keel::u16 outBase = reserveRegs(nout);
        compileSuperCall(callNode, callNode->children[0].get(),
                         keel::as<keel::i32>(outBase), keel::as<keel::u16>(nout));
        distribute(outBase);
        if (complex)
            return nout ? outBase : 0;
        return outRegs.empty() ? 0 : outRegs[0];
    }

    // Dotted multi-output RHS: [a,b] = X.leaf(args). Mirror compileCall's
    // gating so the two shapes route correctly:
    //   • pkg.fn(args), `pkg` NOT a variable → qualified function name on
    //     CALL_MULTI (runtime resolves the namespace / +pkg m-file).
    //   • obj.m(args), root IS a variable → CALL_METHOD_MULTI (runtime
    //     dispatches the class method with nout outputs).
    // (Same split-mode workspace invariant as compileCall.)
    if (callNode->children[0]->type == NodeType::FIELD_ACCESS) {
        const ASTNode *fa = callNode->children[0].get();
        const ASTNode *rootIdent = nullptr;
        keel::String qualified = tryBuildQualifiedName(fa, &rootIdent);
        bool rootIsVar = false;
        if (rootIdent) {
            const keel::String &root = rootIdent->strValue;
            rootIsVar = varRegisters_.contains(root)
                        || upvalueRegs_.contains(root)
                        || (isTopLevel_ && engine_.workspaceEnv().getLocal(root) != nullptr);
        }
        auto compileArgsBlock = [&](keel::u16 &argBaseOut, bool splatCsl) {
            // splatCsl: a brace-index arg (obj.method(c{:})) stays an
            // uncollapsed CSL so the VM handler flattens it at runtime —
            // same split as the single-output CALL_METHOD compile
            // (bugs/closed/core/call-method-multi-no-csl-splat).
            bool anyBrace = false;
            if (splatCsl)
                for (keel::usize i = 1; i < callNode->children.size(); ++i)
                    if (callNode->children[i]->type == NodeType::CELL_INDEX) {
                        anyBrace = true;
                        break;
                    }
            keel::Array<keel::u16> ar;
            ar.reserve(callNode->children.size() - 1);
            for (keel::usize i = 1; i < callNode->children.size(); ++i)
                ar.push_back(anyBrace
                                 ? compileNodeExpand(callNode->children[i].get())
                                 : compileNode(callNode->children[i].get()));
            argBaseOut = nextReg_;
            for (keel::usize i = 0; i < ar.size(); ++i) {
                keel::u16 slot = tempReg();
                if (ar[i] != slot)
                    emitAB(OpCode::MOVE, slot, ar[i]);
            }
            return ar.size();
        };

        if (!qualified.empty() && !rootIsVar
            // Reference `gca.Parent.Children(2)`: nothing registered under
            // the dotted name, but the HEAD is a plain callable → the
            // callee is a VALUE (call-then-fields chain, portion 30) and
            // the args index it — fall through to CALL_METHOD_MULTI.
            && !(rootIdent && engine_.hasCallableName(rootIdent->strValue)
                 && !engine_.findClass(rootIdent->strValue)
                 && !engine_.classCtor(rootIdent->strValue)
                 && !engine_.hasExternalFunction(qualified))) {
            keel::u16 argBase = 0;
            keel::usize nargs = compileArgsBlock(argBase, /*splatCsl=*/true);
            keel::u16 outBase = reserveRegs(nout);
            keel::i32 funcIdx = addStringConstant(qualified);
            emit(Instruction::make_abcde(OpCode::CALL_MULTI, outBase, argBase,
                                         keel::as<keel::u16>(nargs), funcIdx,
                                         keel::as<keel::u16>(nout)));
            distribute(outBase);
            if (complex)
                return nout ? outBase : 0;
            return outRegs.empty() ? 0 : outRegs[0];
        }

        // Receiver compiles into a register whether it is a bare variable or
        // an rvalue expression (`f().m()`, `a.b.m()`), so no IDENTIFIER gate:
        // CALL_METHOD_MULTI dispatches on the value in objReg either way (a
        // handle's shared state still propagates through the register copy).
        if (nout <= 65535u && (callNode->children.size() - 1) <= 65535u) {
            keel::u16 objReg = compileNode(fa->children[0].get());
            keel::u16 argBase = 0;
            keel::usize nargs = compileArgsBlock(argBase, /*splatCsl=*/true);
            keel::u16 outBase = reserveRegs(nout);
            keel::i32 nameIdx = addStringConstant(fa->strValue);
            emit(Instruction::make_abcdef(OpCode::CALL_METHOD_MULTI, outBase, objReg,
                                          argBase, nameIdx,
                                          keel::as<keel::u16>(nargs),
                                          keel::as<keel::u16>(nout)));
            distribute(outBase);
            if (complex)
                return nout ? outBase : 0;
            return outRegs.empty() ? 0 : outRegs[0];
        }
    }

    if (callNode->children[0]->type != NodeType::IDENTIFIER) {
        keel::u16 fhReg = compileNode(callNode->children[0].get());
        bool anyBraceArg = false;
        for (keel::usize i = 1; i < callNode->children.size(); ++i)
            if (callNode->children[i]->type == NodeType::CELL_INDEX) {
                anyBraceArg = true;
                break;
            }
        keel::Array<keel::u16> argRegs;
        argRegs.reserve(callNode->children.size() - 1);
        for (keel::usize i = 1; i < callNode->children.size(); ++i) {
            argRegs.push_back(anyBraceArg
                                  ? compileNodeExpand(callNode->children[i].get())
                                  : compileNode(callNode->children[i].get()));
        }
        keel::u16 argBase = nextReg_;
        for (keel::usize i = 0; i < argRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (argRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, argRegs[i]);
        }
        if (anyBraceArg) {
            const keel::u16 noutF = keel::as<keel::u16>(keel::max<keel::usize>(nout, 1));
            keel::u16 outBase = reserveRegs(noutF);
            emit(Instruction::make_abcde(OpCode::CALL_INDIRECT_FLATTEN,
                                         outBase, fhReg, argBase,
                                         keel::as<keel::i32>(argRegs.size()),
                                         noutF));
            distribute(outBase);
            if (complex)
                return nout ? outBase : 0;
            return outRegs.empty() ? 0 : outRegs[0];
        }
        keel::u16 outBase = reserveRegs(nout);
        keel::usize callIdx = chunk_.code.size();
        emit(Instruction::make_abcde(OpCode::CALL_INDIRECT_MULTI,
                                     outBase, fhReg, argBase,
                                     keel::as<keel::i32>(argRegs.size()),
                                     keel::as<keel::u16>(nout)));
        recordCallArgNames(callNode, callIdx);
        distribute(outBase);
        if (complex)
            return nout ? outBase : 0;
        return outRegs.empty() ? 0 : outRegs[0];
    }

    const bool isSingleCslTarget =
        complex && nout == 1 && node->lhsTargets.size() == 1 && node->lhsTargets[0]
        && ((node->lhsTargets[0]->type == NodeType::CELL_INDEX
             && node->lhsTargets[0]->children.size() == 2
             && node->lhsTargets[0]->children[0]->type == NodeType::IDENTIFIER)
            || (node->lhsTargets[0]->type == NodeType::FIELD_ACCESS
                && node->lhsTargets[0]->children.size() == 1
                && node->lhsTargets[0]->children[0]->type == NodeType::IDENTIFIER));

    // First-class multi-output call args [a,b]=f(x, c{idx}): if any arg is a brace cell-
    // index (a potential CSL, incl. a variable subscript), compile every arg with
    // compileNodeExpand (preserving a CSL) into consecutive registers and emit
    // CALL_FLATTEN_MULTI, which flattens any CSL arg into the runtime arg list and runs
    // the full CALL_MULTI target dispatch. Single-target CSL LHS ([varargout{1:n}]=f(c{:}))
    // falls through to CALL_MULTI_CSL below which already splats CSL args at runtime.
    if (!isSingleCslTarget && callNode->children[0]->type == NodeType::IDENTIFIER) {
        bool anyBraceArg = false;
        for (keel::usize i = 1; i < callNode->children.size(); ++i)
            if (callNode->children[i]->type == NodeType::CELL_INDEX) { anyBraceArg = true; break; }
        const keel::String &fname = callNode->children[0]->strValue;
        const bool calleeIsVar = varRegisters_.contains(fname)
                                 || upvalueRegs_.contains(fname)
                                 || (isTopLevel_ && engine_.workspaceEnv().getLocal(fname) != nullptr);
        if (anyBraceArg && !calleeIsVar) {
            keel::Array<keel::u16> argRegs;
            for (keel::usize i = 1; i < callNode->children.size(); ++i)
                argRegs.push_back(compileNodeExpand(callNode->children[i].get()));
            const NestedFuncInfo *nit = nestedFuncInfo_.get(fname);
            if (nit) {
                for (const auto &uvName : nit->upvalueNames) {
                    const keel::u16 *boxPtr = allScopeUpvalueBoxRegs_.get(uvName);
                    if (!boxPtr)
                        throw numkit::Error("Compiler: missing upvalue box register");
                    argRegs.push_back(*boxPtr);
                }
            }
            keel::u16 argBase = nextReg_;
            for (keel::usize i = 0; i < argRegs.size(); ++i) {
                keel::u16 slot = tempReg();
                if (argRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, argRegs[i]);
            }
            keel::u16 outBase = reserveRegs(nout);
            keel::StringRef subName = nit ? keel::StringRef{} : resolveFileSubfunc(fname);
            keel::i32 funcIdx = addStringConstant(
                nit ? nit->compiledName.as_ref()
                    : (!subName.empty() ? subName : fname.as_ref()));
            emit(Instruction::make_abcde(OpCode::CALL_FLATTEN_MULTI, outBase, argBase,
                                         keel::as<keel::u16>(argRegs.size()), funcIdx,
                                         keel::as<keel::u16>(nout)));
            distribute(outBase);
            if (complex)
                return nout ? outBase : 0;
            return outRegs.empty() ? 0 : outRegs[0];
        }
        if (anyBraceArg && calleeIsVar) {
            keel::Array<keel::u16> flatRegs;
            for (keel::usize i = 1; i < callNode->children.size(); ++i)
                flatRegs.push_back(compileNodeExpand(callNode->children[i].get()));
            keel::u16 flatBase = nextReg_;
            for (keel::usize i = 0; i < flatRegs.size(); ++i) {
                keel::u16 slot = tempReg();
                if (flatRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, flatRegs[i]);
            }
            keel::u16 fhReg = varRegLookup(fname);
            keel::i32 nameIdx = addStringConstant(fname);
            if (const keel::u16 *uv = upvalueRegs_.get(fname))
                emit(Instruction::make_abcde(OpCode::UPVAL_LOAD, fhReg, *uv, 0, nameIdx, 0));
            else
                emit(Instruction::make_abcde(OpCode::ASSERT_DEF, fhReg, fhReg, 0, nameIdx, 1));
            const keel::u16 noutF = keel::as<keel::u16>(keel::max<keel::usize>(nout, 1));
            keel::u16 outBase = reserveRegs(noutF);
            emit(Instruction::make_abcde(OpCode::CALL_INDIRECT_FLATTEN,
                                         outBase, fhReg, flatBase,
                                         keel::as<keel::u16>(flatRegs.size()),
                                         noutF));
            distribute(outBase);
            if (complex)
                return nout ? outBase : 0;
            return outRegs.empty() ? 0 : outRegs[0];
        }
    }

    const keel::String &funcName = callNode->children[0]->strValue;

    bool calleeIsVar = (varRegisters_.contains(funcName)
                        || upvalueRegs_.contains(funcName));
    if (!calleeIsVar && isTopLevel_ && !engine_.isReservedName(funcName)) {
        Value *existing = engine_.getVariable(funcName);
        if (existing && !existing->isUnset() && !existing->isDeleted()) {
            const bool isCallable = existing->isFuncHandle();
            if (isCallable
                || (!engine_.isKnownLeafName(funcName) && !engine_.hasFunction(funcName)))
                calleeIsVar = true;
        }
    }

    // Single CSL assignment target: [C{2:3}] = deal(...) or [arr.Prop] = deal(...)
    if (complex && nout == 1 && !calleeIsVar && node->lhsTargets.size() == 1
        && node->lhsTargets[0]) {
        const ASTNode *tgt0 = node->lhsTargets[0].get();
        const bool isCell1D = (tgt0->type == NodeType::CELL_INDEX
                               && tgt0->children.size() == 2
                               && tgt0->children[0]->type == NodeType::IDENTIFIER);
        const bool isSimpleField = (tgt0->type == NodeType::FIELD_ACCESS
                                    && tgt0->children.size() == 1
                                    && tgt0->children[0]->type == NodeType::IDENTIFIER);
        if (isCell1D || isSimpleField) {
            const keel::String &rootName = tgt0->children[0]->strValue;
            keel::u16 rootReg = varRegWrite(rootName);
            emitUpvalLoadRawIfShared(rootName, rootReg);
            keel::u16 idxReg = 0;
            keel::u16 noutReg = tempReg();
            if (isCell1D) {
                IndexContextGuard guard(*this, rootReg, 1);
                idxReg = compileNode(tgt0->children[1].get());
                emitABC(OpCode::CSL_CELL_COUNT, noutReg, rootReg, idxReg);
            } else {
                emitAB(OpCode::CSL_FIELD_COUNT, noutReg, rootReg);
            }
            keel::Array<keel::u16> cslArgRegs;
            for (keel::usize i = 1; i < callNode->children.size(); ++i)
                cslArgRegs.push_back(compileNodeExpand(callNode->children[i].get()));
            const NestedFuncInfo *nIt = nestedFuncInfo_.get(funcName);
            if (nIt) {
                for (const auto &uvName : nIt->upvalueNames) {
                    const keel::u16 *boxPtr = allScopeUpvalueBoxRegs_.get(uvName);
                    if (!boxPtr)
                        throw numkit::Error("Compiler: missing upvalue box register");
                    cslArgRegs.push_back(*boxPtr);
                }
            }
            keel::u16 argBase = nextReg_;
            for (keel::usize i = 0; i < cslArgRegs.size(); ++i) {
                keel::u16 slot = tempReg();
                if (cslArgRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, cslArgRegs[i]);
            }
            keel::u16 outCslReg = tempReg();
            keel::StringRef subName = nIt ? keel::StringRef{} : resolveFileSubfunc(funcName);
            keel::i32 funcIdx = addStringConstant(
                nIt ? nIt->compiledName.as_ref()
                    : (!subName.empty() ? subName : funcName.as_ref()));
            keel::usize callIdx = chunk_.code.size();
            emit(Instruction::make_abcde(OpCode::CALL_MULTI_CSL, outCslReg, argBase,
                                         keel::as<keel::u16>(cslArgRegs.size()),
                                         funcIdx, noutReg));
            recordCallArgNames(callNode, callIdx);
            if (isCell1D) {
                emitABC(OpCode::CELL_SET, rootReg, idxReg, outCslReg);
            } else {
                keel::i32 fieldIdx = addStringConstant(tgt0->strValue);
                emitABC(OpCode::FIELD_SET, rootReg, outCslReg, 0);
                chunk_.code.back().d = fieldIdx;
            }
            emitUpvalStoreIfShared(rootName, rootReg);
            if (!mayClear_)
                definedRegs_.set(rootReg);
            if (!node->suppressOutput) {
                keel::i32 dispIdx = addStringConstant(rootName);
                emitAD(OpCode::DISPLAY, rootReg, dispIdx);
            }
            return outCslReg;
        }
    }

    // Compile call arguments
    keel::Array<keel::u16> argRegs;
    for (keel::usize i = 1; i < callNode->children.size(); ++i)
        argRegs.push_back(compileNode(callNode->children[i].get()));

    const NestedFuncInfo *nestedIt = (!calleeIsVar) ? nestedFuncInfo_.get(funcName) : nullptr;
    if (nestedIt) {
        for (const auto &uvName : nestedIt->upvalueNames) {
            const keel::u16 *boxPtr = allScopeUpvalueBoxRegs_.get(uvName);
            if (!boxPtr)
                throw numkit::Error("Compiler: missing upvalue box register");
            argRegs.push_back(*boxPtr);
        }
    }

    keel::u16 argBase = nextReg_;
    for (keel::usize i = 0; i < argRegs.size(); ++i) {
        keel::u16 slot = tempReg();
        if (argRegs[i] != slot)
            emitAB(OpCode::MOVE, slot, argRegs[i]);
    }

    // Allocate consecutive registers for output
    keel::u16 outBase = reserveRegs(nout);

    if (calleeIsVar) {
        keel::u16 fhReg = varRegLookup(funcName);
        if (const keel::u16 *uv = upvalueRegs_.get(funcName)) {
            keel::i32 nameIdx = addStringConstant(funcName);
            emit(Instruction::make_abcde(OpCode::UPVAL_LOAD, fhReg, *uv, 0, nameIdx, 0));
        }
        keel::usize callIdx = chunk_.code.size();
        // CALL_INDIRECT_MULTI: a=outBase, b=fhReg, c=argBase, d=nargs, e=nout
        emit(Instruction::make_abcde(OpCode::CALL_INDIRECT_MULTI,
                                     outBase, fhReg, argBase,
                                     keel::as<keel::i32>(argRegs.size()),
                                     keel::as<keel::u16>(nout)));
        recordCallArgNames(callNode, callIdx);
        distribute(outBase);
        if (complex)
            return nout ? outBase : 0;
        return outRegs.empty() ? 0 : outRegs[0];
    }

    keel::StringRef subName = nestedIt ? keel::StringRef{} : resolveFileSubfunc(funcName);
    keel::i32 funcIdx = addStringConstant(
        nestedIt ? nestedIt->compiledName.as_ref()
                 : (!subName.empty() ? subName : funcName.as_ref()));

    // CALL_MULTI: a=outBase, d=funcIdx, b=argBase, c=nargs, e=nout
    keel::usize callMultiIdx = chunk_.code.size();
    emit(Instruction::make_abcde(OpCode::CALL_MULTI,
                                 outBase,
                                 argBase,
                                 keel::as<keel::u16>(argRegs.size()),
                                 funcIdx,
                                 keel::as<keel::u16>(nout)));
    recordCallArgNames(callNode, callMultiIdx);

    distribute(outBase);

    if (complex)
        return nout ? outBase : 0;
    return outRegs.empty() ? 0 : outRegs[0];
}

} // namespace numkit
