#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {

bool nkExtractFieldPathKey(const NkExpr *e, keel::String &outKey, keel::String &outRoot)
{
    outKey.clear();
    outRoot.clear();
    if (!e || e->kind != NkExprKind::FieldAccess) return false;
    keel::SmallArray<keel::StringRef, 4> segs;
    const NkExpr *cur = e;
    while (cur && cur->kind == NkExprKind::FieldAccess) {
        segs.push_back(cur->strVal.as_ref());
        cur = cur->lhs.get();
    }
    if (!cur || cur->kind != NkExprKind::Ident || segs.empty()) return false;
    outRoot = cur->strVal.clone();
    outKey = cur->strVal.clone();
    for (keel::usize i = segs.size(); i > 0u; --i) {
        outKey.push_back('.');
        outKey.append(segs[i - 1u]);
    }
    return true;
}

namespace {

bool typeContainsBox(const NkTypePool &pool, NkTypeId id, keel::u32 depth = 0u) noexcept
{
    if (depth > 8u) return false;
    const NkSemType &t = pool.get(id);
    if (t.kind == NkSemTypeKind::Box) return true;
    if (t.kind == NkSemTypeKind::Ref || t.kind == NkSemTypeKind::Opt
        || t.kind == NkSemTypeKind::Mat || t.kind == NkSemTypeKind::List)
        return typeContainsBox(pool, t.elemType, depth + 1u);
    if (t.kind == NkSemTypeKind::Dict)
        return typeContainsBox(pool, t.elemType, depth + 1u) || typeContainsBox(pool, t.valType, depth + 1u);
    if (t.kind == NkSemTypeKind::Struct) {
        for (const auto &f : pool.structInfo(t.defIdx).fields) {
            if (typeContainsBox(pool, f.type, depth + 1u)) return true;
        }
    }
    return false;
}

NkTypeId lookupFieldPathType(NkResolverCtx &ctx, NkFnContext &fnCtx, const NkExpr *e)
{
    keel::SmallArray<keel::StringRef, 4> segs;
    const NkExpr *cur = e;
    while (cur && cur->kind == NkExprKind::FieldAccess) {
        segs.push_back(cur->strVal.as_ref());
        cur = cur->lhs.get();
    }
    if (!cur || cur->kind != NkExprKind::Ident || segs.empty()) return kNkTypeInvalid;
    const NkLocalBinding *lb = ctx.findLocal(fnCtx, cur->strVal.as_ref());
    if (!lb) return kNkTypeInvalid;
    NkTypeId ty = lb->flowType;
    keel::String path = cur->strVal.clone();
    for (keel::usize i = segs.size(); i > 0u; --i) {
        const NkSemType &pt = ctx.prog.types.get(ty);
        if (pt.kind == NkSemTypeKind::Ref || pt.kind == NkSemTypeKind::Box) ty = pt.elemType;
        const NkSemType &ot = ctx.prog.types.get(ty);
        if (ot.kind != NkSemTypeKind::Struct) return kNkTypeInvalid;
        bool found = false;
        for (const auto &f : ctx.prog.types.structInfo(ot.defIdx).fields) {
            if (f.name.as_ref() == segs[i - 1u]) {
                ty = f.type;
                found = true;
                break;
            }
        }
        if (!found) return kNkTypeInvalid;
        path.push_back('.');
        path.append(segs[i - 1u]);
        if (const NkTypeId *nt = fnCtx.narrowedFields.get(path.as_ref())) ty = *nt;
    }
    return ty;
}

void saveFieldNarrow(NkFnContext &fnCtx, NkNarrowSnapshot &snap, keel::StringRef key)
{
    for (const auto &ek : snap.fieldKeys) {
        if (ek.as_ref() == key) return;
    }
    snap.fieldKeys.push_back(keel::String::from(key));
    if (const NkTypeId *old = fnCtx.narrowedFields.get(key)) {
        snap.fieldExisted.push_back(true);
        snap.fieldOldTypes.push_back(*old);
    } else {
        snap.fieldExisted.push_back(false);
        snap.fieldOldTypes.push_back(kNkTypeInvalid);
    }
}

void collectMutatedIdentExpr(const NkExpr *e, keel::HashMap<keel::String, keel::u8> &out)
{
    if (!e) return;
    if (e->kind == NkExprKind::Unary && e->unaryOp == NkUnaryOp::Borrow && e->lhs) {
        keel::String r;
        if (nkIsTopLevelBorrowRootIdent(e->lhs.get(), r)) out.put(keel::move(r), keel::u8{1});
    }
    collectMutatedIdentExpr(e->lhs.get(), out);
    collectMutatedIdentExpr(e->rhs.get(), out);
    collectMutatedIdentExpr(e->mid.get(), out);
    for (const auto &row : e->argRows)
        for (const auto &a : row.args) collectMutatedIdentExpr(a.value.get(), out);
    for (const auto &ix : e->indices) collectMutatedIdentExpr(ix.get(), out);
    for (const auto &br : e->ifBranches) {
        collectMutatedIdentExpr(br.cond.get(), out);
        for (const auto &s : br.body.stmts) {
            if (s && s->kind == NkStmtKind::Assign) {
                for (const auto &t : s->targets) {
                    keel::String r;
                    if (t.kind == NkAssignTargetKind::LValue && nkIsTopLevelBorrowRootIdent(t.lvalue.get(), r))
                        out.put(keel::move(r), keel::u8{1});
                }
            }
        }
    }
}

void collectMutatedIdentStmt(const NkStmt *st, keel::HashMap<keel::String, keel::u8> &out)
{
    if (!st) return;
    if (st->kind == NkStmtKind::Assign) {
        for (const auto &t : st->targets) {
            keel::String r;
            if (t.kind == NkAssignTargetKind::LValue && nkIsTopLevelBorrowRootIdent(t.lvalue.get(), r))
                out.put(keel::move(r), keel::u8{1});
        }
    } else if (st->kind == NkStmtKind::CompoundAssign) {
        keel::String r;
        if (nkIsTopLevelBorrowRootIdent(st->expr.get(), r)) out.put(keel::move(r), keel::u8{1});
    }
    collectMutatedIdentExpr(st->expr.get(), out);
    collectMutatedIdentExpr(st->iterExpr.get(), out);
    for (const auto &ex : st->exprs) collectMutatedIdentExpr(ex.get(), out);
    for (const auto &br : st->ifBranches) {
        collectMutatedIdentExpr(br.cond.get(), out);
        for (const auto &s : br.body.stmts) collectMutatedIdentStmt(s.get(), out);
    }
    for (const auto &s : st->block.stmts) collectMutatedIdentStmt(s.get(), out);
    for (const auto &s : st->elseBlock.stmts) collectMutatedIdentStmt(s.get(), out);
    for (const auto &arm : st->matchArms)
        for (const auto &s : arm.body.stmts) collectMutatedIdentStmt(s.get(), out);
}

} // namespace

