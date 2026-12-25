#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {
namespace {

bool isGenericTargetForAmbig(NkResolverCtx &ctx, NkModuleId modId, NkFnContext *fnCtx, const NkExpr *e)
{
    if (!e || !e->hasAmbiguousGeneric || e->typeArgs.empty()) return true;
    if (e->kind == NkExprKind::Ident) {
        const keel::StringRef nm = e->strVal.as_ref();
        if (fnCtx && ctx.findLocal(*fnCtx, nm)) return false;
        if (nm == "mat" || nm == "list" || nm == "dict" || nm == "range"
            || nm == "iter" || nm == "box" || nm == "opt" || nm == "isa" || nm == "bitcast")
            return true;
        if (const NkSymbol *sym = ctx.findTopSymbol(modId, nm)) {
            if (sym->kind == NkSymbolKind::TypeAlias && sym->declStmtIdx != kNkInvalidId) {
                const auto *st = ctx.prog.modules[modId].parse.module.items[sym->declStmtIdx].get();
                return st && !st->typeParams.empty();
            }
            if (sym->kind == NkSymbolKind::ModuleFn && sym->declStmtIdx != kNkInvalidId) {
                const auto *st = ctx.prog.modules[modId].parse.module.items[sym->declStmtIdx].get();
                return st && !st->typeParams.empty();
            }
            if (sym->kind == NkSymbolKind::StructType && sym->declStmtIdx != kNkInvalidId) {
                const auto *st = ctx.prog.modules[modId].parse.module.items[sym->declStmtIdx].get();
                return st && !st->typeParams.empty();
            }
            return false;
        }
        if (const auto *bf = findNkPreludeFn(nm)) return bf->genericParamCount > 0u;
        return false;
    }
    if (e->kind == NkExprKind::FieldAccess && e->lhs) {
        const NkResolvedExprInfo baseInfo = ctx.resolveExpr(modId, fnCtx, e->lhs.get(), kNkTypeInvalid);
        const NkSemType &bt = ctx.prog.types.get(baseInfo.type);
        if (bt.kind == NkSemTypeKind::Any || bt.kind == NkSemTypeKind::Invalid) return false;
        if (bt.kind == NkSemTypeKind::ModuleNs) {
            const auto &dep = ctx.prog.modules[bt.moduleId];
            if (dep.kind == NkModuleKind::StdBuiltin) {
                if (const auto *fn = findNkStdModuleFn(dep.canonicalPath.as_ref(), e->strVal.as_ref()))
                    return fn->genericParamCount > 0u;
                return isNkStdModuleType(dep.canonicalPath.as_ref(), e->strVal.as_ref());
            }
            if (const NkSymbolId *es = dep.exports.get(e->strVal.as_ref())) {
                const NkSymbol &sym = dep.symbols[*es];
                if (sym.declStmtIdx != kNkInvalidId) {
                    const auto *st = dep.parse.module.items[sym.declStmtIdx].get();
                    return st && !st->typeParams.empty();
                }
            }
            return false;
        }
        if (bt.kind == NkSemTypeKind::Struct) {
            const auto &si = ctx.prog.types.structInfo(bt.defIdx);
            for (const auto &m : si.methods) {
                if (m.name.as_ref() == e->strVal.as_ref()) return m.isGeneric;
            }
            return false;
        }
        if (bt.kind == NkSemTypeKind::ExtHandle) {
            return bt.handleTag.as_ref() == "ffi.Lib" && e->strVal.as_ref() == "bind";
        }
        return false;
    }
    return true;
}

void collectAmbiguousLt(NkResolverCtx &ctx, NkModuleId modId, NkFnContext *fnCtx,
                        const NkExpr *e, keel::Array<keel::u32> &rejected)
{
    if (!e) return;
    if (e->hasAmbiguousGeneric && !isGenericTargetForAmbig(ctx, modId, fnCtx, e))
        rejected.push_back(e->genericLtToken);
    collectAmbiguousLt(ctx, modId, fnCtx, e->lhs.get(), rejected);
    collectAmbiguousLt(ctx, modId, fnCtx, e->rhs.get(), rejected);
    collectAmbiguousLt(ctx, modId, fnCtx, e->mid.get(), rejected);
    for (const auto &row : e->argRows)
        for (const auto &a : row.args) collectAmbiguousLt(ctx, modId, fnCtx, a.value.get(), rejected);
    for (const auto &ix : e->indices) collectAmbiguousLt(ctx, modId, fnCtx, ix.get(), rejected);
    for (const auto &mr : e->matRows)
        for (const auto &el : mr.elems) collectAmbiguousLt(ctx, modId, fnCtx, el.get(), rejected);
}

bool isNumericConst(const NkConstVal &c) noexcept
{
    return c.kind == NkConstKind::Int || c.kind == NkConstKind::UInt
        || c.kind == NkConstKind::Float || c.kind == NkConstKind::Complex;
}

} // namespace

