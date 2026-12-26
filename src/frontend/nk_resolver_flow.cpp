#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {
namespace {

bool pathsOverlap(const NkBorrowPath &a, const NkBorrowPath &b) noexcept
{
    if (a.rootName.as_ref() != b.rootName.as_ref()) return false;
    if (a.crossesBox || b.crossesBox) return false; // box indirection checked at runtime via borrowPinCount
    const keel::usize n = keel::min(a.fields.size(), b.fields.size());
    for (keel::usize i = 0; i < n; ++i) {
        if (a.fields[i].as_ref() != b.fields[i].as_ref()) return false; // disjoint struct fields
    }
    return true;
}

keel::Array<NkBorrowPath> copyBorrows(const keel::Array<NkBorrowPath> &src)
{
    keel::Array<NkBorrowPath> out;
    out.reserve(src.size());
    for (const auto &b : src) {
        NkBorrowPath c;
        c.rootName = b.rootName.clone();
        for (const auto &f : b.fields) c.fields.push_back(f.clone());
        c.hasIndex = b.hasIndex;
        c.crossesBox = b.crossesBox;
        c.crossesNarrowedOpt = b.crossesNarrowedOpt;
        c.crossesStrMat = b.crossesStrMat;
        c.isMutable = b.isMutable;
        c.isLocalBorrowVar = b.isLocalBorrowVar;
        c.canPruneInSubblock = b.canPruneInSubblock;
        c.borrowVarName = b.borrowVarName.clone();
        c.borrowScopeDepth = b.borrowScopeDepth;
        c.borrowFnDepth = b.borrowFnDepth;
        c.span = b.span;
        out.push_back(keel::move(c));
    }
    return out;
}

void resolveLocalFnGroup(NkResolverCtx &ctx, NkModuleId modId, NkFnContext &fnCtx,
                         NkStmt *const *stmts, keel::usize count, keel::u32 curDepth)
{
    keel::HashMap<keel::String, keel::u8> groupNames;
    for (keel::usize k = 0; k < count; ++k)
        groupNames.put(stmts[k]->name.clone(ctx.alloc), keel::u8{1});
    const keel::usize grpStart = fnCtx.locals.size();
    for (keel::usize k = 0; k < count; ++k) {
        NkStmt *fnSt = stmts[k];
        NkTypeId fnTy = kNkTypeInvalid;
        if (fnSt->typeAnn) {
            fnTy = ctx.resolveTypeAst(modId, fnSt->typeAnn.get(), true, false, true);
        } else if (fnSt->expr) {
            keel::Array<NkSemFnParam> fps;
            for (const auto &p : fnSt->expr->params) {
                NkSemFnParam fp; fp.name = p.name.clone(ctx.alloc);
                fp.hasDefault = (p.defaultExpr != nullptr);
                fp.type = p.type ? ctx.resolveTypeAst(modId, p.type.get(), true, true, true) : kNkTypeAny;
                fps.push_back(keel::move(fp));
            }
            keel::SmallArray<NkTypeId, 2> rts;
            for (const auto &r : fnSt->expr->returnTypes)
                rts.push_back(ctx.resolveTypeAst(modId, r.get(), false, false, true));
            fnTy = ctx.prog.types.makeFn(fps.as_ref(), rts.as_ref(), false);
        } else {
            fnTy = ctx.prog.types.makeFn({}, {}, true);
        }
        NkLocalBinding lb;
        lb.name = fnSt->name.clone(ctx.alloc); lb.kind = NkSymbolKind::LocalFn;
        lb.baseType = fnTy; lb.flowType = fnTy; lb.isAssigned = true;
        lb.isRead = false; lb.isImmutableRecFn = false;
        lb.scopeDepth = curDepth; lb.fnDepth = fnCtx.fnDepth; lb.span = fnSt->span;
        fnCtx.locals.push_back(keel::move(lb));
    }
    for (keel::usize k = 0; k < count; ++k) {
        if (stmts[k]->expr)
            keel::discard(ctx.resolveFnLit(modId, &fnCtx, stmts[k]->expr.get(),
                                           fnCtx.locals[grpStart + k].baseType, true, &groupNames));
    }
    bool anyRec = false;
    for (keel::usize k = grpStart; k < fnCtx.locals.size(); ++k) {
        if (fnCtx.locals[k].isRead) { anyRec = true; break; }
    }
    if (anyRec) {
        for (keel::usize k = grpStart; k < fnCtx.locals.size(); ++k)
            fnCtx.locals[k].isImmutableRecFn = true;
    }
}

} // namespace

