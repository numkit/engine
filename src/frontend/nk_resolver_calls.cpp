#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {
namespace {

bool isMatOrDictTargetName(NkResolverCtx &ctx, NkModuleId modId, const NkExpr *callee,
                           bool &outIsDict, NkTypeId &outType)
{
    outIsDict = false;
    outType = kNkTypeInvalid;
    if (!callee || callee->kind != NkExprKind::Ident) return false;
    const keel::StringRef nm = callee->strVal.as_ref();
    if (nm == "mat") {
        outIsDict = false;
        outType = ctx.prog.types.makeMat(kNkTypeAny, {});
        return true;
    }
    if (nm == "dict") {
        outIsDict = true;
        outType = ctx.prog.types.makeDict(kNkTypeAny, kNkTypeAny);
        return true;
    }
    if (const NkSymbol *sym = ctx.findTopSymbol(modId, nm)) {
        if (sym->kind == NkSymbolKind::TypeAlias) {
            const NkSemType &t = ctx.prog.types.get(sym->type);
            if (t.kind == NkSemTypeKind::Mat) { outIsDict = false; outType = sym->type; return true; }
            if (t.kind == NkSemTypeKind::Dict) { outIsDict = true; outType = sym->type; return true; }
        }
    }
    return false;
}

} // namespace