bool NkResolverCtx::resolveAmbiguousExprList(NkModuleId modId, NkFnContext *fnCtx,
                                             keel::Array<NkExprPtr> &exprs, NkExprListMeta &meta)
{
    if (!meta.hasAmbiguousGeneric) return false;
    keel::Array<keel::u32> rejected;
    for (const auto &e : exprs) collectAmbiguousLt(*this, modId, fnCtx, e.get(), rejected);
    if (rejected.empty()) { meta.hasAmbiguousGeneric = false; return false; }
    auto &mod = prog.modules[modId];
    keel::Array<NkExprPtr> reparsed;
    keel::Array<NkDiagnostic> rdiags;
    if (reparseNkExprList(mod.source.as_ref(), mod.parse.tokens.as_ref(),
                          meta.listStartToken, meta.listEndToken, rejected.as_ref(),
                          reparsed, rdiags, alloc)) {
        exprs = keel::move(reparsed);
        meta.hasAmbiguousGeneric = false;
        return true;
    }
    meta.hasAmbiguousGeneric = false;
    return false;
}

bool NkResolverCtx::resolveAmbiguousCallRow(NkModuleId modId, NkFnContext *fnCtx, NkCallArgRow &row)
{
    if (!row.meta.hasAmbiguousGeneric) return false;
    keel::Array<keel::u32> rejected;
    for (const auto &a : row.args) collectAmbiguousLt(*this, modId, fnCtx, a.value.get(), rejected);
    if (rejected.empty()) { row.meta.hasAmbiguousGeneric = false; return false; }
    auto &mod = prog.modules[modId];
    keel::Array<NkCallArg> reparsed;
    keel::Array<NkDiagnostic> rdiags;
    if (reparseNkCallArgRow(mod.source.as_ref(), mod.parse.tokens.as_ref(),
                            row.meta.listStartToken, row.meta.listEndToken, rejected.as_ref(),
                            reparsed, rdiags, alloc)) {
        row.args = keel::move(reparsed);
        row.meta.hasAmbiguousGeneric = false;
        return true;
    }
    row.meta.hasAmbiguousGeneric = false;
    return false;
}

bool NkResolverCtx::extractBorrowPath(const NkExpr *e, NkFnContext *fnCtx, NkBorrowPath &out) const
{
    out = NkBorrowPath{};
    if (!e) return false;
    const NkExpr *cur = e;
    if (cur->kind == NkExprKind::Unary && cur->unaryOp == NkUnaryOp::Deref)
        cur = cur->lhs.get();
    keel::SmallArray<keel::String, 3> revFields;
    while (cur) {
        if (cur->kind == NkExprKind::FieldAccess) {
            revFields.push_back(cur->strVal.clone());
            cur = cur->lhs.get();
        } else if (cur->kind == NkExprKind::Index) {
            out.hasIndex = true;
            cur = cur->lhs.get();
        } else if (cur->kind == NkExprKind::Unary && cur->unaryOp == NkUnaryOp::Deref) {
            out.crossesBox = true;
            cur = cur->lhs.get();
        } else if (cur->kind == NkExprKind::Ident) {
            out.rootName = cur->strVal.clone();
            out.span = e->span;
            if (fnCtx) {
                if (const NkLocalBinding *lb = findLocal(*fnCtx, out.rootName.as_ref())) {
                    if (prog.types.get(lb->baseType).kind == NkSemTypeKind::Box) out.crossesBox = true;
                    if (lb->isNarrowedFromOpt) out.crossesNarrowedOpt = true;
                    if (prog.types.get(lb->flowType).kind == NkSemTypeKind::Mat
                        && prog.types.get(lb->flowType).elemType == kNkTypeStr)
                        out.crossesStrMat = true;
                }
                keel::String prefix = out.rootName.clone();
                for (keel::usize i = revFields.size(); i > 0u; --i) {
                    prefix.push_back('.');
                    prefix.append(revFields[i - 1u].as_ref());
                    if (fnCtx->narrowedFields.contains(prefix.as_ref()))
                        out.crossesNarrowedOpt = true;
                }
            }
            for (keel::usize i = revFields.size(); i > 0u; --i)
                out.fields.push_back(keel::move(revFields[i - 1u]));
            return true;
        } else {
            return false;
        }
    }
    return false;
}

