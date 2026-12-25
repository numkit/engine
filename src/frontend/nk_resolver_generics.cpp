#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {

bool NkResolverCtx::unifyType(NkTypeId pattern, NkTypeId actual,
                              keel::HashMap<keel::u32, NkTypeId> &typeSubst,
                              keel::HashMap<keel::u32, NkShapeDim> &dimSubst,
                              const NkConstVal *actualConst)
{
    if (pattern == kNkTypeInvalid || actual == kNkTypeInvalid) return true;
    if (actual == kNkTypeNever) return true;
    if (pattern == kNkTypeAny) return true;
    const NkSemType &pt = prog.types.get(pattern);
    const NkSemType &at = prog.types.get(actual);

    if (pt.kind == NkSemTypeKind::TypeParam && !pt.isDimParam) {
        if (const NkTypeId *bound = typeSubst.get(pt.paramIdx)) {
            if (*bound == actual) return true;
            if (nkCanImplicitlyConvert(prog.types, actual, *bound, actualConst)) return true;
            const NkTypeId num = nkCommonNumericType(prog.types, *bound, actual, nullptr, actualConst);
            if (num != kNkTypeInvalid) {
                typeSubst.put(pt.paramIdx, num);
                return true;
            }
            return false;
        }
        typeSubst.put(pt.paramIdx, actual);
        return true;
    }

    if (pt.kind == NkSemTypeKind::Ref && at.kind != NkSemTypeKind::Ref) {
        if (at.kind == NkSemTypeKind::Fn && prog.types.get(pt.elemType).kind == NkSemTypeKind::Fn) {
            return unifyType(pt.elemType, actual, typeSubst, dimSubst, nullptr);
        }
        return false;
    }
    if (pt.kind == NkSemTypeKind::Ref && at.kind == NkSemTypeKind::Ref) {
        if (pt.isDynamicRef) return true;
        return unifyType(pt.elemType, at.elemType, typeSubst, dimSubst, nullptr);
    }

    if (pt.kind == NkSemTypeKind::Opt) {
        if (actual == kNkTypeNone) return true;
        const NkTypeId inner = (at.kind == NkSemTypeKind::Opt) ? at.elemType : actual;
        return unifyType(pt.elemType, inner, typeSubst, dimSubst, actualConst);
    }
    if (pt.kind == NkSemTypeKind::Mat && at.kind == NkSemTypeKind::Mat) {
        if (!unifyType(pt.elemType, at.elemType, typeSubst, dimSubst, nullptr))
            return false;
        if (pt.dims.empty()) return true;
        if (at.dims.empty()) {
            for (const auto &d : pt.dims) {
                if (d.kind == NkShapeDimKind::Param && !dimSubst.contains(d.paramIdx))
                    dimSubst.put(d.paramIdx, {NkShapeDimKind::Dynamic, -1, 0u});
            }
            return true;
        }
        if (pt.dims.size() != at.dims.size()) return false;
        for (keel::usize i = 0; i < pt.dims.size(); ++i) {
            if (pt.dims[i].kind == NkShapeDimKind::Param) {
                if (const NkShapeDim *bd = dimSubst.get(pt.dims[i].paramIdx)) {
                    if (bd->kind == NkShapeDimKind::Fixed && at.dims[i].kind == NkShapeDimKind::Fixed
                        && bd->fixedVal != at.dims[i].fixedVal)
                        return false;
                } else {
                    dimSubst.put(pt.dims[i].paramIdx, at.dims[i]);
                }
            } else if (pt.dims[i].kind == NkShapeDimKind::Fixed && at.dims[i].kind == NkShapeDimKind::Fixed
                       && pt.dims[i].fixedVal != at.dims[i].fixedVal) {
                return false;
            }
        }
        return true;
    }
    if ((pt.kind == NkSemTypeKind::List && at.kind == NkSemTypeKind::List)
        || (pt.kind == NkSemTypeKind::Range && at.kind == NkSemTypeKind::Range)
        || (pt.kind == NkSemTypeKind::Iter && at.kind == NkSemTypeKind::Iter)
        || (pt.kind == NkSemTypeKind::Box && at.kind == NkSemTypeKind::Box)) {
        return unifyType(pt.elemType, at.elemType, typeSubst, dimSubst, nullptr);
    }
    if (pt.kind == NkSemTypeKind::Dict && at.kind == NkSemTypeKind::Dict) {
        return unifyType(pt.elemType, at.elemType, typeSubst, dimSubst, nullptr)
            && unifyType(pt.valType, at.valType, typeSubst, dimSubst, nullptr);
    }
    if (pt.kind == NkSemTypeKind::Fn && at.kind == NkSemTypeKind::Fn) {
        if (pt.isDynamicFn || at.isDynamicFn) return true;
        if (pt.fnParams.size() != at.fnParams.size()) return false;
        for (keel::usize i = 0; i < pt.fnParams.size(); ++i) {
            if (!unifyType(pt.fnParams[i].type, at.fnParams[i].type, typeSubst, dimSubst, nullptr))
                return false;
        }
        // Return-only generic R may unify with void (e.g. Mutex.withLock).
        if (pt.returnTypes.size() == 1u && at.returnTypes.empty()) {
            const NkSemType &rt = prog.types.get(pt.returnTypes[0]);
            if (rt.kind == NkSemTypeKind::TypeParam && !rt.isDimParam) {
                typeSubst.put(rt.paramIdx, kNkTypeVoid);
                return true;
            }
        }
        if (pt.returnTypes.size() != at.returnTypes.size()) return false;
        for (keel::usize i = 0; i < pt.returnTypes.size(); ++i) {
            if (!unifyType(pt.returnTypes[i], at.returnTypes[i], typeSubst, dimSubst, nullptr))
                return false;
        }
        return true;
    }
    if (pt.kind == NkSemTypeKind::Struct && at.kind == NkSemTypeKind::Struct) {
        if (pt.defIdx == at.defIdx) return true;
        const auto &ps = prog.types.structInfo(pt.defIdx);
        const auto &as = prog.types.structInfo(at.defIdx);
        if (ps.moduleId == as.moduleId && ps.name.as_ref() == as.name.as_ref()
            && ps.typeArgs.size() == as.typeArgs.size()
            && ps.dimArgs.size() == as.dimArgs.size()) {
            for (keel::usize i = 0; i < ps.typeArgs.size(); ++i) {
                if (!unifyType(ps.typeArgs[i], as.typeArgs[i], typeSubst, dimSubst, nullptr))
                    return false;
            }
            for (keel::usize i = 0; i < ps.dimArgs.size(); ++i) {
                if (ps.dimArgs[i].kind == NkShapeDimKind::Param) {
                    if (const NkShapeDim *bd = dimSubst.get(ps.dimArgs[i].paramIdx)) {
                        if (bd->kind == NkShapeDimKind::Fixed && as.dimArgs[i].kind == NkShapeDimKind::Fixed
                            && bd->fixedVal != as.dimArgs[i].fixedVal)
                            return false;
                    } else {
                        dimSubst.put(ps.dimArgs[i].paramIdx, as.dimArgs[i]);
                    }
                } else if (ps.dimArgs[i].kind == NkShapeDimKind::Fixed && as.dimArgs[i].kind == NkShapeDimKind::Fixed
                           && ps.dimArgs[i].fixedVal != as.dimArgs[i].fixedVal) {
                    return false;
                }
            }
            return true;
        }
        return false;
    }
    return nkCanImplicitlyConvert(prog.types, actual, pattern, actualConst);
}