void nkExtractNarrowingFromCond(NkResolverCtx &ctx, NkModuleId modId, NkFnContext &fnCtx,
                                const NkExpr *cond, bool negate, NkNarrowSnapshot &snap)
{
    if (!cond) return;
    if (cond->kind == NkExprKind::Unary && cond->unaryOp == NkUnaryOp::Not) {
        nkExtractNarrowingFromCond(ctx, modId, fnCtx, cond->lhs.get(), !negate, snap);
        return;
    }
    if (cond->kind == NkExprKind::Binary) {
        if (cond->binaryOp == NkBinaryOp::ShortAnd && !negate) {
            nkExtractNarrowingFromCond(ctx, modId, fnCtx, cond->lhs.get(), false, snap);
            nkExtractNarrowingFromCond(ctx, modId, fnCtx, cond->rhs.get(), false, snap);
            return;
        }
        if (cond->binaryOp == NkBinaryOp::ShortOr && negate) {
            nkExtractNarrowingFromCond(ctx, modId, fnCtx, cond->lhs.get(), true, snap);
            nkExtractNarrowingFromCond(ctx, modId, fnCtx, cond->rhs.get(), true, snap);
            return;
        }
        if (cond->binaryOp == NkBinaryOp::Ne || cond->binaryOp == NkBinaryOp::Eq) {
            const bool isNotNone = (cond->binaryOp == NkBinaryOp::Ne) != negate;
            if (!isNotNone) return;
            const NkExpr *varExpr = nullptr;
            if (cond->rhs && cond->rhs->kind == NkExprKind::NoneLit) varExpr = cond->lhs.get();
            else if (cond->lhs && cond->lhs->kind == NkExprKind::NoneLit) varExpr = cond->rhs.get();
            if (!varExpr) return;
            if (varExpr->kind == NkExprKind::Ident) {
                if (NkLocalBinding *lb = ctx.findLocal(fnCtx, varExpr->strVal.as_ref())) {
                    const NkSemType &bt = ctx.prog.types.get(lb->flowType);
                    if (bt.kind == NkSemTypeKind::Opt) {
                        snap.varNames.push_back(lb->name.clone());
                        snap.varTypes.push_back(lb->flowType);
                        snap.varOpts.push_back(lb->isNarrowedFromOpt);
                        snap.varAnys.push_back(lb->isNarrowedFromAny);
                        lb->flowType = bt.elemType;
                        lb->isNarrowedFromOpt = true;
                    }
                }
            } else if (varExpr->kind == NkExprKind::FieldAccess) {
                keel::String key, root;
                if (nkExtractFieldPathKey(varExpr, key, root)) {
                    const NkTypeId fty = lookupFieldPathType(ctx, fnCtx, varExpr);
                    const NkSemType &ft = ctx.prog.types.get(fty);
                    if (ft.kind == NkSemTypeKind::Opt) {
                        saveFieldNarrow(fnCtx, snap, key.as_ref());
                        fnCtx.narrowedFields.put(keel::move(key), ft.elemType);
                    }
                }
            }
        }
        return;
    }
    if (!negate && cond->kind == NkExprKind::Call && cond->lhs
        && cond->lhs->kind == NkExprKind::Ident && cond->lhs->strVal.as_ref() == "isa"
        && !cond->lhs->typeArgs.empty() && !cond->argRows.empty()
        && !cond->argRows[0].args.empty()) {
        const NkExpr *varExpr = cond->argRows[0].args[0].value.get();
        const NkTypeId tgt = ctx.resolveTypeAst(modId, cond->lhs->typeArgs[0].typeArg.get(),
                                                false, false, false);
        if (tgt == kNkTypeInvalid || !varExpr) return;
        if (varExpr->kind == NkExprKind::Ident) {
            if (NkLocalBinding *lb = ctx.findLocal(fnCtx, varExpr->strVal.as_ref())) {
                snap.varNames.push_back(lb->name.clone());
                snap.varTypes.push_back(lb->flowType);
                snap.varOpts.push_back(lb->isNarrowedFromOpt);
                snap.varAnys.push_back(lb->isNarrowedFromAny);
                if (lb->flowType == kNkTypeAny) lb->isNarrowedFromAny = true;
                lb->flowType = tgt;
            }
        } else if (varExpr->kind == NkExprKind::FieldAccess) {
            keel::String key, root;
            if (nkExtractFieldPathKey(varExpr, key, root)) {
                saveFieldNarrow(fnCtx, snap, key.as_ref());
                fnCtx.narrowedFields.put(keel::move(key), tgt);
            }
        }
    }
}

