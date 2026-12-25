#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {
namespace {

bool exprUsesIdent(const NkExpr *e, keel::StringRef name) noexcept;
bool stmtUsesIdent(const NkStmt *st, keel::StringRef name) noexcept;

bool blockUsesIdent(const NkBlock &blk, keel::usize startStmtIdx, keel::StringRef name) noexcept
{
    for (keel::usize i = startStmtIdx; i < blk.stmts.size(); ++i) {
        if (stmtUsesIdent(blk.stmts[i].get(), name)) return true;
    }
    return exprUsesIdent(blk.trailingExpr.get(), name);
}

bool exprUsesIdent(const NkExpr *e, keel::StringRef name) noexcept
{
    if (!e) return false;
    if (e->kind == NkExprKind::Ident && e->strVal.as_ref() == name) return true;
    if (exprUsesIdent(e->lhs.get(), name) || exprUsesIdent(e->rhs.get(), name)
        || exprUsesIdent(e->mid.get(), name))
        return true;
    for (const auto &sf : e->structFields) {
        if (exprUsesIdent(sf.value.get(), name)) return true;
    }
    for (const auto &row : e->argRows) {
        for (const auto &a : row.args) {
            if (exprUsesIdent(a.value.get(), name)) return true;
        }
    }
    for (const auto &ix : e->indices) {
        if (exprUsesIdent(ix.get(), name)) return true;
    }
    for (const auto &mr : e->matRows) {
        for (const auto &el : mr.elems) {
            if (exprUsesIdent(el.get(), name)) return true;
        }
    }
    for (const auto &br : e->ifBranches) {
        if (exprUsesIdent(br.cond.get(), name) || blockUsesIdent(br.body, 0u, name)) return true;
    }
    for (const auto &arm : e->matchArms) {
        if (blockUsesIdent(arm.body, 0u, name)) return true;
    }
    if (blockUsesIdent(e->body, 0u, name) || blockUsesIdent(e->elseBody, 0u, name)) return true;
    return false;
}

bool stmtUsesIdent(const NkStmt *st, keel::StringRef name) noexcept
{
    if (!st) return false;
    if (exprUsesIdent(st->expr.get(), name) || exprUsesIdent(st->iterExpr.get(), name)) return true;
    for (const auto &t : st->targets) {
        if (exprUsesIdent(t.lvalue.get(), name)) return true;
    }
    for (const auto &ex : st->exprs) {
        if (exprUsesIdent(ex.get(), name)) return true;
    }
    for (const auto &br : st->ifBranches) {
        if (exprUsesIdent(br.cond.get(), name) || blockUsesIdent(br.body, 0u, name)) return true;
    }
    for (const auto &arm : st->matchArms) {
        if (blockUsesIdent(arm.body, 0u, name)) return true;
    }
    return blockUsesIdent(st->block, 0u, name) || blockUsesIdent(st->elseBlock, 0u, name);
}

void addRootIfLocal(const NkExpr *e, const NkFnContext &fnCtx, bool isWrite,
                    keel::Array<NkBorrowPath> &out)
{
    if (!e) return;
    const NkExpr *cur = e;
    while (cur && (cur->kind == NkExprKind::FieldAccess || cur->kind == NkExprKind::Index
                   || (cur->kind == NkExprKind::Unary && cur->unaryOp == NkUnaryOp::Deref)))
        cur = cur->lhs.get();
    if (!cur || cur->kind != NkExprKind::Ident) return;
    for (const auto &lb : fnCtx.locals) {
        if (lb.name.as_ref() == cur->strVal.as_ref() && lb.fnDepth == fnCtx.fnDepth) {
            NkBorrowPath bp;
            bp.rootName = cur->strVal.clone();
            bp.isMutable = isWrite;
            bp.span = e->span;
            out.push_back(keel::move(bp));
            return;
        }
    }
}

void collectExprRoots(const NkExpr *e, const NkFnContext &fnCtx, keel::Array<NkBorrowPath> &out);
void collectStmtRoots(const NkStmt *st, const NkFnContext &fnCtx, keel::Array<NkBorrowPath> &out);

void collectBlockRoots(const NkBlock &blk, const NkFnContext &fnCtx, keel::Array<NkBorrowPath> &out)
{
    for (const auto &s : blk.stmts) collectStmtRoots(s.get(), fnCtx, out);
    collectExprRoots(blk.trailingExpr.get(), fnCtx, out);
}

void collectExprRoots(const NkExpr *e, const NkFnContext &fnCtx, keel::Array<NkBorrowPath> &out)
{
    if (!e) return;
    if (e->kind == NkExprKind::Ident) { addRootIfLocal(e, fnCtx, false, out); return; }
    if (e->kind == NkExprKind::Unary && e->unaryOp == NkUnaryOp::Borrow) {
        addRootIfLocal(e->lhs.get(), fnCtx, true, out);
        return;
    }
    collectExprRoots(e->lhs.get(), fnCtx, out);
    collectExprRoots(e->rhs.get(), fnCtx, out);
    collectExprRoots(e->mid.get(), fnCtx, out);
    for (const auto &sf : e->structFields) collectExprRoots(sf.value.get(), fnCtx, out);
    for (const auto &row : e->argRows)
        for (const auto &a : row.args) collectExprRoots(a.value.get(), fnCtx, out);
    for (const auto &ix : e->indices) collectExprRoots(ix.get(), fnCtx, out);
    for (const auto &mr : e->matRows)
        for (const auto &el : mr.elems) collectExprRoots(el.get(), fnCtx, out);
    for (const auto &br : e->ifBranches) {
        collectExprRoots(br.cond.get(), fnCtx, out);
        collectBlockRoots(br.body, fnCtx, out);
    }
    for (const auto &arm : e->matchArms) collectBlockRoots(arm.body, fnCtx, out);
    collectBlockRoots(e->body, fnCtx, out);
    collectBlockRoots(e->elseBody, fnCtx, out);
}

void collectStmtRoots(const NkStmt *st, const NkFnContext &fnCtx, keel::Array<NkBorrowPath> &out)
{
    if (!st) return;
    if (st->kind == NkStmtKind::Assign) {
        for (const auto &t : st->targets) {
            if (t.kind == NkAssignTargetKind::LValue) addRootIfLocal(t.lvalue.get(), fnCtx, true, out);
        }
        for (const auto &ex : st->exprs) collectExprRoots(ex.get(), fnCtx, out);
        return;
    }
    if (st->kind == NkStmtKind::CompoundAssign) {
        addRootIfLocal(st->expr.get(), fnCtx, true, out);
        collectExprRoots(st->iterExpr.get(), fnCtx, out);
        return;
    }
    collectExprRoots(st->expr.get(), fnCtx, out);
    collectExprRoots(st->iterExpr.get(), fnCtx, out);
    for (const auto &ex : st->exprs) collectExprRoots(ex.get(), fnCtx, out);
    for (const auto &br : st->ifBranches) {
        collectExprRoots(br.cond.get(), fnCtx, out);
        collectBlockRoots(br.body, fnCtx, out);
    }
    for (const auto &arm : st->matchArms) collectBlockRoots(arm.body, fnCtx, out);
    collectBlockRoots(st->block, fnCtx, out);
    collectBlockRoots(st->elseBlock, fnCtx, out);
}

} // namespace