NkResolvedExprInfo NkResolverCtx::resolveMatOrDictCtor(NkModuleId modId, NkFnContext *fnCtx,
                                                       NkExpr *e, bool isDict, NkTypeId targetType)
{
    NkResolvedExprInfo info;
    NkTypeId elemHint = kNkTypeInvalid, valHint = kNkTypeInvalid;
    const NkSemType &tt = prog.types.get(targetType);
    if (!e->lhs->typeArgs.empty()) {
        elemHint = (e->lhs->typeArgs[0].kind == NkTypeOrDimKind::Type)
            ? resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true)
            : kNkTypeAny;
        if (isDict) {
            valHint = (e->lhs->typeArgs.size() >= 2u && e->lhs->typeArgs[1].kind == NkTypeOrDimKind::Type)
                ? resolveTypeAst(modId, e->lhs->typeArgs[1].typeArg.get(), false, false, true)
                : kNkTypeAny;
        }
    } else if (tt.kind == NkSemTypeKind::Mat) {
        elemHint = tt.elemType;
    } else if (tt.kind == NkSemTypeKind::Dict) {
        elemHint = tt.elemType;
        valHint = tt.valType;
    }

    if (e->argRows.empty()) {
        if (isDict) {
            const NkTypeId k = (elemHint != kNkTypeInvalid) ? elemHint : kNkTypeAny;
            const NkTypeId v = (valHint != kNkTypeInvalid) ? valHint : kNkTypeAny;
            info.type = prog.types.makeDict(k, v);
        } else {
            const NkTypeId el = (elemHint != kNkTypeInvalid) ? elemHint : kNkTypeAny;
            NkShapeDim d[2] = {{NkShapeDimKind::Fixed, 0, 0u}, {NkShapeDimKind::Fixed, 0, 0u}};
            info.type = prog.types.makeMat(el, d);
        }
        return info;
    }

    // Reject mat<i32>(M) on a matrix M (§2.5.1)
    if (!isDict && e->argRows.size() == 1u && e->argRows[0].args.size() == 1u && !e->lhs->typeArgs.empty()) {
        const NkResolvedExprInfo a0 = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get());
        if (prog.types.get(a0.type).kind == NkSemTypeKind::Mat && prog.types.isNumeric(elemHint)) {
            emitError(e->span, "nk:resolve:mat_cast_constructor",
                      keel::format("'mat<{}>(M)' is not an elementwise cast; write '{}(M)'",
                                   prog.types.format(elemHint), prog.types.format(elemHint)).as_ref());
        }
    }

    keel::i64 expectedCols = -1;
    NkTypeId inferredEl = kNkTypeInvalid;
    NkTypeId inferredVal = kNkTypeInvalid;
    bool allDefaultIntOrI64 = true;
    for (auto &row : e->argRows) {
        if (row.meta.hasAmbiguousGeneric) keel::discard(resolveAmbiguousCallRow(modId, fnCtx, row));
        const keel::i64 rc = keel::as<keel::i64>(row.args.size());
        if (isDict && rc != 2) {
            emitError(e->span, "nk:resolve:dict_pair_arity", "Each row in 'dict(...)' must contain exactly 2 entries: key, value");
        }
        if (expectedCols < 0) expectedCols = rc;
        else if (rc != expectedCols)
            emitError(e->span, "nk:resolve:table_row_mismatch", "All rows in table constructor must have the same number of columns");
        for (keel::usize ci = 0; ci < row.args.size(); ++ci) {
            const NkTypeId hint = (isDict && ci == 1u) ? valHint : elemHint;
            const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, row.args[ci].value.get(), hint);
            if (isDict && ci == 0u) {
                if (ai.type != kNkTypeAny && !prog.types.isHashableKey(ai.type) && ai.type != kNkTypeInvalid) {
                    emitError(row.args[ci].span, "nk:resolve:unhashable_key",
                              keel::format("Type '{}' cannot be used as a dict key", prog.types.format(ai.type)).as_ref());
                }
                inferredEl = (inferredEl == kNkTypeInvalid) ? ai.type : nkJoinTypes(prog.types, inferredEl, ai.type);
            } else if (isDict && ci == 1u) {
                inferredVal = (inferredVal == kNkTypeInvalid) ? ai.type : nkJoinTypes(prog.types, inferredVal, ai.type);
            } else {
                if (ai.type != kNkTypeI64 && !ai.constVal.isAdaptableInt) allDefaultIntOrI64 = false;
                inferredEl = (inferredEl == kNkTypeInvalid) ? ai.type : nkJoinTypes(prog.types, inferredEl, ai.type);
            }
        }
    }
    if (isDict) {
        const NkTypeId k = (elemHint != kNkTypeInvalid && elemHint != kNkTypeAny) ? elemHint
            : (inferredEl != kNkTypeInvalid ? inferredEl : kNkTypeAny);
        const NkTypeId v = (valHint != kNkTypeInvalid && valHint != kNkTypeAny) ? valHint
            : (inferredVal != kNkTypeInvalid ? inferredVal : kNkTypeAny);
        info.type = prog.types.makeDict(k, v);
    } else {
        if (tt.kind == NkSemTypeKind::Mat && tt.dims.size() > 2u) {
            emitError(e->span, "nk:resolve:mat_table_nd",
                      "Table constructor 'mat(...)' only supports 2D shapes; use zeros/reshape/stack for N-D");
        }
        const NkTypeId el = (elemHint != kNkTypeInvalid && elemHint != kNkTypeAny) ? elemHint
            : (allDefaultIntOrI64 ? kNkTypeF64 : (inferredEl != kNkTypeInvalid ? inferredEl : kNkTypeAny));
        const keel::i64 rows = keel::as<keel::i64>(e->argRows.size());
        NkShapeDim d[2] = {{NkShapeDimKind::Fixed, rows, 0u}, {NkShapeDimKind::Fixed, keel::max<keel::i64>(0, expectedCols), 0u}};
        if (tt.kind == NkSemTypeKind::Mat && tt.dims.size() == 2u) {
            if (tt.dims[0].kind == NkShapeDimKind::Fixed && tt.dims[0].fixedVal != rows)
                emitError(e->span, "nk:resolve:shape_mismatch", "Table constructor row count does not match fixed axis");
            if (tt.dims[1].kind == NkShapeDimKind::Fixed && tt.dims[1].fixedVal != expectedCols)
                emitError(e->span, "nk:resolve:shape_mismatch", "Table constructor column count does not match fixed axis");
        }
        info.type = prog.types.makeMat(el, d);
    }
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveMFileCall(NkModuleId modId, NkFnContext *fnCtx,
                                                   NkExpr *e, NkModuleId mModId,
                                                   keel::StringRef /*fnName*/)
{
    NkResolvedExprInfo info;
    if (fnCtx && fnCtx->isInTaskWorker) {
        emitError(e->span, "nk:resolve:mfile_in_task",
                  "Calling .m code inside 'task.spawn' or 'task.parMap' is forbidden in v1.0");
    }
    const NkMFileSig &sig = prog.modules[mModId].mfileSig;
    if (!e->argRows.empty()) {
        auto &row = e->argRows[0];
        if (row.meta.hasAmbiguousGeneric) keel::discard(resolveAmbiguousCallRow(modId, fnCtx, row));
        for (const auto &arg : row.args) {
            const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, arg.value.get());
            if (!arg.name.empty() && !sig.hasVarargin) {
                bool known = false;
                for (const auto &pn : sig.paramNames) if (pn.as_ref() == arg.name.as_ref()) known = true;
                for (const auto &af : sig.argBlockFields) if (af.as_ref() == arg.name.as_ref()) known = true;
                if (!known) {
                    emitError(arg.span, "nk:resolve:unknown_named_arg",
                              keel::format("Unknown named argument '.{}' for .m function '{}'",
                                           arg.name, sig.primaryName).as_ref());
                }
            }
            keel::discard(ai);
        }
    }
    info.type = kNkTypeAny;
    const keel::i32 nout = keel::max<keel::i32>(1, sig.maxOutputs);
    for (keel::i32 i = 0; i < nout; ++i) info.multiTypes.push_back(kNkTypeAny);
    return info;
}


