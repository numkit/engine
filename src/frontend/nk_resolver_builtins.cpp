#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>

namespace numkit {

void NkResolverCtx::checkFmtString(keel::StringRef fmtStr, const NkSpan &sp,
                                   keel::ArrayRef<NkTypeId> argTypes)
{
    keel::usize argIdx = 0u;
    for (keel::usize i = 0; i < fmtStr.size(); ++i) {
        if (fmtStr[i] == '{') {
            if (i + 1u < fmtStr.size() && fmtStr[i + 1u] == '{') { ++i; continue; }
            const keel::usize close = fmtStr.find('}', i + 1u);
            if (close == keel::npos) {
                emitError(sp, "nk:resolve:invalid_fmt", "Unclosed '{' in fmt() template string");
                return;
            }
            const keel::StringRef spec = fmtStr.substr(i + 1u, close - (i + 1u));
            if (argIdx >= argTypes.size()) {
                emitError(sp, "nk:resolve:fmt_arg_count", "Not enough arguments for fmt() placeholders");
                return;
            }
            const NkTypeId at = argTypes[argIdx++];
            const bool isTypedFmt = !spec.empty() && spec != ":?";
            if (isTypedFmt && at != kNkTypeAny && at != kNkTypeInvalid && !prog.types.isScalar(at)) {
                emitError(sp, "nk:resolve:fmt_non_scalar",
                          keel::format("Format specifier '{{{}}}' requires a scalar argument, got '{}'",
                                       spec, prog.types.format(at)).as_ref());
            }
            i = close;
        } else if (fmtStr[i] == '}') {
            if (i + 1u < fmtStr.size() && fmtStr[i + 1u] == '}') { ++i; continue; }
            emitError(sp, "nk:resolve:invalid_fmt", "Unmatched '}' in fmt() template string (escape as '}}')");
            return;
        }
    }
    if (argIdx != argTypes.size()) {
        emitError(sp, "nk:resolve:fmt_arg_count",
                  keel::format("fmt() has {} placeholder(s) but {} argument(s)", argIdx, argTypes.size()).as_ref());
    }
}


NkResolvedExprInfo NkResolverCtx::resolveBuiltinCall(NkModuleId modId, NkFnContext *fnCtx,
                                                     NkExpr *e, const NkBuiltinFnSpec *spec,
                                                     keel::StringRef modName, NkTypeId expectedType)
{
    NkResolvedExprInfo info;
    if (!e->argRows.empty() && e->argRows[0].meta.hasAmbiguousGeneric)
        keel::discard(resolveAmbiguousCallRow(modId, fnCtx, e->argRows[0]));

    // Validate pos_after_named, duplicate_arg, named args, and arity on builtins (§2.4.1).
    const bool openOptMod = (modName == "ui" || modName == "plot" || modName == "ode" || modName == "optim");
    if (!e->argRows.empty()) {
        const auto &row = e->argRows[0];
        bool seenNamed = false;
        keel::HashMap<keel::String, keel::u8> seenNames;
        keel::usize posCount = 0u;
        for (const auto &arg : row.args) {
            if (!arg.name.empty()) {
                seenNamed = true;
                if (seenNames.contains(arg.name.as_ref())) {
                    emitError(arg.span, "nk:resolve:duplicate_arg",
                              keel::format("Duplicate named argument '.{}'", arg.name).as_ref());
                } else {
                    seenNames.put(arg.name.clone(), keel::u8{1});
                }
                if (!spec->isVariadic && !openOptMod && spec->paramCount > 0u) {
                    bool known = false;
                    for (keel::u8 pi = 0u; pi < spec->paramCount; ++pi) {
                        if (spec->paramNames[pi] == arg.name.as_ref()) { known = true; break; }
                    }
                    if (!known) {
                        emitError(arg.span, "nk:resolve:unknown_named_arg",
                                  keel::format("Unknown named argument '.{}' for '{}'", arg.name, spec->name).as_ref());
                    }
                }
            } else {
                if (seenNamed)
                    emitError(arg.span, "nk:resolve:pos_after_named",
                              "Positional argument cannot follow a named argument");
                ++posCount;
            }
        }
        const keel::i32 totalArgs = keel::as<keel::i32>(row.args.size());
        if (!spec->isVariadic && !spec->acceptsNamedOpts) {
            if (spec->maxArgs >= 0 && totalArgs > spec->maxArgs) {
                emitError(e->span, "nk:resolve:too_many_args",
                          keel::format("Too many arguments to '{}': expected at most {}, got {}",
                                       spec->name, spec->maxArgs, totalArgs).as_ref());
            }
            if (totalArgs < spec->minArgs) {
                emitError(e->span, "nk:resolve:missing_arg",
                          keel::format("Too few arguments to '{}': expected at least {}, got {}",
                                       spec->name, spec->minArgs, totalArgs).as_ref());
            }
        }
        keel::discard(posCount);
    }

    // Handle isa<Target>(T) before resolving arg0 so type params aren't flagged as values (§8.7.1).
    if (spec->kind == NkBuiltinKind::TypeIntrinsic && spec->name == "isa"
        && e->lhs && !e->lhs->typeArgs.empty() && !e->argRows.empty() && !e->argRows[0].args.empty()) {
        const NkExpr *a0 = e->argRows[0].args[0].value.get();
        if (a0 && a0->kind == NkExprKind::Ident) {
            const keel::StringRef nm = a0->strVal.as_ref();
            NkTypeId srcTy = kNkTypeInvalid;
            if (const NkTypeId *ct = concreteTypeParams.get(nm)) srcTy = *ct;
            else if (const keel::u32 *pid = currentTypeParamMap.get(nm))
                srcTy = prog.types.makeTypeParam(*pid, false);
            else if (lookupNkBuiltinScalarType(nm) != kNkTypeInvalid)
                srcTy = lookupNkBuiltinScalarType(nm);
            if (srcTy != kNkTypeInvalid) {
                const NkTypeId tgt = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
                bool res = false;
                if (evalStaticIsa(srcTy, tgt, res)) {
                    info.staticIsaKnown = true;
                    info.staticIsaResult = res;
                }
                info.type = kNkTypeBool;
                return info;
            }
        }
    }

    // Handle task.spawn, task.parMap, task.every, task.Channel & task.Mutex BEFORE generic arg loop (§11.1).
    if (modName == "task" && (spec->name == "spawn" || spec->name == "parMap" || spec->name == "every"
                              || spec->name == "Channel" || spec->name == "Mutex")) {
        auto checkTaskCb = [&](NkExpr *cbArg, NkTypeId expCbTy) -> NkTypeId {
            if (!cbArg) return kNkTypeInvalid;
            if (cbArg->kind == NkExprKind::FnLit) {
                const NkResolvedExprInfo cbi = resolveFnLit(modId, fnCtx, cbArg, expCbTy, false, nullptr, true);
                return cbi.type;
            }
            const NkResolvedExprInfo cbi = resolveExpr(modId, fnCtx, cbArg, expCbTy);
            if (cbArg->kind == NkExprKind::Ident) {
                if (const NkSymbol *sym = findTopSymbol(modId, cbArg->strVal.as_ref())) {
                    if (sym->kind == NkSymbolKind::ModuleFn || sym->kind == NkSymbolKind::LocalFn) {
                        if (doesFnCallMFile(modId, sym->id))
                            emitError(cbArg->span, "nk:resolve:mfile_in_task",
                                      "Calling .m code inside 'task.spawn' or 'task.parMap' is forbidden in v1.0");
                        return cbi.type;
                    }
                    if (sym->kind == NkSymbolKind::ModuleImport && sym->targetModuleId != kNkInvalidId) {
                        const auto &dep = prog.modules[sym->targetModuleId];
                        if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass)
                            emitError(cbArg->span, "nk:resolve:mfile_in_task",
                                      "Calling .m code inside 'task.spawn' or 'task.parMap' is forbidden in v1.0");
                        return cbi.type;
                    }
                }
            } else if (cbArg->kind == NkExprKind::FieldAccess && cbArg->lhs && cbArg->lhs->kind == NkExprKind::Ident) {
                if (const NkSymbol *ms = findTopSymbol(modId, cbArg->lhs->strVal.as_ref())) {
                    if (ms->kind == NkSymbolKind::ModuleImport && ms->targetModuleId != kNkInvalidId) {
                        const auto &dep = prog.modules[ms->targetModuleId];
                        if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass) {
                            emitError(cbArg->span, "nk:resolve:mfile_in_task",
                                      "Calling .m code inside 'task.spawn' or 'task.parMap' is forbidden in v1.0");
                            return cbi.type;
                        }
                        if (dep.kind == NkModuleKind::NkSource) {
                            if (const NkSymbolId *es = dep.exports.get(cbArg->strVal.as_ref())) {
                                if (doesFnCallMFile(ms->targetModuleId, *es))
                                    emitError(cbArg->span, "nk:resolve:mfile_in_task",
                                              "Calling .m code inside 'task.spawn' or 'task.parMap' is forbidden in v1.0");
                                return cbi.type;
                            }
                        }
                    } else if (ms->kind == NkSymbolKind::StructType && ms->declStmtIdx != kNkInvalidId) {
                        const NkStmt *sd = prog.modules[modId].parse.module.items[ms->declStmtIdx].get();
                        if (sd) {
                            for (const auto &md : sd->structMethods) {
                                if (md.name.as_ref() == cbArg->strVal.as_ref()) {
                                    if (doesFnLitCallMFile(modId, md.fnLit.get()))
                                        emitError(cbArg->span, "nk:resolve:mfile_in_task",
                                                  "Calling .m code inside 'task.spawn' or 'task.parMap' is forbidden in v1.0");
                                    return cbi.type;
                                }
                            }
                        }
                    }
                }
            }
            emitError(cbArg->span, "nk:resolve:task_opaque_fn",
                      "Argument to 'task.spawn'/'task.parMap' must be a fn literal or direct module/static function");
            return cbi.type;
        };
        if (spec->name == "spawn" && !e->argRows.empty() && !e->argRows[0].args.empty()) {
            const NkTypeId cbTy = checkTaskCb(e->argRows[0].args[0].value.get(), kNkTypeInvalid);
            const NkSemType &cft = prog.types.get(cbTy);
            const NkTypeId rt = (cft.kind == NkSemTypeKind::Fn && !cft.returnTypes.empty())
                ? cft.returnTypes[0] : kNkTypeVoid;
            if (rt != kNkTypeVoid && !prog.types.isSendable(rt))
                emitError(e->span, "nk:resolve:not_sendable",
                          "Return type of 'task.spawn' closure must be Sendable");
            info.type = prog.types.makeExtHandle("task.Handle", {rt});
            return info;
        }
        if (spec->name == "every" && !e->argRows.empty() && e->argRows[0].args.size() >= 2u) {
            const NkResolvedExprInfo iv = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), kNkTypeF64);
            if (!nkCanImplicitlyConvert(prog.types, iv.type, kNkTypeF64, &iv.constVal))
                emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch",
                          "task.every intervalSec must be numeric (f64)");
            keel::discard(checkTaskCb(e->argRows[0].args[1].value.get(), kNkTypeInvalid));
            info.type = prog.types.makeExtHandle("task.Handle", {kNkTypeVoid});
            return info;
        }
        if (spec->name == "parMap" && !e->argRows.empty() && e->argRows[0].args.size() >= 2u) {
            if (e->argRows[0].args.size() >= 3u) {
                const NkResolvedExprInfo wi = resolveExpr(modId, fnCtx, e->argRows[0].args[2].value.get(), kNkTypeI64);
                if (!nkCanImplicitlyConvert(prog.types, wi.type, kNkTypeI64, &wi.constVal))
                    emitError(e->argRows[0].args[2].span, "nk:resolve:type_mismatch",
                              "task.parMap '.workers' argument must be an integer");
            }
            const NkResolvedExprInfo srcInfo = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get());
            const NkSemType &st = prog.types.get(srcInfo.type);
            NkTypeId elemTy = kNkTypeAny;
            if (st.kind == NkSemTypeKind::Mat || st.kind == NkSemTypeKind::List) {
                if (!prog.types.isSendable(srcInfo.type))
                    emitError(e->argRows[0].args[0].span, "nk:resolve:not_sendable",
                              "Input collection to 'task.parMap' must be Sendable");
                elemTy = st.elemType;
            } else if (st.kind == NkSemTypeKind::Range) {
                elemTy = st.elemType;
            } else if (st.kind != NkSemTypeKind::Any && st.kind != NkSemTypeKind::Invalid) {
                emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch",
                          "'task.parMap' requires a mat, range, or list input");
            }
            keel::Array<NkSemFnParam> expParams;
            expParams.push_back({keel::String::from("x", alloc), elemTy, false});
            const NkTypeId expCb = prog.types.makeFn(expParams.as_ref(), {}, false);
            const NkTypeId cbTy = checkTaskCb(e->argRows[0].args[1].value.get(), expCb);
            const NkSemType &cft = prog.types.get(cbTy);
            const NkTypeId rt = (cft.kind == NkSemTypeKind::Fn && !cft.returnTypes.empty())
                ? cft.returnTypes[0] : kNkTypeVoid;
            if (rt == kNkTypeVoid) {
                emitError(e->argRows[0].args[1].span, "nk:resolve:type_mismatch",
                          "Callback of 'task.parMap' must return a non-void Sendable value");
            } else if (!prog.types.isSendable(rt)) {
                emitError(e->argRows[0].args[1].span, "nk:resolve:not_sendable",
                          "Return type of 'task.parMap' callback must be Sendable");
            }
            if (st.kind == NkSemTypeKind::Mat) info.type = prog.types.makeMat(rt, st.dims.as_ref());
            else if (st.kind == NkSemTypeKind::Range) {
                NkShapeDim d[2] = {{NkShapeDimKind::Fixed, 1, 0u}, {NkShapeDimKind::Dynamic, -1, 0u}};
                info.type = prog.types.makeMat(rt, d);
            } else if (st.kind == NkSemTypeKind::List) info.type = prog.types.makeList(rt);
            else info.type = kNkTypeAny;
            return info;
        }
        if (spec->name == "Channel") {
            if (!e->lhs || e->lhs->typeArgs.size() != 1u || !e->lhs->typeArgs[0].typeArg) {
                emitError(e->span, "nk:resolve:missing_type_arg",
                          "task.Channel<T> requires exactly 1 type argument");
                info.type = prog.types.makeExtHandle("task.Channel", {kNkTypeAny});
                return info;
            }
            const NkTypeId t0 = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
            if (!prog.types.isSendable(t0)) {
                emitError(e->span, "nk:resolve:not_sendable",
                          keel::format("Type '{}' is not Sendable and cannot be stored in 'task.Channel'",
                                       prog.types.format(t0)).as_ref());
            }
            if (!e->argRows.empty() && !e->argRows[0].args.empty()) {
                const NkResolvedExprInfo cap = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), kNkTypeI64);
                if (!prog.types.isInt(cap.type) && cap.type != kNkTypeAny && cap.type != kNkTypeInvalid
                    && !nkCanImplicitlyConvert(prog.types, cap.type, kNkTypeI64, &cap.constVal)) {
                    emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch",
                              "task.Channel capacity must be an integer");
                }
            }
            info.type = prog.types.makeExtHandle("task.Channel", {t0});
            return info;
        }
        if (spec->name == "Mutex") {
            NkTypeId t0 = kNkTypeInvalid;
            if (e->lhs && !e->lhs->typeArgs.empty()) {
                if (e->lhs->typeArgs.size() != 1u || !e->lhs->typeArgs[0].typeArg) {
                    emitError(e->span, "nk:resolve:missing_type_arg",
                              "task.Mutex<T> requires exactly 1 type argument");
                } else {
                    t0 = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
                }
            }
            NkTypeId initExp = t0;
            if (initExp == kNkTypeInvalid && prog.types.get(expectedType).kind == NkSemTypeKind::ExtHandle
                && prog.types.get(expectedType).handleTag == "task.Mutex"
                && !prog.types.get(expectedType).typeArgs.empty()) {
                initExp = prog.types.get(expectedType).typeArgs[0];
            }
            if (!e->argRows.empty() && !e->argRows[0].args.empty()) {
                const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), initExp);
                if (t0 != kNkTypeInvalid) {
                    if (!nkCanImplicitlyConvert(prog.types, ai.type, t0, &ai.constVal)) {
                        emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch",
                                  keel::format("Cannot initialize task.Mutex<{}> with '{}'",
                                               prog.types.format(t0), prog.types.format(ai.type)).as_ref());
                    }
                } else {
                    t0 = ai.type;
                }
            }
            if (t0 == kNkTypeInvalid) {
                emitError(e->span, "nk:resolve:missing_type_arg",
                          "task.Mutex<T> requires a type argument or initial value");
            } else if (!prog.types.isSendable(t0)) {
                emitError(e->span, "nk:resolve:not_sendable",
                          keel::format("Type '{}' is not Sendable and cannot be stored in 'task.Mutex'",
                                       prog.types.format(t0)).as_ref());
            }
            info.type = prog.types.makeExtHandle("task.Mutex", {t0 != kNkTypeInvalid ? t0 : kNkTypeAny});
            return info;
        }
    }

    // Intercept ffi.callback<Fn>(cb) so cb is checked against <Fn> directly (§12.2).
    if (modName == "ffi" && spec->name == "callback") {
        if (!e->lhs || e->lhs->typeArgs.empty() || !e->lhs->typeArgs[0].typeArg) {
            emitError(e->span, "nk:resolve:missing_type_arg",
                      "ffi.callback<Fn>(cb) requires an explicit C-ABI function type argument");
            return info;
        }
        const NkTypeId fnTy = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
        validateCAbiFnType(fnTy, e->span, "ffi.callback");
        if (!e->argRows.empty() && !e->argRows[0].args.empty()) {
            const NkResolvedExprInfo cbi = resolveExpr(modId, fnCtx, e->argRows[0].args[0].value.get(), fnTy);
            if (!nkCanImplicitlyConvert(prog.types, cbi.type, fnTy, nullptr)) {
                emitError(e->argRows[0].args[0].span, "nk:resolve:type_mismatch",
                          keel::format("Callback of type '{}' does not match '{}'",
                                       prog.types.format(cbi.type), prog.types.format(fnTy)).as_ref());
            }
        }
        info.type = prog.types.makeExtHandle("ffi.Callback", {fnTy});
        return info;
    }

    keel::Array<NkTypeId> argTypes;
    keel::Array<NkConstVal> argConsts;
    keel::Array<NkBorrowPath> borrowPaths;
    const bool isIntMatOp = (spec->kind == NkBuiltinKind::IntMathBinary || spec->kind == NkBuiltinKind::BitBinary);
    if (!e->argRows.empty()) {
        auto &row = e->argRows[0];
        if (isIntMatOp && row.args.size() == 2u) {
            const bool a0Mat = row.args[0].value && row.args[0].value->kind == NkExprKind::MatLit;
            const bool a1Mat = row.args[1].value && row.args[1].value->kind == NkExprKind::MatLit;
            if (a0Mat != a1Mat) {
                const keel::usize nonMatIdx = a0Mat ? 1u : 0u;
                const keel::usize matIdx = a0Mat ? 0u : 1u;
                const NkResolvedExprInfo peer = resolveExpr(modId, fnCtx, row.args[nonMatIdx].value.get());
                const NkSemType &pt = prog.types.get(peer.type);
                const NkTypeId pEl = (pt.kind == NkSemTypeKind::Mat) ? pt.elemType : peer.type;
                const NkTypeId mHint = prog.types.isInt(pEl) ? prog.types.makeMat(pEl, {}) : kNkTypeInvalid;
                const NkResolvedExprInfo matInfo = resolveExpr(modId, fnCtx, row.args[matIdx].value.get(), mHint);
                argTypes.resize(2u, kNkTypeInvalid);
                argConsts.resize(2u);
                argTypes[nonMatIdx] = peer.type;
                argConsts[nonMatIdx] = nkCloneConstVal(peer.constVal, alloc);
                argTypes[matIdx] = matInfo.type;
                argConsts[matIdx] = nkCloneConstVal(matInfo.constVal, alloc);
            }
        }
        if (argTypes.empty()) {
            for (auto &arg : row.args) {
                NkTypeId argExp = kNkTypeInvalid;
                if (modName == "ui" && spec->name == "CanvasWidget"
                    && arg.value && arg.value->kind == NkExprKind::FnLit
                    && (arg.name.empty() || arg.name == "draw")) {
                    keel::Array<NkSemFnParam> dps;
                    dps.push_back({keel::String::from("canvas", alloc), prog.types.makeExtHandle("ui.Canvas"), false});
                    dps.push_back({keel::String::from("rect", alloc), prog.types.makeExtHandle("ui.Rect"), false});
                    argExp = prog.types.makeFn(dps.as_ref(), {}, false);
                }
                if (modName == "bin" && (spec->name == "pack" || spec->name == "unpack")
                    && arg.value && arg.value->kind == NkExprKind::ShortEnumLit) {
                    const keel::StringRef vn = arg.value->strVal.as_ref();
                    if (arg.name == "endian" && vn != "Little" && vn != "Big" && vn != "Native") {
                        emitError(arg.span, "nk:resolve:unknown_enum_variant",
                                  keel::format("Unknown endian variant '.{}'; expected .Little, .Big, or .Native", vn).as_ref());
                    } else if (arg.name == "align" && vn != "Packed" && vn != "C") {
                        emitError(arg.span, "nk:resolve:unknown_enum_variant",
                                  keel::format("Unknown align variant '.{}'; expected .Packed or .C", vn).as_ref());
                    }
                }
                const NkResolvedExprInfo ai = resolveExpr(modId, fnCtx, arg.value.get(), argExp);
                argTypes.push_back(ai.type);
                argConsts.push_back(nkCloneConstVal(ai.constVal, alloc));
                if (arg.value && arg.value->kind == NkExprKind::Unary && arg.value->unaryOp == NkUnaryOp::Borrow) {
                    NkBorrowPath bp;
                    if (extractBorrowPath(arg.value->lhs.get(), fnCtx, bp)) {
                        bp.isMutable = true;
                        borrowPaths.push_back(keel::move(bp));
                    }
                }
            }
        }
        // Invalidate narrowed fields on impure call if root contains box<...>, or any &arg borrow.
        for (const auto &bp : borrowPaths) {
            invalidateNarrowedFieldsForRoot(*fnCtx, bp.rootName.as_ref());
        }
        if (fnCtx && !spec->isPure) {
            invalidateNarrowedFieldsForRoot(*fnCtx, {}, {}, true);
        }
    }
    if (borrowPaths.size() >= 2u) checkDisjointBorrows(borrowPaths, e->span);

    if (spec->returnsNever) { info.type = kNkTypeNever; return info; }
    if (spec->kind == NkBuiltinKind::Fmt && !e->argRows.empty() && !e->argRows[0].args.empty()) {
        const auto &a0 = e->argRows[0].args[0];
        if (a0.value && a0.value->kind == NkExprKind::StringLit) {
            keel::Array<NkTypeId> rest;
            for (keel::usize i = 1u; i < argTypes.size(); ++i) rest.push_back(argTypes[i]);
            checkFmtString(a0.value->strVal.as_ref(), a0.span, rest.as_ref());
        }
        info.type = kNkTypeStr;
        return info;
    }
    if (spec->kind == NkBuiltinKind::TypeIntrinsic) {
        if (spec->name == "isa" && !e->lhs->typeArgs.empty() && !e->argRows.empty()
            && !e->argRows[0].args.empty()) {
            const NkTypeId tgt = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
            const NkExpr *a0 = e->argRows[0].args[0].value.get();
            NkTypeId srcTy = argTypes.empty() ? kNkTypeInvalid : argTypes[0];
            if (a0 && a0->kind == NkExprKind::Ident) {
                if (const NkTypeId *ct = concreteTypeParams.get(a0->strVal.as_ref())) srcTy = *ct;
                else if (const keel::u32 *pid = currentTypeParamMap.get(a0->strVal.as_ref()))
                    srcTy = prog.types.makeTypeParam(*pid, false);
            }
            bool res = false;
            if (evalStaticIsa(srcTy, tgt, res)) {
                info.staticIsaKnown = true;
                info.staticIsaResult = res;
            }
            info.type = kNkTypeBool;
            return info;
        }
        if (spec->name == "bitcast" && !e->lhs->typeArgs.empty() && !argTypes.empty()) {
            const NkTypeId tgt = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
            const NkTypeId src = argTypes[0];
            if (prog.types.isScalar(src) && prog.types.isScalar(tgt)) {
                if (prog.types.byteWidthOfScalar(src) != prog.types.byteWidthOfScalar(tgt)) {
                    emitError(e->span, "nk:resolve:bitcast_width",
                              "bitcast<T>(x) requires equal byte widths for scalar types");
                }
            }
            info.type = tgt;
            return info;
        }
        if (spec->name == "unwrapOr" && argTypes.size() >= 2u) {
            const NkSemType &t0 = prog.types.get(argTypes[0]);
            info.type = (t0.kind == NkSemTypeKind::Opt) ? t0.elemType : argTypes[1];
            return info;
        }
    }
    if (spec->name == "length" || spec->name == "numel" || spec->name == "size") {
        if (!argTypes.empty() && argTypes[0] == kNkTypeStr) {
            emitError(e->span, "nk:resolve:str_length",
                      "Container size functions do not apply to scalar 'str'; use 's.byteLen()' or 's.charLen()'");
        }
    }
    if (spec->kind == NkBuiltinKind::ElemMathUnary && !argTypes.empty()) {
        const NkSemType &t0 = prog.types.get(argTypes[0]);
        const NkTypeId el = (t0.kind == NkSemTypeKind::Mat || t0.kind == NkSemTypeKind::Range) ? t0.elemType : argTypes[0];
        const NkTypeId outEl = (el == kNkTypeF32 || el == kNkTypeC32) ? el
            : (el == kNkTypeC64 ? kNkTypeC64 : kNkTypeF64);
        info.type = (t0.kind == NkSemTypeKind::Mat) ? prog.types.makeMat(outEl, t0.dims.as_ref())
                  : (t0.kind == NkSemTypeKind::Range) ? prog.types.makeMat(outEl, {})
                  : outEl;
        return info;
    }
    if (spec->kind == NkBuiltinKind::MatFactory) {
        NkTypeId el = kNkTypeF64;
        if (e->lhs && !e->lhs->typeArgs.empty() && e->lhs->typeArgs[0].kind == NkTypeOrDimKind::Type)
            el = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
        keel::SmallArray<NkShapeDim, 4> dims;
        for (keel::usize i = 0; i < argConsts.size(); ++i) {
            if (argConsts[i].kind == NkConstKind::Int && argConsts[i].i64Val >= 0)
                dims.push_back({NkShapeDimKind::Fixed, argConsts[i].i64Val, 0u});
            else
                dims.push_back({NkShapeDimKind::Dynamic, -1, 0u});
        }
        if (dims.size() == 1u) dims.push_back(dims[0]);
        info.type = prog.types.makeMat(el, dims.as_ref());
        return info;
    }
    if (spec->kind == NkBuiltinKind::IterFactory && !argTypes.empty()) {
        const NkSemType &t0 = prog.types.get(argTypes[0]);
        if ((spec->name == "eachcol" || spec->name == "eachrow")
            && t0.kind == NkSemTypeKind::Mat && t0.dims.size() > 2u) {
            emitError(e->span, "nk:resolve:eachcol_nd",
                      keel::format("'{}' requires a 2D matrix; use 'eachslice(A, .dim = k)' for N-D", spec->name).as_ref());
        }
        if (spec->name == "eachslice" && argConsts.size() >= 2u && argConsts[1].kind == NkConstKind::Int
            && t0.kind == NkSemTypeKind::Mat && !t0.dims.empty()) {
            const keel::i64 d = argConsts[1].i64Val;
            if (d < 1 || d > keel::as<keel::i64>(t0.dims.size())) {
                emitError(e->span, "nk:resolve:eachslice_dim",
                          "Dimension in 'eachslice(A, dim)' must be within 1..ndims(A)");
            }
        }
        const NkTypeId elemMat = (t0.kind == NkSemTypeKind::Mat) ? prog.types.makeMat(t0.elemType, {}) : kNkTypeAny;
        info.type = prog.types.makeIter(elemMat);
        return info;
    }
    if (spec->kind == NkBuiltinKind::BitBinary && argTypes.size() >= 2u) {
        const NkSemType &t0 = prog.types.get(argTypes[0]);
        const NkSemType &t1 = prog.types.get(argTypes[1]);
        const bool m0 = (t0.kind == NkSemTypeKind::Mat);
        const bool m1 = (t1.kind == NkSemTypeKind::Mat);
        const NkTypeId e0 = m0 ? t0.elemType : argTypes[0];
        const NkTypeId e1 = m1 ? t1.elemType : argTypes[1];
        const NkTypeId resEl = (argConsts[0].isAdaptableInt && !argConsts[1].isAdaptableInt) ? e1
            : (!argConsts[0].isAdaptableInt && argConsts[1].isAdaptableInt) ? e0
            : (m0 && !m1 && argConsts[1].isAdaptableInt) ? e0
            : (m1 && !m0 && argConsts[0].isAdaptableInt) ? e1
            : (prog.types.isInt(e0) ? e0 : (prog.types.isInt(e1) ? e1 : kNkTypeI64));
        if (m0 || m1) {
            keel::SmallArray<NkShapeDim, 4> dims;
            if (m0 && m1) {
                bool ow = false;
                keel::discard(nkBroadcastDimsND(t0.dims.as_ref(), t1.dims.as_ref(), dims, ow));
            } else {
                nkCopyDims(dims, m0 ? t0.dims.as_ref() : t1.dims.as_ref());
            }
            info.type = prog.types.makeMat(resEl, dims.as_ref());
        } else {
            info.type = resEl;
        }
        return info;
    }
    if (spec->kind == NkBuiltinKind::MatReduction && !argTypes.empty()) {
        if (spec->fixedRet != kNkTypeInvalid) { info.type = spec->fixedRet; return info; }
        const NkSemType &t0 = prog.types.get(argTypes[0]);
        info.type = (t0.kind == NkSemTypeKind::Mat || t0.kind == NkSemTypeKind::Range) ? t0.elemType : argTypes[0];
        if (spec->returnsMulti) { info.multiTypes.push_back(info.type); info.multiTypes.push_back(kNkTypeI64); }
        return info;
    }
    if (modName == "json" && spec->name == "encode" && !argTypes.empty()) {
        if (!prog.types.isJsonSerializable(argTypes[0]))
            emitError(e->span, "nk:resolve:not_json_serializable", "Type contains non-serializable fields (fn/box/iter)");
        info.type = kNkTypeStr;
        return info;
    }
    if (modName == "json" && spec->name == "decode") {
        if (!e->lhs || e->lhs->typeArgs.empty() || !e->lhs->typeArgs[0].typeArg) {
            emitError(e->span, "nk:resolve:missing_type_arg", "json.decode<T>(text) requires an explicit target type argument");
            return info;
        }
        const NkTypeId t0 = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
        if (!prog.types.isJsonSerializable(t0))
            emitError(e->span, "nk:resolve:not_json_serializable", "Type contains non-serializable fields (fn/box/iter)");
        info.type = t0;
        return info;
    }
    if (modName == "bin" && spec->name == "pack" && !argTypes.empty()) {
        if (!prog.types.isBinPod(argTypes[0]))
            emitError(e->span, "nk:resolve:not_bin_pod", "bin.pack requires fixed-size POD type");
        NkShapeDim d[2] = {{NkShapeDimKind::Fixed, 1, 0u}, {NkShapeDimKind::Dynamic, -1, 0u}};
        info.type = prog.types.makeMat(kNkTypeU8, d);
        return info;
    }
    if (modName == "bin" && spec->name == "unpack") {
        if (!e->lhs || e->lhs->typeArgs.empty() || !e->lhs->typeArgs[0].typeArg) {
            emitError(e->span, "nk:resolve:missing_type_arg", "bin.unpack<T>(bytes) requires an explicit target type argument");
            return info;
        }
        const NkTypeId t0 = resolveTypeAst(modId, e->lhs->typeArgs[0].typeArg.get(), false, false, true);
        if (!prog.types.isBinPod(t0))
            emitError(e->span, "nk:resolve:not_bin_pod", "bin.unpack requires fixed-size POD type");
        info.type = t0;
        info.multiTypes.push_back(t0);
        info.multiTypes.push_back(kNkTypeI64);
        return info;
    }
    if (modName == "ui" && !argTypes.empty()) {
        if (spec->name == "Slider" || spec->name == "StepSlider" || spec->name == "Switch"
            || spec->name == "Checkbox" || spec->name == "InputField" || spec->name == "Select") {
            const NkSemTypeKind ak = prog.types.get(argTypes[0]).kind;
            if (ak != NkSemTypeKind::Ref && ak != NkSemTypeKind::Any && ak != NkSemTypeKind::Invalid) {
                emitError(e->span, "nk:resolve:type_mismatch",
                          "Interactive UI control requires a mutable borrow '&field'");
            }
        } else if (spec->name == "run") {
            const NkSemType &a0 = prog.types.get(argTypes[0]);
            bool ok = (a0.kind == NkSemTypeKind::Any || a0.kind == NkSemTypeKind::Invalid
                       || a0.kind == NkSemTypeKind::Fn);
            if (a0.kind == NkSemTypeKind::Ref) {
                const NkSemType &inner = prog.types.get(a0.elemType);
                if (inner.kind == NkSemTypeKind::Fn || inner.kind == NkSemTypeKind::Any) {
                    ok = true;
                } else if (inner.kind == NkSemTypeKind::Struct) {
                    const auto &si = prog.types.structInfo(inner.defIdx);
                    for (const auto &m : si.methods) {
                        if (m.name == "view") { ok = true; break; }
                    }
                }
            }
            if (!ok) {
                emitError(e->span, "nk:resolve:type_mismatch",
                          "ui.run expects '&app' where struct defines 'view(self: ref)' or a callable");
            }
        }
    }
    if (modName == "io" && spec->name == "open") {
        info.type = prog.types.makeExtHandle("io.File");
        return info;
    }
    if (modName == "io" && spec->name == "readBytes") {
        NkShapeDim d[2] = {{NkShapeDimKind::Fixed, 1, 0u}, {NkShapeDimKind::Dynamic, -1, 0u}};
        info.type = prog.types.makeMat(kNkTypeU8, d);
        return info;
    }
    if (modName == "ffi" && spec->name == "open") {
        info.type = prog.types.makeExtHandle("ffi.Lib");
        return info;
    }
    if (modName == "ffi" && (spec->name == "ptr" || spec->name == "mutPtr") && !argTypes.empty()) {
        NkTypeId mTy = argTypes[0];
        if (spec->name == "mutPtr") {
            const NkSemType &rt = prog.types.get(mTy);
            if (rt.kind != NkSemTypeKind::Ref) {
                emitError(e->span, "nk:resolve:type_mismatch", "ffi.mutPtr(&M) requires a mutable borrow '&M'");
                return info;
            }
            mTy = rt.elemType;
        }
        const NkSemType &mt = prog.types.get(mTy);
        if (mt.kind != NkSemTypeKind::Mat || !prog.types.isCAbiCompatible(mt.elemType)) {
            emitError(e->span, "nk:resolve:not_c_abi",
                      keel::format("ffi.{}(M) requires a matrix of C-ABI compatible elements", spec->name).as_ref());
            return info;
        }
        info.type = prog.types.makeExtHandle("ffi.CPtr", {mt.elemType});
        return info;
    }
    if (modName == "ffi" && spec->name == "cstr") {
        info.type = prog.types.makeExtHandle("ffi.CPtr", {kNkTypeU8});
        return info;
    }
    if (modName == "ffi" && spec->name == "free" && !argTypes.empty()) {
        const NkSemType &pt = prog.types.get(argTypes[0]);
        const bool ok = (pt.kind == NkSemTypeKind::Any)
            || (pt.kind == NkSemTypeKind::ExtHandle
                && (pt.handleTag.as_ref() == "ffi.Ptr" || pt.handleTag.as_ref() == "ffi.CPtr"));
        if (!ok)
            emitError(e->span, "nk:resolve:type_mismatch",
                      "ffi.free(p) requires an ffi.Ptr or ffi.CPtr<T> handle");
        info.type = kNkTypeVoid;
        return info;
    }
    if (spec->fixedRet != kNkTypeInvalid) {
        info.type = spec->fixedRet;
        if (spec->returnsMulti && spec->fixedRet2 != kNkTypeInvalid) {
            info.multiTypes.push_back(spec->fixedRet);
            info.multiTypes.push_back(spec->fixedRet2);
        }
        return info;
    }
    if (spec->returnsVoid) { info.type = kNkTypeVoid; return info; }
    info.type = kNkTypeAny;
    if (spec->returnsMulti) { info.multiTypes.push_back(kNkTypeAny); info.multiTypes.push_back(kNkTypeAny); }
    return info;
}

} // namespace numkit