bool nkBlockUsesIdentFrom(const NkBlock &blk, keel::usize startStmtIdx,
                          keel::StringRef name) noexcept
{
    return blockUsesIdent(blk, startStmtIdx, name);
}

void nkCollectBlockRootPaths(const NkBlock &blk, const NkFnContext &fnCtx,
                             keel::Array<NkBorrowPath> &out)
{
    collectBlockRoots(blk, fnCtx, out);
}

namespace {

bool scanBlockForMFile(NkResolverCtx &ctx, NkModuleId modId, const NkBlock &blk);
bool scanStmtForMFile(NkResolverCtx &ctx, NkModuleId modId, const NkStmt *st);

bool scanExprForMFile(NkResolverCtx &ctx, NkModuleId modId, const NkExpr *e)
{
    if (!e || modId >= ctx.prog.modules.size()) return false;
    if (e->kind == NkExprKind::Call && e->lhs) {
        if (e->lhs->kind == NkExprKind::Ident) {
            const keel::StringRef nm = e->lhs->strVal.as_ref();
            if (const NkSymbol *sym = ctx.findTopSymbol(modId, nm)) {
                if (sym->kind == NkSymbolKind::ModuleImport && sym->targetModuleId != kNkInvalidId) {
                    const auto &dep = ctx.prog.modules[sym->targetModuleId];
                    if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass)
                        return true;
                } else if (sym->kind == NkSymbolKind::ModuleFn || sym->kind == NkSymbolKind::LocalFn) {
                    if (ctx.doesFnCallMFile(modId, sym->id)) return true;
                }
            }
        } else if (e->lhs->kind == NkExprKind::FieldAccess && e->lhs->lhs) {
            const keel::StringRef mem = e->lhs->strVal.as_ref();
            if (e->lhs->lhs->kind == NkExprKind::Ident) {
                const keel::StringRef head = e->lhs->lhs->strVal.as_ref();
                if (const NkSymbol *ms = ctx.findTopSymbol(modId, head)) {
                    if (ms->kind == NkSymbolKind::ModuleImport && ms->targetModuleId != kNkInvalidId) {
                        const auto &dep = ctx.prog.modules[ms->targetModuleId];
                        if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass)
                            return true;
                        if (dep.kind == NkModuleKind::NkSource) {
                            if (const NkSymbolId *es = dep.exports.get(mem)) {
                                if (ctx.doesFnCallMFile(ms->targetModuleId, *es)) return true;
                            } else if (const NkSymbolId *as = dep.allTopSymbols.get(mem)) {
                                if (ctx.doesFnCallMFile(ms->targetModuleId, *as)) return true;
                            }
                        }
                    } else if (ms->kind == NkSymbolKind::StructType) {
                        const auto &declIdx = ms->declStmtIdx;
                        if (declIdx != kNkInvalidId && declIdx < ctx.prog.modules[modId].parse.module.items.size()) {
                            const NkStmt *sd = ctx.prog.modules[modId].parse.module.items[declIdx].get();
                            if (sd) {
                                for (const auto &md : sd->structMethods) {
                                    if (md.name.as_ref() == mem && ctx.doesFnLitCallMFile(modId, md.fnLit.get()))
                                        return true;
                                }
                            }
                        }
                    }
                }
            }
            if (const NkResolvedExprInfo *ri = ctx.findActiveExpr(modId, e->lhs->lhs.get())) {
                NkTypeId ot = ri->type;
                if (ctx.prog.types.get(ot).kind == NkSemTypeKind::Ref
                    || ctx.prog.types.get(ot).kind == NkSemTypeKind::Box)
                    ot = ctx.prog.types.get(ot).elemType;
                if (ctx.prog.types.get(ot).kind == NkSemTypeKind::Struct) {
                    const auto &si = ctx.prog.types.structInfo(ctx.prog.types.get(ot).defIdx);
                    if (si.moduleId < ctx.prog.modules.size()
                        && si.defStmtIdx < ctx.prog.modules[si.moduleId].parse.module.items.size()) {
                        const NkStmt *sd = ctx.prog.modules[si.moduleId].parse.module.items[si.defStmtIdx].get();
                        if (sd) {
                            for (const auto &md : sd->structMethods) {
                                if (md.name.as_ref() == mem && ctx.doesFnLitCallMFile(si.moduleId, md.fnLit.get()))
                                    return true;
                            }
                        }
                    }
                }
            }
        }
    }
    if (e->kind == NkExprKind::FnLit) return scanBlockForMFile(ctx, modId, e->body);
    if (scanExprForMFile(ctx, modId, e->lhs.get()) || scanExprForMFile(ctx, modId, e->rhs.get())
        || scanExprForMFile(ctx, modId, e->mid.get()))
        return true;
    for (const auto &sf : e->structFields)
        if (scanExprForMFile(ctx, modId, sf.value.get())) return true;
    for (const auto &row : e->argRows)
        for (const auto &a : row.args)
            if (scanExprForMFile(ctx, modId, a.value.get())) return true;
    for (const auto &ix : e->indices)
        if (scanExprForMFile(ctx, modId, ix.get())) return true;
    for (const auto &mr : e->matRows)
        for (const auto &el : mr.elems)
            if (scanExprForMFile(ctx, modId, el.get())) return true;
    for (const auto &br : e->ifBranches)
        if (scanExprForMFile(ctx, modId, br.cond.get()) || scanBlockForMFile(ctx, modId, br.body)) return true;
    for (const auto &arm : e->matchArms)
        if (scanBlockForMFile(ctx, modId, arm.body)) return true;
    return scanBlockForMFile(ctx, modId, e->body) || scanBlockForMFile(ctx, modId, e->elseBody);
}

