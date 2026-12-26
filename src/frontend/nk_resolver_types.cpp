#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>
#include <keel/math.h>

namespace numkit {
namespace {

bool typeUsesParam(const NkType *ty, keel::StringRef paramName)
{
    if (!ty) return false;
    if (ty->kind == NkTypeKind::Named) {
        if (ty->path.size() == 1u && ty->path[0].as_ref() == paramName) return true;
        for (const auto &a : ty->args) {
            if (a.kind == NkTypeOrDimKind::Type && typeUsesParam(a.typeArg.get(), paramName))
                return true;
        }
        return false;
    }
    if (ty->kind == NkTypeKind::Ref) return typeUsesParam(ty->innerType.get(), paramName);
    if (ty->kind == NkTypeKind::Fn) {
        for (const auto &p : ty->fnParams) {
            if (typeUsesParam(p.type.get(), paramName)) return true;
        }
        for (const auto &r : ty->returnTypes) {
            if (typeUsesParam(r.get(), paramName)) return true;
        }
    }
    return false;
}

} // namespace

bool NkResolverCtx::evalCompileTimeConst(NkModuleId modId, const NkExpr *e, NkConstVal &out,
                                         bool reportErr)
{
    out = NkConstVal{};
    if (!e) return false;
    switch (e->kind) {
    case NkExprKind::IntLit:
        out.isAdaptableInt = true;
        if (e->intBits <= 0x7FFFFFFFFFFFFFFFULL) {
            out.kind = NkConstKind::Int;
            out.i64Val = keel::as<keel::i64>(e->intBits);
        } else {
            out.kind = NkConstKind::UInt;
            out.u64Bits = e->intBits;
        }
        return true;
    case NkExprKind::FloatLit:
        out.kind = NkConstKind::Float;
        out.isAdaptableFloat = true;
        out.f64Real = e->floatVal;
        return true;
    case NkExprKind::ImagLit:
        out.kind = NkConstKind::Complex;
        out.isAdaptableComplex = true;
        out.f64Imag = e->floatVal;
        return true;
    case NkExprKind::BoolLit:
        out.kind = NkConstKind::Bool;
        out.boolVal = e->boolVal;
        return true;
    case NkExprKind::StringLit:
        out.kind = NkConstKind::Str;
        out.strVal = e->strVal.clone(alloc);
        return true;
    case NkExprKind::Ident: {
        if (const NkSymbol *sym = findTopSymbol(modId, e->strVal.as_ref())) {
            if (sym->constVal.kind != NkConstKind::None) {
                out.kind = sym->constVal.kind;
                out.isAdaptableInt = sym->constVal.isAdaptableInt;
                out.isAdaptableFloat = sym->constVal.isAdaptableFloat;
                out.isAdaptableComplex = sym->constVal.isAdaptableComplex;
                out.boolVal = sym->constVal.boolVal;
                out.i64Val = sym->constVal.i64Val;
                out.u64Bits = sym->constVal.u64Bits;
                out.f64Real = sym->constVal.f64Real;
                out.f64Imag = sym->constVal.f64Imag;
                out.strVal = sym->constVal.strVal.clone(alloc);
                out.enumType = sym->constVal.enumType;
                return true;
            }
        }
        if (const auto *pc = findNkPreludeConst(e->strVal.as_ref())) {
            out.kind = NkConstKind::Float;
            out.f64Real = pc->val;
            return true;
        }
        return false;
    }
    case NkExprKind::Unary: {
        NkConstVal v;
        if (!evalCompileTimeConst(modId, e->lhs.get(), v, reportErr)) return false;
        if (e->unaryOp == NkUnaryOp::Pos) { out = keel::move(v); return true; }
        if (e->unaryOp == NkUnaryOp::Neg) {
            if (v.kind == NkConstKind::Int) { v.i64Val = -v.i64Val; out = keel::move(v); return true; }
            if (v.kind == NkConstKind::UInt && v.u64Bits == 0x8000000000000000ULL) {
                v.kind = NkConstKind::Int; v.i64Val = (-9223372036854775807LL - 1LL); out = keel::move(v); return true;
            }
            if (v.kind == NkConstKind::Float) { v.f64Real = -v.f64Real; out = keel::move(v); return true; }
            if (v.kind == NkConstKind::Complex) { v.f64Real = -v.f64Real; v.f64Imag = -v.f64Imag; out = keel::move(v); return true; }
        }
        if (e->unaryOp == NkUnaryOp::Not && v.kind == NkConstKind::Bool) {
            v.boolVal = !v.boolVal; out = keel::move(v); return true;
        }
        return false;
    }
    case NkExprKind::Binary: {
        NkConstVal a, b;
        if (!evalCompileTimeConst(modId, e->lhs.get(), a, false)
            || !evalCompileTimeConst(modId, e->rhs.get(), b, false))
            return false;
        const bool allLit = (a.isAdaptableInt || a.isAdaptableFloat || a.isAdaptableComplex)
            && (b.isAdaptableInt || b.isAdaptableFloat || b.isAdaptableComplex);
        if (a.kind == NkConstKind::Int && b.kind == NkConstKind::Int && e->binaryOp != NkBinaryOp::Div) {
            out.kind = NkConstKind::Int;
            out.isAdaptableInt = allLit;
            switch (e->binaryOp) {
            case NkBinaryOp::Add: out.i64Val = a.i64Val + b.i64Val; return true;
            case NkBinaryOp::Sub: out.i64Val = a.i64Val - b.i64Val; return true;
            case NkBinaryOp::Mul: out.i64Val = a.i64Val * b.i64Val; return true;
            default: break;
            }
        }
        auto toReal = [](const NkConstVal &v) -> keel::f64 {
            if (v.kind == NkConstKind::Int) return keel::as<keel::f64>(v.i64Val);
            if (v.kind == NkConstKind::UInt) return keel::as<keel::f64>(v.u64Bits);
            return v.f64Real;
        };
        if ((a.kind == NkConstKind::Complex || b.kind == NkConstKind::Complex)
            && (e->binaryOp == NkBinaryOp::Add || e->binaryOp == NkBinaryOp::Sub)) {
            out.kind = NkConstKind::Complex;
            out.isAdaptableComplex = allLit;
            const keel::f64 ar = toReal(a), br = toReal(b);
            const keel::f64 ai = (a.kind == NkConstKind::Complex) ? a.f64Imag : 0.0;
            const keel::f64 bi = (b.kind == NkConstKind::Complex) ? b.f64Imag : 0.0;
            out.f64Real = (e->binaryOp == NkBinaryOp::Add) ? (ar + br) : (ar - br);
            out.f64Imag = (e->binaryOp == NkBinaryOp::Add) ? (ai + bi) : (ai - bi);
            return true;
        }
        if (e->binaryOp == NkBinaryOp::Add || e->binaryOp == NkBinaryOp::Sub
            || e->binaryOp == NkBinaryOp::Mul || e->binaryOp == NkBinaryOp::Div) {
            const bool isNumA = a.kind == NkConstKind::Int || a.kind == NkConstKind::UInt || a.kind == NkConstKind::Float;
            const bool isNumB = b.kind == NkConstKind::Int || b.kind == NkConstKind::UInt || b.kind == NkConstKind::Float;
            if (isNumA && isNumB) {
                out.kind = NkConstKind::Float;
                out.isAdaptableFloat = allLit;
                const keel::f64 ar = toReal(a), br = toReal(b);
                if (e->binaryOp == NkBinaryOp::Add) out.f64Real = ar + br;
                else if (e->binaryOp == NkBinaryOp::Sub) out.f64Real = ar - br;
                else if (e->binaryOp == NkBinaryOp::Mul) out.f64Real = ar * br;
                else out.f64Real = (br != 0.0) ? (ar / br) : keel::kInf;
                return true;
            }
        }
        return false;
    }
    case NkExprKind::Call: {
        if (e->lhs && e->lhs->kind == NkExprKind::Ident && e->argRows.size() == 1u) {
            const keel::StringRef fn = e->lhs->strVal.as_ref();
            if ((fn == "bitshl" || fn == "bitshr" || fn == "bitand" || fn == "bitor"
                 || fn == "bitxor" || fn == "idiv" || fn == "mod") && e->argRows[0].args.size() == 2u) {
                NkConstVal a, b;
                if (evalCompileTimeConst(modId, e->argRows[0].args[0].value.get(), a, false)
                    && evalCompileTimeConst(modId, e->argRows[0].args[1].value.get(), b, false)
                    && a.kind == NkConstKind::Int && b.kind == NkConstKind::Int) {
                    out.kind = NkConstKind::Int;
                    out.isAdaptableInt = a.isAdaptableInt && b.isAdaptableInt;
                    if (fn == "bitshl" && b.i64Val >= 0 && b.i64Val < 64) {
                        out.i64Val = keel::as<keel::i64>(keel::as<keel::u64>(a.i64Val) << b.i64Val);
                        return true;
                    }
                    if (fn == "bitshr" && b.i64Val >= 0 && b.i64Val < 64) {
                        out.i64Val = a.i64Val >> b.i64Val;
                        return true;
                    }
                    if (fn == "bitand") { out.i64Val = a.i64Val & b.i64Val; return true; }
                    if (fn == "bitor")  { out.i64Val = a.i64Val | b.i64Val; return true; }
                    if (fn == "bitxor") { out.i64Val = a.i64Val ^ b.i64Val; return true; }
                    if (fn == "idiv" && b.i64Val != 0) { out.i64Val = a.i64Val / b.i64Val; return true; }
                    if (fn == "mod" && b.i64Val != 0)  { out.i64Val = a.i64Val % b.i64Val; return true; }
                }
            }
        }
        return false;
    }
    default:
        return false;
    }
}

NkTypeId NkResolverCtx::expandAlias(NkModuleId modId, NkSymbolId symId,
                                    keel::ArrayRef<NkTypeOrDim> args, const NkSpan &sp)
{
    const keel::u64 key = nkPairKey(modId, symId);
    NkAliasInfo *ai = aliases.get(key);
    if (!ai) return kNkTypeInvalid;
    if (ai->state == NkAliasState::Resolving) {
        emitError(sp, "nk:resolve:type_alias_cycle", "Cyclic type alias definition detected; wrap recursion in a nominal 'struct'");
        return kNkTypeInvalid;
    }
    if (ai->state == NkAliasState::Unresolved) {
        ai->state = NkAliasState::Resolving;
        const NkStmt *decl = ai->declStmt;
        keel::Array<keel::String> savedNames;
        keel::Array<keel::u32> savedIds;
        for (const auto &kv : currentTypeParamMap) {
            savedNames.push_back(kv.key.clone());
            savedIds.push_back(kv.value);
        }
        keel::Array<keel::u32> savedCurIds;
        for (keel::u32 v : currentTypeParamIds) savedCurIds.push_back(v);
        currentTypeParamMap.clear();
        currentTypeParamIds.clear();

        if (decl && !decl->typeParams.empty()) {
            for (keel::usize i = 0; i < decl->typeParams.size(); ++i) {
                const keel::StringRef pn = decl->typeParams[i].name.as_ref();
                if (!typeUsesParam(ai->rhsAst, pn)) {
                    emitError(decl->typeParams[i].span, "nk:resolve:unused_type_param",
                              keel::format("Unused type parameter '{}' in alias '{}'", pn, decl->name).as_ref());
                }
                const keel::u32 pid = keel::as<keel::u32>(i);
                currentTypeParamMap.put(keel::String::from(pn), pid);
                currentTypeParamIds.push_back(pid);
            }
        }
        const NkTypeId bodyTy = resolveTypeAst(modId, ai->rhsAst, true, false, true);
        currentTypeParamMap.clear();
        currentTypeParamIds.clear();
        for (keel::usize i = 0; i < savedNames.size(); ++i)
            currentTypeParamMap.put(keel::move(savedNames[i]), savedIds[i]);
        for (keel::u32 v : savedCurIds) currentTypeParamIds.push_back(v);

        ai->resolvedType = bodyTy;
        ai->state = NkAliasState::Resolved;
        prog.modules[modId].symbols[symId].type = bodyTy;
    }

    const NkStmt *decl = ai->declStmt;
    if (!decl || decl->typeParams.empty()) {
        if (!args.empty()) {
            emitError(sp, "nk:resolve:unexpected_type_args", "Non-generic type alias does not accept '<...>' arguments");
        }
        return ai->resolvedType;
    }
    keel::HashMap<keel::u32, NkTypeId> tsub;
    keel::HashMap<keel::u32, NkShapeDim> dsub;
    for (keel::usize i = 0; i < decl->typeParams.size(); ++i) {
        if (i < args.size()) {
            if (args[i].kind == NkTypeOrDimKind::Type)
                tsub.put(keel::as<keel::u32>(i), resolveTypeAst(modId, args[i].typeArg.get(), true, false, true));
            else if (args[i].kind == NkTypeOrDimKind::IntDim)
                dsub.put(keel::as<keel::u32>(i), {NkShapeDimKind::Fixed, keel::as<keel::i64>(args[i].intDim), 0u});
            else
                dsub.put(keel::as<keel::u32>(i), {NkShapeDimKind::Dynamic, -1, 0u});
        } else if (decl->typeParams[i].hasDefault) {
            const auto &dv = decl->typeParams[i].defaultVal;
            if (dv.kind == NkTypeOrDimKind::Type)
                tsub.put(keel::as<keel::u32>(i), resolveTypeAst(modId, dv.typeArg.get(), true, false, true));
            else if (dv.kind == NkTypeOrDimKind::IntDim)
                dsub.put(keel::as<keel::u32>(i), {NkShapeDimKind::Fixed, keel::as<keel::i64>(dv.intDim), 0u});
            else
                dsub.put(keel::as<keel::u32>(i), {NkShapeDimKind::Dynamic, -1, 0u});
        } else {
            emitError(sp, "nk:resolve:missing_type_arg",
                      keel::format("Missing required type argument '{}' for alias '{}'",
                                   decl->typeParams[i].name, decl->name).as_ref());
        }
    }
    return substituteType(ai->resolvedType, tsub, dsub);
}

NkTypeId NkResolverCtx::resolveTypeAst(NkModuleId modId, const NkType *tyAst,
                                       bool allowRef, bool allowDynamicRef, bool reportErrors)
{
    if (!tyAst) return kNkTypeInvalid;
    if (tyAst->kind == NkTypeKind::NoneType) return kNkTypeNone;
    if (tyAst->kind == NkTypeKind::Ref) {
        if (!allowRef && reportErrors) {
            emitError(tyAst->span, "nk:resolve:ref_position",
                      "'ref<T>' is only allowed in function parameters and local borrow aliases");
        }
        if (!tyAst->innerType) {
            if (!allowDynamicRef && reportErrors) {
                emitError(tyAst->span, "nk:resolve:bare_ref", "Expected 'ref<T>' type argument");
            }
            return prog.types.makeRef(kNkTypeAny, true);
        }
        if (tyAst->innerType->kind == NkTypeKind::Ref && reportErrors) {
            emitError(tyAst->span, "nk:resolve:nested_ref", "Nested 'ref<ref<T>>' is forbidden");
        }
        const NkTypeId inner = resolveTypeAst(modId, tyAst->innerType.get(), false, false, reportErrors);
        return prog.types.makeRef(inner, false);
    }
    if (tyAst->kind == NkTypeKind::Fn) {
        if (!tyAst->hasExplicitParams) return prog.types.makeFn({}, {}, true);
        keel::Array<NkSemFnParam> ps;
        for (const auto &p : tyAst->fnParams) {
            NkSemFnParam sp;
            sp.name = p.name.clone(alloc);
            sp.type = resolveTypeAst(modId, p.type.get(), true, true, reportErrors);
            ps.push_back(keel::move(sp));
        }
        keel::SmallArray<NkTypeId, 2> rs;
        for (const auto &r : tyAst->returnTypes)
            rs.push_back(resolveTypeAst(modId, r.get(), false, false, reportErrors));
        return prog.types.makeFn(ps.as_ref(), rs.as_ref(), false);
    }
    if (tyAst->path.empty()) return kNkTypeInvalid;
    const keel::StringRef head = tyAst->path[0].as_ref();

    // Active concrete or generic parameter <T>
    if (tyAst->path.size() == 1u && tyAst->args.empty()) {
        if (const NkTypeId *ct = concreteTypeParams.get(head))
            return *ct;
        if (const keel::u32 *pid = currentTypeParamMap.get(head))
            return prog.types.makeTypeParam(*pid, false);
    }

    // Built-in scalar types
    if (tyAst->path.size() == 1u && tyAst->args.empty()) {
        const NkTypeId sc = lookupNkBuiltinScalarType(head);
        if (sc != kNkTypeInvalid) return sc;
    }

    // Built-in generic constructors
    if (tyAst->path.size() == 1u) {
        auto resolveDimArg = [&](const NkTypeOrDim &d) -> NkShapeDim {
            if (d.kind == NkTypeOrDimKind::Wildcard) return {NkShapeDimKind::Dynamic, -1, 0u};
            if (d.kind == NkTypeOrDimKind::IntDim) return {NkShapeDimKind::Fixed, keel::as<keel::i64>(d.intDim), 0u};
            if (d.typeArg && d.typeArg->kind == NkTypeKind::Named && d.typeArg->path.size() == 1u) {
                const keel::StringRef nm = d.typeArg->path[0].as_ref();
                if (const NkShapeDim *cd = concreteDimParams.get(nm))
                    return *cd;
                if (const keel::u32 *pid = currentTypeParamMap.get(nm))
                    return {NkShapeDimKind::Param, -1, *pid};
                if (const NkSymbol *sym = findTopSymbol(modId, nm)) {
                    if (sym->constVal.kind == NkConstKind::Int)
                        return {NkShapeDimKind::Fixed, sym->constVal.i64Val, 0u};
                }
            }
            if (d.typeArg && d.typeArg->kind == NkTypeKind::Named && d.typeArg->path.size() == 2u) {
                if (const NkSymbol *ms = findTopSymbol(modId, d.typeArg->path[0].as_ref())) {
                    if (ms->kind == NkSymbolKind::ModuleImport && ms->targetModuleId != kNkInvalidId) {
                        if (const NkSymbol *cs = findExportSymbol(ms->targetModuleId, d.typeArg->path[1].as_ref(), d.span, reportErrors)) {
                            if (cs->constVal.kind == NkConstKind::Int)
                                return {NkShapeDimKind::Fixed, cs->constVal.i64Val, 0u};
                        }
                    }
                }
            }
            return {NkShapeDimKind::Dynamic, -1, 0u};
        };

        if (head == "mat") {
            if (tyAst->args.empty()) return prog.types.makeMat(kNkTypeAny, {});
            const NkTypeId elem = (tyAst->args[0].kind == NkTypeOrDimKind::Type)
                ? resolveTypeAst(modId, tyAst->args[0].typeArg.get(), false, false, reportErrors)
                : kNkTypeAny;
            keel::SmallArray<NkShapeDim, 4> dims;
            for (keel::usize i = 1u; i < tyAst->args.size(); ++i)
                dims.push_back(resolveDimArg(tyAst->args[i]));
            if (dims.size() == 1u && reportErrors) {
                emitError(tyAst->span, "nk:resolve:mat_min_dims",
                          "Matrix shape in 'mat<T, R, C, ...>' requires at least 2 axes");
            }
            return prog.types.makeMat(elem, dims.as_ref());
        }
        if (head == "list") {
            const NkTypeId el = tyAst->args.empty() ? kNkTypeAny
                : resolveTypeAst(modId, tyAst->args[0].typeArg.get(), false, false, reportErrors);
            return prog.types.makeList(el);
        }
        if (head == "dict") {
            if (tyAst->args.empty()) return prog.types.makeDict(kNkTypeAny, kNkTypeAny);
            const NkTypeId k = resolveTypeAst(modId, tyAst->args[0].typeArg.get(), false, false, reportErrors);
            const NkTypeId v = (tyAst->args.size() >= 2u)
                ? resolveTypeAst(modId, tyAst->args[1].typeArg.get(), false, false, reportErrors)
                : kNkTypeAny;
            if (reportErrors && k != kNkTypeAny && k != kNkTypeInvalid
                && prog.types.get(k).kind != NkSemTypeKind::TypeParam && !prog.types.isHashableKey(k)) {
                emitError(tyAst->span, "nk:resolve:unhashable_key",
                          keel::format("Type '{}' cannot be used as a dict key", prog.types.format(k)).as_ref());
            }
            return prog.types.makeDict(k, v);
        }
        if (head == "range") {
            const NkTypeId el = tyAst->args.empty() ? kNkTypeF64
                : resolveTypeAst(modId, tyAst->args[0].typeArg.get(), false, false, reportErrors);
            return prog.types.makeRange(el);
        }
        if (head == "iter") {
            const NkTypeId el = tyAst->args.empty() ? kNkTypeAny
                : resolveTypeAst(modId, tyAst->args[0].typeArg.get(), false, false, reportErrors);
            return prog.types.makeIter(el);
        }
        if (head == "box") {
            const NkTypeId el = tyAst->args.empty() ? kNkTypeAny
                : resolveTypeAst(modId, tyAst->args[0].typeArg.get(), false, false, reportErrors);
            if (el != kNkTypeInvalid && prog.types.get(el).kind == NkSemTypeKind::Ref && reportErrors) {
                emitError(tyAst->span, "nk:resolve:box_ref", "'box<ref<T>>' is forbidden");
            }
            return prog.types.makeBox(el);
        }
        if (head == "opt") {
            if (tyAst->args.empty()) {
                if (reportErrors) emitError(tyAst->span, "nk:resolve:invalid_opt", "Bare 'opt' is forbidden; write 'opt<T>' (or use 'any')");
                return kNkTypeInvalid;
            }
            const NkTypeId el = resolveTypeAst(modId, tyAst->args[0].typeArg.get(), true, false, reportErrors);
            if (reportErrors && (el == kNkTypeAny || el == kNkTypeNone || prog.types.get(el).kind == NkSemTypeKind::Opt)) {
                emitError(tyAst->span, "nk:resolve:invalid_opt",
                          keel::format("'opt<{}>' is forbidden; nested opt, opt<any>, and opt<none> are disallowed",
                                       prog.types.format(el)).as_ref());
            }
            return prog.types.makeOpt(el);
        }
    }

    // Qualified module path: mod.Type<...>
    NkModuleId targetMod = modId;
    keel::StringRef typeName = head;
    if (tyAst->path.size() >= 2u) {
        const NkSymbol *ms = findTopSymbol(modId, head);
        if (!ms || ms->kind != NkSymbolKind::ModuleImport || ms->targetModuleId == kNkInvalidId) {
            if (reportErrors)
                emitError(tyAst->span, "nk:resolve:unknown_type",
                          keel::format("Unknown module or type '{}'", head).as_ref());
            return kNkTypeInvalid;
        }
        if (NkSymbol *msMut = findTopSymbol(modId, head)) msMut->isUsed = true;
        targetMod = ms->targetModuleId;
        typeName = tyAst->path[1].as_ref();
        const NkResolvedModule &dep = prog.modules[targetMod];
        if (dep.kind == NkModuleKind::StdBuiltin) {
            if (isNkStdModuleType(dep.canonicalPath.as_ref(), typeName)) {
                keel::SmallArray<NkTypeId, 2> targs;
                for (const auto &a : tyAst->args) {
                    if (a.kind == NkTypeOrDimKind::Type)
                        targs.push_back(resolveTypeAst(modId, a.typeArg.get(), false, false, reportErrors));
                }
                const NkTypeId hTy = prog.types.makeExtHandle(keel::format("{}.{}", dep.canonicalPath, typeName), targs.as_ref());
                if (reportErrors) {
                    if (dep.canonicalPath == "task" && (typeName == "Channel" || typeName == "Mutex")) {
                        if (targs.size() != 1u)
                            emitError(tyAst->span, "nk:resolve:missing_type_arg",
                                      keel::format("task.{}<T> requires exactly 1 type argument", typeName).as_ref());
                        else if (!prog.types.isSendable(targs[0]))
                            emitError(tyAst->span, "nk:resolve:not_sendable",
                                      keel::format("Type argument '{}' for task.{}<T> must be Sendable",
                                                   prog.types.format(targs[0]), typeName).as_ref());
                    } else if (dep.canonicalPath == "ffi" && typeName == "CPtr") {
                        if (targs.size() != 1u)
                            emitError(tyAst->span, "nk:resolve:missing_type_arg",
                                      "ffi.CPtr<T> requires exactly 1 type argument");
                        else if (!prog.types.isCAbiCompatible(targs[0]))
                            emitError(tyAst->span, "nk:resolve:not_c_abi",
                                      keel::format("Pointee type '{}' for ffi.CPtr<T> is not C-ABI compatible",
                                                   prog.types.format(targs[0])).as_ref());
                    } else if (dep.canonicalPath == "ffi" && typeName == "Callback") {
                        if (targs.size() != 1u)
                            emitError(tyAst->span, "nk:resolve:missing_type_arg",
                                      "ffi.Callback<Fn> requires a function type argument");
                        else
                            validateCAbiFnType(targs[0], tyAst->span, "ffi.Callback");
                    }
                }
                return hTy;
            }
            if (reportErrors)
                emitError(tyAst->span, "nk:resolve:unknown_type",
                          keel::format("Module '{}' has no type '{}'", dep.canonicalPath, typeName).as_ref());
            return kNkTypeInvalid;
        }
    }

    NkSymbol *sym = (targetMod == modId)
        ? findTopSymbol(modId, typeName)
        : findExportSymbol(targetMod, typeName, tyAst->span, reportErrors);
    if (!sym) {
        if (reportErrors)
            emitError(tyAst->span, "nk:resolve:unknown_type",
                      keel::format("Unknown type '{}'", typeName).as_ref());
        return kNkTypeInvalid;
    }
    sym->isUsed = true;
    if (sym->kind == NkSymbolKind::TypeAlias) {
        return expandAlias(targetMod, sym->id, tyAst->args.as_ref(), tyAst->span);
    }
    if (sym->kind == NkSymbolKind::StructType) {
        if (sym->declStmtIdx != kNkInvalidId
            && sym->declStmtIdx < prog.modules[targetMod].parse.module.items.size()) {
            const NkStmt *decl = prog.modules[targetMod].parse.module.items[sym->declStmtIdx].get();
            if (decl && !decl->typeParams.empty()) {
                return instantiateStruct(targetMod, sym->id, tyAst->args.as_ref(), modId, tyAst->span, reportErrors);
            }
            if (!tyAst->args.empty() && reportErrors) {
                emitError(tyAst->span, "nk:resolve:unexpected_type_args",
                          keel::format("Non-generic struct '{}' does not accept '<...>' arguments", typeName).as_ref());
            }
        }
        return sym->type;
    }
    if (sym->kind == NkSymbolKind::EnumType) {
        if (!tyAst->args.empty() && reportErrors) {
            emitError(tyAst->span, "nk:resolve:unexpected_type_args",
                      keel::format("Enum '{}' does not accept '<...>' arguments", typeName).as_ref());
        }
        return sym->type;
    }
    if (reportErrors)
        emitError(tyAst->span, "nk:resolve:not_a_type",
                  keel::format("'{}' is not a type", typeName).as_ref());
    return kNkTypeInvalid;
}

bool NkResolverCtx::isModuleFnPure(NkModuleId modId, NkSymbolId symId)
{
    const keel::u64 key = nkPairKey(modId, symId);
    if (const keel::u8 *c = pureFnCache.get(key)) return *c == 2u;
    pureFnCache.put(key, keel::u8{1});
    const NkSymbol &sym = prog.modules[modId].symbols[symId];
    if (sym.kind == NkSymbolKind::BuiltinFn) {
        pureFnCache.put(key, sym.isPure ? keel::u8{2} : keel::u8{3});
        return sym.isPure;
    }
    if (sym.kind != NkSymbolKind::ModuleFn || sym.declStmtIdx >= prog.modules[modId].parse.module.items.size()) {
        pureFnCache.put(key, keel::u8{3});
        return false;
    }
    const NkStmt *st = prog.modules[modId].parse.module.items[sym.declStmtIdx].get();
    const bool pure = st && st->expr ? checkPureInitExpr(modId, st->expr.get(), sym.declStmtIdx, false) : false;
    pureFnCache.put(key, pure ? keel::u8{2} : keel::u8{3});
    return pure;
}

bool NkResolverCtx::checkPureInitExpr(NkModuleId modId, const NkExpr *e, keel::u32 declIdx, bool reportErr)
{
    if (!e) return true;
    switch (e->kind) {
    case NkExprKind::IntLit: case NkExprKind::FloatLit: case NkExprKind::ImagLit:
    case NkExprKind::StringLit: case NkExprKind::BoolLit: case NkExprKind::NoneLit:
    case NkExprKind::ShortEnumLit: case NkExprKind::EndSentinel: case NkExprKind::ColonAll:
        return true;
    case NkExprKind::FnLit:
        for (const auto &s : e->body.stmts) {
            if (!s) continue;
            if (!checkPureInitExpr(modId, s->expr.get(), declIdx, false)) return false;
            if (!checkPureInitExpr(modId, s->iterExpr.get(), declIdx, false)) return false;
            for (const auto &ex : s->exprs)
                if (!checkPureInitExpr(modId, ex.get(), declIdx, false)) return false;
        }
        return checkPureInitExpr(modId, e->body.trailingExpr.get(), declIdx, false);
    case NkExprKind::Ident: {
        if (const NkSymbol *sym = findTopSymbol(modId, e->strVal.as_ref())) {
            if (sym->kind == NkSymbolKind::ModuleConst && sym->declStmtIdx > declIdx) {
                if (reportErr)
                    emitError(e->span, "nk:resolve:const_init_cycle",
                              keel::format("Module constant '{}' cannot reference constant declared later", e->strVal).as_ref());
                return false;
            }
            if (sym->kind == NkSymbolKind::ScriptVar) {
                if (reportErr)
                    emitError(e->span, "nk:resolve:pure_init_violation",
                              keel::format("Module constant cannot depend on impure script variable '{}'", e->strVal).as_ref());
                return false;
            }
        }
        return true;
    }
    case NkExprKind::Call: {
        keel::StringRef modName, fnName;
        if (e->lhs && e->lhs->kind == NkExprKind::Ident) {
            fnName = e->lhs->strVal.as_ref();
            if (const NkSymbol *sym = findTopSymbol(modId, fnName)) {
                if (sym->kind == NkSymbolKind::StructType || sym->kind == NkSymbolKind::TypeAlias) {
                    // constructors are pure
                } else if (sym->kind == NkSymbolKind::ModuleImport && sym->targetModuleId != kNkInvalidId) {
                    const auto &dep = prog.modules[sym->targetModuleId];
                    if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass) {
                        if (reportErr)
                            emitError(e->span, "nk:resolve:pure_init_violation",
                                      "Module constant initializer cannot call .m code");
                        return false;
                    }
                } else if (sym->kind == NkSymbolKind::ModuleFn && !isModuleFnPure(modId, sym->id)) {
                    if (reportErr)
                        emitError(e->span, "nk:resolve:pure_init_violation",
                                  keel::format("Call to impure function '{}' is forbidden in module constant", fnName).as_ref());
                    return false;
                }
            } else if (const auto *bf = findNkPreludeFn(fnName)) {
                if (!bf->isPure) {
                    if (reportErr)
                        emitError(e->span, "nk:resolve:pure_init_violation",
                                  keel::format("Call to impure builtin '{}' is forbidden in module constant", fnName).as_ref());
                    return false;
                }
            } else if (fnName != "mat" && fnName != "list" && fnName != "dict"
                       && lookupNkBuiltinScalarType(fnName) == kNkTypeInvalid) {
                return false;
            }
        } else if (e->lhs && e->lhs->kind == NkExprKind::FieldAccess && e->lhs->lhs
                   && e->lhs->lhs->kind == NkExprKind::Ident) {
            const keel::StringRef obj = e->lhs->lhs->strVal.as_ref();
            fnName = e->lhs->strVal.as_ref();
            if (const NkSymbol *ms = findTopSymbol(modId, obj)) {
                if (ms->kind == NkSymbolKind::ModuleImport && ms->targetModuleId != kNkInvalidId) {
                    const auto &dep = prog.modules[ms->targetModuleId];
                    modName = dep.canonicalPath.as_ref();
                    if (dep.kind == NkModuleKind::StdBuiltin) {
                        if (!nkIsPureBuiltinCall(modName, fnName)) {
                            if (reportErr)
                                emitError(e->span, "nk:resolve:pure_init_violation",
                                          keel::format("Call to impure '{}.{}' is forbidden in module constant", modName, fnName).as_ref());
                            return false;
                        }
                    } else if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass) {
                        if (reportErr)
                            emitError(e->span, "nk:resolve:pure_init_violation",
                                      "Module constant initializer cannot call .m code");
                        return false;
                    }
                }
            }
        }
        for (const auto &row : e->argRows)
            for (const auto &a : row.args)
                if (!checkPureInitExpr(modId, a.value.get(), declIdx, reportErr)) return false;
        return true;
    }
    default:
        if (!checkPureInitExpr(modId, e->lhs.get(), declIdx, reportErr)) return false;
        if (!checkPureInitExpr(modId, e->rhs.get(), declIdx, reportErr)) return false;
        if (!checkPureInitExpr(modId, e->mid.get(), declIdx, reportErr)) return false;
        for (const auto &mr : e->matRows)
            for (const auto &el : mr.elems)
                if (!checkPureInitExpr(modId, el.get(), declIdx, reportErr)) return false;
        for (const auto &sf : e->structFields)
            if (!checkPureInitExpr(modId, sf.value.get(), declIdx, reportErr)) return false;
        return true;
    }
}

} // namespace numkit