void nkApplyMatchArmNarrowing(NkResolverCtx &ctx, NkFnContext &fnCtx, const NkExpr *scrut,
                              NkTypeId scrutType, const NkMatchArm &arm, NkNarrowSnapshot &snap)
{
    if (!scrut || ctx.prog.types.get(scrutType).kind != NkSemTypeKind::Opt) return;
    if (arm.isWildcard) return;
    for (const auto &it : arm.items) {
        if (it.kind == NkMatchPatKind::NoneLit) return;
    }
    const NkTypeId inner = ctx.prog.types.get(scrutType).elemType;
    if (scrut->kind == NkExprKind::Ident) {
        if (NkLocalBinding *lb = ctx.findLocal(fnCtx, scrut->strVal.as_ref())) {
            snap.varNames.push_back(lb->name.clone());
            snap.varTypes.push_back(lb->flowType);
            snap.varOpts.push_back(lb->isNarrowedFromOpt);
            snap.varAnys.push_back(lb->isNarrowedFromAny);
            lb->flowType = inner;
            lb->isNarrowedFromOpt = true;
        }
    } else if (scrut->kind == NkExprKind::FieldAccess) {
        keel::String key, root;
        if (nkExtractFieldPathKey(scrut, key, root)) {
            saveFieldNarrow(fnCtx, snap, key.as_ref());
            fnCtx.narrowedFields.put(keel::move(key), inner);
        }
    }
}