NkTypeId NkResolverCtx::substituteType(NkTypeId ty,
                                       const keel::HashMap<keel::u32, NkTypeId> &typeSubst,
                                       const keel::HashMap<keel::u32, NkShapeDim> &dimSubst)
{
    if (ty == kNkTypeInvalid) return kNkTypeInvalid;
    const NkSemType &t = prog.types.get(ty);
    switch (t.kind) {
    case NkSemTypeKind::TypeParam:
        if (!t.isDimParam) {
            if (const NkTypeId *r = typeSubst.get(t.paramIdx)) return *r;
        }
        return ty;
    case NkSemTypeKind::Mat: {
        const NkTypeId el = substituteType(t.elemType, typeSubst, dimSubst);
        keel::SmallArray<NkShapeDim, 4> dims;
        for (const auto &d : t.dims) {
            if (d.kind == NkShapeDimKind::Param) {
                if (const NkShapeDim *rd = dimSubst.get(d.paramIdx)) dims.push_back(*rd);
                else dims.push_back(d);
            } else {
                dims.push_back(d);
            }
        }
        return prog.types.makeMat(el, dims.as_ref());
    }
    case NkSemTypeKind::List: return prog.types.makeList(substituteType(t.elemType, typeSubst, dimSubst));
    case NkSemTypeKind::Dict:
        return prog.types.makeDict(substituteType(t.elemType, typeSubst, dimSubst),
                                   substituteType(t.valType, typeSubst, dimSubst));
    case NkSemTypeKind::Range: return prog.types.makeRange(substituteType(t.elemType, typeSubst, dimSubst));
    case NkSemTypeKind::Iter: return prog.types.makeIter(substituteType(t.elemType, typeSubst, dimSubst));
    case NkSemTypeKind::Opt: return prog.types.makeOpt(substituteType(t.elemType, typeSubst, dimSubst));
    case NkSemTypeKind::Ref:
        return t.isDynamicRef ? ty : prog.types.makeRef(substituteType(t.elemType, typeSubst, dimSubst));
    case NkSemTypeKind::Box: return prog.types.makeBox(substituteType(t.elemType, typeSubst, dimSubst));
    case NkSemTypeKind::Fn: {
        if (t.isDynamicFn) return ty;
        keel::Array<NkSemFnParam> ps;
        for (const auto &p : t.fnParams) {
            NkSemFnParam np;
            np.name = p.name.clone(alloc);
            np.type = substituteType(p.type, typeSubst, dimSubst);
            np.hasDefault = p.hasDefault;
            ps.push_back(keel::move(np));
        }
        keel::SmallArray<NkTypeId, 2> rs;
        for (NkTypeId r : t.returnTypes) rs.push_back(substituteType(r, typeSubst, dimSubst));
        return prog.types.makeFn(ps.as_ref(), rs.as_ref(), false);
    }
    case NkSemTypeKind::ExtHandle: {
        keel::SmallArray<NkTypeId, 2> args;
        for (NkTypeId a : t.typeArgs) args.push_back(substituteType(a, typeSubst, dimSubst));
        return prog.types.makeExtHandle(t.handleTag.as_ref(), args.as_ref());
    }
    case NkSemTypeKind::Struct: {
        const NkSemStructInfo &si = prog.types.structInfo(t.defIdx);
        if (!si.isGenericTemplate && si.typeArgs.empty() && si.dimArgs.empty()) return ty;
        const NkModuleId defModId = si.moduleId;
        const NkSymbolId tmplSym = si.templateSymId;
        keel::u32 baseDefIdx = t.defIdx;
        if (defModId < prog.modules.size() && tmplSym != kNkInvalidId
            && tmplSym < prog.modules[defModId].symbols.size()) {
            const NkTypeId baseTy = prog.modules[defModId].symbols[tmplSym].type;
            if (prog.types.get(baseTy).kind == NkSemTypeKind::Struct)
                baseDefIdx = prog.types.get(baseTy).defIdx;
        }
        bool hasParam = false;
        keel::Array<NkTypeId> newTargs;
        keel::Array<NkShapeDim> newDargs;
        if (si.isGenericTemplate) {
            const NkStmt *decl = (defModId < prog.modules.size()
                                  && si.defStmtIdx < prog.modules[defModId].parse.module.items.size())
                ? prog.modules[defModId].parse.module.items[si.defStmtIdx].get() : nullptr;
            if (!decl || decl->typeParams.empty()) return ty;
            for (keel::usize pi = 0; pi < decl->typeParams.size(); ++pi) {
                const keel::u32 id = keel::as<keel::u32>(pi);
                if (const NkTypeId *rt = typeSubst.get(id)) {
                    newTargs.push_back(*rt);
                    newDargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
                    hasParam = true;
                } else if (const NkShapeDim *rd = dimSubst.get(id)) {
                    newTargs.push_back(kNkTypeInvalid);
                    newDargs.push_back(*rd);
                    hasParam = true;
                } else {
                    return ty;
                }
            }
            return hasParam ? instantiateStructResolved(defModId, baseDefIdx, newTargs.as_ref(), newDargs.as_ref()) : ty;
        }
        for (NkTypeId a : si.typeArgs) {
            const NkTypeId sa = substituteType(a, typeSubst, dimSubst);
            if (sa != a) hasParam = true;
            newTargs.push_back(sa);
        }
        for (const auto &d : si.dimArgs) {
            if (d.kind == NkShapeDimKind::Param) {
                if (const NkShapeDim *rd = dimSubst.get(d.paramIdx)) {
                    newDargs.push_back(*rd);
                    hasParam = true;
                } else {
                    newDargs.push_back(d);
                }
            } else {
                newDargs.push_back(d);
            }
        }
        return hasParam ? instantiateStructResolved(defModId, baseDefIdx, newTargs.as_ref(), newDargs.as_ref()) : ty;
    }
    default:
        return ty;
    }
}

