#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {

void NkResolverCtx::validateCAbiFnType(NkTypeId fnTy, const NkSpan &sp, keel::StringRef apiName)
{
    const NkSemType &ft = prog.types.get(fnTy);
    if (ft.kind != NkSemTypeKind::Fn || ft.isDynamicFn) {
        emitError(sp, "nk:resolve:invalid_ffi_sig",
                  keel::format("{} requires a concrete function signature 'fn(...) Ret'", apiName).as_ref());
        return;
    }
    if (ft.returnTypes.size() > 1u) {
        emitError(sp, "nk:resolve:invalid_ffi_sig",
                  keel::format("{} does not support multi-return C-ABI signatures", apiName).as_ref());
    }
    for (const auto &p : ft.fnParams) {
        if (!prog.types.isCAbiCompatible(p.type)) {
            emitError(sp, "nk:resolve:not_c_abi",
                      keel::format("Parameter type '{}' in {} is not C-ABI compatible",
                                   prog.types.format(p.type), apiName).as_ref());
        }
    }
    for (NkTypeId r : ft.returnTypes) {
        if (!prog.types.isCAbiCompatible(r)) {
            emitError(sp, "nk:resolve:not_c_abi",
                      keel::format("Return type '{}' in {} is not C-ABI compatible",
                                   prog.types.format(r), apiName).as_ref());
        }
    }
}

namespace {

struct PendingRefShapeUpdate
{
    keel::String varName;
    NkTypeId newFlowType = kNkTypeInvalid;
};

struct BoundSlot
{
    NkCallArg *arg = nullptr;
    keel::usize paramIdx = 0u;
    bool isBound = false;
};

} // namespace

