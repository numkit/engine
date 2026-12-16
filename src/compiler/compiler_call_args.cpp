// src/compiler/compiler_call_args.cpp
// Anonymous closure compilation, free-variable capture, and superclass calls.
#include <keel/core.h>
#include <keel/number.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/code_registry.hpp"
#include "engine/environment.hpp"
#include "engine/stack_guard.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/fn_handle.hpp>

namespace numkit {

// Collect free variables in AST node — identifiers used but not in params/locals
void Compiler::collectFreeVars(const ASTNode *node,
                               keel::ArrayRef<keel::String> params,
                               keel::Array<keel::String> &freeVars)
{
    if (!node)
        return;

    if (node->type == NodeType::IDENTIFIER) {
        const keel::String &name = node->strValue;
        // Skip if it's a parameter
        for (const auto &p : params)
            if (p == name)
                return;
        // Skip if already collected
        for (const auto &f : freeVars)
            if (f == name)
                return;
        // Skip __result__ (synthetic return var)
        if (name == "__result__")
            return;
        // Skip unshadowed built-in reserved constants (pi, eps, inf, nan, ...):
        // the anonymous function chunk resolves them directly from constantsEnv_.
        if (engine_.isReservedName(name) && !chunk_.assignedVars.contains(name)
            && (!isTopLevel_ || !engine_.workspaceEnv().get(name)))
            return;
        // Check if exists in outer scope
        if (varRegisters_.contains(name) || upvalueRegs_.contains(name) || nestedFuncInfo_.contains(name)) {
            freeVars.push_back(name.clone());
        }
        return;
    }

    if (node->type == NodeType::ANON_FUNC) {
        if (!node->strValue.empty() && node->children.empty()) {
            const keel::String &fn = node->strValue;
            for (const auto &p : params)
                if (p == fn)
                    return;
            for (const auto &f : freeVars)
                if (f == fn)
                    return;
            if (nestedFuncInfo_.contains(fn))
                freeVars.push_back(fn.clone());
            return;
        }
        keel::Array<keel::String> mergedParams;
        mergedParams.reserve(params.size() + node->paramNames.size());
        for (const auto &p : params)
            mergedParams.push_back(p.clone());
        for (const auto &p : node->paramNames)
            mergedParams.push_back(p.clone());
        for (auto &child : node->children)
            collectFreeVars(child.get(), mergedParams.as_ref(), freeVars);
        return;
    }

    // Recurse into children
    for (auto &child : node->children)
        collectFreeVars(child.get(), params, freeVars);
    for (auto &[a, b] : node->branches) {
        collectFreeVars(a.get(), params, freeVars);
        collectFreeVars(b.get(), params, freeVars);
    }
    if (node->elseBranch)
        collectFreeVars(node->elseBranch.get(), params, freeVars);
}

keel::u16 Compiler::compileAnonFunc(const ASTNode *node)
{
    // Case 1: @funcname — handle to existing function
    if (!node->strValue.empty() && node->children.empty()) {
        if (const NestedFuncInfo *ninfo = nestedFuncInfo_.get(node->strValue))
            return emitNestedFuncHandle(*ninfo);
        keel::u16 dst = tempReg();
        keel::StringRef sub = resolveFileSubfunc(node->strValue);
        Value fh = fn_handle::create(sub.empty() ? node->strValue.as_ref() : sub,
                                     engine_.allocator());
        if (!sub.empty())
            fn_handle::setSource(fh, node->strValue);
        keel::i32 constIdx = appendConstant(keel::move(fh));
        emitAD(OpCode::LOAD_CONST, dst, constIdx);
        return dst;
    }

    // Case 2: @(params) expr — anonymous function with possible closure capture.
    keel::i32 id = engine_.anonNameCounter_.fetch_add(1, keel::MemoryOrder::Relaxed);
    keel::String anonName = keel::format("__anon_{}", id);

    // Build a synthetic function AST node
    auto funcNode = makeNode(NodeType::FUNCTION_DEF);
    funcNode->strValue = anonName.clone();
    funcNode->paramNames = node->paramNames.clone();
    const ASTNode *bodyExpr = node->children[0].get();
    bool forwardVarargout =
        bodyExpr->type == NodeType::CALL
        && !bodyExpr->children.empty()
        && bodyExpr->children[0]->type == NodeType::IDENTIFIER
        && bodyExpr->children[0]->strValue != "__numkit_fwd_call__";
    if (forwardVarargout) {
        const keel::String &callee = bodyExpr->children[0]->strValue;
        bool calleeIsVar =
            varRegisters_.contains(callee)
            || upvalueRegs_.contains(callee)
            || nestedFuncInfo_.contains(callee);
        for (const auto &p : node->paramNames)
            if (p == callee) { calleeIsVar = true; break; }
        if (calleeIsVar)
            forwardVarargout = false;
    }

    auto rewriteNestedRefs = [&](auto &self, ASTNode *cur,
                                 keel::ArrayRef<keel::String> boundParams,
                                 bool isCallCallee) -> void {
        if (!cur || nestedFuncInfo_.empty())
            return;
        auto isBound = [&](keel::StringRef nm) {
            for (const auto &bp : boundParams)
                if (bp == nm)
                    return true;
            return false;
        };
        if (cur->type == NodeType::ANON_FUNC) {
            if (!cur->strValue.empty() && cur->children.empty()
                && !isBound(cur->strValue) && nestedFuncInfo_.contains(cur->strValue)) {
                cur->type = NodeType::IDENTIFIER;
                return;
            }
            keel::Array<keel::String> merged;
            merged.reserve(boundParams.size() + cur->paramNames.size());
            for (const auto &bp : boundParams)
                merged.push_back(bp.clone());
            for (const auto &p : cur->paramNames)
                merged.push_back(p.clone());
            for (auto &ch : cur->children)
                self(self, ch.get(), merged.as_ref(), false);
            return;
        }
        if (cur->type == NodeType::IDENTIFIER && !isCallCallee
            && !isBound(cur->strValue) && nestedFuncInfo_.contains(cur->strValue)
            && !varRegisters_.contains(cur->strValue) && !upvalueRegs_.contains(cur->strValue)) {
            keel::String fn = keel::move(cur->strValue);
            cur->type = NodeType::CALL;
            cur->strValue.clear();
            auto calleeNode = makeNode(NodeType::IDENTIFIER);
            calleeNode->strValue = keel::move(fn);
            cur->children.push_back(keel::move(calleeNode));
            return;
        }
        for (keel::usize i = 0; i < cur->children.size(); ++i) {
            const bool childIsCallee = (cur->type == NodeType::CALL && i == 0);
            self(self, cur->children[i].get(), boundParams, childIsCallee);
        }
        for (auto &[a, b] : cur->branches) {
            self(self, a.get(), boundParams, false);
            self(self, b.get(), boundParams, false);
        }
        if (cur->elseBranch)
            self(self, cur->elseBranch.get(), boundParams, false);
    };

    auto bodyBlock = makeNode(NodeType::BLOCK);
    auto assignNode = makeNode(NodeType::ASSIGN);
    assignNode->suppressOutput = true;

    if (forwardVarargout) {
        funcNode->returnNames.push_back(keel::String::from("varargout"));
        auto vaId = makeNode(NodeType::IDENTIFIER);
        vaId->strValue.assign("varargout");
        assignNode->children.push_back(keel::move(vaId));
        // RHS: __numkit_fwd_call__(nargout, 'g', args...)
        auto fwdCall = makeNode(NodeType::CALL);
        auto fwdId = makeNode(NodeType::IDENTIFIER);
        fwdId->strValue.assign("__numkit_fwd_call__");
        fwdCall->children.push_back(keel::move(fwdId));
        auto nargoutId = makeNode(NodeType::IDENTIFIER);
        nargoutId->strValue.assign("nargout");
        fwdCall->children.push_back(keel::move(nargoutId));
        auto fnameStr = makeNode(NodeType::STRING_LITERAL);
        keel::StringRef sub = resolveFileSubfunc(bodyExpr->children[0]->strValue);
        fnameStr->strValue = sub.empty()
                                 ? bodyExpr->children[0]->strValue.clone()
                                 : keel::String::from(sub);
        fwdCall->children.push_back(keel::move(fnameStr));
        for (keel::usize i = 1; i < bodyExpr->children.size(); ++i) {
            auto clonedArg = cloneNode(bodyExpr->children[i].get());
            rewriteNestedRefs(rewriteNestedRefs, clonedArg.get(), node->paramNames.as_ref(), false);
            fwdCall->children.push_back(keel::move(clonedArg));
        }
        assignNode->children.push_back(keel::move(fwdCall));
    } else {
        funcNode->returnNames.push_back(keel::String::from("__result__"));
        auto resultId = makeNode(NodeType::IDENTIFIER);
        resultId->strValue.assign("__result__");
        assignNode->children.push_back(keel::move(resultId));
        auto clonedExpr = cloneNode(node->children[0].get());
        rewriteNestedRefs(rewriteNestedRefs, clonedExpr.get(), node->paramNames.as_ref(), false);
        assignNode->children.push_back(keel::move(clonedExpr));
    }
    bodyBlock->children.push_back(keel::move(assignNode));
    funcNode->children.push_back(keel::move(bodyBlock));

    // Find free variables in body that exist in outer scope but are not params
    keel::Array<keel::String> capturedNames;
    collectFreeVars(node->children[0].get(), node->paramNames.as_ref(), capturedNames);

    keel::Array<keel::String> activeCaptures;
    for (auto &name : capturedNames) {
        if (varRegisters_.contains(name) || upvalueRegs_.contains(name) || nestedFuncInfo_.contains(name)) {
            activeCaptures.push_back(name.clone());
            funcNode->paramNames.push_back(name.clone());
        }
    }

    // Compile as separate chunk
    BytecodeChunk funcChunk = compileFunction(funcNode.get());

    keel::Array<keel::u16> capturedOuterRegs;
    capturedOuterRegs.reserve(activeCaptures.size());
    for (const auto &name : activeCaptures) {
        if (const keel::u16 *uvReg = upvalueRegs_.get(name)) {
            keel::u16 capReg = tempReg();
            emit(Instruction::make_abcde(OpCode::UPVAL_LOAD, capReg, *uvReg, 1, 0, 0));
            capturedOuterRegs.push_back(capReg);
            continue;
        }
        if (const keel::u16 *regp = varRegisters_.get(name)) {
            capturedOuterRegs.push_back(*regp);
            continue;
        }
        if (const NestedFuncInfo *ninfo = nestedFuncInfo_.get(name)) {
            capturedOuterRegs.push_back(emitNestedFuncHandle(*ninfo));
        }
    }
    funcChunk.capturedRegisters = capturedOuterRegs.clone();
    // Provenance is fixed at creation (reference rule). Compilation of a
    // NAMED function body carries that function's file explicitly (the
    // resolver compiles before the origin frame is active); everywhere
    // else the currently executing origin at compile time equals the one
    // at the ANON_FUNC node's runtime — capture from the stack.
    {
        UserFunction stamp;
        if (anonOriginKnown_) {
            stamp.originKnown = true;
            stamp.sourceFs = anonOriginFs_.clone();
            stamp.sourceDir = anonOriginDir_.clone();
            stamp.sourceFile = anonOriginFile_.clone();
        } else {
            engine_.captureScriptOrigin(stamp);
        }
        funcChunk.originKnown = true;
        funcChunk.originFs = keel::move(stamp.sourceFs);
        funcChunk.originDir = keel::move(stamp.sourceDir);
        funcChunk.originFile = keel::move(stamp.sourceFile);
    }
    funcChunk.fileSubfuncs = fileSubfuncs_;
    funcChunk.isAnonymous = true;
    codeReg_.putWorkspace(anonName.clone(), keel::make_arc<BytecodeChunk>(keel::move(funcChunk)));

    // Mirror-register the anon-fn into engine.userFuncs_ so that callbacks
    // routed through Engine::callFunctionHandle (engine-side) can find it
    // even when VM was the active backend at handle creation time.
    // Captures travel as appended args (Engine::callFunctionHandle
    // unwraps the {handle, captures} closure cell), and our funcNode's
    // paramNames is exactly [user_params..., captured_names...] — the
    // same layout VM uses for the cell→params mapping.
    {
        UserFunction uf;
        uf.name = anonName.clone();
        uf.params = funcNode->paramNames.clone();
        uf.returns = funcNode->returnNames.clone();   // {"__result__"} or {"varargout"}
        uf.body = keel::Arc<const ASTNode>(cloneNode(funcNode->children[0].get()));
        uf.closureEnv = nullptr;
        uf.fileSubfuncs = fileSubfuncs_;
        engine_.captureScriptOrigin(uf);
        engine_.adoptUserFunction(anonName, keel::move(uf));
    }

    if (capturedOuterRegs.empty()) {
        // No captures — simple func handle
        keel::u16 dst = tempReg();
        Value fh = fn_handle::create(anonName, engine_.allocator());
        fn_handle::setSource(fh, node->strValue);   // reconstructed "@(...)..." for func2str
        keel::i32 constIdx = appendConstant(keel::move(fh));
        emitAD(OpCode::LOAD_CONST, dst, constIdx);
        return dst;
    }

    // Has captures — create a cell: {funcHandle, cap1, cap2, ...}
    keel::usize totalSlots = 1 + capturedOuterRegs.size();

    // Compile elements: funcHandle, then captured values
    keel::Array<keel::u16> elemRegs;
    // funcHandle constant
    keel::u16 fhReg = tempReg();
    Value fh = fn_handle::create(anonName, engine_.allocator());
    fn_handle::setSource(fh, node->strValue);   // reconstructed "@(...)..." for func2str
    keel::i32 constIdx = appendConstant(keel::move(fh));
    emitAD(OpCode::LOAD_CONST, fhReg, constIdx);
    elemRegs.push_back(fhReg);

    for (keel::u16 outerReg : capturedOuterRegs) {
        elemRegs.push_back(outerReg);
    }

    // Pack into consecutive registers for CLOSURE_MAKE (FUNC_HANDLE with captures)
    keel::u16 base = nextReg_;
    for (keel::usize i = 0; i < totalSlots; ++i) {
        keel::u16 slot = tempReg();
        if (elemRegs[i] != slot)
            emitAB(OpCode::MOVE, slot, elemRegs[i]);
    }

    keel::u16 dst = tempReg();
    emitABC(OpCode::CLOSURE_MAKE, dst, base, keel::as<keel::u16>(totalSlots));
    return dst;
}

keel::u16 Compiler::compileSuperCall(const ASTNode *callNode, const ASTNode *superRef,
                                   keel::i32 explicitOutBase, keel::u16 nout)
{
    const keel::String &base = superRef->strValue;
    const ASTNode *lhs = superRef->children[0].get();
    // `obj@Base(args)` (lhs is a local var/param) → super-constructor;
    // `method@Base(obj,…)` (lhs is a method-name identifier) → super-method.
    const bool isCtor = lhs->type == NodeType::IDENTIFIER
                        && (varRegisters_.contains(lhs->strValue)
                            || upvalueRegs_.contains(lhs->strValue));

    // Constructor: the seed object comes from lhs; args are the ctor args.
    keel::u16 objReg = isCtor ? compileNode(lhs) : 0;

    // Compile the call args (children[1..]) into a contiguous register
    // block. Brace-index args (obj@Base(c{:})) compile expand so the
    // runtime CSL survives to the VM chain, which splats it
    // (bugs/closed/core/super-call-no-csl-splat).
    bool anyBrace = false;
    for (keel::usize i = 1; i < callNode->children.size(); ++i)
        if (callNode->children[i]->type == NodeType::CELL_INDEX) {
            anyBrace = true;
            break;
        }
    keel::Array<keel::u16> ar;
    for (keel::usize i = 1; i < callNode->children.size(); ++i)
        ar.push_back(anyBrace ? compileNodeExpand(callNode->children[i].get())
                              : compileNode(callNode->children[i].get()));
    keel::u16 argBase = nextReg_;
    for (keel::usize i = 0; i < ar.size(); ++i) {
        keel::u16 slot = tempReg();
        if (ar[i] != slot)
            emitAB(OpCode::MOVE, slot, ar[i]);
    }
    const keel::u16 nargs = keel::as<keel::u16>(ar.size());

    if (isCtor) {
        // The super-ctor initialises obj in place: the reference engine's `obj@Base(a)`
        // is a statement form — no assignment needed. Write the result
        // straight to the obj register (varRegRead returns the
        // variable's own register, so dst == objReg updates obj
        // directly; the assign form's follow-up MOVE is skipped by
        // compileAssign's dst==src check). Saves the extra temp
        // register the tempReg()+MOVE sequence spent
        // (bugs/closed/core/super-ctor-result-discarded.md).
        keel::u16 dst = (explicitOutBase >= 0) ? keel::as<keel::u16>(explicitOutBase)
                                             : objReg;
        keel::i32 baseIdx = addStringConstant(base);
        emit(Instruction::make_abcde(OpCode::CALL_SUPER_CTOR, dst, objReg, argBase, baseIdx,
                                     nargs));
        if (dst != objReg)
            emitAB(OpCode::MOVE, objReg, dst);
        emitUpvalStoreIfShared(lhs->strValue, objReg);
        return dst;
    }
    keel::u16 outBase;
    if (explicitOutBase >= 0) {
        outBase = keel::as<keel::u16>(explicitOutBase);
    } else {
        outBase = reserveRegs(keel::max<keel::u16>(nout, 1));
    }
    keel::i32 qualIdx = addStringConstant(keel::format("{}>{}", base, lhs->strValue));
    emit(Instruction::make_abcde(OpCode::CALL_SUPER_METHOD, outBase, argBase, nargs, qualIdx,
                                 nout));
    return outBase;
}

} // namespace numkit