NkResolvedExprInfo NkResolverCtx::resolveExpr(NkModuleId modId, NkFnContext *fnCtx,
                                              NkExpr *e, NkTypeId expectedType)
{
    NkResolvedExprInfo info;
    if (!e) return info;
    auto &mod = prog.modules[modId];
    switch (e->kind) {
    case NkExprKind::IntLit: {
        info.constVal.isAdaptableInt = true;
        if (e->intBits <= 0x7FFFFFFFFFFFFFFFULL) {
            info.constVal.kind = NkConstKind::Int;
            info.constVal.i64Val = keel::as<keel::i64>(e->intBits);
            info.type = kNkTypeI64;
        } else {
            info.constVal.kind = NkConstKind::UInt;
            info.constVal.u64Bits = e->intBits;
            info.type = kNkTypeU64;
        }
        if (expectedType != kNkTypeInvalid && expectedType != kNkTypeAny) {
            const NkTypeId inner = (prog.types.get(expectedType).kind == NkSemTypeKind::Opt)
                ? prog.types.get(expectedType).elemType : expectedType;
            keel::String err;
            if (prog.types.isNumeric(inner)) {
                if (nkAdaptConstLiteral(info.constVal, inner, prog.types, err))
                    info.type = inner;
                else if (!err.empty())
                    emitError(e->span, "nk:resolve:literal_out_of_range", err.as_ref());
            }
        }
        break;
    }
    case NkExprKind::FloatLit: {
        info.constVal.kind = NkConstKind::Float;
        info.constVal.isAdaptableFloat = true;
        info.constVal.f64Real = e->floatVal;
        info.type = kNkTypeF64;
        if (expectedType == kNkTypeF32 || expectedType == kNkTypeC32) {
            keel::String err;
            if (nkAdaptConstLiteral(info.constVal, expectedType, prog.types, err))
                info.type = expectedType;
            else if (!err.empty())
                emitError(e->span, "nk:resolve:literal_out_of_range", err.as_ref());
        }
        break;
    }
    case NkExprKind::ImagLit: {
        info.constVal.kind = NkConstKind::Complex;
        info.constVal.isAdaptableComplex = true;
        info.constVal.f64Imag = e->floatVal;
        info.type = kNkTypeC64;
        if (expectedType == kNkTypeC32) {
            keel::String err;
            if (nkAdaptConstLiteral(info.constVal, kNkTypeC32, prog.types, err))
                info.type = kNkTypeC32;
            else if (!err.empty())
                emitError(e->span, "nk:resolve:literal_out_of_range", err.as_ref());
        }
        break;
    }
    case NkExprKind::StringLit:
        info.type = kNkTypeStr;
        info.constVal.kind = NkConstKind::Str;
        info.constVal.strVal = e->strVal.clone(alloc);
        break;
    case NkExprKind::BoolLit:
        info.type = kNkTypeBool;
        info.constVal.kind = NkConstKind::Bool;
        info.constVal.boolVal = e->boolVal;
        break;
    case NkExprKind::NoneLit:
        info.type = kNkTypeNone;
        break;
    case NkExprKind::ColonAll:
        info.type = prog.types.makeRange(kNkTypeI64);
        break;
    case NkExprKind::EndSentinel:
        if (!fnCtx || fnCtx->endIndexDepth == 0u) {
            emitError(e->span, "nk:resolve:end_outside_index",
                      "'end' is only valid inside '[...]' indexing expressions");
        }
        info.type = kNkTypeI64;
        break;
    case NkExprKind::Ident: {
        const keel::StringRef nm = e->strVal.as_ref();
        if (const NkShapeDim *cd = concreteDimParams.get(nm)) {
            if (cd->kind == NkShapeDimKind::Fixed && cd->fixedVal >= 1) {
                info.type = kNkTypeI64;
                info.constVal.kind = NkConstKind::Int;
                info.constVal.i64Val = cd->fixedVal;
            } else {
                emitError(e->span, "nk:resolve:dynamic_dim_as_value",
                          keel::format("Dimension parameter '{}' is used as a runtime value, requiring a statically known size >= 1 at call site",
                                       nm).as_ref());
                info.type = kNkTypeI64;
            }
            break;
        }
        if (inUninstantiatedGeneric && currentTypeParamMap.contains(nm)) {
            usedAsValueDimParams.put(keel::String::from(nm, alloc), keel::u8{1});
            info.type = kNkTypeI64;
            break;
        }
        if (fnCtx) {
            if (NkLocalBinding *lb = findLocal(*fnCtx, nm)) {
                if (!lb->isAssigned && lb->kind == NkSymbolKind::LocalVar) {
                    emitError(e->span, "nk:resolve:unassigned_var",
                              keel::format("Variable '{}' is used before definite assignment", nm).as_ref());
                }
                lb->isRead = true;
                if (lb->hasPendingValueMut) lb->readSincePendingMut = true;
                fnCtx->splitUsedExterns.put(lb->name.clone(alloc), keel::u8{0});
                info.type = (lb->flowType != kNkTypeInvalid) ? lb->flowType : lb->baseType;
                info.resolvedSym = lb->symId;
                info.isLValue = (lb->fnDepth == fnCtx->fnDepth);
                if (lb->fnDepth < fnCtx->fnDepth) {
                    fnCtx->splitUsedExterns.put(lb->name.clone(alloc), keel::u8{1});
                }
                NkBorrowPath bp;
                if (extractBorrowPath(e, fnCtx, bp)) checkBorrowConflictWithAccess(*fnCtx, bp, false, true);
                break;
            }
        }
        if (NkSymbol *sym = findTopSymbol(modId, nm)) {
            sym->isUsed = true;
            if (fnCtx) fnCtx->splitUsedExterns.put(sym->name.clone(alloc), keel::u8{1});
            if (sym->kind == NkSymbolKind::TypeAlias && sym->wasAssignOrAlias) {
                emitError(e->span, "nk:resolve:type_alias_as_value",
                          keel::format("'{}' is a type alias, not an instance; add '()' to call its constructor: '{}()'",
                                       nm, nm).as_ref());
                info.type = kNkTypeInvalid;
                break;
            }
            if (sym->kind == NkSymbolKind::StructType || sym->kind == NkSymbolKind::EnumType
                || sym->kind == NkSymbolKind::TypeAlias) {
                emitError(e->span, "nk:resolve:type_as_value",
                          keel::format("Type '{}' cannot be used as a value; use 'isa<{}>(x)' or call '{}()'",
                                       nm, nm, nm).as_ref());
                info.type = sym->type;
                break;
            }
            if (fnCtx && fnCtx->isModuleFn && sym->kind == NkSymbolKind::ScriptVar) {
                emitError(e->span, "nk:resolve:script_var_in_module_fn",
                          keel::format("Module function cannot access script variable '{}'", nm).as_ref());
            }
            info.type = sym->type;
            info.resolvedSym = sym->id;
            info.isLValue = (sym->kind == NkSymbolKind::ScriptVar);
            info.constVal = nkCloneConstVal(sym->constVal, alloc);
            if (sym->kind == NkSymbolKind::ModuleFn && !e->typeArgs.empty()) {
                keel::Array<NkTypeId> targs;
                keel::Array<NkShapeDim> dargs;
                for (const auto &ta : e->typeArgs) {
                    if (ta.kind == NkTypeOrDimKind::Type)
                        targs.push_back(resolveTypeAst(modId, ta.typeArg.get(), false, false, true));
                    else if (ta.kind == NkTypeOrDimKind::IntDim)
                        dargs.push_back({NkShapeDimKind::Fixed, keel::as<keel::i64>(ta.intDim), 0u});
                }
                info.monomorphId = recordMonomorph(modId, sym->id, targs.as_ref(), dargs.as_ref(), sym->type);
            }
            break;
        }
        if (const auto *pc = findNkPreludeConst(nm)) {
            info.type = pc->type;
            info.constVal.kind = NkConstKind::Float;
            info.constVal.f64Real = pc->val;
            break;
        }
        if (findNkPreludeFn(nm)) {
            info.type = prog.types.makeFn({}, {}, true);
            break;
        }
        if (isNkBuiltinTypeName(nm)) {
            emitError(e->span, "nk:resolve:type_as_value",
                      keel::format("Built-in type '{}' cannot be used as a value; use 'isa<{}>(x)'", nm, nm).as_ref());
            info.type = kNkTypeInvalid;
            break;
        }
        emitError(e->span, "nk:resolve:unknown_ident",
                  keel::format("Undefined identifier '{}'", nm).as_ref());
        break;
    }
    case NkExprKind::ShortEnumLit: {
        if (expectedType != kNkTypeInvalid) {
            const NkTypeId inner = (prog.types.get(expectedType).kind == NkSemTypeKind::Opt)
                ? prog.types.get(expectedType).elemType : expectedType;
            const NkSemType &et = prog.types.get(inner);
            if (et.kind == NkSemTypeKind::Enum) {
                const auto &ei = prog.types.enumInfo(et.defIdx);
                bool found = false;
                for (const auto &v : ei.variants) {
                    if (v.name.as_ref() == e->strVal.as_ref()) {
                        found = true;
                        info.type = inner;
                        info.constVal.kind = NkConstKind::EnumVal;
                        info.constVal.enumType = inner;
                        info.constVal.i64Val = v.signedVal;
                        info.constVal.u64Bits = v.unsignedBits;
                        break;
                    }
                }
                if (!found)
                    emitError(e->span, "nk:resolve:unknown_enum_variant",
                              keel::format("Enum '{}' has no variant '{}'", ei.name, e->strVal).as_ref());
                break;
            }
        }
        info.type = kNkTypeAny;
        break;
    }
    case NkExprKind::StructLit: info = resolveStructLit(modId, fnCtx, e, expectedType); break;
    case NkExprKind::Unary: info = resolveUnary(modId, fnCtx, e); break;
    case NkExprKind::Binary: info = resolveBinary(modId, fnCtx, e); break;
    case NkExprKind::Range: {
        const NkResolvedExprInfo a = resolveExpr(modId, fnCtx, e->lhs.get());
        const NkResolvedExprInfo b = resolveExpr(modId, fnCtx, e->rhs.get());
        bool isFloat = prog.types.isFloat(a.type) || prog.types.isFloat(b.type);
        if (e->mid) {
            const NkResolvedExprInfo st = resolveExpr(modId, fnCtx, e->mid.get());
            if (prog.types.isFloat(st.type)) isFloat = true;
        }
        info.type = prog.types.makeRange(isFloat ? kNkTypeF64 : kNkTypeI64);
        break;
    }
    case NkExprKind::FieldAccess: info = resolveFieldAccess(modId, fnCtx, e); break;
    case NkExprKind::Call: info = resolveCall(modId, fnCtx, e, expectedType); break;
    case NkExprKind::Index: info = resolveIndex(modId, fnCtx, e); break;
    case NkExprKind::MatLit: info = resolveMatLit(modId, fnCtx, e, expectedType); break;
    case NkExprKind::FnLit: info = resolveFnLit(modId, fnCtx, e, expectedType, false); break;
    case NkExprKind::IfExpr: info = resolveIfExpr(modId, fnCtx, e, expectedType); break;
    case NkExprKind::MatchExpr: info = resolveMatchExpr(modId, fnCtx, e, expectedType); break;
    case NkExprKind::TryExpr: info = resolveTryExpr(modId, fnCtx, e, expectedType); break;
    case NkExprKind::ErrorExpr: info.type = kNkTypeInvalid; break;
    }
    recordExpr(mod, e, info);
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveUnary(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e)
{
    NkResolvedExprInfo info;
    if (e->unaryOp == NkUnaryOp::Borrow) {
        if (!e->lhs) return info;
        if (fnCtx) {
            if (e->lhs->kind == NkExprKind::Ident) {
                if (const NkLocalBinding *lb = findLocal(*fnCtx, e->lhs->strVal.as_ref())) {
                    if (lb->isNarrowedFromAny) {
                        emitError(e->span, "nk:resolve:borrow_narrowed_any",
                                  "Cannot take typed '&' borrow of 'any' narrowed with 'isa<T>'");
                    }
                    if (prog.types.get(lb->baseType).kind == NkSemTypeKind::Ref) {
                        emitError(e->span, "nk:resolve:nested_ref", "Cannot take '&' of a 'ref<T>'");
                    }
                }
            }
        }
        const NkResolvedExprInfo inner = resolveExpr(modId, fnCtx, e->lhs.get());
        if (!inner.isLValue) {
            emitError(e->span, "nk:resolve:invalid_borrow",
                      "Cannot take '&' of a temporary value or strided vector projection");
        }
        NkBorrowPath bp;
        if (extractBorrowPath(e->lhs.get(), fnCtx, bp)) {
            if (bp.crossesBox && (bp.crossesNarrowedOpt || bp.crossesStrMat)) {
                emitError(e->span, "nk:resolve:box_writeback_borrow",
                          "Cannot take '&' simultaneously through 'box<...>' and a narrowed 'opt' field or 'mat<str>' cell");
            }
            if (bp.crossesNarrowedOpt) info.borrowSlot = NkBorrowSlotKind::WriteBackOptField;
            else if (bp.crossesStrMat) info.borrowSlot = NkBorrowSlotKind::WriteBackStrMat;
            else if (bp.hasIndex) info.borrowSlot = NkBorrowSlotKind::PinContainerElem;
        }
        info.type = prog.types.makeRef(inner.type, false);
        return info;
    }
    const NkResolvedExprInfo sub = resolveExpr(modId, fnCtx, e->lhs.get());
    const NkSemType &st = prog.types.get(sub.type);
    if (e->unaryOp == NkUnaryOp::Deref) {
        if (st.kind == NkSemTypeKind::Ref || st.kind == NkSemTypeKind::Box) {
            info.type = st.elemType;
            info.isLValue = true;
            return info;
        }
        if (sub.type == kNkTypeAny) { info.type = kNkTypeAny; info.isLValue = true; return info; }
        emitError(e->span, "nk:resolve:invalid_deref",
                  keel::format("Cannot dereference non-reference type '{}'", prog.types.format(sub.type)).as_ref());
        return info;
    }
    if (e->unaryOp == NkUnaryOp::Not) {
        if (sub.type == kNkTypeBool || sub.type == kNkTypeAny) info.type = sub.type;
        else if (st.kind == NkSemTypeKind::Mat && st.elemType == kNkTypeBool) info.type = sub.type;
        else info.type = kNkTypeBool;
        if (sub.constVal.kind == NkConstKind::Bool) {
            info.constVal.kind = NkConstKind::Bool;
            info.constVal.boolVal = !sub.constVal.boolVal;
        }
        return info;
    }
    if (e->unaryOp == NkUnaryOp::TransposeConj || e->unaryOp == NkUnaryOp::TransposeNonConj) {
        if (st.kind == NkSemTypeKind::Mat && st.dims.size() == 2u) {
            NkShapeDim d[2] = {st.dims[1], st.dims[0]};
            info.type = prog.types.makeMat(st.elemType, d);
            return info;
        }
        info.type = sub.type;
        return info;
    }
    info.type = sub.type;
    if (isNumericConst(sub.constVal) && e->unaryOp == NkUnaryOp::Neg) {
        info.constVal = nkCloneConstVal(sub.constVal, alloc);
        if (info.constVal.kind == NkConstKind::Int) info.constVal.i64Val = -info.constVal.i64Val;
        else info.constVal.f64Real = -info.constVal.f64Real;
    }
    return info;
}

NkResolvedExprInfo NkResolverCtx::resolveBinary(NkModuleId modId, NkFnContext *fnCtx, NkExpr *e)
{
    NkResolvedExprInfo info;
    // Detect `x == []` / `x != []` (§10.3)
    const bool isEqOp = (e->binaryOp == NkBinaryOp::Eq || e->binaryOp == NkBinaryOp::Ne);
    auto isEmptyMatLit = [](const NkExpr *x) { return x && x->kind == NkExprKind::MatLit && x->matRows.empty(); };
    if (isEqOp && (isEmptyMatLit(e->lhs.get()) || isEmptyMatLit(e->rhs.get()))) {
        emitError(e->span, "nk:resolve:compare_empty_mat",
                  "Operator '==' on matrices is elementwise; use 'isempty(x)' or '!isempty(x)'");
        info.type = kNkTypeBool;
        return info;
    }
    NkResolvedExprInfo l = resolveExpr(modId, fnCtx, e->lhs.get());
    NkTypeId rhsHint = kNkTypeInvalid;
    if (isEqOp && l.type != kNkTypeInvalid && prog.types.get(l.type).kind == NkSemTypeKind::Enum)
        rhsHint = l.type;
    NkNarrowSnapshot scSnap;
    const bool isShortLogic = (e->binaryOp == NkBinaryOp::ShortAnd || e->binaryOp == NkBinaryOp::ShortOr);
    if (isShortLogic && fnCtx) {
        nkExtractNarrowingFromCond(*this, modId, *fnCtx, e->lhs.get(),
                                   e->binaryOp == NkBinaryOp::ShortOr, scSnap);
    }
    NkResolvedExprInfo r = resolveExpr(modId, fnCtx, e->rhs.get(), rhsHint);
    if (isShortLogic && fnCtx) nkRestoreNarrowings(*this, *fnCtx, scSnap);
    if (isEqOp && r.type != kNkTypeInvalid && prog.types.get(r.type).kind == NkSemTypeKind::Enum
        && e->lhs && e->lhs->kind == NkExprKind::ShortEnumLit) {
        l = resolveExpr(modId, fnCtx, e->lhs.get(), r.type);
    }

    const NkSemType &lt = prog.types.get(l.type);
    const NkSemType &rt = prog.types.get(r.type);

    if (e->binaryOp == NkBinaryOp::ShortAnd || e->binaryOp == NkBinaryOp::ShortOr) {
        if ((l.type != kNkTypeBool && l.type != kNkTypeAny && l.type != kNkTypeInvalid)
            || (r.type != kNkTypeBool && r.type != kNkTypeAny && r.type != kNkTypeInvalid)) {
            emitError(e->span, "nk:resolve:non_bool_short_logic",
                      "Operators '&&' and '||' require scalar 'bool' operands; use '&'/'|' for elementwise masks");
        }
        info.type = kNkTypeBool;
        return info;
    }
    if (e->binaryOp == NkBinaryOp::ElemAnd || e->binaryOp == NkBinaryOp::ElemOr) {
        if (lt.kind == NkSemTypeKind::Mat || rt.kind == NkSemTypeKind::Mat) {
            keel::SmallArray<NkShapeDim, 4> dims;
            bool outerWarn = false;
            if (lt.kind == NkSemTypeKind::Mat && rt.kind == NkSemTypeKind::Mat) {
                keel::discard(nkBroadcastDimsND(lt.dims.as_ref(), rt.dims.as_ref(), dims, outerWarn));
                if (outerWarn) emitWarn(e->span, "nk:resolve:outer_product_warn",
                                        "Implicit outer-product broadcast (1xN with Mx1); verify transpose \".'\" or use outer()");
            } else {
                nkCopyDims(dims, (lt.kind == NkSemTypeKind::Mat) ? lt.dims.as_ref() : rt.dims.as_ref());
            }
            info.type = prog.types.makeMat(kNkTypeBool, dims.as_ref());
        } else {
            info.type = kNkTypeBool;
        }
        return info;
    }
    if (isEqOp) {
        if (l.type == kNkTypeNone || r.type == kNkTypeNone) {
            info.type = kNkTypeBool; // always scalar bool per §2.6.2
            return info;
        }
        if (l.type != kNkTypeAny && !prog.types.supportsEquality(l.type) && l.type != kNkTypeInvalid) {
            emitError(e->span, "nk:resolve:no_equality",
                      keel::format("Type '{}' does not support '=='/'!='", prog.types.format(l.type)).as_ref());
        }
        if (lt.kind == NkSemTypeKind::Mat || rt.kind == NkSemTypeKind::Mat) {
            keel::SmallArray<NkShapeDim, 4> dims;
            bool outerWarn = false;
            if (lt.kind == NkSemTypeKind::Mat && rt.kind == NkSemTypeKind::Mat) {
                keel::discard(nkBroadcastDimsND(lt.dims.as_ref(), rt.dims.as_ref(), dims, outerWarn));
            } else {
                nkCopyDims(dims, (lt.kind == NkSemTypeKind::Mat) ? lt.dims.as_ref() : rt.dims.as_ref());
            }
            info.type = prog.types.makeMat(kNkTypeBool, dims.as_ref());
            return info;
        }
        info.type = kNkTypeBool;
        return info;
    }
    if (e->binaryOp == NkBinaryOp::Lt || e->binaryOp == NkBinaryOp::Le
        || e->binaryOp == NkBinaryOp::Gt || e->binaryOp == NkBinaryOp::Ge) {
        if (lt.kind == NkSemTypeKind::Mat || rt.kind == NkSemTypeKind::Mat) {
            keel::SmallArray<NkShapeDim, 4> dims;
            bool outerWarn = false;
            if (lt.kind == NkSemTypeKind::Mat && rt.kind == NkSemTypeKind::Mat) {
                keel::discard(nkBroadcastDimsND(lt.dims.as_ref(), rt.dims.as_ref(), dims, outerWarn));
                if (outerWarn) emitWarn(e->span, "nk:resolve:outer_product_warn",
                                        "Implicit outer-product broadcast (1xN with Mx1); verify transpose \".'\" or use outer()");
            } else {
                nkCopyDims(dims, (lt.kind == NkSemTypeKind::Mat) ? lt.dims.as_ref() : rt.dims.as_ref());
            }
            info.type = prog.types.makeMat(kNkTypeBool, dims.as_ref());
            return info;
        }
        info.type = kNkTypeBool;
        return info;
    }
    // Arithmetic operators
    if (lt.kind == NkSemTypeKind::Struct || rt.kind == NkSemTypeKind::Struct) {
        emitError(e->span, "nk:resolve:struct_operator",
                  "Custom operator overloading on structs does not exist in .nk; call an explicit method (e.g. q1.mul(q2))");
        return info;
    }
    if (e->binaryOp == NkBinaryOp::Add && (l.type == kNkTypeStr || r.type == kNkTypeStr)) {
        if (l.type != r.type && l.type != kNkTypeAny && r.type != kNkTypeAny) {
            emitError(e->span, "nk:resolve:str_concat_non_str",
                      "String '+' requires both operands to be 'str'; use str(x) or fmt(...)");
        }
        info.type = kNkTypeStr;
        return info;
    }
    if (l.type == kNkTypeAny || r.type == kNkTypeAny) { info.type = kNkTypeAny; return info; }
    // Range arithmetic (§2.8.1)
    const bool lMat = (lt.kind == NkSemTypeKind::Mat || lt.kind == NkSemTypeKind::Range);
    const bool rMat = (rt.kind == NkSemTypeKind::Mat || rt.kind == NkSemTypeKind::Range);
    const NkTypeId le = lMat ? lt.elemType : l.type;
    const NkTypeId re = rMat ? rt.elemType : r.type;
    NkTypeId elem = kNkTypeInvalid;
    if (e->binaryOp == NkBinaryOp::Div || e->binaryOp == NkBinaryOp::ElemDiv) {
        elem = (le == kNkTypeF32 && re == kNkTypeF32) ? kNkTypeF32
             : (le == kNkTypeC32 || re == kNkTypeC32) ? kNkTypeC32
             : (le == kNkTypeC64 || re == kNkTypeC64) ? kNkTypeC64
             : kNkTypeF64;
    } else if (e->binaryOp == NkBinaryOp::Pow || e->binaryOp == NkBinaryOp::ElemPow) {
        elem = (le == kNkTypeC64 || re == kNkTypeC64) ? kNkTypeC64
             : (le == kNkTypeC32 || re == kNkTypeC32) ? kNkTypeC32
             : (le == kNkTypeF32 && re == kNkTypeF32) ? kNkTypeF32
             : kNkTypeF64;
    } else {
        elem = nkCommonNumericType(prog.types, le, re, &l.constVal, &r.constVal);
        if (elem == kNkTypeInvalid) {
            emitError(e->span, "nk:resolve:type_mismatch",
                      keel::format("Incompatible operand types '{}' and '{}'",
                                   prog.types.format(l.type), prog.types.format(r.type)).as_ref());
            return info;
        }
    }
    if (lMat || rMat) {
        keel::SmallArray<NkShapeDim, 4> dims;
        bool outerWarn = false;
        if (lt.kind == NkSemTypeKind::Mat && rt.kind == NkSemTypeKind::Mat) {
            if (e->binaryOp != NkBinaryOp::Mul && e->binaryOp != NkBinaryOp::LeftDiv) {
                if (!nkBroadcastDimsND(lt.dims.as_ref(), rt.dims.as_ref(), dims, outerWarn)) {
                    emitError(e->span, "nk:resolve:shape_mismatch", "Incompatible matrix dimensions for broadcast");
                }
                if (outerWarn) {
                    emitWarn(e->span, "nk:resolve:outer_product_warn",
                             "Implicit outer-product broadcast (1xN with Mx1); verify transpose \".'\" or use outer()");
                }
            }
        } else if (lt.kind == NkSemTypeKind::Mat) {
            nkCopyDims(dims, lt.dims.as_ref());
        } else if (rt.kind == NkSemTypeKind::Mat) {
            nkCopyDims(dims, rt.dims.as_ref());
        } else {
            dims.push_back({NkShapeDimKind::Fixed, 1, 0u});
            dims.push_back({NkShapeDimKind::Dynamic, -1, 0u});
        }
        info.type = prog.types.makeMat(elem, dims.as_ref());
    } else {
        info.type = elem;
        keel::discard(evalCompileTimeConst(modId, e, info.constVal, false));
    }
    return info;
}

} // namespace numkit
