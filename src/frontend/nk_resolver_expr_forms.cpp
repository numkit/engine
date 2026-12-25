#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {

NkResolvedExprInfo NkResolverCtx::resolveFieldAccess(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e)
{
    NkResolvedExprInfo info;
    if (!e->lhs) return info;
    // Qualified type/enum access: Mod.Type or EnumType.Variant
    if (e->lhs->kind == NkExprKind::Ident) {
        const keel::StringRef head = e->lhs->strVal.as_ref();
        if (!fnCtx || !findLocal(*fnCtx, head)) {
            if (NkSymbol *sym = findTopSymbol(modId, head)) {
                sym->isUsed = true;
                if (sym->kind == NkSymbolKind::EnumType) {
                    const auto &ei = prog.types.enumInfo(prog.types.get(sym->type).defIdx);
                    for (const auto &v : ei.variants) {
                        if (v.name.as_ref() == e->strVal.as_ref()) {
                            info.type = sym->type;
                            info.constVal.kind = NkConstKind::EnumVal;
                            info.constVal.enumType = sym->type;
                            info.constVal.i64Val = v.signedVal;
                            info.constVal.u64Bits = v.unsignedBits;
                            return info;
                        }
                    }
                    emitError(e->span, "nk:resolve:unknown_enum_variant",
                              keel::format("Enum '{}' has no variant '{}'", ei.name, e->strVal).as_ref());
                    return info;
                }
                if (sym->kind == NkSymbolKind::ModuleImport && sym->targetModuleId != kNkInvalidId) {
                    const NkResolvedModule &dep = prog.modules[sym->targetModuleId];
                    if (dep.kind == NkModuleKind::StdBuiltin) {
                        if (const auto *cs = findNkStdModuleConst(dep.canonicalPath.as_ref(), e->strVal.as_ref())) {
                            info.type = (cs->type != kNkTypeInvalid) ? cs->type
                                                                     : prog.types.makeExtHandle("ffi.Ptr");
                            return info;
                        }
                        if (findNkStdModuleFn(dep.canonicalPath.as_ref(), e->strVal.as_ref())) {
                            info.type = prog.types.makeFn({}, {}, true);
                            return info;
                        }
                        emitError(e->span, "nk:resolve:unknown_member",
                                  keel::format("Module '{}' has no member '{}'", dep.canonicalPath, e->strVal).as_ref());
                        return info;
                    }
                    if (dep.kind == NkModuleKind::NkSource) {
                        if (NkSymbol *es = findExportSymbol(sym->targetModuleId, e->strVal.as_ref(), e->span, true)) {
                            info.type = es->type;
                            info.resolvedSym = es->id;
                            info.constVal = nkCloneConstVal(es->constVal, alloc);
                            return info;
                        }
                        return info;
                    }
                    info.type = kNkTypeAny;
                    return info;
                }
                if (sym->kind == NkSymbolKind::TypeAlias && sym->wasAssignOrAlias) {
                    emitError(e->span, "nk:resolve:type_alias_as_value",
                              keel::format("'{}' is a type alias, not an instance; add '()' to call its constructor: '{}()'",
                                           head, head).as_ref());
                    return info;
                }
            }
        }
    }

    const NkResolvedExprInfo base = resolveExpr(modId, fnCtx, e->lhs.get());
    if (fnCtx && !fnCtx->narrowedFields.empty()) {
        keel::String fk, fr;
        if (nkExtractFieldPathKey(e, fk, fr)) {
            if (const NkTypeId *nt = fnCtx->narrowedFields.get(fk.as_ref())) {
                info.type = *nt;
                info.isLValue = base.isLValue || prog.types.get(base.type).kind == NkSemTypeKind::Ref
                    || prog.types.get(base.type).kind == NkSemTypeKind::Box;
                return info;
            }
        }
    }
    NkTypeId ownerTy = base.type;
    if (prog.types.get(ownerTy).kind == NkSemTypeKind::Ref
        || prog.types.get(ownerTy).kind == NkSemTypeKind::Box)
        ownerTy = prog.types.get(ownerTy).elemType;
    const NkSemType &ot = prog.types.get(ownerTy);
    if (ot.kind == NkSemTypeKind::Any) { info.type = kNkTypeAny; info.isLValue = base.isLValue; return info; }
    if (ot.kind == NkSemTypeKind::ErrorStruct) {
        if (e->strVal.as_ref() == "id" || e->strVal.as_ref() == "message" || e->strVal.as_ref() == "file")
            info.type = kNkTypeStr;
        else if (e->strVal.as_ref() == "line") info.type = kNkTypeI64;
        else if (e->strVal.as_ref() == "stack") info.type = prog.types.makeList(kNkTypeStr);
        return info;
    }
    if (ot.kind == NkSemTypeKind::ExtHandle && ot.handleTag.as_ref() == "ui.Rect") {
        const keel::StringRef rf = e->strVal.as_ref();
        if (rf == "x" || rf == "y" || rf == "w" || rf == "h" || rf == "width" || rf == "height") {
            info.type = kNkTypeF64;
            return info;
        }
        emitError(e->span, "nk:resolve:unknown_field",
                  keel::format("Type 'ui.Rect' has no field '{}'", e->strVal).as_ref());
        return info;
    }
    if (ot.kind == NkSemTypeKind::Struct) {
        const auto &si = prog.types.structInfo(ot.defIdx);
        for (const auto &f : si.fields) {
            if (f.name.as_ref() == e->strVal.as_ref()) {
                info.type = f.type;
                info.isLValue = base.isLValue || prog.types.get(base.type).kind == NkSemTypeKind::Ref
                    || prog.types.get(base.type).kind == NkSemTypeKind::Box;
                return info;
            }
        }
        emitError(e->span, "nk:resolve:unknown_field",
                  keel::format("Struct '{}' has no field '{}'", si.name, e->strVal).as_ref());
        return info;
    }
    // Strided field projection on mat<Struct> / list<Struct> (§8.4.1)
    if ((ot.kind == NkSemTypeKind::Mat || ot.kind == NkSemTypeKind::List)
        && prog.types.get(ot.elemType).kind == NkSemTypeKind::Struct) {
        const auto &si = prog.types.structInfo(prog.types.get(ot.elemType).defIdx);
        for (const auto &f : si.fields) {
            if (f.name.as_ref() == e->strVal.as_ref()) {
                info.type = (ot.kind == NkSemTypeKind::Mat)
                    ? prog.types.makeMat(f.type, ot.dims.as_ref())
                    : prog.types.makeList(f.type);
                info.isLValue = false; // strided projection cannot be borrowed with '&'
                return info;
            }
        }
    }
    emitError(e->span, "nk:resolve:unknown_field",
              keel::format("Type '{}' has no field '{}'", prog.types.format(ownerTy), e->strVal).as_ref());
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveIndex(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e)
{
    NkResolvedExprInfo info;
    const NkResolvedExprInfo base = resolveExpr(modId, fnCtx, e->lhs.get());
    if (e->listMeta.hasAmbiguousGeneric) {
        keel::discard(resolveAmbiguousExprList(modId, fnCtx, e->indices, e->listMeta));
    }
    NkTypeId bty = base.type;
    if (prog.types.get(bty).kind == NkSemTypeKind::Ref || prog.types.get(bty).kind == NkSemTypeKind::Box)
        bty = prog.types.get(bty).elemType;
    const NkSemType &bt = prog.types.get(bty);

    if (bt.kind == NkSemTypeKind::Dict) {
        for (const auto &ix : e->indices) {
            if (ix && ix->kind == NkExprKind::EndSentinel)
                emitError(ix->span, "nk:resolve:end_on_dict", "'end' is not valid when indexing a dict");
            keel::discard(resolveExpr(modId, fnCtx, ix.get(), bt.elemType));
        }
        info.type = bt.valType;
        info.indexMode = NkIndexMode::Scalar;
        info.isLValue = base.isLValue;
        return info;
    }

    const NkTypeId prevEndTy = fnCtx ? fnCtx->endContainerType : kNkTypeInvalid;
    if (fnCtx) { ++fnCtx->endIndexDepth; fnCtx->endContainerType = bty; }
    bool anySlice = false, anyDynamic = false;
    for (const auto &ix : e->indices) {
        if (!ix) continue;
        if (ix->kind == NkExprKind::ColonAll || ix->kind == NkExprKind::Range) {
            anySlice = true;
            if (ix->kind == NkExprKind::Range) keel::discard(resolveExpr(modId, fnCtx, ix.get()));
            continue;
        }
        const NkResolvedExprInfo ii = resolveExpr(modId, fnCtx, ix.get());
        const NkSemType &it = prog.types.get(ii.type);
        if (it.kind == NkSemTypeKind::Mat || it.kind == NkSemTypeKind::Range || it.kind == NkSemTypeKind::List)
            anySlice = true;
        else if (it.kind == NkSemTypeKind::Any)
            anyDynamic = true;
    }
    if (fnCtx) { --fnCtx->endIndexDepth; fnCtx->endContainerType = prevEndTy; }

    if (bt.kind == NkSemTypeKind::Str) {
        if (!anySlice && !anyDynamic) {
            emitError(e->span, "nk:resolve:str_scalar_index",
                      "Single-character indexing 's[i]' is forbidden on UTF-8 'str'; use s.chars(), s.charIndices() + s[pos:end], or s.bytes()[i]");
        }
        info.type = kNkTypeStr;
        info.indexMode = NkIndexMode::Slice;
        info.isLValue = false;
        return info;
    }
    if (bt.kind == NkSemTypeKind::Mat) {
        bool defND = false;
        const bool is1D = nkIsMat1D(prog.types, bty, defND);
        if (e->indices.size() == 1u && defND) {
            const NkResolvedExprInfo *i0 = findActiveExpr(modId, e->indices[0].get());
            const bool isBoolMask = i0 && prog.types.get(i0->type).kind == NkSemTypeKind::Mat
                && prog.types.get(i0->type).elemType == kNkTypeBool;
            const bool isColonAll = e->indices[0] && e->indices[0]->kind == NkExprKind::ColonAll;
            if (!isBoolMask && !isColonAll) {
                emitError(e->span, "nk:resolve:nd_linear_index",
                          "Single-index access 'A[k]' on 2D/N-D matrix is forbidden; specify all axes 'A[i, j, ...]' or flatten with 'A[:][k]'");
            }
        }
        keel::discard(is1D);
        info.indexMode = anySlice ? NkIndexMode::Slice : (anyDynamic ? NkIndexMode::Dynamic : NkIndexMode::Scalar);
        info.type = (info.indexMode == NkIndexMode::Scalar) ? bt.elemType : prog.types.makeMat(bt.elemType, {});
        info.isLValue = base.isLValue || prog.types.get(base.type).kind == NkSemTypeKind::Ref
            || prog.types.get(base.type).kind == NkSemTypeKind::Box;
        return info;
    }
    if (bt.kind == NkSemTypeKind::List) {
        info.indexMode = anySlice ? NkIndexMode::Slice : NkIndexMode::Scalar;
        info.type = anySlice ? bty : bt.elemType;
        info.isLValue = !anySlice && base.isLValue;
        return info;
    }
    if (bt.kind == NkSemTypeKind::Range) {
        info.indexMode = anySlice ? NkIndexMode::Slice : NkIndexMode::Scalar;
        info.type = anySlice ? bty : bt.elemType;
        return info;
    }
    info.type = kNkTypeAny;
    info.indexMode = NkIndexMode::Dynamic;
    info.isLValue = base.isLValue;
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveMatLit(NkModuleId modId, NkFnContext *fnCtx,
                                                NkExpr *e, NkTypeId expectedType)
{
    NkResolvedExprInfo info;
    const NkSemType &et = prog.types.get(expectedType);
    const bool hasMatTarget = (et.kind == NkSemTypeKind::Mat);
    const NkTypeId elemTarget = hasMatTarget ? et.elemType : kNkTypeInvalid;

    if (e->matRows.empty()) {
        if (hasMatTarget) {
            bool allFixedPos = !et.dims.empty();
            keel::SmallArray<NkShapeDim, 4> outDims;
            for (const auto &d : et.dims) {
                if (d.kind == NkShapeDimKind::Dynamic) {
                    allFixedPos = false;
                    outDims.push_back({NkShapeDimKind::Fixed, 0, 0u});
                } else {
                    if (d.kind == NkShapeDimKind::Fixed && d.fixedVal == 0) allFixedPos = false;
                    outDims.push_back(d);
                }
            }
            if (allFixedPos) {
                emitError(e->span, "nk:resolve:empty_mat_fixed_shape",
                          keel::format("Cannot assign empty '[]' to fixed non-empty shape '{}'",
                                       prog.types.format(expectedType)).as_ref());
            }
            if (outDims.empty()) {
                outDims.push_back({NkShapeDimKind::Fixed, 0, 0u});
                outDims.push_back({NkShapeDimKind::Fixed, 0, 0u});
            }
            info.type = prog.types.makeMat(et.elemType, outDims.as_ref());
            return info;
        }
        NkShapeDim d[2] = {{NkShapeDimKind::Fixed, 0, 0u}, {NkShapeDimKind::Fixed, 0, 0u}};
        info.type = prog.types.makeMat(kNkTypeF64, d);
        return info;
    }

    NkTypeId inferredElem = elemTarget;
    bool allDefaultIntOrI64 = true;
    keel::i64 rows = keel::as<keel::i64>(e->matRows.size());
    keel::i64 cols = -1;
    for (auto &mr : e->matRows) {
        if (mr.meta.hasAmbiguousGeneric)
            keel::discard(resolveAmbiguousExprList(modId, fnCtx, mr.elems, mr.meta));
        if (cols < 0) cols = keel::as<keel::i64>(mr.elems.size());
        for (auto &el : mr.elems) {
            const NkResolvedExprInfo ei = resolveExpr(modId, fnCtx, el.get(), elemTarget);
            const NkTypeId bEl = (prog.types.get(ei.type).kind == NkSemTypeKind::Mat)
                ? prog.types.get(ei.type).elemType : ei.type;
            if (!hasMatTarget) {
                if (bEl != kNkTypeI64 && !ei.constVal.isAdaptableInt) allDefaultIntOrI64 = false;
                if (inferredElem == kNkTypeInvalid) inferredElem = bEl;
                else if (bEl != inferredElem) {
                    const NkTypeId num = nkCommonNumericType(prog.types, inferredElem, bEl, nullptr, &ei.constVal);
                    if (num != kNkTypeInvalid) inferredElem = num;
                    else inferredElem = kNkTypeAny;
                }
            }
        }
    }
    if (!hasMatTarget) {
        if (allDefaultIntOrI64) inferredElem = kNkTypeF64; // [1, 2; 3, 4] -> mat<f64> by design (§2.5.1)
        if (inferredElem == kNkTypeInvalid) inferredElem = kNkTypeF64;
    }
    NkShapeDim d[2] = {{NkShapeDimKind::Fixed, rows, 0u}, {NkShapeDimKind::Fixed, keel::max<keel::i64>(0, cols), 0u}};
    info.type = prog.types.makeMat(inferredElem, d);
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveStructLit(NkModuleId modId, NkFnContext *fnCtx,
                                                   NkExpr *e, NkTypeId expectedType)
{
    NkResolvedExprInfo info;
    const NkSemType &et = prog.types.get(expectedType);
    if (et.kind != NkSemTypeKind::Struct) {
        for (const auto &sf : e->structFields) keel::discard(resolveExpr(modId, fnCtx, sf.value.get()));
        info.type = (expectedType != kNkTypeInvalid) ? expectedType : kNkTypeAny;
        return info;
    }
    const auto &si = prog.types.structInfo(et.defIdx);
    for (const auto &sf : e->structFields) {
        NkTypeId ft = kNkTypeInvalid;
        for (const auto &f : si.fields) {
            if (f.name.as_ref() == sf.name.as_ref()) { ft = f.type; break; }
        }
        if (ft == kNkTypeInvalid) {
            emitError(sf.span, "nk:resolve:unknown_field",
                      keel::format("Struct '{}' has no field '{}'", si.name, sf.name).as_ref());
        }
        keel::discard(resolveExpr(modId, fnCtx, sf.value.get(), ft));
    }
    info.type = expectedType;
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveIfExpr(NkModuleId modId, NkFnContext *fnCtx,
                                                NkExpr *e, NkTypeId expectedType)
{
    NkResolvedExprInfo info;
    NkTypeId joined = kNkTypeNever;
    bool multiInit = false, multiOk = true;
    keel::SmallArray<NkTypeId, 2> multi;
    auto mergeMulti = [&](const NkBlock &body) {
        if (!body.trailingExpr) { multiOk = false; return; }
        const NkResolvedExprInfo *ti = findActiveExpr(modId, body.trailingExpr.get());
        if (!ti || ti->multiTypes.size() < 2u) { multiOk = false; return; }
        if (!multiInit) {
            multiInit = true;
            for (NkTypeId mt : ti->multiTypes) multi.push_back(mt);
        } else if (multi.size() != ti->multiTypes.size()) {
            multiOk = false;
        } else {
            for (keel::usize i = 0; i < multi.size(); ++i)
                multi[i] = nkJoinTypes(prog.types, multi[i], ti->multiTypes[i]);
        }
    };
    const keel::usize nLoc = fnCtx ? fnCtx->locals.size() : 0u;
    keel::Array<NkTypeId> origFlow, accFlow;
    keel::Array<bool> flowInit;
    if (fnCtx) {
        origFlow.reserve(nLoc); accFlow.resize(nLoc, kNkTypeInvalid); flowInit.resize(nLoc, false);
        for (keel::usize i = 0; i < nLoc; ++i) origFlow.push_back(fnCtx->locals[i].flowType);
    }
    bool staticBranchTaken = false;
    keel::Array<NkNarrowSnapshot> priorNeg;
    for (auto &br : e->ifBranches) {
        if (fnCtx) for (keel::usize i = 0; i < nLoc; ++i) fnCtx->locals[i].flowType = origFlow[i];
        NkNarrowSnapshot brSnap;
        const NkResolvedExprInfo ci = resolveExpr(modId, fnCtx, br.cond.get(), kNkTypeBool);
        if (ci.type != kNkTypeBool && ci.type != kNkTypeAny && ci.type != kNkTypeInvalid)
            emitError(br.cond->span, "nk:resolve:non_bool_cond", "Condition in 'if' must have scalar type 'bool'");
        if (activeMonomorphId != kNkInvalidId && ci.staticIsaKnown && !ci.staticIsaResult)
            continue;
        NkTypeId bt = kNkTypeVoid; bool div = false;
        if (fnCtx) {
            nkExtractNarrowingFromCond(*this, modId, *fnCtx, br.cond.get(), false, brSnap);
            keel::discard(resolveBlock(modId, *fnCtx, br.body, true, expectedType, bt, div));
            if (!div) {
                for (keel::usize i = 0; i < nLoc; ++i) {
                    accFlow[i] = flowInit[i] ? nkJoinTypes(prog.types, accFlow[i], fnCtx->locals[i].flowType)
                                             : fnCtx->locals[i].flowType;
                    flowInit[i] = true;
                }
            }
            nkRestoreNarrowings(*this, *fnCtx, brSnap);
            if (activeMonomorphId != kNkInvalidId && ci.staticIsaKnown && ci.staticIsaResult) {
                staticBranchTaken = true;
                if (!div) { joined = nkJoinTypes(prog.types, joined, bt); mergeMulti(br.body); }
                break;
            }
            NkNarrowSnapshot negSnap;
            nkExtractNarrowingFromCond(*this, modId, *fnCtx, br.cond.get(), true, negSnap);
            priorNeg.push_back(keel::move(negSnap));
        }
        if (!div) { joined = nkJoinTypes(prog.types, joined, bt); mergeMulti(br.body); }
        if (activeMonomorphId != kNkInvalidId && ci.staticIsaKnown && ci.staticIsaResult) {
            staticBranchTaken = true;
            break;
        }
    }
    if (e->hasElse && !staticBranchTaken) {
        if (fnCtx) for (keel::usize i = 0; i < nLoc; ++i) fnCtx->locals[i].flowType = origFlow[i];
        NkTypeId bt = kNkTypeVoid; bool div = false;
        if (fnCtx) {
            keel::discard(resolveBlock(modId, *fnCtx, e->elseBody, true, expectedType, bt, div));
            if (!div) {
                for (keel::usize i = 0; i < nLoc; ++i) {
                    accFlow[i] = flowInit[i] ? nkJoinTypes(prog.types, accFlow[i], fnCtx->locals[i].flowType)
                                             : fnCtx->locals[i].flowType;
                    flowInit[i] = true;
                }
            }
        }
        if (!div) { joined = nkJoinTypes(prog.types, joined, bt); mergeMulti(e->elseBody); }
    }
    if (fnCtx) {
        for (keel::usize i = priorNeg.size(); i > 0u; --i) nkRestoreNarrowings(*this, *fnCtx, priorNeg[i - 1u]);
        for (keel::usize i = 0; i < nLoc; ++i)
            fnCtx->locals[i].flowType = flowInit[i] ? accFlow[i] : origFlow[i];
    }
    info.type = (joined == kNkTypeNever) ? kNkTypeNever : joined;
    if (multiInit && multiOk) for (NkTypeId mt : multi) info.multiTypes.push_back(mt);
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveMatchExpr(NkModuleId modId, NkFnContext *fnCtx,
                                                   NkExpr *e, NkTypeId expectedType)
{
    NkResolvedExprInfo info;
    const NkResolvedExprInfo sc = resolveExpr(modId, fnCtx, e->lhs.get());
    bool coversAll = false;
    resolveMatchExhaustiveness(modId, sc.type, e->matchArms, true, e->span, coversAll);
    keel::discard(coversAll);
    NkTypeId joined = kNkTypeNever;
    bool multiInit = false, multiOk = true;
    keel::SmallArray<NkTypeId, 2> multi;
    const keel::usize nLoc = fnCtx ? fnCtx->locals.size() : 0u;
    keel::Array<NkTypeId> origFlow, accFlow;
    keel::Array<bool> flowInit;
    if (fnCtx) {
        origFlow.reserve(nLoc); accFlow.resize(nLoc, kNkTypeInvalid); flowInit.resize(nLoc, false);
        for (keel::usize i = 0; i < nLoc; ++i) origFlow.push_back(fnCtx->locals[i].flowType);
    }
    for (auto &arm : e->matchArms) {
        if (fnCtx) for (keel::usize i = 0; i < nLoc; ++i) fnCtx->locals[i].flowType = origFlow[i];
        NkNarrowSnapshot armSnap;
        NkTypeId bt = kNkTypeVoid; bool div = false;
        if (fnCtx) {
            nkApplyMatchArmNarrowing(*this, *fnCtx, e->lhs.get(), sc.type, arm, armSnap);
            keel::discard(resolveBlock(modId, *fnCtx, arm.body, true, expectedType, bt, div));
            if (!div) {
                for (keel::usize i = 0; i < nLoc; ++i) {
                    accFlow[i] = flowInit[i] ? nkJoinTypes(prog.types, accFlow[i], fnCtx->locals[i].flowType)
                                             : fnCtx->locals[i].flowType;
                    flowInit[i] = true;
                }
            }
            nkRestoreNarrowings(*this, *fnCtx, armSnap);
        }
        if (!div) {
            joined = nkJoinTypes(prog.types, joined, bt);
            const NkResolvedExprInfo *ti = arm.body.trailingExpr
                ? findActiveExpr(modId, arm.body.trailingExpr.get()) : nullptr;
            if (!ti || ti->multiTypes.size() < 2u) { multiOk = false; }
            else if (!multiInit) { multiInit = true; for (NkTypeId mt : ti->multiTypes) multi.push_back(mt); }
            else if (multi.size() != ti->multiTypes.size()) { multiOk = false; }
            else { for (keel::usize i = 0; i < multi.size(); ++i) multi[i] = nkJoinTypes(prog.types, multi[i], ti->multiTypes[i]); }
        }
    }
    if (fnCtx) {
        for (keel::usize i = 0; i < nLoc; ++i)
            fnCtx->locals[i].flowType = flowInit[i] ? accFlow[i] : origFlow[i];
    }
    info.type = joined;
    if (multiInit && multiOk) for (NkTypeId mt : multi) info.multiTypes.push_back(mt);
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveTryExpr(NkModuleId modId, NkFnContext *fnCtx,
                                                 NkExpr *e, NkTypeId expectedType)
{
    NkResolvedExprInfo info;
    NkTypeId bt1 = kNkTypeVoid, bt2 = kNkTypeVoid;
    bool div1 = false, div2 = false;
    if (fnCtx) {
        keel::discard(resolveBlock(modId, *fnCtx, e->body, true, expectedType, bt1, div1));
        fnCtx->scopeMarks.push_back(fnCtx->locals.size());
        if (!e->catchVar.empty() && e->catchVar.as_ref() != "_") {
            NkLocalBinding cb;
            cb.name = e->catchVar.clone(alloc);
            cb.kind = NkSymbolKind::CatchVar;
            cb.baseType = kNkTypeErrorStruct;
            cb.flowType = kNkTypeErrorStruct;
            cb.isAssigned = true;
            cb.scopeDepth = keel::as<keel::u32>(fnCtx->scopeMarks.size());
            cb.fnDepth = fnCtx->fnDepth;
            cb.span = e->span;
            fnCtx->locals.push_back(keel::move(cb));
        }
        keel::discard(resolveBlock(modId, *fnCtx, e->elseBody, true, expectedType, bt2, div2));
        fnCtx->locals.resize(fnCtx->scopeMarks.back());
        fnCtx->scopeMarks.pop_back();
    }
    info.type = (div1 && div2) ? kNkTypeNever : (div1 ? bt2 : (div2 ? bt1 : nkJoinTypes(prog.types, bt1, bt2)));
    const NkResolvedExprInfo *t1 = (!div1 && e->body.trailingExpr) ? findActiveExpr(modId, e->body.trailingExpr.get()) : nullptr;
    const NkResolvedExprInfo *t2 = (!div2 && e->elseBody.trailingExpr) ? findActiveExpr(modId, e->elseBody.trailingExpr.get()) : nullptr;
    if (t1 && t2 && t1->multiTypes.size() >= 2u && t1->multiTypes.size() == t2->multiTypes.size()) {
        for (keel::usize i = 0; i < t1->multiTypes.size(); ++i)
            info.multiTypes.push_back(nkJoinTypes(prog.types, t1->multiTypes[i], t2->multiTypes[i]));
    } else if (!div1 && div2 && t1 && t1->multiTypes.size() >= 2u) {
        for (NkTypeId mt : t1->multiTypes) info.multiTypes.push_back(mt);
    } else if (div1 && !div2 && t2 && t2->multiTypes.size() >= 2u) {
        for (NkTypeId mt : t2->multiTypes) info.multiTypes.push_back(mt);
    }
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveFnLit(NkModuleId modId, NkFnContext *outerCtx,
                                               NkExpr *e, NkTypeId expectedType,
                                               bool isLocalRecGroup,
                                               const keel::HashMap<keel::String, keel::u8> *recGroupNames,
                                               bool forceTaskWorker)
{
    NkResolvedExprInfo info;
    NkFnContext sub;
    sub.fnDepth = outerCtx ? (outerCtx->fnDepth + 1u) : 1u;
    sub.isNestedFn = (outerCtx != nullptr && !isLocalRecGroup);
    sub.isInTaskWorker = forceTaskWorker || (outerCtx ? outerCtx->isInTaskWorker : false);
    sub.currentFnDecl = nullptr;

    const NkSemType &et = prog.types.get(expectedType);
    const NkSemType *expFn = nullptr;
    if (et.kind == NkSemTypeKind::Fn && !et.isDynamicFn) expFn = &et;
    else if (et.kind == NkSemTypeKind::Ref && prog.types.get(et.elemType).kind == NkSemTypeKind::Fn
             && !prog.types.get(et.elemType).isDynamicFn) expFn = &prog.types.get(et.elemType);

    keel::Array<NkSemFnParam> fps;
    for (keel::usize i = 0; i < e->params.size(); ++i) {
        const auto &p = e->params[i];
        NkSemFnParam fp;
        fp.name = p.name.clone(alloc);
        fp.hasDefault = (p.defaultExpr != nullptr);
        if (p.type) {
            fp.type = resolveTypeAst(modId, p.type.get(), true, true, true);
        } else if (expFn && i < expFn->fnParams.size()) {
            fp.type = expFn->fnParams[i].type;
        } else {
            fp.type = kNkTypeAny;
        }
        if (p.defaultExpr) keel::discard(resolveExpr(modId, outerCtx, p.defaultExpr.get(), fp.type));
        if (p.name.as_ref() != "_") {
            if (isShadowingTypeParam(p.name.as_ref())) {
                emitError(p.span, "nk:resolve:forbidden_type_shadow",
                          keel::format("Parameter '{}' cannot shadow active template parameter", p.name).as_ref());
            }
            NkLocalBinding lb;
            lb.name = p.name.clone(alloc);
            lb.kind = NkSymbolKind::Param;
            lb.baseType = fp.type;
            lb.flowType = fp.type;
            lb.isAssigned = true;
            lb.isRead = true; // formal parameter names never emit unused warning (§3.2.4)
            lb.fnDepth = sub.fnDepth;
            lb.span = p.span;
            sub.locals.push_back(keel::move(lb));
        }
        fps.push_back(keel::move(fp));
    }

    for (const auto &r : e->returnTypes)
        sub.expectedReturns.push_back(resolveTypeAst(modId, r.get(), false, false, true));
    sub.hasExplicitReturn = !sub.expectedReturns.empty();

    keel::Array<keel::String> outerNames;
    if (outerCtx) {
        for (const auto &ol : outerCtx->locals) {
            if (ol.name.as_ref() == "_") continue;
            outerNames.push_back(ol.name.clone(alloc));
            if (ol.fnDepth == outerCtx->fnDepth)
                sub.deadShadowCandidates.put(ol.name.clone(alloc), ol.span);
            NkLocalBinding cap;
            cap.symId = ol.symId;
            cap.name = ol.name.clone(alloc);
            cap.kind = ol.kind;
            cap.baseType = ol.baseType;
            cap.flowType = ol.flowType;
            cap.isAssigned = ol.isAssigned;
            cap.isRead = true; // never emit duplicate unused warning for captured outer local
            cap.isImmutableRecFn = ol.isImmutableRecFn;
            cap.scopeDepth = 0u;
            cap.fnDepth = ol.fnDepth;
            cap.span = ol.span;
            cap.constVal = nkCloneConstVal(ol.constVal, alloc);
            sub.locals.push_back(keel::move(cap));
        }
    }
    keel::HashMap<keel::String, keel::u8> emptyRec;
    prescanSplitBinding(modId, sub, e, outerNames, recGroupNames ? *recGroupNames : emptyRec);

    NkTypeId unusedTrail = kNkTypeVoid;
    bool diverges = false;
    keel::discard(resolveBlock(modId, sub, e->body, false, kNkTypeInvalid, unusedTrail, diverges));

    if (sub.hasExplicitReturn && !diverges && !inUninstantiatedGeneric) {
        bool hasNonVoid = false;
        for (NkTypeId r : sub.expectedReturns) if (r != kNkTypeVoid) hasNonVoid = true;
        if (hasNonVoid) {
            emitError(e->span, "nk:resolve:missing_return",
                      "Function must return a value on all control-flow paths");
        }
    }

    if (forceTaskWorker) {
        for (const auto &kv : sub.splitUsedExterns) {
            if (kv.value != 1u) continue;
            if (outerCtx) {
                if (const NkLocalBinding *ol = findLocal(*outerCtx, kv.key.as_ref())) {
                    if (ol->kind != NkSymbolKind::LocalFn && ol->baseType != kNkTypeInvalid
                        && !prog.types.isSendable(ol->baseType)) {
                        emitError(e->span, "nk:resolve:not_sendable",
                                  keel::format("Captured variable '{}' of type '{}' is not Sendable in task worker",
                                               kv.key, prog.types.format(ol->baseType)).as_ref());
                    }
                    continue;
                }
            }
            if (const NkSymbol *ts = findTopSymbol(modId, kv.key.as_ref())) {
                if ((ts->kind == NkSymbolKind::ScriptVar || ts->kind == NkSymbolKind::ModuleConst)
                    && ts->type != kNkTypeInvalid && !prog.types.isSendable(ts->type)) {
                    emitError(e->span, "nk:resolve:not_sendable",
                              keel::format("Captured variable '{}' of type '{}' is not Sendable in task worker",
                                           kv.key, prog.types.format(ts->type)).as_ref());
                }
            }
        }
    }

    if (outerCtx) {
        for (const auto &kv : sub.splitUsedExterns) {
            if (kv.value != 1u) continue;
            if (NkLocalBinding *ol = findLocal(*outerCtx, kv.key.as_ref())) {
                ol->isRead = true;
                if (ol->fnDepth < outerCtx->fnDepth)
                    outerCtx->splitUsedExterns.put(ol->name.clone(alloc), keel::u8{1});
            }
        }
    }

    keel::SmallArray<NkTypeId, 2> rts;
    if (!sub.expectedReturns.empty()) {
        for (NkTypeId r : sub.expectedReturns) rts.push_back(r);
    } else if (sub.returnArityKnown && sub.returnArity > 0u) {
        for (keel::u32 i = 0; i < sub.returnArity; ++i) rts.push_back(kNkTypeAny);
    }
    info.type = prog.types.makeFn(fps.as_ref(), rts.as_ref(), false);
    return info;
}

} // namespace numkit