void nkRestoreNarrowings(NkResolverCtx &ctx, NkFnContext &fnCtx, const NkNarrowSnapshot &snap)
{
    for (keel::usize i = snap.varNames.size(); i > 0u; --i) {
        const keel::usize k = i - 1u;
        if (NkLocalBinding *lb = ctx.findLocal(fnCtx, snap.varNames[k].as_ref())) {
            lb->flowType = snap.varTypes[k];
            lb->isNarrowedFromOpt = snap.varOpts[k];
            lb->isNarrowedFromAny = snap.varAnys[k];
        }
    }
    for (keel::usize i = snap.fieldKeys.size(); i > 0u; --i) {
        const keel::usize k = i - 1u;
        if (snap.fieldExisted[k])
            fnCtx.narrowedFields.put(snap.fieldKeys[k].clone(), snap.fieldOldTypes[k]);
        else
            fnCtx.narrowedFields.remove(snap.fieldKeys[k].as_ref());
    }
}

void nkWidenLoopMutatedMats(NkResolverCtx &ctx, NkFnContext &fnCtx, const NkBlock &blk, keel::usize nLoc)
{
    keel::HashMap<keel::String, keel::u8> mutated;
    for (const auto &s : blk.stmts) collectMutatedIdentStmt(s.get(), mutated);
    for (keel::usize i = 0; i < nLoc && i < fnCtx.locals.size(); ++i) {
        auto &lb = fnCtx.locals[i];
        if (!lb.hasExplicitTypeAnn && ctx.prog.types.get(lb.baseType).kind == NkSemTypeKind::Mat
            && mutated.contains(lb.name.as_ref())) {
            lb.flowType = lb.baseType;
        }
    }
}

void NkResolverCtx::invalidateNarrowedFieldsForRoot(NkFnContext &fnCtx, keel::StringRef root,
                                                    keel::StringRef fullPath, bool isImpureCall)
{
    if (fnCtx.narrowedFields.empty()) return;
    keel::Array<keel::String> dropKeys;
    for (const auto &kv : fnCtx.narrowedFields) {
        const keel::StringRef k = kv.key.as_ref();
        const keel::usize dot = k.find('.');
        const keel::StringRef kRoot = (dot == keel::npos) ? k : k.substr(0u, dot);
        if (isImpureCall) {
            if (const NkLocalBinding *lb = findLocal(fnCtx, kRoot)) {
                if (typeContainsBox(prog.types, lb->baseType)) dropKeys.push_back(kv.key.clone());
            }
            continue;
        }
        if (!fullPath.empty()) {
            if (k == fullPath || k.starts_with(keel::format("{}.", fullPath).as_ref())
                || fullPath.starts_with(keel::format("{}.", k).as_ref()))
                dropKeys.push_back(kv.key.clone());
        } else if (!root.empty() && kRoot == root) {
            dropKeys.push_back(kv.key.clone());
        }
    }
    for (const auto &dk : dropKeys) fnCtx.narrowedFields.remove(dk.as_ref());
}