NkResolvedExprInfo NkResolverCtx::bindAndResolveFnCall(NkModuleId modId, NkFnContext *fnCtx,
                                                       NkExpr *e, NkTypeId calleeFnTy,
                                                       NkModuleId declModId, NkSymbolId declSymId,
                                                       keel::u32 methodIdx, NkTypeId ownerStructTy,
                                                       bool takesSelf, bool hasTrailingBlock)
{
    NkResolvedExprInfo info;
    const NkSemType baseCtCopy = [&]() {
        const NkSemType &src = prog.types.get(calleeFnTy);
        NkSemType c;
        c.kind = src.kind;
        c.isDynamicFn = src.isDynamicFn;
        for (const auto &p : src.fnParams) {
            NkSemFnParam cp;
            cp.name = p.name.clone(alloc);
            cp.type = p.type;
            cp.hasDefault = p.hasDefault;
            c.fnParams.push_back(keel::move(cp));
        }
        for (NkTypeId r : src.returnTypes) c.returnTypes.push_back(r);
        return c;
    }();

    // Locate optional generic declaration for type/dim params and defaults.
    const NkStmt *declStmt = nullptr;
    const keel::Array<NkTypeParam> *fnTypeParams = nullptr;
    const keel::Array<NkTypeParam> *ownerTypeParams = nullptr;
    if (declModId != kNkInvalidId && declSymId != kNkInvalidId
        && declModId < prog.modules.size() && declSymId < prog.modules[declModId].symbols.size()) {
        const keel::u32 dIdx = prog.modules[declModId].symbols[declSymId].declStmtIdx;
        if (dIdx != kNkInvalidId && dIdx < prog.modules[declModId].parse.module.items.size()) {
            declStmt = prog.modules[declModId].parse.module.items[dIdx].get();
            if (declStmt) {
                if (methodIdx != kNkInvalidId && methodIdx < declStmt->structMethods.size()) {
                    ownerTypeParams = &declStmt->typeParams;
                    fnTypeParams = &declStmt->structMethods[methodIdx].typeParams;
                } else if (methodIdx == kNkInvalidId) {
                    fnTypeParams = &declStmt->typeParams;
                }
            }
        }
    }

    // Check task worker transitive .m calls.
    if (fnCtx && fnCtx->isInTaskWorker && declModId != kNkInvalidId && declSymId != kNkInvalidId) {
        bool callsM = false;
        if (methodIdx != kNkInvalidId && declStmt && methodIdx < declStmt->structMethods.size())
            callsM = doesFnLitCallMFile(declModId, declStmt->structMethods[methodIdx].fnLit.get());
        else
            callsM = doesFnCallMFile(declModId, declSymId);
        if (callsM) {
            emitError(e->span, "nk:resolve:mfile_in_task",
                      "Calling .m code inside 'task.spawn' or 'task.parMap' is forbidden in v1.0");
        }
    }

    const keel::usize ownerTpCount = ownerTypeParams ? ownerTypeParams->size() : 0u;
    const keel::usize fnTpCount = fnTypeParams ? fnTypeParams->size() : 0u;
    const keel::usize totalTpCount = ownerTpCount + fnTpCount;
    const bool isGeneric = (fnTpCount > 0u) || (ownerTpCount > 0u && methodIdx != kNkInvalidId);

    keel::HashMap<keel::u32, NkTypeId> tsub;
    keel::HashMap<keel::u32, NkShapeDim> dsub;
    if (ownerTypeParams && ownerStructTy != kNkTypeInvalid
        && prog.types.get(ownerStructTy).kind == NkSemTypeKind::Struct) {
        const auto &osi = prog.types.structInfo(prog.types.get(ownerStructTy).defIdx);
        for (keel::usize i = 0; i < osi.typeArgs.size(); ++i) {
            if (osi.typeArgs[i] != kNkTypeInvalid) tsub.put(keel::as<keel::u32>(i), osi.typeArgs[i]);
        }
        for (keel::usize i = 0; i < osi.dimArgs.size(); ++i) {
            if (i >= osi.typeArgs.size() || osi.typeArgs[i] == kNkTypeInvalid)
                dsub.put(keel::as<keel::u32>(i), osi.dimArgs[i]);
        }
    }

    // Bind explicit type args on callee (e.g. clamp<f64>(...) or obj.method<f32>(...)).
    if (fnTypeParams && e->lhs && !e->lhs->typeArgs.empty()) {
        for (keel::usize ti = 0; ti < fnTypeParams->size() && ti < e->lhs->typeArgs.size(); ++ti) {
            const auto &ta = e->lhs->typeArgs[ti];
            const keel::u32 pid = keel::as<keel::u32>(ownerTpCount + ti);
            if (ta.kind == NkTypeOrDimKind::Type)
                tsub.put(pid, resolveTypeAst(modId, ta.typeArg.get(), false, false, true));
            else if (ta.kind == NkTypeOrDimKind::IntDim)
                dsub.put(pid, {NkShapeDimKind::Fixed, keel::as<keel::i64>(ta.intDim), 0u});
            else
                dsub.put(pid, {NkShapeDimKind::Dynamic, -1, 0u});
        }
    }

    const keel::usize selfOff = takesSelf ? 1u : 0u;
    const keel::usize totalParams = baseCtCopy.fnParams.size();
    const keel::usize effParamCount = (hasTrailingBlock && totalParams > selfOff) ? (totalParams - 1u) : totalParams;
    const keel::usize userParamCount = (effParamCount >= selfOff) ? (effParamCount - selfOff) : 0u;

    // Validate trailing block requirement.
    if (hasTrailingBlock) {
        bool okTrail = baseCtCopy.isDynamicFn || baseCtCopy.kind == NkSemTypeKind::Any
            || baseCtCopy.kind == NkSemTypeKind::Invalid;
        if (baseCtCopy.kind == NkSemTypeKind::Fn && !baseCtCopy.isDynamicFn && !baseCtCopy.fnParams.empty()) {
            const NkSemType &lastP = prog.types.get(baseCtCopy.fnParams.back().type);
            if (lastP.kind == NkSemTypeKind::Ref && !lastP.isDynamicRef) {
                const NkSemType &inner = prog.types.get(lastP.elemType);
                if (inner.kind == NkSemTypeKind::Fn && !inner.isDynamicFn && inner.fnParams.empty())
                    okTrail = true;
            }
        }
        if (!okTrail) {
            emitError(e->span, "nk:resolve:trailing_block_not_ref_fn",
                      "Trailing block requires the last parameter to have type 'ref<fn()>'");
        }
    }

    keel::Array<bool> paramFilled;
    paramFilled.resize(userParamCount, false);
    keel::Array<BoundSlot> bindings;
    bool seenNamed = false;
    keel::usize posIdx = 0u;

    if (!e->argRows.empty()) {
        auto &row = e->argRows[0];
        if (row.meta.hasAmbiguousGeneric) keel::discard(resolveAmbiguousCallRow(modId, fnCtx, row));
        for (keel::usize ai = 0; ai < row.args.size(); ++ai) {
            NkCallArg &arg = row.args[ai];
            keel::usize slot = userParamCount;
            if (!arg.name.empty()) {
                seenNamed = true;
                if (baseCtCopy.kind == NkSemTypeKind::Fn && !baseCtCopy.isDynamicFn) {
                    for (keel::usize pi = 0; pi < userParamCount; ++pi) {
                        if (baseCtCopy.fnParams[selfOff + pi].name.as_ref() == arg.name.as_ref()) {
                            slot = pi;
                            break;
                        }
                    }
                    if (slot == userParamCount) {
                        emitError(arg.span, "nk:resolve:unknown_named_arg",
                                  keel::format("Unknown named argument '.{}'", arg.name).as_ref());
                    }
                }
            } else {
                if (seenNamed)
                    emitError(arg.span, "nk:resolve:pos_after_named",
                              "Positional argument cannot follow a named argument");
                slot = posIdx++;
                if (baseCtCopy.kind == NkSemTypeKind::Fn && !baseCtCopy.isDynamicFn
                    && slot >= userParamCount) {
                    emitError(arg.span, "nk:resolve:too_many_args",
                              keel::format("Too many arguments: expected at most {}, got {}",
                                           userParamCount, posIdx).as_ref());
                }
            }
            if (slot < userParamCount) {
                if (paramFilled[slot]) {
                    emitError(arg.span, "nk:resolve:duplicate_arg",
                              keel::format("Parameter '{}' specified more than once",
                                           baseCtCopy.fnParams[selfOff + slot].name).as_ref());
                }
                paramFilled[slot] = true;
            }
            BoundSlot bs;
            bs.arg = &arg;
            bs.paramIdx = slot;
            bs.isBound = (slot < userParamCount);
            bindings.push_back(bs);
        }
    }

    if (baseCtCopy.kind == NkSemTypeKind::Fn && !baseCtCopy.isDynamicFn) {
        for (keel::usize pi = 0; pi < userParamCount; ++pi) {
            if (!paramFilled[pi] && !baseCtCopy.fnParams[selfOff + pi].hasDefault) {
                emitError(e->span, "nk:resolve:missing_arg",
                          keel::format("Missing required argument for parameter '{}'",
                                       baseCtCopy.fnParams[selfOff + pi].name).as_ref());
            }
        }
    }

    // Resolve bound arguments, deduce generics, check borrows & broadcasts.
    keel::Array<NkBorrowPath> borrowPaths;
    keel::Array<PendingRefShapeUpdate> pendingShapes;
    bool anyUnpacked = false;
    bool sawListUnpack = false, sawMatUnpack = false;
    keel::SmallArray<NkShapeDim, 4> bcastDims;
    bool bcastDimsInit = false;

    if (takesSelf && e->lhs && e->lhs->kind == NkExprKind::FieldAccess && e->lhs->lhs
        && !baseCtCopy.fnParams.empty()) {
        const NkSemType &s0 = prog.types.get(baseCtCopy.fnParams[0].type);
        if (s0.kind == NkSemTypeKind::Ref) {
            NkBorrowPath rbp;
            if (extractBorrowPath(e->lhs->lhs.get(), fnCtx, rbp)) {
                rbp.isMutable = true;
                if (fnCtx && rbp.rootName.as_ref() == "self" && fnCtx->isMethodByValueSelf) {
                    fnCtx->selfMutatedUnreturned = true;
                    fnCtx->selfMutSpan = e->span;
                }
                if (fnCtx) {
                    if (NkLocalBinding *lb = findLocal(*fnCtx, rbp.rootName.as_ref())) {
                        if (lb->kind == NkSymbolKind::ForVar) {
                            lb->hasPendingValueMut = true;
                            lb->readSincePendingMut = false;
                        }
                    }
                    invalidateNarrowedFieldsForRoot(*fnCtx, rbp.rootName.as_ref());
                }
                borrowPaths.push_back(keel::move(rbp));
            }
        }
    }

    for (keel::usize bi = 0; bi < bindings.size(); ++bi) {
        NkCallArg *arg = bindings[bi].arg;
        const bool isBound = bindings[bi].isBound;
        const NkTypeId rawParamTy = isBound ? baseCtCopy.fnParams[selfOff + bindings[bi].paramIdx].type
                                            : kNkTypeInvalid;
        const NkTypeId expTy = (rawParamTy != kNkTypeInvalid) ? substituteType(rawParamTy, tsub, dsub)
                                                              : kNkTypeInvalid;
        const bool expIsRef = (prog.types.get(expTy).kind == NkSemTypeKind::Ref);
        const NkResolvedExprInfo ainf = resolveExpr(modId, fnCtx, arg->value.get(),
                                                    expIsRef ? kNkTypeInvalid : expTy);

        if (isBound && rawParamTy != kNkTypeInvalid) {
            // Check unannotated mat &M passed to ref<mat<E, ...>> (§3.2.1 / §5.1).
            bool allowUnannMatRef = false;
            if (expIsRef && arg->value && arg->value->kind == NkExprKind::Unary
                && arg->value->unaryOp == NkUnaryOp::Borrow && arg->value->lhs
                && arg->value->lhs->kind == NkExprKind::Ident && fnCtx) {
                const NkSemType &refTarget = prog.types.get(prog.types.get(expTy).elemType);
                if (refTarget.kind == NkSemTypeKind::Mat && !prog.types.get(expTy).isDynamicRef) {
                    if (const NkLocalBinding *lb = findLocal(*fnCtx, arg->value->lhs->strVal.as_ref())) {
                        const NkSemType &bt = prog.types.get(lb->baseType);
                        if (!lb->hasExplicitTypeAnn && bt.kind == NkSemTypeKind::Mat
                            && (refTarget.elemType == kNkTypeAny || bt.elemType == refTarget.elemType)) {
                            allowUnannMatRef = true;
                            PendingRefShapeUpdate upd;
                            upd.varName = lb->name.clone(alloc);
                            upd.newFlowType = prog.types.get(expTy).elemType;
                            pendingShapes.push_back(keel::move(upd));
                        }
                    }
                }
            }
            if (isGeneric) {
                if (!allowUnannMatRef)
                    keel::discard(unifyType(rawParamTy, ainf.type, tsub, dsub, &ainf.constVal));
            } else if (!allowUnannMatRef && !baseCtCopy.isDynamicFn && !e->isBroadcast) {
                if (!nkCanImplicitlyConvert(prog.types, ainf.type, expTy, &ainf.constVal)) {
                    const NkSemType &at = prog.types.get(ainf.type);
                    const NkSemType &pt = prog.types.get(expTy);
                    const bool isScalarVsMat = (at.kind == NkSemTypeKind::Mat || at.kind == NkSemTypeKind::List)
                        && pt.kind != NkSemTypeKind::Mat && pt.kind != NkSemTypeKind::List
                        && pt.kind != NkSemTypeKind::Any && pt.kind != NkSemTypeKind::Ref
                        && nkCanImplicitlyConvert(prog.types, at.elemType, expTy, nullptr);
                    if (isScalarVsMat) {
                        emitError(e->span, "nk:resolve:missing_broadcast_dot",
                                  "Function expects a single element; use 'f.(vec)' for elementwise broadcast");
                    } else {
                        emitError(arg->span, "nk:resolve:type_mismatch",
                                  keel::format("Cannot pass '{}' for parameter '{}' of type '{}'",
                                               prog.types.format(ainf.type),
                                               baseCtCopy.fnParams[selfOff + bindings[bi].paramIdx].name,
                                               prog.types.format(expTy)).as_ref());
                    }
                }
            }
        }

        const NkSemType &at = prog.types.get(ainf.type);
        if (e->isBroadcast && (at.kind == NkSemTypeKind::Mat || at.kind == NkSemTypeKind::List
                               || at.kind == NkSemTypeKind::Range)) {
            const NkTypeId pCheck = (expTy != kNkTypeInvalid) ? expTy : kNkTypeAny;
            const bool elemFits = (pCheck == kNkTypeAny
                || nkCanImplicitlyConvert(prog.types, at.elemType, pCheck, nullptr));
            const bool wholeFits = (pCheck != kNkTypeAny
                && nkCanImplicitlyConvert(prog.types, ainf.type, pCheck, nullptr));
            if (elemFits && (!wholeFits || at.elemType == pCheck)) {
                anyUnpacked = true;
                info.unpackedArgMask |= (1ULL << (bi < 63u ? bi : 63u));
                if (at.kind == NkSemTypeKind::List) {
                    sawListUnpack = true;
                } else {
                    sawMatUnpack = true;
                    if (!bcastDimsInit) {
                        bcastDimsInit = true;
                        nkCopyDims(bcastDims, at.dims.as_ref());
                    } else {
                        keel::SmallArray<NkShapeDim, 4> nextDims;
                        bool outerWarn = false;
                        if (!nkBroadcastDimsND(bcastDims.as_ref(), at.dims.as_ref(), nextDims, outerWarn)) {
                            emitError(e->span, "nk:resolve:shape_mismatch",
                                      "Incompatible matrix dimensions in broadcast call");
                        }
                        if (outerWarn) {
                            emitWarn(e->span, "nk:resolve:outer_product_warn",
                                     "Implicit outer-product broadcast (1xN with Mx1); verify transpose \".'\" or use outer()");
                        }
                        bcastDims = keel::move(nextDims);
                    }
                }
            }
        } else if (!e->isBroadcast && !isGeneric && isBound && expTy != kNkTypeInvalid
                   && expTy != kNkTypeAny
                   && (at.kind == NkSemTypeKind::Mat || at.kind == NkSemTypeKind::List)
                   && prog.types.get(expTy).kind != NkSemTypeKind::Mat
                   && prog.types.get(expTy).kind != NkSemTypeKind::List
                   && prog.types.get(expTy).kind != NkSemTypeKind::Any
                   && prog.types.get(expTy).kind != NkSemTypeKind::Ref
                   && nkCanImplicitlyConvert(prog.types, at.elemType, expTy, nullptr)) {
            emitError(e->span, "nk:resolve:missing_broadcast_dot",
                      "Function expects a single element; use 'f.(vec)' for elementwise broadcast");
        }

        if (arg->value && arg->value->kind == NkExprKind::Unary
            && arg->value->unaryOp == NkUnaryOp::Borrow) {
            NkBorrowPath bp;
            if (extractBorrowPath(arg->value->lhs.get(), fnCtx, bp)) {
                bp.isMutable = true;
                if (fnCtx) invalidateNarrowedFieldsForRoot(*fnCtx, bp.rootName.as_ref());
                borrowPaths.push_back(keel::move(bp));
            }
        } else {
            NkBorrowPath bp;
            if (extractBorrowPath(arg->value.get(), fnCtx, bp)) {
                bp.isMutable = false;
                borrowPaths.push_back(keel::move(bp));
            }
        }
    }

    if (e->isBroadcast && !anyUnpacked) {
        emitError(e->span, "nk:resolve:unnecessary_broadcast_dot",
                  "Broadcast call 'f.(...)' has no unpacked collection argument; remove the '.'");
    }
    if (sawListUnpack && sawMatUnpack) {
        emitError(e->span, "nk:resolve:mixed_broadcast_axes",
                  "Cannot mix 'list' and 'mat' unpacked axes in a single '.(' call; use mat.row/mat.col");
    }
    if (borrowPaths.size() >= 2u) checkDisjointBorrows(borrowPaths, e->span);

    // Apply flow-sensitive shape invalidation for unannotated &M passed to ref<mat<T, ...>>.
    if (fnCtx) {
        for (const auto &u : pendingShapes) {
            if (NkLocalBinding *lb = findLocal(*fnCtx, u.varName.as_ref()))
                lb->flowType = u.newFlowType;
        }
        if (methodIdx == kNkInvalidId && declModId == kNkInvalidId)
            invalidateNarrowedFieldsForRoot(*fnCtx, {}, {}, true);
    }

    // Apply default generic type/dim params and record monomorphization.
    NkTypeId concFnTy = calleeFnTy;
    if (isGeneric && totalTpCount > 0u) {
        for (keel::usize i = 0; i < totalTpCount; ++i) {
            const keel::u32 pid = keel::as<keel::u32>(i);
            if (tsub.contains(pid) || dsub.contains(pid)) continue;
            const NkTypeParam *tp = (i < ownerTpCount && ownerTypeParams)
                ? &(*ownerTypeParams)[i]
                : ((fnTypeParams && i >= ownerTpCount) ? &(*fnTypeParams)[i - ownerTpCount] : nullptr);
            if (tp && tp->hasDefault) {
                if (tp->defaultVal.kind == NkTypeOrDimKind::Type)
                    tsub.put(pid, resolveTypeAst(declModId, tp->defaultVal.typeArg.get(), false, false, false));
                else if (tp->defaultVal.kind == NkTypeOrDimKind::IntDim)
                    dsub.put(pid, {NkShapeDimKind::Fixed, keel::as<keel::i64>(tp->defaultVal.intDim), 0u});
                else
                    dsub.put(pid, {NkShapeDimKind::Dynamic, -1, 0u});
            }
        }
        concFnTy = substituteType(calleeFnTy, tsub, dsub);
        keel::Array<NkTypeId> targs;
        keel::Array<NkShapeDim> dargs;
        for (keel::usize i = 0; i < totalTpCount; ++i) {
            const keel::u32 pid = keel::as<keel::u32>(i);
            if (const NkTypeId *bt = tsub.get(pid)) {
                targs.push_back(*bt);
                dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
            } else if (const NkShapeDim *bd = dsub.get(pid)) {
                targs.push_back(kNkTypeInvalid);
                dargs.push_back(*bd);
            } else {
                targs.push_back(kNkTypeInvalid);
                dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
            }
        }
        if (declModId != kNkInvalidId && declSymId != kNkInvalidId) {
            if (methodIdx != kNkInvalidId) {
                info.monomorphId = recordMethodMonomorph(declModId, declSymId, methodIdx, ownerStructTy,
                                                         targs.as_ref(), dargs.as_ref(), concFnTy);
            } else {
                info.monomorphId = recordMonomorph(declModId, declSymId, targs.as_ref(), dargs.as_ref(), concFnTy);
            }
        }
    }

    const NkSemType &cft = prog.types.get(concFnTy);
    const NkTypeId baseRet = (cft.kind == NkSemTypeKind::Fn && !cft.isDynamicFn)
        ? (cft.returnTypes.empty() ? kNkTypeVoid : cft.returnTypes[0])
        : kNkTypeAny;
    if (e->isBroadcast && anyUnpacked) {
        if (cft.kind == NkSemTypeKind::Fn && !cft.isDynamicFn && !cft.returnTypes.empty()) {
            for (NkTypeId r : cft.returnTypes) {
                info.multiTypes.push_back(sawListUnpack ? prog.types.makeList(r)
                                                        : prog.types.makeMat(r, bcastDims.as_ref()));
            }
            info.type = info.multiTypes[0];
        } else {
            info.type = sawListUnpack ? prog.types.makeList(baseRet)
                                      : prog.types.makeMat(baseRet, bcastDims.as_ref());
        }
    } else {
        info.type = baseRet;
        if (cft.kind == NkSemTypeKind::Fn && !cft.isDynamicFn) {
            for (NkTypeId r : cft.returnTypes) info.multiTypes.push_back(r);
        }
    }
    if (declSymId != kNkInvalidId) info.resolvedSym = declSymId;
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveStructCtor(NkModuleId modId, NkFnContext *fnCtx,
                                                    NkExpr *e, NkTypeId structType)
{
    NkResolvedExprInfo info;
    const keel::u32 baseDefIdx = prog.types.get(structType).defIdx;
    const bool isTmpl = prog.types.structInfo(baseDefIdx).isGenericTemplate;
    const NkModuleId defModId = prog.types.structInfo(baseDefIdx).moduleId;
    const NkSymbolId tmplSym = prog.types.structInfo(baseDefIdx).templateSymId;
    NkTypeId targetStructTy = structType;
    if (isTmpl && e->lhs && !e->lhs->typeArgs.empty()) {
        targetStructTy = instantiateStruct(defModId, tmplSym, e->lhs->typeArgs.as_ref(), modId, e->span, true);
    }

    if (!e->argRows.empty() && e->argRows[0].meta.hasAmbiguousGeneric)
        keel::discard(resolveAmbiguousCallRow(modId, fnCtx, e->argRows[0]));

    // Deduce generic struct args from constructor arguments when omitted (e.g. Pair(1, 2.0)).
    if (isTmpl && (!e->lhs || e->lhs->typeArgs.empty()) && !e->argRows.empty()) {
        const NkSemStructInfo &tsi = prog.types.structInfo(baseDefIdx);
        keel::HashMap<keel::u32, NkTypeId> tsub;
        keel::HashMap<keel::u32, NkShapeDim> dsub;
        bool seenN = false;
        keel::usize pIdx = 0u;
        for (const auto &arg : e->argRows[0].args) {
            keel::usize fIdx = tsi.fields.size();
            if (!arg.name.empty()) {
                seenN = true;
                for (keel::usize fi = 0; fi < tsi.fields.size(); ++fi)
                    if (tsi.fields[fi].name.as_ref() == arg.name.as_ref()) { fIdx = fi; break; }
            } else {
                if (!seenN) fIdx = pIdx++;
            }
            if (fIdx < tsi.fields.size()) {
                const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, arg.value.get());
                keel::discard(unifyType(tsi.fields[fIdx].type, ai.type, tsub, dsub, &ai.constVal));
            }
        }
        const NkStmt *decl = (defModId < prog.modules.size()
                              && tsi.defStmtIdx < prog.modules[defModId].parse.module.items.size())
            ? prog.modules[defModId].parse.module.items[tsi.defStmtIdx].get() : nullptr;
        if (decl && !decl->typeParams.empty()) {
            keel::Array<NkTypeId> targs;
            keel::Array<NkShapeDim> dargs;
            for (keel::usize i = 0; i < decl->typeParams.size(); ++i) {
                const keel::u32 pid = keel::as<keel::u32>(i);
                if (const NkTypeId *bt = tsub.get(pid)) {
                    targs.push_back(*bt);
                    dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
                } else if (const NkShapeDim *bd = dsub.get(pid)) {
                    targs.push_back(kNkTypeInvalid);
                    dargs.push_back(*bd);
                } else if (decl->typeParams[i].hasDefault) {
                    const auto &dv = decl->typeParams[i].defaultVal;
                    if (dv.kind == NkTypeOrDimKind::Type) {
                        targs.push_back(resolveTypeAst(defModId, dv.typeArg.get(), false, false, false));
                        dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
                    } else if (dv.kind == NkTypeOrDimKind::IntDim) {
                        targs.push_back(kNkTypeInvalid);
                        dargs.push_back({NkShapeDimKind::Fixed, keel::as<keel::i64>(dv.intDim), 0u});
                    } else {
                        targs.push_back(kNkTypeInvalid);
                        dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
                    }
                } else {
                    targs.push_back(kNkTypeAny);
                    dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
                }
            }
            targetStructTy = instantiateStructResolved(defModId, baseDefIdx, targs.as_ref(), dargs.as_ref());
        }
    }

    info.type = targetStructTy;
    const auto &si = prog.types.structInfo(prog.types.get(targetStructTy).defIdx);
    keel::Array<bool> filled;
    filled.resize(si.fields.size(), false);
    bool seenNamed = false;
    keel::usize posIdx = 0u;
    if (!e->argRows.empty()) {
        auto &row = e->argRows[0];
        for (auto &arg : row.args) {
            keel::usize fieldIdx = si.fields.size();
            if (!arg.name.empty()) {
                seenNamed = true;
                for (keel::usize fi = 0; fi < si.fields.size(); ++fi) {
                    if (si.fields[fi].name.as_ref() == arg.name.as_ref()) { fieldIdx = fi; break; }
                }
                if (fieldIdx == si.fields.size()) {
                    emitError(arg.span, "nk:resolve:unknown_field",
                              keel::format("Struct '{}' has no field '{}'", si.name, arg.name).as_ref());
                    keel::discard(resolveExpr(modId, fnCtx, arg.value.get()));
                    continue;
                }
            } else {
                if (seenNamed)
                    emitError(arg.span, "nk:resolve:pos_after_named", "Positional argument cannot follow a named argument");
                fieldIdx = posIdx++;
                if (fieldIdx >= si.fields.size()) {
                    emitError(arg.span, "nk:resolve:too_many_args",
                              keel::format("Too many arguments to constructor '{}'", si.name).as_ref());
                    keel::discard(resolveExpr(modId, fnCtx, arg.value.get()));
                    continue;
                }
            }
            if (filled[fieldIdx])
                emitError(arg.span, "nk:resolve:duplicate_field",
                          keel::format("Field '{}' specified more than once", si.fields[fieldIdx].name).as_ref());
            filled[fieldIdx] = true;
            const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, arg.value.get(), si.fields[fieldIdx].type);
            if (!nkCanImplicitlyConvert(prog.types, ai.type, si.fields[fieldIdx].type, &ai.constVal)) {
                emitError(arg.span, "nk:resolve:type_mismatch",
                          keel::format("Cannot initialize field '{}' of type '{}' with '{}'",
                                       si.fields[fieldIdx].name, prog.types.format(si.fields[fieldIdx].type),
                                       prog.types.format(ai.type)).as_ref());
            }
        }
    }
    for (keel::usize fi = 0; fi < si.fields.size(); ++fi) {
        if (!filled[fi] && !si.fields[fi].hasDefault) {
            emitError(e->span, "nk:resolve:missing_field",
                      keel::format("Missing required field '{}' in constructor '{}'",
                                   si.fields[fi].name, si.name).as_ref());
        }
    }
    return info;
}

} // namespace numkit