bool NkResolverCtx::isShadowingTypeParam(keel::StringRef name) const noexcept
{
    return currentTypeParamMap.contains(name)
        || concreteTypeParams.contains(name)
        || concreteDimParams.contains(name);
}

NkTypeId NkResolverCtx::instantiateStructResolved(NkModuleId defModId, keel::u32 baseDefIdx,
                                                  keel::ArrayRef<NkTypeId> targs,
                                                  keel::ArrayRef<NkShapeDim> dargs)
{
    if (baseDefIdx >= prog.types.typeCount()) return kNkTypeInvalid;
    const keel::String baseName = prog.types.structInfo(baseDefIdx).name.clone(alloc);
    if (const NkTypeId ex = prog.types.lookupStruct(defModId, baseName.as_ref(), targs, dargs);
        ex != kNkTypeInvalid)
        return ex;

    // Copy template fields/methods metadata before registering (vector may reallocate).
    const NkSemStructInfo baseCopy = [&]() {
        const NkSemStructInfo &src = prog.types.structInfo(baseDefIdx);
        NkSemStructInfo c;
        c.moduleId = src.moduleId;
        c.defStmtIdx = src.defStmtIdx;
        c.isPub = src.isPub;
        c.name = src.name.clone(alloc);
        c.isGenericTemplate = false;
        c.templateSymId = src.templateSymId;
        for (const auto &f : src.fields) {
            NkSemStructField cf;
            cf.name = f.name.clone(alloc);
            cf.type = f.type;
            cf.hasDefault = f.hasDefault;
            cf.isCallbackField = f.isCallbackField;
            c.fields.push_back(keel::move(cf));
        }
        for (const auto &m : src.methods) {
            NkSemStructMethod cm;
            cm.name = m.name.clone(alloc);
            cm.methodSymId = m.methodSymId;
            cm.fnType = m.fnType;
            cm.takesSelf = m.takesSelf;
            cm.takesSelfRef = m.takesSelfRef;
            cm.isGeneric = m.isGeneric;
            c.methods.push_back(keel::move(cm));
        }
        return c;
    }();

    NkSemStructInfo instInfo;
    instInfo.moduleId = baseCopy.moduleId;
    instInfo.defStmtIdx = baseCopy.defStmtIdx;
    instInfo.isPub = baseCopy.isPub;
    instInfo.name = baseCopy.name.clone(alloc);
    instInfo.isGenericTemplate = false;
    instInfo.templateSymId = baseCopy.templateSymId;
    for (NkTypeId a : targs) instInfo.typeArgs.push_back(a);
    for (const auto &d : dargs) instInfo.dimArgs.push_back(d);
    const NkTypeId newStructTy = prog.types.registerStruct(keel::move(instInfo));

    keel::HashMap<keel::u32, NkTypeId> tsub;
    keel::HashMap<keel::u32, NkShapeDim> dsub;
    const NkStmt *decl = (defModId < prog.modules.size()
                          && baseCopy.defStmtIdx < prog.modules[defModId].parse.module.items.size())
        ? prog.modules[defModId].parse.module.items[baseCopy.defStmtIdx].get() : nullptr;
    if (decl) {
        for (keel::usize pi = 0; pi < decl->typeParams.size(); ++pi) {
            if (pi < targs.size() && targs[pi] != kNkTypeInvalid)
                tsub.put(keel::as<keel::u32>(pi), targs[pi]);
            if (pi < dargs.size() && (pi >= targs.size() || targs[pi] == kNkTypeInvalid))
                dsub.put(keel::as<keel::u32>(pi), dargs[pi]);
        }
    }

    keel::Array<NkSemStructField> newFields;
    for (const auto &f : baseCopy.fields) {
        NkSemStructField nf;
        nf.name = f.name.clone(alloc);
        nf.type = substituteType(f.type, tsub, dsub);
        nf.hasDefault = f.hasDefault;
        nf.isCallbackField = (prog.types.get(nf.type).kind == NkSemTypeKind::Fn);
        newFields.push_back(keel::move(nf));
    }
    keel::Array<NkSemStructMethod> newMethods;
    for (const auto &m : baseCopy.methods) {
        NkSemStructMethod nm;
        nm.name = m.name.clone(alloc);
        nm.methodSymId = m.methodSymId;
        nm.takesSelf = m.takesSelf;
        nm.takesSelfRef = m.takesSelfRef;
        nm.isGeneric = m.isGeneric;
        const NkTypeId subFn = substituteType(m.fnType, tsub, dsub);
        const NkSemType &ft = prog.types.get(subFn);
        keel::Array<NkSemFnParam> fps;
        for (keel::usize pi = 0; pi < ft.fnParams.size(); ++pi) {
            NkSemFnParam fp;
            fp.name = ft.fnParams[pi].name.clone(alloc);
            fp.hasDefault = ft.fnParams[pi].hasDefault;
            if (pi == 0u && m.takesSelf) {
                fp.type = m.takesSelfRef ? prog.types.makeRef(newStructTy, false) : newStructTy;
            } else {
                fp.type = ft.fnParams[pi].type;
            }
            fps.push_back(keel::move(fp));
        }
        nm.fnType = prog.types.makeFn(fps.as_ref(), ft.returnTypes.as_ref(), ft.isDynamicFn);
        newMethods.push_back(keel::move(nm));
    }
    auto &dst = prog.types.structInfoMut(prog.types.get(newStructTy).defIdx);
    dst.fields = keel::move(newFields);
    dst.methods = keel::move(newMethods);
    return newStructTy;
}