NkResolvedExprInfo NkResolverCtx::resolveCall(NkModuleId modId, NkFnContext *fnCtx,
                                              NkExpr *e, NkTypeId expectedType,
                                              bool hasTrailingBlock)
{
    NkResolvedExprInfo info;
    if (!e->lhs) return info;

    // Detect misplaced unshadowed use(...) outside top-level UseStmt (§9.1.1)
    if (e->lhs->kind == NkExprKind::Ident && e->lhs->strVal.as_ref() == "use"
        && (!fnCtx || !findLocal(*fnCtx, "use")) && !findTopSymbol(modId, "use")) {
        emitError(e->span, "nk:resolve:misplaced_use",
                  "'use(\"...\")' is only allowed at module top level: write '[pub] name = use(\"...\");'");
        info.type = kNkTypeInvalid;
        return info;
    }
    // Detect ifelse(...) (§10.3)
    if (e->lhs->kind == NkExprKind::Ident && e->lhs->strVal.as_ref() == "ifelse"
        && (!fnCtx || !findLocal(*fnCtx, "ifelse")) && !findTopSymbol(modId, "ifelse")) {
        emitError(e->span, "nk:resolve:ifelse_builtin",
                  "Use 'if cond { a } else { b }' for bool or 'where(mask, a, b)' for mat<bool>");
        info.type = kNkTypeInvalid;
        return info;
    }

    // Table `;` validation (§10.3)
    bool isDictTbl = false;
    NkTypeId tblType = kNkTypeInvalid;
    const bool isMatOrDict = isMatOrDictTargetName(*this, modId, e->lhs.get(), isDictTbl, tblType);
    if (e->hasTableSemicolon && !isMatOrDict) {
        emitError(e->span, "nk:resolve:table_semicolon",
                  "Semicolon ';' inside '(...)' is only valid in 'mat' and 'dict' constructors (check for unclosed ')')");
    }
    if (isMatOrDict) {
        const NkTypeId tgt = (expectedType != kNkTypeInvalid && expectedType != kNkTypeAny)
            ? expectedType : tblType;
        return resolveMatOrDictCtor(modId, fnCtx, e, isDictTbl, tgt);
    }

    // Scalar casts (f32(x), i64(M), str(x), i64([id1, id2]), list(...), box(...))
    if (e->lhs->kind == NkExprKind::Ident && (!fnCtx || !findLocal(*fnCtx, e->lhs->strVal.as_ref()))) {
        const keel::StringRef nm = e->lhs->strVal.as_ref();
        NkTypeId scTy = lookupNkBuiltinScalarType(nm);
        if (scTy == kNkTypeInvalid) {
            if (const NkSymbol *ts = findTopSymbol(modId, nm);
                ts && ts->kind == NkSymbolKind::TypeAlias && prog.types.isNumeric(ts->type)) {
                scTy = ts->type;
            }
        }
        if (scTy != kNkTypeInvalid) {
            if (!e->argRows.empty() && !e->argRows[0].args.empty()) {
                NkExpr *a0 = e->argRows[0].args[0].value.get();
                // Direct explicit elementwise cast T([e1, e2; ...]) without intermediate mat<f64> (§2.5.1).
                if (e->argRows.size() == 1u && e->argRows[0].args.size() == 1u
                    && a0 && a0->kind == NkExprKind::MatLit && prog.types.isNumeric(scTy)) {
                    const keel::i64 rows = keel::as<keel::i64>(a0->matRows.size());
                    keel::i64 cols = -1;
                    for (auto &mr : a0->matRows) {
                        if (mr.meta.hasAmbiguousGeneric)
                            keel::discard(resolveAmbiguousExprList(modId, fnCtx, mr.elems, mr.meta));
                        if (cols < 0) cols = keel::as<keel::i64>(mr.elems.size());
                        for (auto &el : mr.elems) {
                            const NkResolvedExprInfo ei = resolveExpr(modId, fnCtx, el.get(), kNkTypeInvalid);
                            const NkSemType &et = prog.types.get(ei.type);
                            const NkTypeId bEl = (et.kind == NkSemTypeKind::Mat) ? et.elemType : ei.type;
                            if (bEl != kNkTypeAny && bEl != kNkTypeInvalid
                                && !prog.types.isNumeric(bEl) && bEl != kNkTypeBool
                                && prog.types.get(bEl).kind != NkSemTypeKind::Enum) {
                                emitError(el->span, "nk:resolve:type_mismatch",
                                          keel::format("Cannot cast element of type '{}' to '{}'",
                                                       prog.types.format(ei.type), prog.types.format(scTy)).as_ref());
                            }
                        }
                    }
                    NkShapeDim d[2] = {
                        {NkShapeDimKind::Fixed, rows, 0u},
                        {NkShapeDimKind::Fixed, keel::max<keel::i64>(0, cols), 0u},
                    };
                    const NkTypeId outTy = prog.types.makeMat(scTy, d);
                    NkResolvedExprInfo mlInfo; mlInfo.type = outTy;
                    recordExpr(prog.modules[modId], a0, mlInfo);
                    info.type = outTy;
                    return info;
                }
                const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, a0);
                if (nm == "str" && ai.type != kNkTypeAny && ai.type != kNkTypeInvalid && !prog.types.isScalar(ai.type)) {
                    emitError(e->span, "nk:resolve:str_non_scalar",
                              "str(x) accepts only scalars; use str.(M) for matrices or fmt(\"{}\", x)");
                }
                if (prog.types.get(ai.type).kind == NkSemTypeKind::Mat && prog.types.isNumeric(scTy)) {
                    info.type = prog.types.makeMat(scTy, prog.types.get(ai.type).dims.as_ref());
                    return info;
                }
            }
            info.type = scTy;
            return info;
        }
        if (nm == "list") {
            NkTypeId elemHint = (e->lhs->typeArgs.empty()) ? kNkTypeInvalid
                : resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
            if (elemHint == kNkTypeInvalid && prog.types.get(expectedType).kind == NkSemTypeKind::List)
                elemHint = prog.types.get(expectedType).elemType;
            NkTypeId inf = kNkTypeInvalid;
            if (!e->argRows.empty()) {
                for (auto &arg : e->argRows[0].args) {
                    const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, arg.value.get(), elemHint);
                    inf = (inf == kNkTypeInvalid) ? ai.type : nkJoinTypes(prog.types, inf, ai.type);
                }
            }
            const NkTypeId finalEl = (elemHint != kNkTypeInvalid && elemHint != kNkTypeAny) ? elemHint
                : (inf != kNkTypeInvalid ? inf : kNkTypeAny);
            info.type = prog.types.makeList(finalEl);
            return info;
        }
        if (nm == "box") {
            NkTypeId el = (!e->lhs->typeArgs.empty())
                ? resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true)
                : kNkTypeInvalid;
            if (!e->argRows.empty() && !e->argRows[0].args.empty()) {
                const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), el);
                if (el == kNkTypeInvalid) el = ai.type;
            }
            info.type = prog.types.makeBox(el != kNkTypeInvalid ? el : kNkTypeAny);
            return info;
        }
        // Struct constructor or direct Prelude builtin
        if (NkSymbol *sym = findTopSymbol(modId, nm)) {
            sym->isUsed = true;
            if (sym->kind == NkSymbolKind::StructType) return resolveStructCtor(modId, fnCtx, e, sym->type);
            if (sym->kind == NkSymbolKind::TypeAlias) {
                const NkSemType &at = prog.types.get(sym->type);
                if (at.kind == NkSemTypeKind::Struct) return resolveStructCtor(modId, fnCtx, e, sym->type);
                if (prog.types.isScalar(sym->type)) {
                    if (!e->argRows.empty() && !e->argRows[0].args.empty())
                        keel::discard(resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get()));
                    info.type = sym->type;
                    return info;
                }
            }
            if (sym->kind == NkSymbolKind::ModuleImport && sym->targetModuleId != kNkInvalidId) {
                const auto &dep = prog.modules[sym->targetModuleId];
                if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass)
                    return resolveMFileCall(modId, fnCtx, e, sym->targetModuleId, nm);
            }
            if (sym->kind == NkSymbolKind::ModuleFn) {
                return bindAndResolveFnCall(modId, fnCtx, e, sym->type, modId, sym->id,
                                            kNkInvalidId, kNkTypeInvalid, false, hasTrailingBlock);
            }
        } else if (const auto *bf = findNkPreludeFn(nm)) {
            if (hasTrailingBlock && !bf->isTrailingBlockContainer)
                emitError(e->span, "nk:resolve:trailing_block_not_ref_fn",
                          "Trailing block requires the last parameter to have type 'ref<fn()>'");
            return resolveBuiltinCall(modId, fnCtx, e, bf, {}, expectedType);
        }
    }

    // Qualified call: mod.fn(...), obj.method(...), Type.static(...)
    if (e->lhs->kind == NkExprKind::FieldAccess && e->lhs->lhs) {
        const keel::StringRef member = e->lhs->strVal.as_ref();
        if (e->lhs->lhs->kind == NkExprKind::Ident && (!fnCtx || !findLocal(*fnCtx, e->lhs->lhs->strVal.as_ref()))) {
            const keel::StringRef head = e->lhs->lhs->strVal.as_ref();
            if (NkSymbol *ms = findTopSymbol(modId, head)) {
                ms->isUsed = true;
                if (ms->kind == NkSymbolKind::ModuleImport && ms->targetModuleId != kNkInvalidId) {
                    const auto &dep = prog.modules[ms->targetModuleId];
                    if (dep.kind == NkModuleKind::StdBuiltin) {
                        if (const auto *bf = findNkStdModuleFn(dep.canonicalPath.as_ref(), member)) {
                            if (hasTrailingBlock && !bf->isTrailingBlockContainer)
                                emitError(e->span, "nk:resolve:trailing_block_not_ref_fn",
                                          "Trailing block requires the last parameter to have type 'ref<fn()>'");
                            return resolveBuiltinCall(modId, fnCtx, e, bf, dep.canonicalPath.as_ref(), expectedType);
                        }
                        emitError(e->span, "nk:resolve:unknown_member",
                                  keel::format("Module '{}' has no function '{}'", dep.canonicalPath, member).as_ref());
                        return info;
                    }
                    if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass)
                        return resolveMFileCall(modId, fnCtx, e, ms->targetModuleId, member);
                    if (dep.kind == NkModuleKind::NkSource) {
                        if (NkSymbol *es = findExportSymbol(ms->targetModuleId, member, e->span, true)) {
                            if (es->kind == NkSymbolKind::StructType)
                                return resolveStructCtor(modId, fnCtx, e, es->type);
                            if (es->kind == NkSymbolKind::ModuleFn)
                                return bindAndResolveFnCall(modId, fnCtx, e, es->type, ms->targetModuleId,
                                                            es->id, kNkInvalidId, kNkTypeInvalid, false, hasTrailingBlock);
                            return bindAndResolveFnCall(modId, fnCtx, e, es->type, ms->targetModuleId,
                                                        es->id, kNkInvalidId, kNkTypeInvalid, false, hasTrailingBlock);
                        }
                        return info;
                    }
                }
                if (ms->kind == NkSymbolKind::StructType) {
                    NkTypeId stTy = ms->type;
                    const auto &baseSi = prog.types.structInfo(prog.types.get(stTy).defIdx);
                    if (baseSi.isGenericTemplate && e->lhs->lhs && !e->lhs->lhs->typeArgs.empty()) {
                        stTy = instantiateStruct(baseSi.moduleId, baseSi.templateSymId,
                                                 e->lhs->lhs->typeArgs.as_ref(), modId, e->span, true);
                    }
                    const auto &si = prog.types.structInfo(prog.types.get(stTy).defIdx);
                    for (keel::usize mi = 0; mi < si.methods.size(); ++mi) {
                        const auto &m = si.methods[mi];
                        if (m.name.as_ref() == member) {
                            return bindAndResolveFnCall(modId, fnCtx, e, m.fnType, si.moduleId,
                                                        si.templateSymId, keel::as<keel::u32>(mi),
                                                        stTy, m.takesSelf, hasTrailingBlock);
                        }
                    }
                    emitError(e->span, "nk:resolve:unknown_member",
                              keel::format("Struct '{}' has no static method '{}'", si.name, member).as_ref());
                    return info;
                }
            }
            // Static core methods: str.fromUtf8, str.join, f64.parse, i64.parse, mat.fill/row/col, list.from
            const NkTypeId sc = lookupNkBuiltinScalarType(head);
            const NkSemTypeKind sk = (sc != kNkTypeInvalid) ? prog.types.get(sc).kind
                : (head == "mat" ? NkSemTypeKind::Mat : (head == "list" ? NkSemTypeKind::List : NkSemTypeKind::Invalid));
            if (const auto *cm = findNkCoreMethod(sk, member, true)) {
                if (!e->argRows.empty()) {
                    for (auto &arg : e->argRows[0].args)
                        keel::discard(resolveExpr(modId, fnCtx, arg.value.get()));
                }
                if (cm->fixedRet != kNkTypeInvalid) info.type = cm->fixedRet;
                else if (head == "f64") info.type = prog.types.makeOpt(kNkTypeF64);
                else if (head == "i64") info.type = prog.types.makeOpt(kNkTypeI64);
                else info.type = kNkTypeAny;
                return info;
            }
        }
        // Instance method call: obj.method(...) or obj.method.(...)
        const NkResolvedExprInfo objInfo = resolveExpr(modId, fnCtx, e->lhs->lhs.get());
        NkTypeId ownerTy = objInfo.type;
        if (prog.types.get(ownerTy).kind == NkSemTypeKind::Ref
            || prog.types.get(ownerTy).kind == NkSemTypeKind::Box)
            ownerTy = prog.types.get(ownerTy).elemType;
        const NkSemType &ot = prog.types.get(ownerTy);
        if (ot.kind == NkSemTypeKind::ExtHandle) {
            if (const auto *hm = findNkHandleMethod(ot.handleTag.as_ref(), member)) {
                const keel::i32 totalArgs = e->argRows.empty() ? 0 : keel::as<keel::i32>(e->argRows[0].args.size());
                if (totalArgs < hm->minArgs)
                    emitError(e->span, "nk:resolve:missing_arg", keel::format("Too few arguments to '{}': expected >= {}, got {}", member, hm->minArgs, totalArgs).as_ref());
                if (hm->maxArgs >= 0 && totalArgs > hm->maxArgs)
                    emitError(e->span, "nk:resolve:too_many_args", keel::format("Too many arguments to '{}': expected <= {}, got {}", member, hm->maxArgs, totalArgs).as_ref());
                if (!e->argRows.empty()) {
                    bool seenN = false;
                    keel::HashMap<keel::String, keel::u8> seenH;
                    for (auto &arg : e->argRows[0].args) {
                        if (!arg.name.empty()) {
                            seenN = true;
                            if (seenH.contains(arg.name.as_ref()))
                                emitError(arg.span, "nk:resolve:duplicate_arg", keel::format("Duplicate named argument '.{}'", arg.name).as_ref());
                            else seenH.put(arg.name.clone(), keel::u8{1});
                            if (hm->paramCount > 0u) {
                                bool ok = false;
                                for (keel::u8 pi = 0u; pi < hm->paramCount; ++pi) if (hm->paramNames[pi] == arg.name.as_ref()) ok = true;
                                if (!ok) emitError(arg.span, "nk:resolve:unknown_named_arg", keel::format("Unknown named argument '.{}' for '{}'", arg.name, member).as_ref());
                            }
                        } else if (seenN) emitError(arg.span, "nk:resolve:pos_after_named", "Positional argument cannot follow a named argument");
                    }
                }
                if (ot.handleTag.as_ref() == "task.Channel" && !ot.typeArgs.empty()
                    && (member == "send" || member == "trySend" || member == "sendTimeout") && !e->argRows.empty() && !e->argRows[0].args.empty()) {
                    const NkTypeId elemTy = ot.typeArgs[0];
                    const NkResolvedExprInfo vi = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), elemTy);
                    if (!nkCanImplicitlyConvert(prog.types, vi.type, elemTy, &vi.constVal))
                        emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch", keel::format("Cannot send '{}' into task.Channel<{}>", prog.types.format(vi.type), prog.types.format(elemTy)).as_ref());
                    if (member == "sendTimeout" && e->argRows[0].args.size() >= 2u) {
                        const NkResolvedExprInfo ti = resolveExpr(modId, fnCtx, e->argRows[0].args[1].value.get(), kNkTypeF64);
                        if (!nkCanImplicitlyConvert(prog.types, ti.type, kNkTypeF64, &ti.constVal))
                            emitError(e->argRows[0].args[1].span, "nk:resolve:type_mismatch", "sendTimeout timeout must be numeric (f64)");
                    }
                    info.type = hm->fixedRet != kNkTypeInvalid ? hm->fixedRet : kNkTypeVoid;
                    return info;
                }
                if (ot.handleTag.as_ref() == "task.Channel" && member == "recvTimeout" && !e->argRows.empty() && !e->argRows[0].args.empty()) {
                    const NkResolvedExprInfo ti = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), kNkTypeF64);
                    if (!nkCanImplicitlyConvert(prog.types, ti.type, kNkTypeF64, &ti.constVal))
                        emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch", "recvTimeout timeout must be numeric (f64)");
                    info.type = ot.typeArgs.empty() ? kNkTypeAny : prog.types.makeOpt(ot.typeArgs[0]);
                    return info;
                }
                if (ot.handleTag.as_ref() == "task.Mutex" && member == "withLock" && !ot.typeArgs.empty() && !e->argRows.empty() && !e->argRows[0].args.empty()) {
                    const NkTypeId innerTy = ot.typeArgs[0];
                    keel::Array<NkSemFnParam> expParams;
                    expParams.push_back({keel::String::from("state", alloc), prog.types.makeRef(innerTy, false), false});
                    const NkTypeId expCb = prog.types.makeFn(expParams.as_ref(), {}, false);
                    NkExpr *cbArg = e->argRows[0].args[0].value.get();
                    const NkResolvedExprInfo cbi = (cbArg && cbArg->kind == NkExprKind::FnLit) ? resolveFnLit(modId, fnCtx, cbArg, expCb, false) : resolveExpr(modId, fnCtx, cbArg, expCb);
                    const NkSemType &cft = prog.types.get(cbi.type);
                    const NkTypeId ret = (cft.kind == NkSemTypeKind::Fn && !cft.returnTypes.empty()) ? cft.returnTypes[0] : kNkTypeVoid;
                    if (cft.kind != NkSemTypeKind::Fn || cft.fnParams.size() != 1u || (cft.fnParams[0].type != expParams[0].type && cft.fnParams[0].type != kNkTypeAny && !nkCanImplicitlyConvert(prog.types, expParams[0].type, cft.fnParams[0].type, nullptr)))
                        emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch", keel::format("Mutex.withLock expects fn(ref<{}>) R", prog.types.format(innerTy)).as_ref());
                    if (prog.types.get(ret).kind == NkSemTypeKind::Ref) emitError(e->span, "nk:resolve:ref_escape", "Reference borrowed inside Mutex.withLock cannot escape the lock scope");
                    info.type = ret;
                    return info;
                }
                if (ot.handleTag.as_ref() == "ffi.Lib" && member == "bind") {
                    if (!e->argRows.empty() && !e->argRows[0].args.empty()) {
                        const NkResolvedExprInfo si = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), kNkTypeStr);
                        if (!nkCanImplicitlyConvert(prog.types, si.type, kNkTypeStr, &si.constVal))
                            emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch", "ffi.Lib.bind symbol name must be a string");
                    }
                    if (e->lhs->typeArgs.empty() || !e->lhs->typeArgs[0].typeArg) { emitError(e->span, "nk:resolve:missing_type_arg", "ffi.Lib.bind<Fn>(symbol) requires an explicit C-ABI function type argument"); return info; }
                    const NkTypeId fnTy = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
                    validateCAbiFnType(fnTy, e->span, "ffi.Lib.bind");
                    info.type = fnTy;
                    return info;
                }
                if (!e->argRows.empty()) for (auto &arg : e->argRows[0].args) keel::discard(resolveExpr(modId, fnCtx, arg.value.get()));
                info.type = (hm->fixedRet != kNkTypeInvalid) ? hm->fixedRet
                    : (ot.handleTag.as_ref() == "io.File" && member == "lines" ? prog.types.makeIter(kNkTypeStr)
                    : (ot.handleTag.as_ref() == "task.Handle" && !ot.typeArgs.empty() ? ot.typeArgs[0]
                    : (ot.handleTag.as_ref() == "task.Channel" && !ot.typeArgs.empty() ? prog.types.makeOpt(ot.typeArgs[0]) : kNkTypeAny)));
                return info;
            }
        }
        if (const auto *cm = findNkCoreMethod(ot.kind, member, false)) {
            if (!e->argRows.empty()) {
                for (auto &arg : e->argRows[0].args)
                    keel::discard(resolveExpr(modId, fnCtx, arg.value.get()));
            }
            if (cm->fixedRet != kNkTypeInvalid) info.type = cm->fixedRet;
            else if (ot.kind == NkSemTypeKind::Str && member == "bytes") info.type = prog.types.makeMat(kNkTypeU8, {});
            else if (ot.kind == NkSemTypeKind::Str && member == "chars") info.type = prog.types.makeIter(kNkTypeStr);
            else if (ot.kind == NkSemTypeKind::Str && member == "charIndices") info.type = prog.types.makeIter(kNkTypeI64);
            else if (ot.kind == NkSemTypeKind::Str && member == "split") info.type = prog.types.makeList(kNkTypeStr);
            else if (ot.kind == NkSemTypeKind::Str) info.type = prog.types.makeOpt(kNkTypeI64);
            else if (ot.kind == NkSemTypeKind::List) info.type = ot.elemType;
            else if (ot.kind == NkSemTypeKind::Dict && member == "get") info.type = prog.types.makeOpt(ot.valType);
            else if (ot.kind == NkSemTypeKind::Dict && member == "getOr") info.type = ot.valType;
            else if (ot.kind == NkSemTypeKind::Dict && member == "keys") info.type = prog.types.makeList(ot.elemType);
            else if (ot.kind == NkSemTypeKind::Dict && member == "values") info.type = prog.types.makeList(ot.valType);
            else if (ot.kind == NkSemTypeKind::Range && member == "toMat") info.type = prog.types.makeMat(ot.elemType, {});
            else if (ot.kind == NkSemTypeKind::Iter && member == "next") info.type = prog.types.makeOpt(ot.elemType);
            else info.type = kNkTypeAny;
            return info;
        }
        // Detect calling scalar struct method without '.(' on mat<Struct> (§10.3)
        if (!e->isBroadcast && (ot.kind == NkSemTypeKind::Mat || ot.kind == NkSemTypeKind::List)
            && prog.types.get(ot.elemType).kind == NkSemTypeKind::Struct) {
            const auto &si = prog.types.structInfo(prog.types.get(ot.elemType).defIdx);
            for (const auto &m : si.methods) {
                if (m.name.as_ref() == member) {
                    emitError(e->span, "nk:resolve:missing_broadcast_dot",
                              keel::format("Method '{}.{}' expects a single element; use '.{}.(...)' for elementwise broadcast",
                                           si.name, member, member).as_ref());
                    return info;
                }
            }
        }
        if (ot.kind == NkSemTypeKind::Struct) {
            const auto &si = prog.types.structInfo(ot.defIdx);
            for (keel::usize mi = 0; mi < si.methods.size(); ++mi) {
                const auto &m = si.methods[mi];
                if (m.name.as_ref() == member) {
                    if (m.takesSelfRef && !objInfo.isLValue
                        && prog.types.get(objInfo.type).kind != NkSemTypeKind::Ref
                        && prog.types.get(objInfo.type).kind != NkSemTypeKind::Box) {
                        emitError(e->span, "nk:resolve:invalid_borrow",
                                  keel::format("Cannot call 'self: ref' method '{}' on a temporary value", member).as_ref());
                    }
                    return bindAndResolveFnCall(modId, fnCtx, e, m.fnType, si.moduleId,
                                                si.templateSymId, keel::as<keel::u32>(mi),
                                                ownerTy, m.takesSelf, hasTrailingBlock);
                }
            }
        }
    }

    // General callable expression: f(args) or f.(args)
    const NkResolvedExprInfo calleeInfo = resolveExpr(modId, fnCtx, e->lhs.get());
    const NkSemType &ct = prog.types.get(calleeInfo.type);
    if (ct.kind == NkSemTypeKind::Fn && !ct.isDynamicFn) {
        return bindAndResolveFnCall(modId, fnCtx, e, calleeInfo.type, kNkInvalidId,
                                    kNkInvalidId, kNkInvalidId, kNkTypeInvalid,
                                    false, hasTrailingBlock);
    }
    keel::Array<NkBorrowPath> borrowPaths;
    bool anyUnpacked = false;
    bool sawListUnpack = false, sawMatUnpack = false;
    keel::usize unpackedIdx = 0u;
    if (!e->argRows.empty()) {
        auto &row = e->argRows[0];
        if (row.meta.hasAmbiguousGeneric) keel::discard(resolveAmbiguousCallRow(modId, fnCtx, row));
        for (keel::usize ai = 0; ai < row.args.size(); ++ai) {
            NkTypeId paramTy = kNkTypeInvalid;
            if (ct.kind == NkSemTypeKind::Fn && !ct.isDynamicFn && ai < ct.fnParams.size())
                paramTy = ct.fnParams[ai].type;
            const NkResolvedExprInfo argInfo = resolveExpr(modId, fnCtx, row.args[ai].value.get(), paramTy);
            if (row.args[ai].value && row.args[ai].value->kind == NkExprKind::Unary
                && row.args[ai].value->unaryOp == NkUnaryOp::Borrow) {
                NkBorrowPath bp;
                if (extractBorrowPath(row.args[ai].value->lhs.get(), fnCtx, bp)) {
                    bp.isMutable = true;
                    borrowPaths.push_back(keel::move(bp));
                }
            } else {
                NkBorrowPath bp;
                if (extractBorrowPath(row.args[ai].value.get(), fnCtx, bp)) {
                    bp.isMutable = false;
                    borrowPaths.push_back(keel::move(bp));
                }
            }
            const NkSemType &at = prog.types.get(argInfo.type);
            if (e->isBroadcast && (at.kind == NkSemTypeKind::Mat || at.kind == NkSemTypeKind::List || at.kind == NkSemTypeKind::Range)) {
                const bool elemFits = (paramTy == kNkTypeInvalid || paramTy == kNkTypeAny
                    || nkCanImplicitlyConvert(prog.types, at.elemType, paramTy, nullptr));
                const bool wholeFits = (paramTy != kNkTypeInvalid && paramTy != kNkTypeAny
                    && nkCanImplicitlyConvert(prog.types, argInfo.type, paramTy, nullptr));
                if (elemFits && (!wholeFits || at.elemType == paramTy)) {
                    anyUnpacked = true;
                    info.unpackedArgMask |= (1ULL << (ai < 63u ? ai : 63u));
                    unpackedIdx = ai;
                    if (at.kind == NkSemTypeKind::List) sawListUnpack = true;
                    else sawMatUnpack = true;
                }
            } else if (!e->isBroadcast && paramTy != kNkTypeInvalid && paramTy != kNkTypeAny
                       && (at.kind == NkSemTypeKind::Mat || at.kind == NkSemTypeKind::List)
                       && prog.types.get(paramTy).kind != NkSemTypeKind::Mat
                       && prog.types.get(paramTy).kind != NkSemTypeKind::List
                       && prog.types.get(paramTy).kind != NkSemTypeKind::Any
                       && prog.types.get(paramTy).kind != NkSemTypeKind::Ref
                       && nkCanImplicitlyConvert(prog.types, at.elemType, paramTy, nullptr)) {
                emitError(e->span, "nk:resolve:missing_broadcast_dot",
                          "Function expects a single element; use 'f.(vec)' for elementwise broadcast");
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
    if (hasTrailingBlock) {
        bool okTrail = ct.isDynamicFn || calleeInfo.type == kNkTypeAny || calleeInfo.type == kNkTypeInvalid;
        if (ct.kind == NkSemTypeKind::Fn && !ct.isDynamicFn && !ct.fnParams.empty()) {
            const NkSemType &lastP = prog.types.get(ct.fnParams.back().type);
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
    if (borrowPaths.size() >= 2u) checkDisjointBorrows(borrowPaths, e->span);

    NkTypeId baseRet = (ct.kind == NkSemTypeKind::Fn && !ct.isDynamicFn)
        ? (ct.returnTypes.empty() ? kNkTypeVoid : ct.returnTypes[0])
        : kNkTypeAny;
    if (e->isBroadcast && anyUnpacked) {
        keel::discard(unpackedIdx);
        info.type = sawListUnpack ? prog.types.makeList(baseRet) : prog.types.makeMat(baseRet, {});
    } else {
        info.type = baseRet;
        if (ct.kind == NkSemTypeKind::Fn && !ct.isDynamicFn) {
            for (NkTypeId r : ct.returnTypes) info.multiTypes.push_back(r);
        }
    }
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveCallWithBlock(NkModuleId modId, NkFnContext *fnCtx, NkStmt *st)
{
    NkResolvedExprInfo info;
    if (st->expr) info = resolveCall(modId, fnCtx, st->expr.get(), kNkTypeInvalid, true);
    if (fnCtx) {
        if (st->expr && st->expr->kind == NkExprKind::Call && !st->expr->argRows.empty()) {
            keel::Array<NkBorrowPath> paths;
            for (const auto &a : st->expr->argRows[0].args) {
                if (a.value && a.value->kind == NkExprKind::Unary && a.value->unaryOp == NkUnaryOp::Borrow) {
                    NkBorrowPath bp;
                    if (extractBorrowPath(a.value->lhs.get(), fnCtx, bp)) {
                        bp.isMutable = true; paths.push_back(keel::move(bp));
                    }
                }
            }
            if (!paths.empty()) {
                nkCollectBlockRootPaths(st->block, *fnCtx, paths);
                checkDisjointBorrows(paths, st->span);
            }
        }
        // Trailing blocks execute 0..N times: restore pre-existing Definite Assignment afterward (§3.2.1).
        const keel::usize nLoc = fnCtx->locals.size();
        keel::Array<bool> origAssigned; origAssigned.reserve(nLoc);
        for (keel::usize i = 0; i < nLoc; ++i) origAssigned.push_back(fnCtx->locals[i].isAssigned);
        const bool prevTrail = fnCtx->isTrailingBlock;
        fnCtx->isTrailingBlock = true;
        NkTypeId unusedTrail = kNkTypeVoid;
        bool div = false;
        keel::discard(resolveBlock(modId, *fnCtx, st->block, false, kNkTypeInvalid, unusedTrail, div));
        fnCtx->isTrailingBlock = prevTrail;
        for (keel::usize i = 0; i < nLoc && i < fnCtx->locals.size(); ++i)
            fnCtx->locals[i].isAssigned = origAssigned[i];
    }
    return info;
}

} // namespace numkit