bool scanBlockForMFile(NkResolverCtx &ctx, NkModuleId modId, const NkBlock &blk)
{
    for (const auto &s : blk.stmts)
        if (scanStmtForMFile(ctx, modId, s.get())) return true;
    return scanExprForMFile(ctx, modId, blk.trailingExpr.get());
}

bool scanStmtForMFile(NkResolverCtx &ctx, NkModuleId modId, const NkStmt *st)
{
    if (!st) return false;
    if (scanExprForMFile(ctx, modId, st->expr.get()) || scanExprForMFile(ctx, modId, st->iterExpr.get()))
        return true;
    for (const auto &ex : st->exprs)
        if (scanExprForMFile(ctx, modId, ex.get())) return true;
    for (const auto &br : st->ifBranches)
        if (scanExprForMFile(ctx, modId, br.cond.get()) || scanBlockForMFile(ctx, modId, br.body)) return true;
    for (const auto &arm : st->matchArms)
        if (scanBlockForMFile(ctx, modId, arm.body)) return true;
    return scanBlockForMFile(ctx, modId, st->block) || scanBlockForMFile(ctx, modId, st->elseBlock);
}

} // namespace

bool NkResolverCtx::doesFnLitCallMFile(NkModuleId modId, const NkExpr *fnLit)
{
    if (!fnLit) return false;
    return scanBlockForMFile(*this, modId, fnLit->body);
}

