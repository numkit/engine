// src/compiler/compiler_func_capture.cpp
// Function body compilation, lexical upvalue capture, return, and delete-assign.
#include <keel/core.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include "engine/stack_guard.hpp"
#include "vm/vm.hpp"
#include "compiler/compiler_internal.hpp"
#include "frontend/scope_analysis.hpp"

namespace numkit {

using scope::collectDirectNestedDefs;
using scope::collectScopeGlobalPersistentDecls;
using scope::isPseudoScopeVar;

BytecodeChunk Compiler::compileFunction(const ASTNode *funcDef,
                                        keel::Arc<const keel::String> sourceCode)
{
    struct FunctionCompileGuard
    {
        Compiler &c;
        BytecodeChunk savedChunk;
        keel::HashMap<keel::String, keel::u16> savedVarRegs;
        keel::Array<LoopContext> savedLoopStack;
        keel::HashMap<keel::i32, keel::u16> savedConstCache;
        keel::HashMap<keel::i32, keel::u16> savedPinnedConsts;
        RegBitset savedScalarRegs;
        RegBitset savedDefinedRegs;
        bool savedMayClear;
        bool savedMayInjectVars;
        keel::HashMap<keel::String, keel::u16> savedUpvalueRegs;
        keel::HashMap<keel::String, keel::u16> savedAllScopeUpvalBoxRegs;
        keel::HashMap<keel::String, NestedFuncInfo> savedNestedFuncInfo;
        const EnclosingLexicalContext *savedPendingLexicalCtx;
        keel::i32 savedNextReg;
        keel::i32 savedPeakReg;
        keel::i32 savedMaxVarReg;
        bool savedTopLevel;
        bool savedInFunctionBody;
        bool savedInFusionFallback;
        keel::u16 savedNargoutContext;
        keel::i32 savedActiveTryDepth;
        keel::u16 savedIdxArr;
        keel::u16 savedIdxDim;
        keel::u16 savedIdxNdims;
        SourceLoc savedLoc;

        explicit FunctionCompileGuard(Compiler &comp)
            : c(comp)
            , savedChunk(keel::move(comp.chunk_))
            , savedVarRegs(keel::move(comp.varRegisters_))
            , savedLoopStack(keel::move(comp.loopStack_))
            , savedConstCache(keel::move(comp.constRegCache_))
            , savedPinnedConsts(keel::move(comp.pinnedConstRegs_))
            , savedScalarRegs(keel::move(comp.scalarRegs_))
            , savedDefinedRegs(keel::move(comp.definedRegs_))
            , savedMayClear(comp.mayClear_)
            , savedMayInjectVars(comp.mayInjectVars_)
            , savedUpvalueRegs(keel::move(comp.upvalueRegs_))
            , savedAllScopeUpvalBoxRegs(keel::move(comp.allScopeUpvalueBoxRegs_))
            , savedNestedFuncInfo(keel::move(comp.nestedFuncInfo_))
            , savedPendingLexicalCtx(comp.pendingLexicalCtx_)
            , savedNextReg(comp.nextReg_)
            , savedPeakReg(comp.peakReg_)
            , savedMaxVarReg(comp.maxVarReg_)
            , savedTopLevel(comp.isTopLevel_)
            , savedInFunctionBody(comp.inFunctionBody_)
            , savedInFusionFallback(comp.inFusionFallback_)
            , savedNargoutContext(comp.nargoutContext_)
            , savedActiveTryDepth(comp.activeTryDepth_)
            , savedIdxArr(comp.indexContextArr_)
            , savedIdxDim(comp.indexContextDim_)
            , savedIdxNdims(comp.indexContextNdims_)
            , savedLoc(comp.currentLoc_)
        {}

        ~FunctionCompileGuard()
        {
            c.chunk_ = keel::move(savedChunk);
            c.varRegisters_ = keel::move(savedVarRegs);
            c.loopStack_ = keel::move(savedLoopStack);
            c.constRegCache_ = keel::move(savedConstCache);
            c.pinnedConstRegs_ = keel::move(savedPinnedConsts);
            c.scalarRegs_ = keel::move(savedScalarRegs);
            c.definedRegs_ = keel::move(savedDefinedRegs);
            c.mayClear_ = savedMayClear;
            c.mayInjectVars_ = savedMayInjectVars;
            c.upvalueRegs_ = keel::move(savedUpvalueRegs);
            c.allScopeUpvalueBoxRegs_ = keel::move(savedAllScopeUpvalBoxRegs);
            c.nestedFuncInfo_ = keel::move(savedNestedFuncInfo);
            c.pendingLexicalCtx_ = savedPendingLexicalCtx;
            c.nextReg_ = savedNextReg;
            c.peakReg_ = savedPeakReg;
            c.maxVarReg_ = savedMaxVarReg;
            c.isTopLevel_ = savedTopLevel;
            c.inFunctionBody_ = savedInFunctionBody;
            c.inFusionFallback_ = savedInFusionFallback;
            c.nargoutContext_ = savedNargoutContext;
            c.activeTryDepth_ = savedActiveTryDepth;
            c.indexContextArr_ = savedIdxArr;
            c.indexContextDim_ = savedIdxDim;
            c.indexContextNdims_ = savedIdxNdims;
            c.currentLoc_ = savedLoc;
        }
    } stateGuard(*this);

    const EnclosingLexicalContext *lexicalCtx = stateGuard.savedPendingLexicalCtx;
    pendingLexicalCtx_ = nullptr;

    isTopLevel_ = false;
    inFunctionBody_ = true;
    inFusionFallback_ = false;
    nargoutContext_ = 1;
    activeTryDepth_ = 0;
    indexContextArr_ = kInvalidReg;
    indexContextDim_ = 0;
    indexContextNdims_ = 1;

    chunk_ = BytecodeChunk{};
    chunk_.name = funcDef->strValue.clone();
    chunk_.sourceCode = sourceCode ? keel::move(sourceCode) : stateGuard.savedChunk.sourceCode;
    chunk_.paramNames = funcDef->paramNames.clone();
    chunk_.returnNames = funcDef->returnNames.clone();
    if (funcDef->paramNames.size() >= keel::as<keel::usize>(kInvalidReg)
        || funcDef->returnNames.size() >= keel::as<keel::usize>(kInvalidReg))
        throw numkit::Error(
            keel::format("Compiler: function '{}' declares more than 65534 parameters or returns",
                         funcDef->strValue)
                .c_str());
    chunk_.numParams = keel::as<keel::u16>(funcDef->paramNames.size());
    chunk_.numReturns = keel::as<keel::u16>(funcDef->returnNames.size());
    chunk_.fileSubfuncs = fileSubfuncs_;
    varRegisters_.clear();
    loopStack_.clear();
    constRegCache_.clear();
    pinnedConstRegs_.clear();
    scalarRegs_.reset();
    definedRegs_.reset();
    mayClear_ = false;
    mayInjectVars_ = false;
    upvalueRegs_.clear();
    allScopeUpvalueBoxRegs_.clear();
    nestedFuncInfo_.clear();
    nextReg_ = 0;
    peakReg_ = 0;
    maxVarReg_ = 0;

    const ASTNode *bodyRoot = funcDef->children.empty() ? nullptr : funcDef->children[0].get();

    // Pre-scan global and persistent declarations in this function's own body
    // before setting up lexical upvalues and preallocating locals.
    if (bodyRoot)
        collectScopeGlobalPersistentDecls(bodyRoot, chunk_.globalNames, chunk_.persistentNames);

    // Allocate registers for parameters (they come pre-loaded by VM)
    for (auto &param : funcDef->paramNames) {
        varRegWrite(param);
    }

    // Allocate registers for return variables (default to empty; no initialization needed).
    for (auto &ret : funcDef->returnNames) {
        varRegWrite(ret); // will be populated by the body
    }

    for (auto &gn : chunk_.globalNames)
        varRegWrite(gn);
    for (auto &pn : chunk_.persistentNames)
        varRegWrite(pn);

    // Always allocate nargin/nargout so they're visible in debugger (pre-
    // loaded by the VM on entry).
    keel::u16 narginReg = varRegLookup("nargin");
    keel::u16 nargoutReg = varRegLookup("nargout");
    definedRegs_.set(narginReg);
    definedRegs_.set(nargoutReg);
    setupFunctionArguments(bodyRoot);

    // Collect direct nested function definitions and set up lexical upvalues.
    keel::Array<const ASTNode *> directNestedDefs;
    if (bodyRoot)
        collectDirectNestedDefs(bodyRoot, directNestedDefs);

    keel::HashSet<keel::String> ownDeclaredShadow;
    for (const auto &p : funcDef->paramNames) ownDeclaredShadow.insert(p.clone());
    for (const auto &r : funcDef->returnNames) ownDeclaredShadow.insert(r.clone());
    for (const auto &g : chunk_.globalNames) ownDeclaredShadow.insert(g.clone());
    for (const auto &p : chunk_.persistentNames) ownDeclaredShadow.insert(p.clone());

    keel::Array<keel::String> activeUpvalues;
    if (lexicalCtx) {
        for (const auto &u : lexicalCtx->inheritedUpvalueNames) {
            keel::u16 boxReg = allocPinnedReg();
            chunk_.upvalueParamRegs.push_back(boxReg);
            allScopeUpvalueBoxRegs_.put(u.clone(), boxReg);
            activeUpvalues.push_back(u.clone());
            if (!ownDeclaredShadow.contains(u) && !isPseudoScopeVar(u)) {
                varRegLookup(u, /*preloadReserved=*/false);
                upvalueRegs_.put(u.clone(), boxReg);
                chunk_.upvalueBoxRegs.put(u.clone(), boxReg);
            }
        }
        for (auto [sibName, sibInfo] : lexicalCtx->siblingNestedFuncs)
            nestedFuncInfo_.put(sibName.clone(), sibInfo.clone());
    }

    keel::Array<keel::String> assignedVec;
    if (bodyRoot)
        collectAssignedNames(bodyRoot, assignedVec);
    keel::HashSet<keel::String> assignedSet;
    for (const auto &a : assignedVec)
        assignedSet.insert(a.clone());
    keel::HashSet<keel::String> identifiers;
    if (bodyRoot)
        collectAllIdentifiers(bodyRoot, identifiers);

    if (!directNestedDefs.empty()) {
        keel::HashSet<keel::String> directNestedNames;
        for (const ASTNode *nd : directNestedDefs)
            directNestedNames.insert(nd->strValue.clone());

        auto collectDescendantRefs = [&](auto &self, const ASTNode *nfn,
                                         keel::HashSet<keel::String> &allRefs,
                                         keel::HashSet<keel::String> &asgnRefs) -> void {
            if (!nfn || nfn->children.empty())
                return;
            const ASTNode *nb = nfn->children[0].get();
            keel::HashSet<keel::String> shadow;
            for (const auto &p : nfn->paramNames) shadow.insert(p.clone());
            for (const auto &r : nfn->returnNames) shadow.insert(r.clone());
            keel::Array<keel::String> ng, np;
            collectScopeGlobalPersistentDecls(nb, ng, np);
            for (const auto &g : ng) shadow.insert(g.clone());
            for (const auto &p : np) shadow.insert(p.clone());

            keel::HashSet<keel::String> nIds;
            collectAllIdentifiers(nb, nIds);
            keel::Array<keel::String> nAsgnVec;
            collectAssignedNames(nb, nAsgnVec);

            for (const auto &id : nIds) {
                if (!shadow.contains(id) && !isPseudoScopeVar(id))
                    allRefs.insert(id.clone());
            }
            for (const auto &asgn : nAsgnVec) {
                if (!shadow.contains(asgn) && !isPseudoScopeVar(asgn)) {
                    allRefs.insert(asgn.clone());
                    asgnRefs.insert(asgn.clone());
                }
            }

            keel::Array<const ASTNode *> subDefs;
            collectDirectNestedDefs(nb, subDefs);
            for (const ASTNode *sd : subDefs)
                shadow.insert(sd->strValue.clone());
            for (const ASTNode *sd : subDefs) {
                keel::HashSet<keel::String> subAll, subAsgn;
                self(self, sd, subAll, subAsgn);
                for (const auto &id : subAll)
                    if (!shadow.contains(id) && !isPseudoScopeVar(id))
                        allRefs.insert(id.clone());
                for (const auto &asgn : subAsgn)
                    if (!shadow.contains(asgn) && !isPseudoScopeVar(asgn))
                        asgnRefs.insert(asgn.clone());
            }
        };

        keel::HashSet<keel::String> descAllRefs, descAsgnRefs;
        for (const ASTNode *nd : directNestedDefs)
            collectDescendantRefs(collectDescendantRefs, nd, descAllRefs, descAsgnRefs);

        keel::HashSet<keel::String> ownDeclaredOrAssigned = ownDeclaredShadow.clone();
        for (const auto &a : assignedVec)
            ownDeclaredOrAssigned.insert(a.clone());

        // Deterministic order for newly boxed variables of this scope
        keel::Array<keel::String> candidateVars;
        auto addCandidate = [&](keel::StringRef nm) {
            if (nm.empty() || isPseudoScopeVar(nm) || directNestedNames.contains(nm)
                || allScopeUpvalueBoxRegs_.contains(nm))
                return;
            for (const auto &cv : candidateVars)
                if (cv == nm)
                    return;
            candidateVars.push_back(keel::String::from(nm));
        };
        for (const auto &p : funcDef->paramNames) addCandidate(p);
        for (const auto &r : funcDef->returnNames) addCandidate(r);
        for (const auto &g : chunk_.globalNames) addCandidate(g);
        for (const auto &p : chunk_.persistentNames) addCandidate(p);
        for (const auto &a : assignedVec) addCandidate(a);
        for (const auto &id : identifiers) {
            if (descAsgnRefs.contains(id))
                addCandidate(id);
        }

        keel::HashSet<keel::String> preloadedOnEntry;
        for (const auto &p : funcDef->paramNames) preloadedOnEntry.insert(p.clone());
        for (const auto &r : funcDef->returnNames) preloadedOnEntry.insert(r.clone());
        for (const auto &g : chunk_.globalNames) preloadedOnEntry.insert(g.clone());
        for (const auto &p : chunk_.persistentNames) preloadedOnEntry.insert(p.clone());

        for (const auto &nm : candidateVars) {
            const bool shared = (ownDeclaredOrAssigned.contains(nm) && descAllRefs.contains(nm))
                                || (identifiers.contains(nm) && descAsgnRefs.contains(nm));
            if (!shared)
                continue;
            keel::u16 mirrorReg = varRegLookup(nm, /*preloadReserved=*/false);
            keel::u16 boxReg = allocPinnedReg();
            keel::u16 initSrc = preloadedOnEntry.contains(nm) ? mirrorReg : kInvalidReg;
            emitAB(OpCode::UPVAL_NEW, boxReg, initSrc);
            upvalueRegs_.put(nm.clone(), boxReg);
            allScopeUpvalueBoxRegs_.put(nm.clone(), boxReg);
            chunk_.upvalueBoxRegs.put(nm.clone(), boxReg);
            activeUpvalues.push_back(nm.clone());
            chunk_.assignedVars.insert(nm.clone());
        }

        // Register all direct nested functions before compiling any of them so
        // mutual recursion between siblings and self-recursion resolve cleanly.
        for (const ASTNode *nd : directNestedDefs) {
            keel::String compiledName = keel::format("{}>{}", chunk_.name, nd->strValue);
            keel::String dispSrc = compiledName.clone();
            for (keel::usize ci = 0; ci < dispSrc.size(); ++ci)
                if (dispSrc[ci] == '>')
                    dispSrc[ci] = '/';
            nestedFuncInfo_.put(nd->strValue.clone(), NestedFuncInfo{
                keel::move(compiledName), keel::move(dispSrc), activeUpvalues.clone()});
        }

        EnclosingLexicalContext childLexCtx{activeUpvalues.clone(), nestedFuncInfo_.clone()};
        for (const ASTNode *nd : directNestedDefs) {
            const NestedFuncInfo &info = *nestedFuncInfo_.get(nd->strValue);
            ASTNode nestedNode(NodeType::FUNCTION_DEF);
            nestedNode.strValue = info.compiledName.clone();
            nestedNode.paramNames = nd->paramNames.clone();
            nestedNode.returnNames = nd->returnNames.clone();
            nestedNode.line = nd->line;
            nestedNode.col = nd->col;
            nestedNode.endLine = nd->endLine;
            if (!nd->children.empty())
                nestedNode.children.push_back(cloneNode(nd->children[0].get()));

            pendingLexicalCtx_ = &childLexCtx;
            BytecodeChunk nestedChunk = compileFunction(&nestedNode, chunk_.sourceCode);
            pendingLexicalCtx_ = nullptr;
            nestedChunk.parentFuncName = chunk_.parentFuncName.empty()
                                             ? chunk_.name.clone()
                                             : chunk_.parentFuncName.clone();

            UserFunction nuf;
            nuf.name = info.compiledName.clone();
            nuf.params = nd->paramNames.clone();
            nuf.returns = nd->returnNames.clone();
            if (!nd->children.empty())
                nuf.body = keel::Arc<const ASTNode>(cloneNode(nd->children[0].get()));
            nuf.closureEnv = nullptr;
            nuf.numUpvalueCaptures = info.upvalueNames.size();

            auto nestedChunkArc = keel::make_arc<BytecodeChunk>(keel::move(nestedChunk));
            if (scriptDepth_ > 0) {
                scriptLocalCompiledFuncs_.put(info.compiledName.clone(), keel::move(nestedChunkArc));
                engine_.adoptUserFunction(info.compiledName, keel::move(nuf), /*scriptScope=*/true);
            } else {
                compiledFuncs_.put(info.compiledName.clone(), keel::move(nestedChunkArc));
                engine_.adoptUserFunction(info.compiledName, keel::move(nuf), /*scriptScope=*/false);
            }
        }
    }

    for (const auto &name : identifiers) {
        if (varRegisters_.contains(name) || assignedSet.contains(name) || upvalueRegs_.contains(name))
            continue;
        if (engine_.isReservedName(name)) {
            varRegLookup(name, /*preloadReserved=*/true);
        }
    }

    if (bodyRoot) {
        preallocateAssignedVars(bodyRoot);
        preallocatePinnedConstants(bodyRoot);
    }
    if (!mayClear_) {
        definedRegs_.set(narginReg);
        definedRegs_.set(nargoutReg);
    }

    // Compile body
    if (bodyRoot) {
        const ASTNode *savedRoot = chunkRootAst_;
        chunkRootAst_            = bodyRoot;
        if (chunk_.hasArgumentsBlock)
            compileArgumentsPrologue(bodyRoot);
        compileNode(bodyRoot);
        chunkRootAst_ = savedRoot;
    }

    // Set source location to the 'end' keyword so breakpoints on it fire
    if (funcDef->endLine > 0)
        currentLoc_ = {funcDef->endLine, 1};

    // Emit return: collect return values
    const auto &rnames = funcDef->returnNames;
    const bool hasVarargout = !rnames.empty() && rnames.back() == "varargout";
    if (hasVarargout) {
        emitVarargoutReturn();
    } else if (rnames.size() == 1) {
        keel::u16 retReg = varRegLookup(funcDef->returnNames[0]);
        emitUpvalLoadRawIfShared(funcDef->returnNames[0], retReg);
        emitA(OpCode::RET, retReg);
    } else if (funcDef->returnNames.empty()) {
        emitNone(OpCode::RET_EMPTY);
    } else {
        keel::usize nret = funcDef->returnNames.size();
        keel::Array<keel::u16> retRegs;
        for (auto &name : funcDef->returnNames) {
            keel::u16 r = varRegLookup(name);
            emitUpvalLoadRawIfShared(name, r);
            retRegs.push_back(r);
        }
        bool consecutive = true;
        for (keel::usize i = 1; i < nret; ++i)
            if (retRegs[i] != retRegs[0] + i) { consecutive = false; break; }
        if (consecutive) {
            emitAB(OpCode::RET_MULTI, retRegs[0], keel::as<keel::u16>(nret));
        } else {
            keel::u16 base = nextReg_;
            for (keel::usize i = 0; i < nret; ++i) {
                keel::u16 slot = tempReg();
                if (retRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, retRegs[i]);
            }
            emitAB(OpCode::RET_MULTI, base, keel::as<keel::u16>(nret));
        }
    }

    chunk_.numRegisters = keel::as<keel::u32>(peakReg_);

    for (auto [name, reg] : varRegisters_)
        chunk_.varMap.push_back(VarRegEntry{name.clone(), reg});

    chunk_.narginReg = narginReg;
    chunk_.nargoutReg = nargoutReg;
    if (const keel::u16 *vaReg = varRegisters_.get("varargin"))
        chunk_.vararginReg = *vaReg;
    if (!chunk_.returnNames.empty()) {
        if (const keel::u16 *frReg = varRegisters_.get(chunk_.returnNames[0]))
            chunk_.firstReturnReg = *frReg;
    }
    chunk_.mayUseInputname = mayInjectVars_;
    if (!chunk_.mayUseInputname) {
        for (const auto &s : chunk_.strings) {
            if (s == "inputname" || s == "eval" || s == "evalin" || s == "feval") {
                chunk_.mayUseInputname = true;
                break;
            }
        }
    }

    return keel::move(chunk_);
}

void Compiler::emitVarargoutReturn()
{
    const auto &rns = chunk_.returnNames;
    const keel::usize numFixed = rns.size() - 1;
    keel::u16 vaReg = varRegLookup("varargout");
    emitUpvalLoadRawIfShared("varargout", vaReg);
    keel::u16 fixedBase = 0;
    if (numFixed > 0) {
        fixedBase = keel::as<keel::u16>(nextReg_);
        for (keel::usize i = 0; i < numFixed; ++i) {
            keel::u16 slot = tempReg();
            keel::u16 r = varRegLookup(rns[i]);
            emitUpvalLoadRawIfShared(rns[i], r);
            if (r != slot)
                emitAB(OpCode::MOVE, slot, r);
        }
    }
    emit(Instruction::make_abcde(OpCode::RET_VARARGOUT, fixedBase,
                                 keel::as<keel::u16>(numFixed), vaReg, 0, 0));
}

keel::u16 Compiler::compileReturn(const ASTNode * /*node*/)
{
    if (!chunk_.returnNames.empty() && chunk_.returnNames.back() == "varargout") {
        emitVarargoutReturn();
        return 0;
    }
    if (chunk_.returnNames.size() <= 1) {
        if (!chunk_.returnNames.empty()) {
            keel::u16 retReg = varRegLookup(chunk_.returnNames[0]);
            emitUpvalLoadRawIfShared(chunk_.returnNames[0], retReg);
            emitA(OpCode::RET, retReg);
        } else {
            emitNone(OpCode::RET_EMPTY);
        }
    } else {
        keel::usize nret = chunk_.returnNames.size();
        keel::Array<keel::u16> retRegs;
        for (auto &name : chunk_.returnNames) {
            keel::u16 r = varRegLookup(name);
            emitUpvalLoadRawIfShared(name, r);
            retRegs.push_back(r);
        }
        bool consecutive = true;
        for (keel::usize i = 1; i < nret; ++i)
            if (retRegs[i] != retRegs[0] + i) { consecutive = false; break; }
        if (consecutive) {
            emitAB(OpCode::RET_MULTI, retRegs[0], keel::as<keel::u16>(nret));
        } else {
            keel::u16 base = nextReg_;
            for (keel::usize i = 0; i < nret; ++i) {
                keel::u16 slot = tempReg();
                if (retRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, retRegs[i]);
            }
            emitAB(OpCode::RET_MULTI, base, keel::as<keel::u16>(nret));
        }
    }
    return 0;
}

keel::u16 Compiler::compileDeleteAssign(const ASTNode *node)
{
    auto *lhs = node->children[0].get();
    if (lhs->type != NodeType::CALL || lhs->children.empty())
        throw numkit::Error("Compiler: invalid delete assignment syntax");

    auto *target = lhs->children[0].get();
    if (target->type != NodeType::IDENTIFIER)
        throw numkit::Error("Compiler: invalid delete target");

    keel::u16 arr = varRegWrite(target->strValue);
    emitUpvalLoadRawIfShared(target->strValue, arr);
    keel::usize nargs = lhs->children.size() - 1;

    {
        IndexContextGuard guard(*this, arr, keel::as<keel::u16>(nargs));

        if (nargs == 1) {
            keel::u16 idx = compileNode(lhs->children[1].get());
            emitAB(OpCode::INDEX_DELETE, arr, idx);
        } else if (nargs == 2) {
            keel::u16 row = compileNode(lhs->children[1].get());
            guard.setDim(1);
            keel::u16 col = compileNode(lhs->children[2].get());
            emitABC(OpCode::INDEX_DELETE_2D, arr, row, col);
        } else {
            keel::Array<keel::u16> idxRegs;
            for (keel::usize i = 0; i < nargs; ++i) {
                idxRegs.push_back(compileNode(lhs->children[1 + i].get()));
                if (i + 1 < nargs)
                    guard.setDim(keel::as<keel::u16>(i + 1));
            }
            keel::u16 base = nextReg_;
            for (keel::usize i = 0; i < nargs; ++i) {
                keel::u16 slot = tempReg();
                if (idxRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, idxRegs[i]);
            }
            emitABC(OpCode::INDEX_DELETE_ND, arr, base, keel::as<keel::u16>(nargs));
        }
    }

    emitUpvalStoreIfShared(target->strValue, arr);
    return arr;
}

} // namespace numkit