NkTypeId NkResolverCtx::instantiateStruct(NkModuleId defModId, NkSymbolId structSymId,
                                          keel::ArrayRef<NkTypeOrDim> astArgs,
                                          NkModuleId callerModId, const NkSpan &sp,
                                          bool reportErrors)
{
    if (defModId >= prog.modules.size() || structSymId >= prog.modules[defModId].symbols.size())
        return kNkTypeInvalid;
    const NkSymbol &sym = prog.modules[defModId].symbols[structSymId];
    const NkTypeId baseTy = sym.type;
    if (sym.declStmtIdx == kNkInvalidId
        || sym.declStmtIdx >= prog.modules[defModId].parse.module.items.size())
        return baseTy;
    const NkStmt *decl = prog.modules[defModId].parse.module.items[sym.declStmtIdx].get();
    if (!decl || decl->typeParams.empty()) {
        if (!astArgs.empty() && reportErrors)
            emitError(sp, "nk:resolve:unexpected_type_args",
                      keel::format("Non-generic struct '{}' does not accept '<...>' arguments", sym.name).as_ref());
        return baseTy;
    }
    if (astArgs.empty() && reportErrors) {
        bool anyReq = false;
        for (const auto &tp : decl->typeParams) {
            if (!tp.hasDefault) { anyReq = true; break; }
        }
        if (anyReq) {
            emitError(sp, "nk:resolve:missing_type_arg",
                      keel::format("Missing required type arguments for generic struct '{}'", sym.name).as_ref());
            return baseTy;
        }
    }
    if (astArgs.size() > decl->typeParams.size() && reportErrors) {
        emitError(sp, "nk:resolve:too_many_type_args",
                  keel::format("Too many type arguments for generic struct '{}'", sym.name).as_ref());
    }

    keel::Array<NkTypeId> targs;
    keel::Array<NkShapeDim> dargs;
    keel::HashMap<keel::u32, NkTypeId> tsub;
    keel::HashMap<keel::u32, NkShapeDim> dsub;
    bool allConcrete = true;
    for (keel::usize i = 0; i < decl->typeParams.size(); ++i) {
        const NkTypeOrDim *src = nullptr;
        NkModuleId srcMod = callerModId;
        if (i < astArgs.size()) {
            src = &astArgs[i];
        } else if (decl->typeParams[i].hasDefault) {
            src = &decl->typeParams[i].defaultVal;
            srcMod = defModId;
        } else {
            if (reportErrors)
                emitError(sp, "nk:resolve:missing_type_arg",
                          keel::format("Missing required type argument '{}' for struct '{}'",
                                       decl->typeParams[i].name, decl->name).as_ref());
            targs.push_back(kNkTypeAny);
            dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
            continue;
        }
        if (src->kind == NkTypeOrDimKind::IntDim) {
            const NkShapeDim d{NkShapeDimKind::Fixed, keel::as<keel::i64>(src->intDim), 0u};
            dsub.put(keel::as<keel::u32>(i), d);
            dargs.push_back(d);
            targs.push_back(kNkTypeInvalid);
        } else if (src->kind == NkTypeOrDimKind::Wildcard) {
            const NkShapeDim d{NkShapeDimKind::Dynamic, -1, 0u};
            dsub.put(keel::as<keel::u32>(i), d);
            dargs.push_back(d);
            targs.push_back(kNkTypeInvalid);
        } else if (src->typeArg && src->typeArg->kind == NkTypeKind::Named
                   && src->typeArg->path.size() == 1u && src->typeArg->args.empty()) {
            const keel::StringRef nm = src->typeArg->path[0].as_ref();
            if (const NkShapeDim *cd = concreteDimParams.get(nm)) {
                dsub.put(keel::as<keel::u32>(i), *cd);
                dargs.push_back(*cd);
                targs.push_back(kNkTypeInvalid);
            } else if (const NkSymbol *cs = findTopSymbol(srcMod, nm);
                       cs && cs->constVal.kind == NkConstKind::Int) {
                const NkShapeDim d{NkShapeDimKind::Fixed, cs->constVal.i64Val, 0u};
                dsub.put(keel::as<keel::u32>(i), d);
                dargs.push_back(d);
                targs.push_back(kNkTypeInvalid);
            } else {
                const NkTypeId t = resolveTypeAst(srcMod, src->typeArg.get(), false, false, reportErrors);
                if (prog.types.get(t).kind == NkSemTypeKind::TypeParam) allConcrete = false;
                tsub.put(keel::as<keel::u32>(i), t);
                targs.push_back(t);
                dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
            }
        } else {
            const NkTypeId t = resolveTypeAst(srcMod, src->typeArg.get(), false, false, reportErrors);
            if (prog.types.get(t).kind == NkSemTypeKind::TypeParam) allConcrete = false;
            tsub.put(keel::as<keel::u32>(i), t);
            targs.push_back(t);
            dargs.push_back({NkShapeDimKind::Dynamic, -1, 0u});
        }
    }
    keel::discard(allConcrete);
    const keel::u32 baseDefIdx = prog.types.get(baseTy).defIdx;
    return instantiateStructResolved(defModId, baseDefIdx, targs.as_ref(), dargs.as_ref());
}