void nkResolveLocalFnGroup(NkResolverCtx &ctx, NkModuleId modId, NkFnContext &fnCtx,
                           NkStmt *const *stmts, keel::usize count, keel::u32 curDepth)
{
    resolveLocalFnGroup(ctx, modId, fnCtx, stmts, count, curDepth);
}


void NkResolverCtx::resolveStmt(NkModuleId modId, NkFnContext &fnCtx, NkStmt *st, bool &outDiverges)
{
    outDiverges = false;
    if (!st) return;
    switch (st->kind) {
    case NkStmtKind::Empty:
    case NkStmtKind::Use:
    case NkStmtKind::StructDef:
    case NkStmtKind::EnumDef:
    case NkStmtKind::TypeAlias:
        break;
    case NkStmtKind::PubConst:
        if (st->expr) {
            NkTypeId annTy = kNkTypeInvalid;
            if (st->typeAnn) annTy = resolveTypeAst(modId, st->typeAnn.get(), false, false, true);
            const NkResolvedExprInfo ri = resolveExpr(modId, &fnCtx, st->expr.get(), annTy);
            if (NkSymbol *s = findTopSymbol(modId, st->name.as_ref())) {
                if (annTy != kNkTypeInvalid) {
                    if (!nkCanImplicitlyConvert(prog.types, ri.type, annTy, &ri.constVal)) {
                        emitError(st->span, "nk:resolve:type_mismatch",
                                  keel::format("Cannot assign '{}' to constant '{}' of type '{}'",
                                               prog.types.format(ri.type), st->name, prog.types.format(annTy)).as_ref());
                    }
                    s->type = annTy;
                } else {
                    s->type = ri.type;
                }
            }
        }
        break;
    case NkStmtKind::AssignOrAlias:
        if (NkSymbol *s = findTopSymbol(modId, st->name.as_ref())) {
            if (s->isAliasToValue && st->expr) {
                const NkResolvedExprInfo ri = resolveExpr(modId, &fnCtx, st->expr.get());
                s->type = ri.type;
                s->constVal = nkCloneConstVal(ri.constVal, alloc);
            }
        }
        break;
    case NkStmtKind::FnDef: {
        if (st->isLocal) {
            if (st->expr) {
                const NkTypeId annTy = st->typeAnn ? resolveTypeAst(modId, st->typeAnn.get(), true, false, true) : kNkTypeInvalid;
                const NkResolvedExprInfo fi = resolveFnLit(modId, &fnCtx, st->expr.get(), annTy, false);
                if (NkLocalBinding *ex = findLocal(fnCtx, st->name.as_ref())) {
                    if (ex->fnDepth == fnCtx.fnDepth && !st->typeAnn) {
                        if (ex->isImmutableRecFn)
                            emitError(st->span, "nk:resolve:reassign_recursive_fn",
                                      keel::format("Cannot reassign recursive local function '{}'", st->name).as_ref());
                        ex->flowType = fi.type;
                        break;
                    }
                }
                NkLocalBinding lb;
                lb.name = st->name.clone(alloc);
                lb.kind = NkSymbolKind::LocalFn;
                lb.baseType = (annTy != kNkTypeInvalid) ? annTy : fi.type;
                lb.flowType = lb.baseType;
                lb.isAssigned = true;
                lb.scopeDepth = keel::as<keel::u32>(fnCtx.scopeMarks.size());
                lb.fnDepth = fnCtx.fnDepth;
                lb.span = st->span;
                fnCtx.locals.push_back(keel::move(lb));
            }
        }
        break;
    }
    case NkStmtKind::VarDecl: {
        const NkTypeId ty = resolveTypeAst(modId, st->typeAnn.get(), true, false, true);
        if (const NkLocalBinding *ex = findLocal(fnCtx, st->name.as_ref())) {
            if (ex->fnDepth == fnCtx.fnDepth)
                emitError(st->span, "nk:resolve:duplicate_type_ann",
                          keel::format("Variable '{}' is already declared in this function", st->name).as_ref());
        }
        NkLocalBinding lb;
        lb.name = st->name.clone(alloc);
        lb.kind = NkSymbolKind::LocalVar;
        lb.baseType = ty;
        lb.flowType = ty;
        lb.isAssigned = false;
        lb.hasExplicitTypeAnn = true;
        lb.scopeDepth = keel::as<keel::u32>(fnCtx.scopeMarks.size());
        lb.fnDepth = fnCtx.fnDepth;
        lb.span = st->span;
        fnCtx.locals.push_back(keel::move(lb));
        break;
    }
    case NkStmtKind::DeclOrRange: {
        const NkTypeId ty = resolveTypeAst(modId, st->typeAnn.get(), true, false, false);
        if (ty != kNkTypeInvalid) {
            st->kind = NkStmtKind::VarDecl;
            resolveStmt(modId, fnCtx, st, outDiverges);
        } else if (st->expr) {
            st->kind = NkStmtKind::Expr;
            keel::discard(resolveExpr(modId, &fnCtx, st->expr.get()));
        }
        break;
    }
    case NkStmtKind::Assign:
        resolveAssignStmt(modId, fnCtx, st);
        break;
    case NkStmtKind::CompoundAssign:
        resolveCompoundAssignStmt(modId, fnCtx, st);
        break;
    case NkStmtKind::If: {
        const keel::usize nLoc = fnCtx.locals.size();
        keel::Array<bool> origAssigned; origAssigned.reserve(nLoc);
        keel::Array<bool> allAssigned;  allAssigned.resize(nLoc, true);
        keel::Array<NkTypeId> origFlow; origFlow.reserve(nLoc);
        keel::Array<NkTypeId> accFlow;  accFlow.resize(nLoc, kNkTypeInvalid);
        keel::Array<bool> flowInit;     flowInit.resize(nLoc, false);
        for (keel::usize i = 0; i < nLoc; ++i) {
            origAssigned.push_back(fnCtx.locals[i].isAssigned);
            origFlow.push_back(fnCtx.locals[i].flowType);
        }
        auto savedBorrows = copyBorrows(fnCtx.activeBorrows);
        bool anyNonDiv = false;
        bool staticBranchTaken = false;
        keel::Array<NkNarrowSnapshot> priorNeg;
        for (auto &br : st->ifBranches) {
            fnCtx.activeBorrows = copyBorrows(savedBorrows);
            for (keel::usize i = 0; i < nLoc; ++i) {
                fnCtx.locals[i].isAssigned = origAssigned[i];
                fnCtx.locals[i].flowType = origFlow[i];
            }
            const NkResolvedExprInfo ci = resolveExpr(modId, &fnCtx, br.cond.get(), kNkTypeBool);
            if (ci.type != kNkTypeBool && ci.type != kNkTypeAny && ci.type != kNkTypeInvalid)
                emitError(br.cond->span, "nk:resolve:non_bool_cond", "Condition in 'if' must have scalar type 'bool'");
            if (activeMonomorphId != kNkInvalidId && ci.staticIsaKnown && !ci.staticIsaResult)
                continue;
            NkNarrowSnapshot brSnap;
            nkExtractNarrowingFromCond(*this, modId, fnCtx, br.cond.get(), false, brSnap);
            NkTypeId ut = kNkTypeVoid; bool div = false;
            keel::discard(resolveBlock(modId, fnCtx, br.body, false, kNkTypeInvalid, ut, div));
            if (!div) {
                anyNonDiv = true;
                for (keel::usize i = 0; i < nLoc; ++i) {
                    allAssigned[i] = allAssigned[i] && fnCtx.locals[i].isAssigned;
                    accFlow[i] = flowInit[i] ? nkJoinTypes(prog.types, accFlow[i], fnCtx.locals[i].flowType)
                                             : fnCtx.locals[i].flowType;
                    flowInit[i] = true;
                }
            }
            nkRestoreNarrowings(*this, fnCtx, brSnap);
            if (activeMonomorphId != kNkInvalidId && ci.staticIsaKnown && ci.staticIsaResult) {
                staticBranchTaken = true;
                if (div) outDiverges = true;
                break;
            }
            NkNarrowSnapshot negSnap;
            nkExtractNarrowingFromCond(*this, modId, fnCtx, br.cond.get(), true, negSnap);
            if (div && st->ifBranches.size() == 1u && st->elseBlock.stmts.empty()) {
                // Early exit: keep negated narrowing in enclosing block (§8.7.2).
                keel::discard(negSnap);
            } else {
                priorNeg.push_back(keel::move(negSnap));
            }
        }
        const bool hasElse = !staticBranchTaken && !st->elseBlock.stmts.empty();
        if (hasElse) {
            fnCtx.activeBorrows = copyBorrows(savedBorrows);
            for (keel::usize i = 0; i < nLoc; ++i) {
                fnCtx.locals[i].isAssigned = origAssigned[i];
                fnCtx.locals[i].flowType = origFlow[i];
            }
            NkTypeId ut = kNkTypeVoid; bool div = false;
            keel::discard(resolveBlock(modId, fnCtx, st->elseBlock, false, kNkTypeInvalid, ut, div));
            if (!div) {
                anyNonDiv = true;
                for (keel::usize i = 0; i < nLoc; ++i) {
                    allAssigned[i] = allAssigned[i] && fnCtx.locals[i].isAssigned;
                    accFlow[i] = flowInit[i] ? nkJoinTypes(prog.types, accFlow[i], fnCtx.locals[i].flowType)
                                             : fnCtx.locals[i].flowType;
                    flowInit[i] = true;
                }
            }
        }
        if ((hasElse || staticBranchTaken) && !anyNonDiv) outDiverges = true;
        fnCtx.activeBorrows = copyBorrows(savedBorrows);
        for (keel::usize i = priorNeg.size(); i > 0u; --i) nkRestoreNarrowings(*this, fnCtx, priorNeg[i - 1u]);
        for (keel::usize i = 0; i < nLoc; ++i) {
            fnCtx.locals[i].isAssigned = origAssigned[i] || ((hasElse || staticBranchTaken) && anyNonDiv && allAssigned[i]);
            if ((hasElse || staticBranchTaken) && anyNonDiv && flowInit[i]) fnCtx.locals[i].flowType = accFlow[i];
            else if (!hasElse && !staticBranchTaken && flowInit[i]) fnCtx.locals[i].flowType = nkJoinTypes(prog.types, origFlow[i], accFlow[i]);
            else fnCtx.locals[i].flowType = origFlow[i];
        }
        break;
    }
    case NkStmtKind::Match: {
        const NkResolvedExprInfo sc = resolveExpr(modId, &fnCtx, st->expr.get());
        bool cov = false;
        resolveMatchExhaustiveness(modId, sc.type, st->matchArms, false, st->span, cov);
        const keel::usize nLoc = fnCtx.locals.size();
        keel::Array<bool> origAssigned; origAssigned.reserve(nLoc);
        keel::Array<bool> allAssigned;  allAssigned.resize(nLoc, true);
        keel::Array<NkTypeId> origFlow; origFlow.reserve(nLoc);
        keel::Array<NkTypeId> accFlow;  accFlow.resize(nLoc, kNkTypeInvalid);
        keel::Array<bool> flowInit;     flowInit.resize(nLoc, false);
        for (keel::usize i = 0; i < nLoc; ++i) {
            origAssigned.push_back(fnCtx.locals[i].isAssigned);
            origFlow.push_back(fnCtx.locals[i].flowType);
        }
        auto savedBorrows = copyBorrows(fnCtx.activeBorrows);
        bool anyNonDiv = false;
        for (auto &arm : st->matchArms) {
            fnCtx.activeBorrows = copyBorrows(savedBorrows);
            for (keel::usize i = 0; i < nLoc; ++i) {
                fnCtx.locals[i].isAssigned = origAssigned[i];
                fnCtx.locals[i].flowType = origFlow[i];
            }
            NkNarrowSnapshot armSnap;
            nkApplyMatchArmNarrowing(*this, fnCtx, st->expr.get(), sc.type, arm, armSnap);
            NkTypeId ut = kNkTypeVoid; bool div = false;
            keel::discard(resolveBlock(modId, fnCtx, arm.body, false, kNkTypeInvalid, ut, div));
            nkRestoreNarrowings(*this, fnCtx, armSnap);
            if (!div) {
                anyNonDiv = true;
                for (keel::usize i = 0; i < nLoc; ++i) {
                    allAssigned[i] = allAssigned[i] && fnCtx.locals[i].isAssigned;
                    accFlow[i] = flowInit[i] ? nkJoinTypes(prog.types, accFlow[i], fnCtx.locals[i].flowType)
                                             : fnCtx.locals[i].flowType;
                    flowInit[i] = true;
                }
            }
        }
        fnCtx.activeBorrows = copyBorrows(savedBorrows);
        if (cov && !anyNonDiv) outDiverges = true;
        for (keel::usize i = 0; i < nLoc; ++i) {
            fnCtx.locals[i].isAssigned = origAssigned[i] || (cov && anyNonDiv && allAssigned[i]);
            if (cov && anyNonDiv && flowInit[i]) fnCtx.locals[i].flowType = accFlow[i];
            else if (!cov && flowInit[i]) fnCtx.locals[i].flowType = nkJoinTypes(prog.types, origFlow[i], accFlow[i]);
            else fnCtx.locals[i].flowType = origFlow[i];
        }
        break;
    }
    case NkStmtKind::For: {
        const NkResolvedExprInfo itInfo = resolveExpr(modId, &fnCtx, st->iterExpr.get());
        const NkSemType &itTy = prog.types.get(itInfo.type);
        NkTypeId v1Ty = kNkTypeAny, v2Ty = kNkTypeAny;
        if (itTy.kind == NkSemTypeKind::Mat) {
            bool defND = false;
            keel::discard(nkIsMat1D(prog.types, itInfo.type, defND));
            if (defND) {
                emitError(st->iterExpr->span, "nk:resolve:nd_for_iter",
                          "Direct 'for x in A' on 2D/N-D matrix is forbidden; use eachcol(A), eachrow(A), eachslice(A, .dim = m), or A[:]");
            }
            if (st->var2.empty()) { v1Ty = itTy.elemType; }
            else { v1Ty = kNkTypeI64; v2Ty = itTy.elemType; }
        } else if (itTy.kind == NkSemTypeKind::Range || itTy.kind == NkSemTypeKind::List || itTy.kind == NkSemTypeKind::Iter) {
            if (st->var2.empty()) { v1Ty = itTy.elemType; }
            else { v1Ty = kNkTypeI64; v2Ty = itTy.elemType; }
        } else if (itTy.kind == NkSemTypeKind::Dict) {
            v1Ty = itTy.elemType;
            v2Ty = itTy.valType;
        } else if (itTy.kind == NkSemTypeKind::ExtHandle && itTy.handleTag.as_ref() == "task.Channel") {
            const NkTypeId el = itTy.typeArgs.empty() ? kNkTypeAny : itTy.typeArgs[0];
            if (st->var2.empty()) { v1Ty = el; }
            else { v1Ty = kNkTypeI64; v2Ty = el; }
        }
        fnCtx.scopeMarks.push_back(fnCtx.locals.size());
        const keel::u32 myLoop = fnCtx.nextLoopId++;
        auto addLoopVar = [&](keel::StringRef nm, NkTypeId ty) {
            if (nm.empty() || nm == "_") return;
            if (const NkLocalBinding *ex = findLocal(fnCtx, nm)) {
                if (ex->fnDepth == fnCtx.fnDepth) {
                    emitError(st->span, "nk:resolve:for_catch_shadow",
                              keel::format("Loop variable '{}' shadows an existing local in the same function", nm).as_ref());
                }
            }
            NkLocalBinding lb;
            lb.name = keel::String::from(nm, alloc);
            lb.kind = NkSymbolKind::ForVar;
            lb.baseType = ty;
            lb.flowType = ty;
            lb.isAssigned = true;
            lb.scopeDepth = keel::as<keel::u32>(fnCtx.scopeMarks.size());
            lb.fnDepth = fnCtx.fnDepth;
            lb.loopId = myLoop;
            lb.span = st->span;
            fnCtx.locals.push_back(keel::move(lb));
        };
        addLoopVar(st->name.as_ref(), v1Ty);
        addLoopVar(st->var2.as_ref(), v2Ty);
        nkWidenLoopMutatedMats(*this, fnCtx, st->block, fnCtx.locals.size());
        auto savedLoopBorrows = copyBorrows(fnCtx.activeBorrows);
        for (auto &ab : fnCtx.activeBorrows) ab.canPruneInSubblock = false;
        ++fnCtx.loopDepth;
        NkTypeId ut = kNkTypeVoid; bool div = false;
        keel::discard(resolveBlock(modId, fnCtx, st->block, false, kNkTypeInvalid, ut, div));
        --fnCtx.loopDepth;
        fnCtx.activeBorrows = keel::move(savedLoopBorrows);
        // Check Lost Loop-Value Mutation (single-iteration liveness, §2.8.3)
        for (keel::usize i = fnCtx.scopeMarks.back(); i < fnCtx.locals.size(); ++i) {
            const auto &lb = fnCtx.locals[i];
            if (lb.kind == NkSymbolKind::ForVar && lb.hasPendingValueMut && !lb.readSincePendingMut) {
                emitError(lb.span, "nk:resolve:lost_loop_mutation",
                          keel::format("Mutation of loop variable '{}' is discarded at the end of the iteration; modify the container by index instead",
                                       lb.name).as_ref());
            }
        }
        fnCtx.locals.resize(fnCtx.scopeMarks.back());
        fnCtx.scopeMarks.pop_back();
        break;
    }
    case NkStmtKind::While: {
        const NkResolvedExprInfo ci = resolveExpr(modId, &fnCtx, st->expr.get(), kNkTypeBool);
        if (ci.type != kNkTypeBool && ci.type != kNkTypeAny && ci.type != kNkTypeInvalid)
            emitError(st->expr->span, "nk:resolve:non_bool_cond", "Condition in 'while' must have scalar type 'bool'");
        nkWidenLoopMutatedMats(*this, fnCtx, st->block, fnCtx.locals.size());
        auto savedLoopBorrows = copyBorrows(fnCtx.activeBorrows);
        for (auto &ab : fnCtx.activeBorrows) ab.canPruneInSubblock = false;
        ++fnCtx.loopDepth;
        NkTypeId ut = kNkTypeVoid; bool div = false;
        keel::discard(resolveBlock(modId, fnCtx, st->block, false, kNkTypeInvalid, ut, div));
        --fnCtx.loopDepth;
        fnCtx.activeBorrows = keel::move(savedLoopBorrows);
        break;
    }
    case NkStmtKind::Try: {
        NkTypeId ut = kNkTypeVoid; bool div1 = false, div2 = false;
        keel::discard(resolveBlock(modId, fnCtx, st->block, false, kNkTypeInvalid, ut, div1));
        fnCtx.scopeMarks.push_back(fnCtx.locals.size());
        if (!st->catchVar.empty() && st->catchVar.as_ref() != "_") {
            if (const NkLocalBinding *ex = findLocal(fnCtx, st->catchVar.as_ref())) {
                if (ex->fnDepth == fnCtx.fnDepth)
                    emitError(st->span, "nk:resolve:for_catch_shadow",
                              keel::format("Catch variable '{}' shadows an existing local in the same function", st->catchVar).as_ref());
            }
            NkLocalBinding cb;
            cb.name = st->catchVar.clone(alloc);
            cb.kind = NkSymbolKind::CatchVar;
            cb.baseType = kNkTypeErrorStruct;
            cb.flowType = kNkTypeErrorStruct;
            cb.isAssigned = true;
            cb.scopeDepth = keel::as<keel::u32>(fnCtx.scopeMarks.size());
            cb.fnDepth = fnCtx.fnDepth;
            cb.span = st->span;
            fnCtx.locals.push_back(keel::move(cb));
        }
        keel::discard(resolveBlock(modId, fnCtx, st->elseBlock, false, kNkTypeInvalid, ut, div2));
        if (div1 && div2) outDiverges = true;
        fnCtx.locals.resize(fnCtx.scopeMarks.back());
        fnCtx.scopeMarks.pop_back();
        break;
    }
    case NkStmtKind::Defer: {
        const bool prevDefer = fnCtx.isInDefer;
        fnCtx.isInDefer = true;
        if (st->isBlock) {
            NkTypeId ut = kNkTypeVoid; bool div = false;
            keel::discard(resolveBlock(modId, fnCtx, st->block, false, kNkTypeInvalid, ut, div));
        } else if (st->expr) {
            if (st->expr->kind != NkExprKind::Call) {
                emitError(st->span, "nk:resolve:defer_not_call", "Short 'defer' requires a function or method call");
            } else {
                keel::discard(resolveExpr(modId, &fnCtx, st->expr.get()));
                keel::String root;
                if (st->expr->lhs && st->expr->lhs->kind == NkExprKind::FieldAccess
                    && nkIsTopLevelBorrowRootIdent(st->expr->lhs->lhs.get(), root)) {
                    fnCtx.deferLockedVars.put(keel::move(root), st->span);
                }
                for (const auto &row : st->expr->argRows) {
                    for (const auto &arg : row.args) {
                        keel::String ar;
                        if (arg.value && arg.value->kind == NkExprKind::Ident)
                            fnCtx.deferLockedVars.put(arg.value->strVal.clone(alloc), arg.span);
                        else if (nkIsTopLevelBorrowRootIdent(arg.value.get(), ar))
                            keel::discard(ar);
                    }
                }
            }
        }
        fnCtx.isInDefer = prevDefer;
        break;
    }
    case NkStmtKind::Return: {
        outDiverges = true;
        if (fnCtx.isInDefer)
            emitError(st->span, "nk:resolve:control_in_defer", "'return' is forbidden inside 'defer'");
        if (fnCtx.isTrailingBlock && !st->exprs.empty())
            emitError(st->span, "nk:resolve:nonlocal_return",
                      "Trailing block can only use bare 'return;' (no return value)");
        if (st->listMeta.hasAmbiguousGeneric)
            keel::discard(resolveAmbiguousExprList(modId, &fnCtx, st->exprs, st->listMeta));
        for (keel::usize i = 0; i < st->exprs.size(); ++i) {
            const NkTypeId hint = (i < fnCtx.expectedReturns.size()) ? fnCtx.expectedReturns[i] : kNkTypeInvalid;
            const NkResolvedExprInfo ri = resolveExpr(modId, &fnCtx, st->exprs[i].get(), hint);
            if (hint != kNkTypeInvalid && !nkCanImplicitlyConvert(prog.types, ri.type, hint, &ri.constVal)) {
                emitError(st->exprs[i]->span, "nk:resolve:type_mismatch",
                          keel::format("Cannot return '{}' where '{}' is expected",
                                       prog.types.format(ri.type), prog.types.format(hint)).as_ref());
            }
        }
        if (fnCtx.isMethodByValueSelf && !st->exprs.empty())
            fnCtx.selfMutatedUnreturned = false;
        const keel::u32 arity = keel::as<keel::u32>(st->exprs.size());
        if (fnCtx.hasExplicitReturn && arity != fnCtx.expectedReturns.size()) {
            emitError(st->span, "nk:resolve:return_arity",
                      keel::format("Expected {} return value(s), got {}",
                                   fnCtx.expectedReturns.size(), arity).as_ref());
        }
        if (!fnCtx.returnArityKnown) { fnCtx.returnArityKnown = true; fnCtx.returnArity = arity; }
        else if (fnCtx.returnArity != arity)
            emitError(st->span, "nk:resolve:return_arity", "Inconsistent number of return values across 'return' statements");
        fnCtx.sawReturn = true;
        break;
    }
    case NkStmtKind::Break:
    case NkStmtKind::Continue:
        outDiverges = true;
        if (fnCtx.isInDefer)
            emitError(st->span, "nk:resolve:control_in_defer", "'break'/'continue' forbidden inside 'defer'");
        else if (fnCtx.isTrailingBlock)
            emitError(st->span, "nk:resolve:nonlocal_break", "'break'/'continue' cannot exit an outer loop from a trailing block");
        else if (fnCtx.loopDepth == 0u)
            emitError(st->span, "nk:resolve:break_outside_loop", "'break'/'continue' used outside a loop");
        break;
    case NkStmtKind::CallWithBlock:
        keel::discard(resolveCallWithBlock(modId, &fnCtx, st));
        break;
    case NkStmtKind::Expr:
        if (st->expr) {
            const NkResolvedExprInfo ei = resolveExpr(modId, &fnCtx, st->expr.get());
            if (ei.type == kNkTypeNever) outDiverges = true;
        }
        break;
    }
}