bool NkResolverCtx::doesFnCallMFile(NkModuleId modId, NkSymbolId symId)
{
    const keel::u64 key = nkPairKey(modId, symId);
    if (const keel::u8 *c = mfileCallCache.get(key)) return *c == 2u;
    mfileCallCache.put(key, keel::u8{1});
    if (modId >= prog.modules.size()) { mfileCallCache.put(key, keel::u8{3}); return false; }
    const NkResolvedModule &mod = prog.modules[modId];
    if (mod.kind == NkModuleKind::MFileFunction || mod.kind == NkModuleKind::MFileClass) {
        mfileCallCache.put(key, keel::u8{2});
        return true;
    }
    if (symId >= mod.symbols.size()) { mfileCallCache.put(key, keel::u8{3}); return false; }
    const NkSymbol &sym = mod.symbols[symId];
    if (sym.kind == NkSymbolKind::ModuleImport && sym.targetModuleId != kNkInvalidId) {
        const auto &dep = prog.modules[sym.targetModuleId];
        const bool isM = (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass);
        mfileCallCache.put(key, isM ? keel::u8{2} : keel::u8{3});
        return isM;
    }
    if (sym.declStmtIdx == kNkInvalidId || sym.declStmtIdx >= mod.parse.module.items.size()) {
        mfileCallCache.put(key, keel::u8{3});
        return false;
    }
    const NkStmt *st = mod.parse.module.items[sym.declStmtIdx].get();
    const bool callsM = (st && st->expr) ? doesFnLitCallMFile(modId, st->expr.get()) : false;
    mfileCallCache.put(key, callsM ? keel::u8{2} : keel::u8{3});
    return callsM;
}