keel::u32 NkResolverCtx::recordMonomorph(NkModuleId modId, NkSymbolId symId,
                                         keel::ArrayRef<NkTypeId> targs,
                                         keel::ArrayRef<NkShapeDim> dargs,
                                         NkTypeId concreteFnType)
{
    if (inUninstantiatedGeneric) return kNkInvalidId;
    for (NkTypeId t : targs) {
        if (t != kNkTypeInvalid && prog.types.get(t).kind == NkSemTypeKind::TypeParam)
            return kNkInvalidId;
    }
    for (const auto &d : dargs) {
        if (d.kind == NkShapeDimKind::Param) return kNkInvalidId;
    }
    keel::u64 h = keel::hash_combine(nkPairKey(modId, symId), concreteFnType);
    for (NkTypeId t : targs) h = keel::hash_combine(h, t);
    for (const auto &d : dargs) h = keel::hash_combine(h, keel::as<keel::u64>(d.fixedVal));
    if (const keel::u32 *ex = monomorphMap.get(h)) return *ex;
    const keel::u32 id = keel::as<keel::u32>(prog.monomorphs.size());
    NkMonomorphInst inst;
    inst.instId = id;
    inst.originModuleId = modId;
    inst.originSymId = symId;
    keel::String baseName = (modId < prog.modules.size() && symId < prog.modules[modId].symbols.size())
        ? prog.modules[modId].symbols[symId].name.clone(alloc)
        : keel::String::from("gen", alloc);
    inst.mangledName = keel::format("{}__{}", baseName, id);
    for (NkTypeId t : targs) inst.typeArgs.push_back(t);
    for (const auto &d : dargs) inst.dimArgs.push_back(d);
    inst.concreteFnType = concreteFnType;
    prog.monomorphs.push_back(keel::move(inst));
    monomorphMap.put(h, id);
    return id;
}