void NkResolverCtx::resolveCompoundAssignStmt(NkModuleId modId, NkFnContext &fnCtx, NkStmt *st)
{
    if (!st || !st->expr) return;
    const NkResolvedExprInfo lv = resolveExpr(modId, &fnCtx, st->expr.get());
    if (!lv.isLValue) {
        emitError(st->expr->span, "nk:resolve:invalid_lvalue",
                  "Left-hand side of compound assignment must be an assignable lvalue");
    }
    keel::String rootNm;
    const bool hasRoot = nkIsTopLevelBorrowRootIdent(st->expr.get(), rootNm);
    NkTypeId targetBaseTy = lv.type;
    NkLocalBinding *targetLb = nullptr;
    if (st->expr->kind == NkExprKind::Ident) {
        const keel::StringRef vname = st->expr->strVal.as_ref();
        if (fnCtx.deferLockedVars.contains(vname)) {
            emitError(st->span, "nk:resolve:defer_var_reassign",
                      keel::format("Cannot reassign '{}' because it is referenced by a short 'defer' call in this block",
                                   vname).as_ref());
        }
        if (NkLocalBinding *lb = findLocal(fnCtx, vname)) {
            if (lb->fnDepth == fnCtx.fnDepth) {
                if (lb->isImmutableRecFn) {
                    emitError(st->span, "nk:resolve:reassign_recursive_fn",
                              keel::format("Cannot reassign recursive local function '{}'", vname).as_ref());
                }
                if (prog.types.get(lb->baseType).kind == NkSemTypeKind::Ref) {
                    emitError(st->span, "nk:resolve:ref_rebind",
                              keel::format("Cannot rebind 'ref' variable '{}'; use '*{} = ...' to write through the borrow",
                                           vname, vname).as_ref());
                }
                targetLb = lb;
                targetBaseTy = lb->baseType;
            }
        }
    }
    if (hasRoot) {
        if (rootNm.as_ref() == "self" && fnCtx.isMethodByValueSelf) {
            fnCtx.selfMutatedUnreturned = true;
            fnCtx.selfMutSpan = st->span;
        }
        if (NkLocalBinding *lb = findLocal(fnCtx, rootNm.as_ref())) {
            if (lb->kind == NkSymbolKind::ForVar) {
                lb->hasPendingValueMut = true;
                lb->readSincePendingMut = false;
            }
        }
    }
    NkBorrowPath bp;
    if (extractBorrowPath(st->expr.get(), &fnCtx, bp))
        checkBorrowConflictWithAccess(fnCtx, bp, true, true);

    const NkResolvedExprInfo rv = resolveExpr(modId, &fnCtx, st->iterExpr.get(), lv.type);
    const NkSemType &lt = prog.types.get(lv.type);
    const NkSemType &rt = prog.types.get(rv.type);
    NkTypeId resTy = kNkTypeInvalid;
    if (lv.type == kNkTypeAny || rv.type == kNkTypeAny
        || lv.type == kNkTypeInvalid || rv.type == kNkTypeInvalid) {
        resTy = lv.type;
    } else if (st->compoundOp == NkCompoundOp::AndEq || st->compoundOp == NkCompoundOp::OrEq) {
        const NkTypeId le = (lt.kind == NkSemTypeKind::Mat) ? lt.elemType : lv.type;
        const NkTypeId re = (rt.kind == NkSemTypeKind::Mat) ? rt.elemType : rv.type;
        if (le != kNkTypeBool || re != kNkTypeBool) {
            emitError(st->span, "nk:resolve:type_mismatch",
                      "Operators '&=' and '|=' require 'bool' or 'mat<bool>' operands");
        }
        resTy = lv.type;
    } else if (st->compoundOp == NkCompoundOp::AddEq && (lv.type == kNkTypeStr || rv.type == kNkTypeStr)) {
        if (lv.type != kNkTypeStr || rv.type != kNkTypeStr) {
            emitError(st->span, "nk:resolve:str_concat_non_str",
                      "String '+=' requires both operands to be 'str'; use str(x) or fmt(...)");
        }
        resTy = kNkTypeStr;
    } else if (lt.kind == NkSemTypeKind::Struct || rt.kind == NkSemTypeKind::Struct) {
        emitError(st->span, "nk:resolve:struct_operator",
                  "Custom operator overloading on structs does not exist in .nk");
        resTy = lv.type;
    } else {
        const bool lMat = (lt.kind == NkSemTypeKind::Mat || lt.kind == NkSemTypeKind::Range);
        const bool rMat = (rt.kind == NkSemTypeKind::Mat || rt.kind == NkSemTypeKind::Range);
        const NkTypeId le = lMat ? lt.elemType : lv.type;
        const NkTypeId re = rMat ? rt.elemType : rv.type;
        NkTypeId elem = kNkTypeInvalid;
        if (st->compoundOp == NkCompoundOp::DivEq || st->compoundOp == NkCompoundOp::ElemDivEq) {
            elem = (le == kNkTypeF32 && re == kNkTypeF32) ? kNkTypeF32
                 : (le == kNkTypeC32 || re == kNkTypeC32) ? kNkTypeC32
                 : (le == kNkTypeC64 || re == kNkTypeC64) ? kNkTypeC64
                 : kNkTypeF64;
        } else if (st->compoundOp == NkCompoundOp::ElemPowEq) {
            elem = (le == kNkTypeC64 || re == kNkTypeC64) ? kNkTypeC64
                 : (le == kNkTypeC32 || re == kNkTypeC32) ? kNkTypeC32
                 : (le == kNkTypeF32 && re == kNkTypeF32) ? kNkTypeF32
                 : kNkTypeF64;
        } else {
            elem = nkCommonNumericType(prog.types, le, re, nullptr, &rv.constVal);
        }
        if (elem == kNkTypeInvalid) {
            emitError(st->span, "nk:resolve:type_mismatch",
                      keel::format("Incompatible operand types '{}' and '{}' for compound assignment",
                                   prog.types.format(lv.type), prog.types.format(rv.type)).as_ref());
            resTy = lv.type;
        } else if (lMat || rMat) {
            keel::SmallArray<NkShapeDim, 4> dims;
            bool outerWarn = false;
            if (lt.kind == NkSemTypeKind::Mat && rt.kind == NkSemTypeKind::Mat) {
                if (st->compoundOp != NkCompoundOp::MulEq)
                    keel::discard(nkBroadcastDimsND(lt.dims.as_ref(), rt.dims.as_ref(), dims, outerWarn));
            } else if (lt.kind == NkSemTypeKind::Mat) nkCopyDims(dims, lt.dims.as_ref());
            else if (rt.kind == NkSemTypeKind::Mat) nkCopyDims(dims, rt.dims.as_ref());
            resTy = prog.types.makeMat(elem, dims.as_ref());
        } else {
            resTy = elem;
        }
    }

    if (resTy != kNkTypeInvalid && targetBaseTy != kNkTypeInvalid
        && !nkCanImplicitlyConvert(prog.types, resTy, targetBaseTy, nullptr)) {
        const bool unannMatOk = targetLb && !targetLb->hasExplicitTypeAnn
            && prog.types.get(targetBaseTy).kind == NkSemTypeKind::Mat
            && prog.types.get(resTy).kind == NkSemTypeKind::Mat
            && prog.types.get(targetBaseTy).elemType == prog.types.get(resTy).elemType;
        if (!unannMatOk) {
            emitError(st->span, "nk:resolve:type_mismatch",
                      keel::format("Cannot store result of type '{}' back into '{}'",
                                   prog.types.format(resTy), prog.types.format(targetBaseTy)).as_ref());
        }
    }
    if (targetLb) {
        targetLb->isAssigned = true;
        targetLb->isMutated = true;
        if (!targetLb->hasExplicitTypeAnn && prog.types.get(targetBaseTy).kind == NkSemTypeKind::Mat
            && prog.types.get(resTy).kind == NkSemTypeKind::Mat) {
            targetLb->flowType = resTy;
        }
    }
    if (st->expr->kind == NkExprKind::FieldAccess) {
        keel::String fk, fr;
        if (nkExtractFieldPathKey(st->expr.get(), fk, fr))
            invalidateNarrowedFieldsForRoot(fnCtx, fr.as_ref(), fk.as_ref());
    } else if (st->expr->kind == NkExprKind::Ident) {
        invalidateNarrowedFieldsForRoot(fnCtx, st->expr->strVal.as_ref());
    }
}

} // namespace numkit