void NkResolverCtx::resolveModuleBodies(NkModuleId modId)
{
    auto &mod = prog.modules[modId];
    const keel::usize nItems = mod.parse.module.items.size();

    // Resolve struct method bodies and module fn bodies.
    for (const auto &sym : mod.symbols) {
        if (sym.declStmtIdx == kNkInvalidId) continue;
        NkStmt *it = mod.parse.module.items[sym.declStmtIdx].get();
        if (!it) continue;

        if (sym.kind == NkSymbolKind::ModuleFn && it->expr) {
            if (!it->typeParams.empty()) {
                inUninstantiatedGeneric = true;
                usedAsValueDimParams.clear();
            }
            NkFnContext fctx;
            fctx.fnDepth = 1u;
            fctx.isModuleFn = true;
            fctx.currentFnDecl = it;
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
            for (keel::usize ti = 0; ti < it->typeParams.size(); ++ti) {
                currentTypeParamMap.put(it->typeParams[ti].name.clone(), keel::as<keel::u32>(ti));
                currentTypeParamIds.push_back(keel::as<keel::u32>(ti));
            }
            const NkSemType &ft = prog.types.get(sym.type);
            for (keel::usize pi = 0; pi < it->expr->params.size(); ++pi) {
                const auto &p = it->expr->params[pi];
                if (p.defaultExpr) keel::discard(resolveExpr(modId, nullptr, p.defaultExpr.get()));
                if (p.name.as_ref() == "_") continue;
                NkLocalBinding lb;
                lb.name = p.name.clone(alloc);
                lb.kind = NkSymbolKind::Param;
                lb.baseType = (pi < ft.fnParams.size()) ? ft.fnParams[pi].type : kNkTypeAny;
                lb.flowType = lb.baseType;
                lb.isAssigned = true;
                lb.isRead = true;
                lb.fnDepth = 1u;
                lb.span = p.span;
                fctx.locals.push_back(keel::move(lb));
            }
            for (NkTypeId rt : ft.returnTypes) fctx.expectedReturns.push_back(rt);
            fctx.hasExplicitReturn = !it->expr->returnTypes.empty() && !fctx.expectedReturns.empty();
            if (!fctx.hasExplicitReturn && it->typeAnn && !ft.returnTypes.empty())
                fctx.hasExplicitReturn = (ft.returnTypes[0] != kNkTypeVoid);
            keel::Array<keel::String> emptyOuter;
            keel::HashMap<keel::String, keel::u8> emptyRec;
            prescanSplitBinding(modId, fctx, it->expr.get(), emptyOuter, emptyRec);
            NkTypeId ut = kNkTypeVoid; bool div = false;
            keel::discard(resolveBlock(modId, fctx, it->expr->body, false, kNkTypeInvalid, ut, div));
            if (fctx.hasExplicitReturn && !div && !inUninstantiatedGeneric) {
                emitError(it->span, "nk:resolve:missing_return",
                          keel::format("Function '{}' must return a value on all control-flow paths",
                                       sym.name).as_ref());
            }
            inUninstantiatedGeneric = false;
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
        } else if (sym.kind == NkSymbolKind::StructType) {
            const auto &si = prog.types.structInfo(prog.types.get(sym.type).defIdx);
            const bool structIsGen = !it->typeParams.empty();
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
            for (keel::usize ti = 0; ti < it->typeParams.size(); ++ti) {
                currentTypeParamMap.put(it->typeParams[ti].name.clone(), keel::as<keel::u32>(ti));
                currentTypeParamIds.push_back(keel::as<keel::u32>(ti));
            }
            for (keel::usize fi = 0; fi < it->structFields.size(); ++fi) {
                if (it->structFields[fi].defaultExpr) {
                    const NkTypeId ft = (fi < si.fields.size()) ? si.fields[fi].type : kNkTypeInvalid;
                    keel::discard(resolveExpr(modId, nullptr, it->structFields[fi].defaultExpr.get(), ft));
                }
            }
            for (keel::usize mi = 0; mi < it->structMethods.size(); ++mi) {
                auto &md = it->structMethods[mi];
                if (!md.fnLit) continue;
                const bool mIsGen = structIsGen || !md.typeParams.empty();
                if (mIsGen) inUninstantiatedGeneric = true;
                for (keel::usize mti = 0; mti < md.typeParams.size(); ++mti) {
                    const keel::u32 id = keel::as<keel::u32>(it->typeParams.size() + mti);
                    currentTypeParamMap.put(md.typeParams[mti].name.clone(), id);
                    currentTypeParamIds.push_back(id);
                }
                const NkSemStructMethod &sm = si.methods[mi];
                NkFnContext fctx;
                fctx.fnDepth = 1u;
                fctx.isModuleFn = true;
                fctx.isMethodByValueSelf = (sm.takesSelf && !sm.takesSelfRef);
                const NkSemType &ft = prog.types.get(sm.fnType);
                for (keel::usize pi = 0; pi < md.fnLit->params.size(); ++pi) {
                    const auto &p = md.fnLit->params[pi];
                    if (p.defaultExpr) keel::discard(resolveExpr(modId, nullptr, p.defaultExpr.get()));
                    if (p.name.as_ref() == "_") continue;
                    NkLocalBinding lb;
                    lb.name = p.name.clone(alloc);
                    lb.kind = NkSymbolKind::Param;
                    lb.baseType = (pi < ft.fnParams.size()) ? ft.fnParams[pi].type : kNkTypeAny;
                    lb.flowType = lb.baseType;
                    lb.isAssigned = true;
                    lb.isRead = true;
                    lb.fnDepth = 1u;
                    lb.span = p.span;
                    fctx.locals.push_back(keel::move(lb));
                }
                for (NkTypeId rt : ft.returnTypes) fctx.expectedReturns.push_back(rt);
                fctx.hasExplicitReturn = !md.fnLit->returnTypes.empty() && !fctx.expectedReturns.empty();
                keel::Array<keel::String> emptyOuter;
                keel::HashMap<keel::String, keel::u8> emptyRec;
                prescanSplitBinding(modId, fctx, md.fnLit.get(), emptyOuter, emptyRec);
                NkTypeId ut = kNkTypeVoid; bool div = false;
                keel::discard(resolveBlock(modId, fctx, md.fnLit->body, false, kNkTypeInvalid, ut, div));
                if (fctx.hasExplicitReturn && !div && !inUninstantiatedGeneric) {
                    emitError(md.span, "nk:resolve:missing_return",
                              keel::format("Method '{}.{}' must return a value on all control-flow paths",
                                           si.name, md.name).as_ref());
                }
                if (fctx.isMethodByValueSelf && fctx.selfMutatedUnreturned) {
                    emitError(fctx.selfMutSpan, "nk:resolve:lost_self_mutation",
                              "Mutation of by-value 'self' is lost on return; change parameter to 'self: ref' or add 'return self;'");
                }
                for (keel::usize mti = 0; mti < md.typeParams.size(); ++mti) {
                    currentTypeParamMap.remove(md.typeParams[mti].name.as_ref());
                    currentTypeParamIds.pop_back();
                }
                inUninstantiatedGeneric = false;
            }
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
        }
    }

    // Resolve module constant initializers and script main items (including script helper LocalFn groups).
    NkFnContext mainCtx;
    mainCtx.fnDepth = 0u;
    mainCtx.isScriptMain = true;
    for (keel::u32 idx : mod.moduleConstInitOrder) {
        if (idx >= nItems) continue;
        NkStmt *it = mod.parse.module.items[idx].get();
        if (!it) continue;
        bool div = false;
        resolveStmt(modId, mainCtx, it, div);
    }
    checkPrivateInPublic(modId);
    for (keel::usize si = 0; si < mod.scriptMainItems.size(); ++si) {
        const keel::u32 idx = mod.scriptMainItems[si];
        if (idx >= nItems) continue;
        NkStmt *it = mod.parse.module.items[idx].get();
        if (!it) continue;
        if (it->kind == NkStmtKind::FnDef && it->isLocal) {
            keel::Array<NkStmt *> grp;
            keel::usize sj = si;
            while (sj < mod.scriptMainItems.size()) {
                const keel::u32 jIdx = mod.scriptMainItems[sj];
                if (jIdx >= nItems) break;
                NkStmt *cand = mod.parse.module.items[jIdx].get();
                if (!cand || cand->kind != NkStmtKind::FnDef || !cand->isLocal) break;
                grp.push_back(cand);
                ++sj;
            }
            nkResolveLocalFnGroup(*this, modId, mainCtx, grp.data(), grp.size(), 0u);
            si = sj - 1u;
            continue;
        }
        bool div = false;
        resolveStmt(modId, mainCtx, it, div);
    }
}

void NkResolverCtx::checkUnusedSymbols(NkModuleId modId)
{
    const auto &mod = prog.modules[modId];
    if (modId == prog.entryModuleId && opts.isEntryScript) return;
    for (const auto &sym : mod.symbols) {
        if (sym.isPub || sym.isUsed) continue;
        if (sym.kind == NkSymbolKind::ModuleImport || sym.kind == NkSymbolKind::ModuleFn
            || sym.kind == NkSymbolKind::ModuleConst || sym.kind == NkSymbolKind::StructType
            || sym.kind == NkSymbolKind::EnumType || sym.kind == NkSymbolKind::TypeAlias) {
            emitWarn(sym.span, "nk:resolve:unused_symbol",
                     keel::format("Unused private symbol '{}' in module '{}'", sym.name, mod.canonicalPath).as_ref());
        }
    }
}

} // namespace numkit