keel::u32 NkResolverCtx::recordMethodMonomorph(NkModuleId modId, NkSymbolId structSymId,
                                               keel::u32 methodIdx, NkTypeId ownerStructTy,
                                               keel::ArrayRef<NkTypeId> targs,
                                               keel::ArrayRef<NkShapeDim> dargs,
                                               NkTypeId concreteFnType)
{
    if (inUninstantiatedGeneric) return kNkInvalidId;
    for (NkTypeId t : targs) {
        if (t != kNkTypeInvalid && prog.types.get(t).kind == NkSemTypeKind::TypeParam)
            return kNkInvalidId;
    }
    for (const auto &d : dargs) {
        if (d.kind == NkShapeDimKind::Param) return kNkInvalidId;
    }
    keel::u64 h = keel::hash_combine(nkPairKey(modId, structSymId), nkPairKey(methodIdx, ownerStructTy));
    h = keel::hash_combine(h, concreteFnType);
    for (NkTypeId t : targs) h = keel::hash_combine(h, t);
    for (const auto &d : dargs) h = keel::hash_combine(h, keel::as<keel::u64>(d.fixedVal));
    if (const keel::u32 *ex = monomorphMap.get(h)) return *ex;
    const keel::u32 id = keel::as<keel::u32>(prog.monomorphs.size());
    NkMonomorphInst inst;
    inst.instId = id;
    inst.originModuleId = modId;
    inst.originSymId = structSymId;
    inst.originMethodIdx = methodIdx;
    inst.ownerStructType = ownerStructTy;
    inst.mangledName = keel::format("m__{}_{}", methodIdx, id);
    for (NkTypeId t : targs) inst.typeArgs.push_back(t);
    for (const auto &d : dargs) inst.dimArgs.push_back(d);
    inst.concreteFnType = concreteFnType;
    prog.monomorphs.push_back(keel::move(inst));
    monomorphMap.put(h, id);
    return id;
}