bool NkResolverCtx::resolveBlock(NkModuleId modId, NkFnContext &fnCtx, NkBlock &blk,
                                 bool allowTrailing, NkTypeId expectedTrail,
                                 NkTypeId &outTrailType, bool &outDiverges)
{
    outTrailType = kNkTypeVoid;
    outDiverges = false;
    const keel::usize mark = fnCtx.locals.size();
    const keel::usize borrowMark = fnCtx.activeBorrows.size();
    fnCtx.scopeMarks.push_back(mark);

    const keel::u32 curDepth = keel::as<keel::u32>(fnCtx.scopeMarks.size());
    for (keel::usize i = 0; i < blk.stmts.size(); ++i) {
        NkStmt *st = blk.stmts[i].get();
        if (!st) continue;
        // Last-use borrow pruning for local ref<T> aliases (including inside loop iterations §5.3.2).
        for (keel::usize bi = fnCtx.activeBorrows.size(); bi > 0u; --bi) {
            const auto &ab = fnCtx.activeBorrows[bi - 1u];
            if (ab.isLocalBorrowVar && ab.borrowFnDepth == fnCtx.fnDepth
                && (ab.borrowScopeDepth == curDepth || ab.canPruneInSubblock)
                && !nkBlockUsesIdentFrom(blk, i, ab.borrowVarName.as_ref())) {
                fnCtx.activeBorrows.erase(bi - 1u);
            }
        }
        // Mark outer borrows unused after If/Match/Try as prunable inside branches.
        keel::Array<bool> savedPruneFlags;
        if (st->kind == NkStmtKind::If || st->kind == NkStmtKind::Match || st->kind == NkStmtKind::Try) {
            savedPruneFlags.reserve(fnCtx.activeBorrows.size());
            for (auto &ab : fnCtx.activeBorrows) {
                savedPruneFlags.push_back(ab.canPruneInSubblock);
                if (ab.isLocalBorrowVar && ab.borrowFnDepth == fnCtx.fnDepth
                    && ab.borrowScopeDepth == curDepth
                    && !nkBlockUsesIdentFrom(blk, i + 1u, ab.borrowVarName.as_ref())) {
                    ab.canPruneInSubblock = true;
                }
            }
        }
        // Pre-bind contiguous LocalFnStmt mutual-recursion groups (§3.2.2)
        if (st->kind == NkStmtKind::FnDef && st->isLocal) {
            keel::usize j = i;
            keel::Array<NkStmt *> grp;
            keel::HashMap<keel::String, keel::u8> groupNames;
            while (j < blk.stmts.size() && blk.stmts[j] && blk.stmts[j]->kind == NkStmtKind::FnDef
                   && blk.stmts[j]->isLocal) {
                NkStmt *cand = blk.stmts[j].get();
                if (groupNames.contains(cand->name.as_ref())) break;
                if (!cand->typeAnn) {
                    if (const NkLocalBinding *ex = findLocal(fnCtx, cand->name.as_ref())) {
                        if (ex->fnDepth == fnCtx.fnDepth) break;
                    }
                }
                groupNames.put(cand->name.clone(alloc), keel::u8{1});
                grp.push_back(cand);
                ++j;
            }
            if (!grp.empty()) {
                resolveLocalFnGroup(*this, modId, fnCtx, grp.data(), grp.size(), curDepth);
                i = j - 1u;
                continue;
            }
        }
        bool sd = false;
        resolveStmt(modId, fnCtx, st, sd);
        if (sd) outDiverges = true;
        if (!savedPruneFlags.empty()) {
            for (keel::usize bi = 0; bi < savedPruneFlags.size() && bi < fnCtx.activeBorrows.size(); ++bi)
                fnCtx.activeBorrows[bi].canPruneInSubblock = savedPruneFlags[bi];
        }
    }

    if (allowTrailing && blk.trailingExpr) {
        const NkResolvedExprInfo ti = resolveExpr(modId, &fnCtx, blk.trailingExpr.get(), expectedTrail);
        outTrailType = ti.type;
        if (ti.type == kNkTypeNever) outDiverges = true;
    }

    // Check dead unannotated shadow writes & warn unused locals before popping (§3.2.2, §3.2.4)
    for (keel::usize i = mark; i < fnCtx.locals.size(); ++i) {
        const auto &lb = fnCtx.locals[i];
        if (lb.fnDepth == fnCtx.fnDepth && !lb.isRead && lb.kind == NkSymbolKind::LocalVar
            && !lb.hasExplicitTypeAnn && fnCtx.deadShadowCandidates.contains(lb.name.as_ref())) {
            emitError(lb.span, "nk:resolve:dead_shadow_write",
                      keel::format("Write to unannotated local '{}' shadows outer variable and is never read before exiting fn; wrap shared state in 'box(val)'",
                                   lb.name).as_ref());
        } else if (!lb.isRead && lb.kind == NkSymbolKind::LocalVar && lb.name.as_ref() != "_"
                   && !fnCtx.isScriptMain) {
            emitWarn(lb.span, "nk:resolve:unused_symbol",
                     keel::format("Unused local variable '{}' (prefix with '_' if intentional)", lb.name).as_ref());
        }
    }

    fnCtx.activeBorrows.resize(borrowMark);
    fnCtx.locals.resize(mark);
    fnCtx.scopeMarks.pop_back();
    return true;
}

} // namespace numkit