void NkResolverCtx::instantiatePendingMonomorphs()
{
    for (keel::usize idx = 0u; idx < prog.monomorphs.size(); ++idx) {
        if (prog.monomorphs[idx].bodyResolved) continue;
        prog.monomorphs[idx].bodyResolved = true;
        const NkModuleId modId = prog.monomorphs[idx].originModuleId;
        const NkSymbolId symId = prog.monomorphs[idx].originSymId;
        const keel::u32 methodIdx = prog.monomorphs[idx].originMethodIdx;
        const NkTypeId ownerTy = prog.monomorphs[idx].ownerStructType;
        const NkTypeId concFnTy = prog.monomorphs[idx].concreteFnType;
        if (modId >= prog.modules.size() || symId >= prog.modules[modId].symbols.size()) continue;
        const keel::u32 declIdx = prog.modules[modId].symbols[symId].declStmtIdx;
        if (declIdx == kNkInvalidId || declIdx >= prog.modules[modId].parse.module.items.size()) continue;
        NkStmt *decl = prog.modules[modId].parse.module.items[declIdx].get();
        if (!decl) continue;

        NkExpr *fnLit = nullptr;
        keel::Array<keel::String> paramNames;
        bool isMethodByVal = false;
        if (methodIdx != kNkInvalidId) {
            if (methodIdx >= decl->structMethods.size()) continue;
            auto &md = decl->structMethods[methodIdx];
            fnLit = md.fnLit.get();
            for (const auto &tp : decl->typeParams) paramNames.push_back(tp.name.clone(alloc));
            for (const auto &tp : md.typeParams) paramNames.push_back(tp.name.clone(alloc));
            if (fnLit && !fnLit->params.empty() && fnLit->params[0].name.as_ref() == "self") {
                isMethodByVal = !(fnLit->params[0].type && fnLit->params[0].type->kind == NkTypeKind::Ref);
            }
        } else {
            fnLit = decl->expr.get();
            for (const auto &tp : decl->typeParams) paramNames.push_back(tp.name.clone(alloc));
        }
        if (!fnLit) continue;

        keel::Array<NkTypeId> targsCopy;
        keel::Array<NkShapeDim> dargsCopy;
        for (NkTypeId t : prog.monomorphs[idx].typeArgs) targsCopy.push_back(t);
        for (const auto &d : prog.monomorphs[idx].dimArgs) dargsCopy.push_back(d);

        const keel::u32 savedMono = activeMonomorphId;
        const bool savedInGen = inUninstantiatedGeneric;
        keel::Array<keel::String> sTpKeys, sCtKeys, sCdKeys;
        keel::Array<keel::u32> sTpVals;
        keel::Array<NkTypeId> sCtVals;
        keel::Array<NkShapeDim> sCdVals;
        for (const auto &kv : currentTypeParamMap) { sTpKeys.push_back(kv.key.clone()); sTpVals.push_back(kv.value); }
        for (const auto &kv : concreteTypeParams) { sCtKeys.push_back(kv.key.clone()); sCtVals.push_back(kv.value); }
        for (const auto &kv : concreteDimParams) { sCdKeys.push_back(kv.key.clone()); sCdVals.push_back(kv.value); }

        activeMonomorphId = keel::as<keel::u32>(idx);
        inUninstantiatedGeneric = false;
        currentTypeParamMap.clear();
        concreteTypeParams.clear();
        concreteDimParams.clear();
        for (keel::usize pi = 0; pi < paramNames.size(); ++pi) {
            if (pi < targsCopy.size() && targsCopy[pi] != kNkTypeInvalid) {
                concreteTypeParams.put(paramNames[pi].clone(alloc), targsCopy[pi]);
            }
            if (pi < dargsCopy.size()) {
                if (pi >= targsCopy.size() || targsCopy[pi] == kNkTypeInvalid)
                    concreteDimParams.put(paramNames[pi].clone(alloc), dargsCopy[pi]);
            }
        }

        NkFnContext fctx;
        fctx.fnDepth = 1u;
        fctx.isModuleFn = true;
        fctx.isMethodByValueSelf = isMethodByVal;
        fctx.currentFnDecl = decl;
        const NkSemType &ft = prog.types.get(concFnTy);
        for (keel::usize pi = 0; pi < fnLit->params.size(); ++pi) {
            const auto &p = fnLit->params[pi];
            if (p.name.as_ref() == "_") continue;
            NkLocalBinding lb;
            lb.name = p.name.clone(alloc);
            lb.kind = NkSymbolKind::Param;
            lb.baseType = (pi < ft.fnParams.size()) ? ft.fnParams[pi].type : kNkTypeAny;
            if (pi == 0u && p.name.as_ref() == "self" && ownerTy != kNkTypeInvalid) {
                lb.baseType = isMethodByVal ? ownerTy : prog.types.makeRef(ownerTy, false);
            }
            lb.flowType = lb.baseType;
            lb.isAssigned = true;
            lb.isRead = true;
            lb.fnDepth = 1u;
            lb.span = p.span;
            fctx.locals.push_back(keel::move(lb));
        }
        for (NkTypeId rt : ft.returnTypes) {
            if (rt != kNkTypeVoid) fctx.expectedReturns.push_back(rt);
        }
        fctx.hasExplicitReturn = !fnLit->returnTypes.empty() && !fctx.expectedReturns.empty();
        NkTypeId ut = kNkTypeVoid; bool div = false;
        keel::discard(resolveBlock(modId, fctx, fnLit->body, false, kNkTypeInvalid, ut, div));
        if (fctx.hasExplicitReturn && !div) {
            emitError(decl->span, "nk:resolve:missing_return",
                      keel::format("Function '{}' must return a value on all control-flow paths",
                                   decl->name).as_ref());
        }
        if (fctx.isMethodByValueSelf && fctx.selfMutatedUnreturned) {
            emitError(fctx.selfMutSpan, "nk:resolve:lost_self_mutation",
                      "Mutation of by-value 'self' is lost on return; change parameter to 'self: ref' or add 'return self;'");
        }

        activeMonomorphId = savedMono;
        inUninstantiatedGeneric = savedInGen;
        currentTypeParamMap.clear();
        concreteTypeParams.clear();
        concreteDimParams.clear();
        for (keel::usize k = 0; k < sTpKeys.size(); ++k) currentTypeParamMap.put(keel::move(sTpKeys[k]), sTpVals[k]);
        for (keel::usize k = 0; k < sCtKeys.size(); ++k) concreteTypeParams.put(keel::move(sCtKeys[k]), sCtVals[k]);
        for (keel::usize k = 0; k < sCdKeys.size(); ++k) concreteDimParams.put(keel::move(sCdKeys[k]), sCdVals[k]);
    }
}

bool NkResolverCtx::evalStaticIsa(NkTypeId valType, NkTypeId targetType, bool &outResult) const noexcept
{
    if (valType == kNkTypeInvalid || targetType == kNkTypeInvalid) return false;
    const NkSemType &vt = prog.types.get(valType);
    const NkSemType &tt = prog.types.get(targetType);
    if (vt.kind == NkSemTypeKind::Any || vt.kind == NkSemTypeKind::TypeParam
        || tt.kind == NkSemTypeKind::TypeParam)
        return false;
    if (vt.kind == NkSemTypeKind::Opt) {
        if (targetType == kNkTypeNone) return false;
        return false; // runtime check needed for opt<T>
    }
    if (targetType == kNkTypeAny) { outResult = true; return true; }
    if (vt.kind == NkSemTypeKind::Mat && tt.kind == NkSemTypeKind::Mat) {
        if (tt.elemType != kNkTypeAny && vt.elemType != tt.elemType) { outResult = false; return true; }
        if (tt.dims.empty()) { outResult = true; return true; }
        if (vt.dims.empty()) return false;
        if (vt.dims.size() != tt.dims.size()) { outResult = false; return true; }
        for (keel::usize i = 0; i < vt.dims.size(); ++i) {
            if (tt.dims[i].kind == NkShapeDimKind::Fixed) {
                if (vt.dims[i].kind != NkShapeDimKind::Fixed) return false;
                if (vt.dims[i].fixedVal != tt.dims[i].fixedVal) { outResult = false; return true; }
            }
        }
        outResult = true;
        return true;
    }
    outResult = (valType == targetType);
    return true;
}

} // namespace numkit
