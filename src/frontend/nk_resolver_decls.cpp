#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>
#include <keel/math.h>

namespace numkit {
namespace {

bool isSelfParamName(keel::StringRef n) noexcept { return n == "self"; }

void collectMutatedTopVars(const NkExpr *e, keel::HashMap<keel::String, keel::u8> &mutSet)
{
    if (!e) return;
    if (e->kind == NkExprKind::Unary && e->unaryOp == NkUnaryOp::Borrow && e->lhs) {
        const NkExpr *r = e->lhs.get();
        while (r && (r->kind == NkExprKind::FieldAccess || r->kind == NkExprKind::Index))
            r = r->lhs.get();
        if (r && r->kind == NkExprKind::Ident) mutSet.put(r->strVal.clone(), keel::u8{1});
    }
    collectMutatedTopVars(e->lhs.get(), mutSet);
    collectMutatedTopVars(e->rhs.get(), mutSet);
    collectMutatedTopVars(e->mid.get(), mutSet);
    for (const auto &sf : e->structFields) collectMutatedTopVars(sf.value.get(), mutSet);
    for (const auto &row : e->argRows)
        for (const auto &a : row.args) collectMutatedTopVars(a.value.get(), mutSet);
    for (const auto &ix : e->indices) collectMutatedTopVars(ix.get(), mutSet);
    for (const auto &mr : e->matRows)
        for (const auto &el : mr.elems) collectMutatedTopVars(el.get(), mutSet);
}

void collectMutatedTopVarsStmt(const NkStmt *st, keel::HashMap<keel::String, keel::u8> &mutSet)
{
    if (!st) return;
    if (st->kind == NkStmtKind::Assign) {
        for (const auto &t : st->targets) {
            if (t.kind == NkAssignTargetKind::LValue && t.lvalue) {
                const NkExpr *r = t.lvalue.get();
                while (r && (r->kind == NkExprKind::FieldAccess || r->kind == NkExprKind::Index))
                    r = r->lhs.get();
                if (r && r->kind == NkExprKind::Ident) mutSet.put(r->strVal.clone(), keel::u8{1});
            }
        }
    } else if (st->kind == NkStmtKind::CompoundAssign && st->expr) {
        const NkExpr *r = st->expr.get();
        while (r && (r->kind == NkExprKind::FieldAccess || r->kind == NkExprKind::Index))
            r = r->lhs.get();
        if (r && r->kind == NkExprKind::Ident) mutSet.put(r->strVal.clone(), keel::u8{1});
    }
    collectMutatedTopVars(st->expr.get(), mutSet);
    collectMutatedTopVars(st->iterExpr.get(), mutSet);
    for (const auto &ex : st->exprs) collectMutatedTopVars(ex.get(), mutSet);
    for (const auto &b : st->ifBranches) {
        collectMutatedTopVars(b.cond.get(), mutSet);
        for (const auto &s2 : b.body.stmts) collectMutatedTopVarsStmt(s2.get(), mutSet);
    }
    for (const auto &s2 : st->block.stmts) collectMutatedTopVarsStmt(s2.get(), mutSet);
    for (const auto &s2 : st->elseBlock.stmts) collectMutatedTopVarsStmt(s2.get(), mutSet);
    for (const auto &arm : st->matchArms)
        for (const auto &s2 : arm.body.stmts) collectMutatedTopVarsStmt(s2.get(), mutSet);
}

bool checkStructFieldTypePub(const NkTypePool &pool, NkTypeId ty, NkModuleId /*ownerMod*/,
                             keel::String &outOffender)
{
    const NkSemType &t = pool.get(ty);
    switch (t.kind) {
    case NkSemTypeKind::Struct: {
        const auto &si = pool.structInfo(t.defIdx);
        if (!si.isPub) { outOffender = si.name.clone(); return false; }
        for (NkTypeId a : si.typeArgs) {
            if (a != kNkTypeInvalid && !checkStructFieldTypePub(pool, a, si.moduleId, outOffender))
                return false;
        }
        for (NkTypeId a : t.typeArgs) {
            if (a != kNkTypeInvalid && !checkStructFieldTypePub(pool, a, si.moduleId, outOffender))
                return false;
        }
        return true;
    }
    case NkSemTypeKind::Enum: {
        const auto &ei = pool.enumInfo(t.defIdx);
        if (!ei.isPub) { outOffender = ei.name.clone(); return false; }
        return true;
    }
    case NkSemTypeKind::ExtHandle:
        for (NkTypeId a : t.typeArgs) {
            if (a != kNkTypeInvalid && !checkStructFieldTypePub(pool, a, 0u, outOffender))
                return false;
        }
        return true;
    case NkSemTypeKind::Mat: case NkSemTypeKind::List: case NkSemTypeKind::Opt:
    case NkSemTypeKind::Range: case NkSemTypeKind::Iter: case NkSemTypeKind::Ref:
    case NkSemTypeKind::Box:
        return checkStructFieldTypePub(pool, t.elemType, 0u, outOffender);
    case NkSemTypeKind::Dict:
        return checkStructFieldTypePub(pool, t.elemType, 0u, outOffender)
            && checkStructFieldTypePub(pool, t.valType, 0u, outOffender);
    case NkSemTypeKind::Fn:
        for (const auto &p : t.fnParams) {
            if (!checkStructFieldTypePub(pool, p.type, 0u, outOffender)) return false;
        }
        for (NkTypeId r : t.returnTypes) {
            if (!checkStructFieldTypePub(pool, r, 0u, outOffender)) return false;
        }
        return true;
    default:
        return true;
    }
}

void collectIdentRefsStmt(const NkStmt *st, keel::HashMap<keel::String, keel::u8> &refs);
void collectIdentRefsExpr(const NkExpr *e, keel::HashMap<keel::String, keel::u8> &refs)
{
    if (!e) return;
    if (e->kind == NkExprKind::Ident) refs.put(e->strVal.clone(), keel::u8{1});
    for (const auto &ta : e->typeArgs)
        if (ta.kind == NkTypeOrDimKind::Type && ta.typeArg && !ta.typeArg->path.empty())
            refs.put(ta.typeArg->path[0].clone(), keel::u8{1});
    collectIdentRefsExpr(e->lhs.get(), refs);
    collectIdentRefsExpr(e->rhs.get(), refs);
    collectIdentRefsExpr(e->mid.get(), refs);
    for (const auto &sf : e->structFields) collectIdentRefsExpr(sf.value.get(), refs);
    for (const auto &row : e->argRows)
        for (const auto &a : row.args) collectIdentRefsExpr(a.value.get(), refs);
    for (const auto &ix : e->indices) collectIdentRefsExpr(ix.get(), refs);
    for (const auto &mr : e->matRows)
        for (const auto &el : mr.elems) collectIdentRefsExpr(el.get(), refs);
    for (const auto &br : e->ifBranches) {
        collectIdentRefsExpr(br.cond.get(), refs);
        for (const auto &s : br.body.stmts) collectIdentRefsStmt(s.get(), refs);
        collectIdentRefsExpr(br.body.trailingExpr.get(), refs);
    }
    for (const auto &arm : e->matchArms) {
        for (const auto &s : arm.body.stmts) collectIdentRefsStmt(s.get(), refs);
        collectIdentRefsExpr(arm.body.trailingExpr.get(), refs);
    }
    for (const auto &s : e->body.stmts) collectIdentRefsStmt(s.get(), refs);
    for (const auto &s : e->elseBody.stmts) collectIdentRefsStmt(s.get(), refs);
    collectIdentRefsExpr(e->body.trailingExpr.get(), refs);
    collectIdentRefsExpr(e->elseBody.trailingExpr.get(), refs);
}
void collectIdentRefsStmt(const NkStmt *st, keel::HashMap<keel::String, keel::u8> &refs)
{
    if (!st) return;
    collectIdentRefsExpr(st->expr.get(), refs);
    collectIdentRefsExpr(st->iterExpr.get(), refs);
    for (const auto &t : st->targets) collectIdentRefsExpr(t.lvalue.get(), refs);
    for (const auto &ex : st->exprs) collectIdentRefsExpr(ex.get(), refs);
    for (const auto &br : st->ifBranches) {
        collectIdentRefsExpr(br.cond.get(), refs);
        for (const auto &s : br.body.stmts) collectIdentRefsStmt(s.get(), refs);
    }
    for (const auto &s : st->block.stmts) collectIdentRefsStmt(s.get(), refs);
    for (const auto &s : st->elseBlock.stmts) collectIdentRefsStmt(s.get(), refs);
    for (const auto &arm : st->matchArms)
        for (const auto &s : arm.body.stmts) collectIdentRefsStmt(s.get(), refs);
}

bool containsByValueStruct(const NkTypePool &pool, keel::u32 structIdx, keel::u32 targetIdx,
                           keel::Array<keel::u8> &visiting)
{
    if (structIdx == targetIdx) return true;
    if (structIdx >= visiting.size() || visiting[structIdx]) return false;
    visiting[structIdx] = 1u;
    const auto &si = pool.structInfo(structIdx);
    for (const auto &f : si.fields) {
        const auto &ft = pool.get(f.type);
        if (ft.kind == NkSemTypeKind::Struct) {
            if (containsByValueStruct(pool, ft.defIdx, targetIdx, visiting)) return true;
        }
    }
    visiting[structIdx] = 0u;
    return false;
}

bool isTopPureDefKind(NkStmtKind k) noexcept
{
    return k == NkStmtKind::Use || k == NkStmtKind::StructDef || k == NkStmtKind::EnumDef
        || k == NkStmtKind::TypeAlias || k == NkStmtKind::FnDef;
}

} // namespace


void NkResolverCtx::checkStructValueCycles(NkModuleId modId)
{
    for (const auto &sym : prog.modules[modId].symbols) {
        if (sym.kind != NkSymbolKind::StructType) continue;
        const auto &st = prog.types.get(sym.type);
        if (st.kind != NkSemTypeKind::Struct) continue;
        const keel::u32 selfIdx = st.defIdx;
        const auto &si = prog.types.structInfo(selfIdx);
        keel::Array<keel::u8> visiting;
        visiting.resize(128u, 0u);
        for (const auto &f : si.fields) {
            const auto &ft = prog.types.get(f.type);
            if (ft.kind == NkSemTypeKind::Struct) {
                if (containsByValueStruct(prog.types, ft.defIdx, selfIdx, visiting)) {
                    emitError(sym.span, "nk:resolve:recursive_struct_by_value",
                              keel::format("Recursive struct '{}' by value is forbidden; use 'opt<box<{}>>' or 'list<{}>'",
                                           si.name, si.name, si.name).as_ref());
                    break;
                }
            }
        }
    }
}

void NkResolverCtx::checkPrivateInPublic(NkModuleId modId)
{
    const NkResolvedModule &mod = prog.modules[modId];
    auto checkDefaultTypeParams = [&](const keel::Array<NkTypeParam> &tps, const NkSpan &sp,
                                      keel::StringRef ownerName) {
        for (const auto &tp : tps) {
            if (!tp.hasDefault || tp.defaultVal.kind != NkTypeOrDimKind::Type) continue;
            const NkTypeId dt = resolveTypeAst(modId, tp.defaultVal.typeArg.get(), false, false, false);
            keel::String off;
            if (dt != kNkTypeInvalid && !checkStructFieldTypePub(prog.types, dt, modId, off)) {
                emitError(sp, "nk:resolve:private_in_public",
                          keel::format("Public symbol '{}' exposes private default type argument '{}'; add 'pub' to '{}'",
                                       ownerName, off, off).as_ref());
            }
        }
    };
    for (const auto &sym : mod.symbols) {
        if (!sym.isPub) continue;
        const NkStmt *decl = (sym.declStmtIdx != kNkInvalidId
                              && sym.declStmtIdx < mod.parse.module.items.size())
            ? mod.parse.module.items[sym.declStmtIdx].get() : nullptr;
        if (decl) checkDefaultTypeParams(decl->typeParams, sym.span, sym.name.as_ref());
        keel::String offender;
        if (sym.kind == NkSymbolKind::StructType) {
            const auto &si = prog.types.structInfo(prog.types.get(sym.type).defIdx);
            for (const auto &f : si.fields) {
                if (!checkStructFieldTypePub(prog.types, f.type, modId, offender)) {
                    emitError(sym.span, "nk:resolve:private_in_public",
                              keel::format("Public struct '{}' exposes private type '{}'; add 'pub' to '{}'",
                                           si.name, offender, offender).as_ref());
                }
            }
            for (keel::usize mi = 0; mi < si.methods.size(); ++mi) {
                const auto &m = si.methods[mi];
                if (decl && mi < decl->structMethods.size())
                    checkDefaultTypeParams(decl->structMethods[mi].typeParams, sym.span, m.name.as_ref());
                if (!checkStructFieldTypePub(prog.types, m.fnType, modId, offender)) {
                    emitError(sym.span, "nk:resolve:private_in_public",
                              keel::format("Public method '{}.{}' exposes private type '{}'",
                                           si.name, m.name, offender).as_ref());
                }
            }
        } else if (sym.kind == NkSymbolKind::ModuleFn || sym.kind == NkSymbolKind::TypeAlias
                   || sym.kind == NkSymbolKind::ModuleConst) {
            if (!checkStructFieldTypePub(prog.types, sym.type, modId, offender)) {
                emitError(sym.span, "nk:resolve:private_in_public",
                          keel::format("Public symbol '{}' exposes private type '{}'; add 'pub' to '{}'",
                                       sym.name, offender, offender).as_ref());
            }
        }
    }
}

void NkResolverCtx::resolveModuleDecls(NkModuleId modId)
{
    auto &mod = prog.modules[modId];
    const keel::usize nItems = mod.parse.module.items.size();

    // Pre-scan mutated top-level variables.
    keel::HashMap<keel::String, keel::u8> mutSet;
    for (keel::usize i = 0; i < nItems; ++i)
        collectMutatedTopVarsStmt(mod.parse.module.items[i].get(), mutSet);

    // Phase 1A: Register top-level declarations (order-independent).
    for (keel::usize i = 0; i < nItems; ++i) {
        const NkStmt *it = mod.parse.module.items[i].get();
        if (!it || it->kind == NkStmtKind::Use || it->kind == NkStmtKind::Empty) continue;
        if (!isTopPureDefKind(it->kind) && it->kind != NkStmtKind::AssignOrAlias
            && it->kind != NkStmtKind::PubConst) {
            // Candidate script main item (or single top-level Assign).
            if (it->kind == NkStmtKind::Assign && it->targets.size() == 1u
                && it->targets[0].kind == NkAssignTargetKind::LValue
                && it->targets[0].lvalue && it->targets[0].lvalue->kind == NkExprKind::Ident
                && it->exprs.size() == 1u) {
                const keel::StringRef vname = it->targets[0].lvalue->strVal.as_ref();
                if (!mod.allTopSymbols.contains(vname)) {
                    const bool isMut = mutSet.contains(vname);
                    NkSymbol sym;
                    sym.id = keel::as<NkSymbolId>(mod.symbols.size());
                    sym.kind = isMut ? NkSymbolKind::ScriptVar : NkSymbolKind::ModuleConst;
                    sym.name = keel::String::from(vname, alloc);
                    sym.span = it->span;
                    sym.declStmtIdx = keel::as<keel::u32>(i);
                    sym.isMutable = isMut;
                    sym.isPure = !isMut && checkPureInitExpr(modId, it->exprs[0].get(), keel::as<keel::u32>(i), false);
                    if (!sym.isPure) sym.kind = NkSymbolKind::ScriptVar;
                    else keel::discard(evalCompileTimeConst(modId, it->exprs[0].get(), sym.constVal, false));
                    mod.allTopSymbols.put(sym.name.clone(alloc), sym.id);
                    mod.symbols.push_back(keel::move(sym));
                }
            }
            continue;
        }
        if (isNkBuiltinTypeName(it->name.as_ref())) {
            emitError(it->span, "nk:resolve:forbidden_type_shadow",
                      keel::format("Cannot shadow built-in type '{}'", it->name).as_ref());
            continue;
        }
        if (mod.allTopSymbols.contains(it->name.as_ref())) {
            emitError(it->span, "nk:resolve:duplicate_symbol",
                      keel::format("Duplicate top-level symbol '{}'", it->name).as_ref());
            continue;
        }
        NkSymbol sym;
        sym.id = keel::as<NkSymbolId>(mod.symbols.size());
        sym.isPub = it->isPub;
        sym.name = it->name.clone(alloc);
        sym.span = it->span;
        sym.declStmtIdx = keel::as<keel::u32>(i);
        if (it->kind == NkStmtKind::StructDef) {
            sym.kind = NkSymbolKind::StructType;
            NkSemStructInfo si;
            si.moduleId = modId;
            si.defStmtIdx = keel::as<keel::u32>(i);
            si.isPub = it->isPub;
            si.name = it->name.clone(alloc);
            si.isGenericTemplate = !it->typeParams.empty();
            si.templateSymId = sym.id;
            sym.type = prog.types.registerStruct(keel::move(si));
        } else if (it->kind == NkStmtKind::EnumDef) {
            sym.kind = NkSymbolKind::EnumType;
            NkSemEnumInfo ei;
            ei.moduleId = modId;
            ei.defStmtIdx = keel::as<keel::u32>(i);
            ei.isPub = it->isPub;
            ei.name = it->name.clone(alloc);
            sym.type = prog.types.registerEnum(keel::move(ei));
        } else if (it->kind == NkStmtKind::TypeAlias || it->kind == NkStmtKind::AssignOrAlias) {
            sym.kind = NkSymbolKind::TypeAlias;
            sym.wasAssignOrAlias = (it->kind == NkStmtKind::AssignOrAlias);
            NkAliasInfo ai;
            ai.rhsAst = it->typeAnn.get();
            ai.declStmt = it;
            ai.wasAssignOrAlias = (it->kind == NkStmtKind::AssignOrAlias);
            aliases.put(nkPairKey(modId, sym.id), keel::move(ai));
        } else if (it->kind == NkStmtKind::FnDef) {
            sym.kind = NkSymbolKind::ModuleFn;
        } else if (it->kind == NkStmtKind::PubConst) {
            sym.kind = NkSymbolKind::ModuleConst;
            sym.isPure = checkPureInitExpr(modId, it->expr.get(), keel::as<keel::u32>(i), true);
            keel::discard(evalCompileTimeConst(modId, it->expr.get(), sym.constVal, false));
            if (sym.type == kNkTypeInvalid) {
                switch (sym.constVal.kind) {
                case NkConstKind::Int: sym.type = kNkTypeI64; break;
                case NkConstKind::UInt: sym.type = kNkTypeU64; break;
                case NkConstKind::Float: sym.type = kNkTypeF64; break;
                case NkConstKind::Complex: sym.type = kNkTypeC64; break;
                case NkConstKind::Bool: sym.type = kNkTypeBool; break;
                case NkConstKind::Str: sym.type = kNkTypeStr; break;
                case NkConstKind::EnumVal: sym.type = sym.constVal.enumType; break;
                default: break;
                }
            }
        }
        mod.allTopSymbols.put(sym.name.clone(alloc), sym.id);
        if (sym.isPub) mod.exports.put(sym.name.clone(alloc), sym.id);
        mod.symbols.push_back(keel::move(sym));
    }

    // Phase 1B: Classify AssignOrAlias & resolve TypeAliases.
    for (keel::usize i = 0; i < mod.symbols.size(); ++i) {
        auto &sym = mod.symbols[i];
        if (sym.kind != NkSymbolKind::TypeAlias) continue;
        const keel::u64 key = nkPairKey(modId, sym.id);
        NkAliasInfo *ai = aliases.get(key);
        if (!ai || !ai->declStmt) continue;
        if (ai->wasAssignOrAlias && ai->rhsAst && ai->rhsAst->kind == NkTypeKind::Named && !ai->rhsAst->path.empty()) {
            const keel::StringRef head = ai->rhsAst->path[0].as_ref();
            const bool isSingle = (ai->rhsAst->path.size() == 1u);
            const bool isType = (isSingle && isNkBuiltinTypeName(head))
                || [&]() {
                    const NkSymbol *t = findTopSymbol(modId, head);
                    if (!t) return false;
                    if (isSingle && (t->kind == NkSymbolKind::StructType || t->kind == NkSymbolKind::EnumType
                                     || t->kind == NkSymbolKind::TypeAlias))
                        return true;
                    if (t->kind == NkSymbolKind::ModuleImport && !isSingle) {
                        const NkResolvedModule &dep = prog.modules[t->targetModuleId];
                        if (dep.kind == NkModuleKind::StdBuiltin)
                            return isNkStdModuleType(dep.canonicalPath.as_ref(), ai->rhsAst->path[1].as_ref());
                        if (const NkSymbolId *es = dep.exports.get(ai->rhsAst->path[1].as_ref())) {
                            const auto ek = dep.symbols[*es].kind;
                            return ek == NkSymbolKind::StructType || ek == NkSymbolKind::EnumType
                                || ek == NkSymbolKind::TypeAlias;
                        }
                    }
                    return false;
                }();
            if (!isType) {
                const bool isMut = mutSet.contains(sym.name.as_ref());
                sym.isAliasToValue = true;
                sym.isMutable = isMut;
                sym.isPure = !isMut && checkPureInitExpr(modId, ai->declStmt->expr.get(), sym.declStmtIdx, false);
                sym.kind = sym.isPure ? NkSymbolKind::ModuleConst : NkSymbolKind::ScriptVar;
                if (sym.isPure && isSingle) {
                    if (const NkSymbol *t = findTopSymbol(modId, head); t && t->constVal.kind != NkConstKind::None)
                        sym.constVal = nkCloneConstVal(t->constVal, alloc);
                }
                continue;
            }
        }
        keel::discard(expandAlias(modId, sym.id, {}, sym.span));
    }

    // Phase 1C: Populate EnumDef, StructDef, and ModuleFn signatures.
    for (keel::usize i = 0; i < mod.symbols.size(); ++i) {
        auto &sym = mod.symbols[i];
        if (sym.declStmtIdx == kNkInvalidId) continue;
        const NkStmt *it = mod.parse.module.items[sym.declStmtIdx].get();
        if (!it) continue;

        if (sym.kind == NkSymbolKind::EnumType) {
            const keel::u32 eIdx = prog.types.get(sym.type).defIdx;
            NkTypeId baseTy = kNkTypeI32;
            if (it->enumBaseType) {
                baseTy = resolveTypeAst(modId, it->enumBaseType.get(), false, false, true);
                if (!prog.types.isInt(baseTy)) {
                    emitError(it->enumBaseType->span, "nk:resolve:enum_base_type",
                              "Enum base type must be an integer type (i8..i64, u8..u64)");
                    baseTy = kNkTypeI32;
                }
            }
            bool isSigned = true; keel::i64 sMin = 0, sMax = 0; keel::u64 uMax = 0ULL;
            keel::discard(nkIntRangeOf(baseTy, isSigned, sMin, sMax, uMax));
            NkSemEnumInfo ei;
            ei.moduleId = modId;
            ei.defStmtIdx = sym.declStmtIdx;
            ei.isPub = it->isPub;
            ei.name = it->name.clone(alloc);
            ei.underlyingIntType = baseTy;
            keel::i64 nextS = 0;
            keel::u64 nextU = 0ULL;
            keel::HashMap<keel::String, keel::u8> seenNames;
            keel::HashMap<keel::u64, keel::u8> seenCodes;
            for (const auto &v : it->enumVariants) {
                if (seenNames.contains(v.name.as_ref())) {
                    emitError(v.span, "nk:resolve:duplicate_enum_variant",
                              keel::format("Duplicate enum variant '{}'", v.name).as_ref());
                    continue;
                }
                seenNames.put(v.name.clone(alloc), keel::u8{1});
                NkSemEnumVariant ev;
                ev.name = v.name.clone(alloc);
                if (v.hasExplicitValue) {
                    if (isSigned) {
                        const keel::i64 sv = v.isNegative ? -keel::as<keel::i64>(v.magnitudeBits)
                                                          : keel::as<keel::i64>(v.magnitudeBits);
                        if (sv < sMin || sv > sMax) {
                            emitError(v.span, "nk:resolve:enum_value_overflow",
                                      keel::format("Enum variant '{}' value out of range", v.name).as_ref());
                        }
                        ev.signedVal = sv;
                        ev.unsignedBits = keel::as<keel::u64>(sv);
                        nextS = sv + 1;
                    } else {
                        if (v.isNegative || v.magnitudeBits > uMax) {
                            emitError(v.span, "nk:resolve:enum_value_overflow",
                                      keel::format("Enum variant '{}' value out of range", v.name).as_ref());
                        }
                        ev.unsignedBits = v.magnitudeBits;
                        ev.signedVal = keel::as<keel::i64>(v.magnitudeBits);
                        nextU = v.magnitudeBits + 1ULL;
                    }
                } else {
                    if (isSigned) {
                        ev.signedVal = nextS; ev.unsignedBits = keel::as<keel::u64>(nextS); ++nextS;
                    } else {
                        ev.unsignedBits = nextU; ev.signedVal = keel::as<keel::i64>(nextU); ++nextU;
                    }
                }
                if (seenCodes.contains(ev.unsignedBits)) {
                    emitError(v.span, "nk:resolve:duplicate_enum_value",
                              keel::format("Duplicate discriminant value for enum variant '{}'", v.name).as_ref());
                }
                seenCodes.put(ev.unsignedBits, keel::u8{1});
                ei.variants.push_back(keel::move(ev));
            }
            const_cast<NkSemEnumInfo &>(prog.types.enumInfo(eIdx)) = keel::move(ei);
        } else if (sym.kind == NkSymbolKind::StructType) {
            const NkTypeId selfTy = sym.type;
            const keel::u32 sIdx = prog.types.get(selfTy).defIdx;
            auto &si = prog.types.structInfoMut(sIdx);
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
            for (keel::usize ti = 0; ti < it->typeParams.size(); ++ti) {
                currentTypeParamMap.put(it->typeParams[ti].name.clone(), keel::as<keel::u32>(ti));
                currentTypeParamIds.push_back(keel::as<keel::u32>(ti));
            }
            keel::HashMap<keel::String, keel::u8> seenMembers;
            for (const auto &f : it->structFields) {
                if (seenMembers.contains(f.name.as_ref())) {
                    emitError(f.span, "nk:resolve:duplicate_struct_member",
                              keel::format("Duplicate struct member '{}'", f.name).as_ref());
                    continue;
                }
                seenMembers.put(f.name.clone(alloc), keel::u8{1});
                NkSemStructField sf;
                sf.name = f.name.clone(alloc);
                sf.type = resolveTypeAst(modId, f.type.get(), false, false, true);
                sf.hasDefault = (f.defaultExpr != nullptr);
                sf.isCallbackField = (prog.types.get(sf.type).kind == NkSemTypeKind::Fn);
                si.fields.push_back(keel::move(sf));
            }
            for (const auto &m : it->structMethods) {
                if (seenMembers.contains(m.name.as_ref())) {
                    emitError(m.span, "nk:resolve:duplicate_struct_member",
                              keel::format("Duplicate struct member '{}'", m.name).as_ref());
                    continue;
                }
                seenMembers.put(m.name.clone(alloc), keel::u8{1});
                NkSemStructMethod sm;
                sm.name = m.name.clone(alloc);
                sm.isGeneric = !m.typeParams.empty();
                const keel::usize baseTpCount = it->typeParams.size();
                for (keel::usize mti = 0; mti < m.typeParams.size(); ++mti) {
                    const keel::u32 id = keel::as<keel::u32>(baseTpCount + mti);
                    currentTypeParamMap.put(m.typeParams[mti].name.clone(), id);
                    currentTypeParamIds.push_back(id);
                }
                keel::Array<NkSemFnParam> fps;
                keel::SmallArray<NkTypeId, 2> rts;
                if (m.fnLit) {
                    for (keel::usize pi = 0; pi < m.fnLit->params.size(); ++pi) {
                        const auto &p = m.fnLit->params[pi];
                        NkSemFnParam fp;
                        fp.name = p.name.clone(alloc);
                        fp.hasDefault = (p.defaultExpr != nullptr);
                        if (pi == 0u && isSelfParamName(p.name.as_ref())) {
                            sm.takesSelf = true;
                            if (p.type && p.type->kind == NkTypeKind::Ref) {
                                sm.takesSelfRef = true;
                                fp.type = prog.types.makeRef(selfTy, false);
                            } else {
                                fp.type = selfTy;
                            }
                        } else {
                            fp.type = p.type ? resolveTypeAst(modId, p.type.get(), true, true, true) : kNkTypeAny;
                        }
                        fps.push_back(keel::move(fp));
                    }
                    for (const auto &r : m.fnLit->returnTypes)
                        rts.push_back(resolveTypeAst(modId, r.get(), false, false, true));
                }
                for (keel::usize mti = 0; mti < m.typeParams.size(); ++mti) {
                    currentTypeParamMap.remove(m.typeParams[mti].name.as_ref());
                    currentTypeParamIds.pop_back();
                }
                sm.fnType = prog.types.makeFn(fps.as_ref(), rts.as_ref(), false);
                si.methods.push_back(keel::move(sm));
            }
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
        } else if (sym.kind == NkSymbolKind::ModuleFn && it->expr) {
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
            for (keel::usize ti = 0; ti < it->typeParams.size(); ++ti) {
                currentTypeParamMap.put(it->typeParams[ti].name.clone(), keel::as<keel::u32>(ti));
                currentTypeParamIds.push_back(keel::as<keel::u32>(ti));
            }
            if (it->typeAnn) {
                sym.type = resolveTypeAst(modId, it->typeAnn.get(), false, false, true);
            } else {
                keel::Array<NkSemFnParam> fps;
                for (const auto &p : it->expr->params) {
                    NkSemFnParam fp;
                    fp.name = p.name.clone(alloc);
                    fp.type = p.type ? resolveTypeAst(modId, p.type.get(), true, true, true) : kNkTypeAny;
                    fp.hasDefault = (p.defaultExpr != nullptr);
                    fps.push_back(keel::move(fp));
                }
                keel::SmallArray<NkTypeId, 2> rts;
                for (const auto &r : it->expr->returnTypes)
                    rts.push_back(resolveTypeAst(modId, r.get(), false, false, true));
                sym.type = prog.types.makeFn(fps.as_ref(), rts.as_ref(), false);
            }
            currentTypeParamMap.clear();
            currentTypeParamIds.clear();
        }
    }

    // Identify top-level non-pub, non-generic script helper functions after __nk_main ScriptVars (§3.2.3).
    keel::HashMap<keel::String, keel::u32> scriptVars;
    for (const auto &sym : mod.symbols) {
        if (sym.kind == NkSymbolKind::ScriptVar && sym.declStmtIdx != kNkInvalidId)
            scriptVars.put(sym.name.clone(alloc), sym.declStmtIdx);
    }
    if (!scriptVars.empty()) {
        keel::HashMap<keel::String, keel::u8> modReach;
        keel::Array<keel::String> worklist;
        auto markSeed = [&](const keel::HashMap<keel::String, keel::u8> &refs) {
            for (const auto &kv : refs) {
                if (const NkSymbolId *sid = mod.allTopSymbols.get(kv.key.as_ref())) {
                    if (mod.symbols[*sid].kind == NkSymbolKind::ModuleFn && !modReach.contains(kv.key.as_ref())) {
                        modReach.put(kv.key.clone(alloc), keel::u8{1});
                        worklist.push_back(kv.key.clone(alloc));
                    }
                }
            }
        };
        for (const auto &sym : mod.symbols) {
            if (sym.declStmtIdx == kNkInvalidId) continue;
            const NkStmt *it = mod.parse.module.items[sym.declStmtIdx].get();
            if (!it) continue;
            keel::HashMap<keel::String, keel::u8> refs;
            if (sym.kind == NkSymbolKind::ModuleFn && (sym.isPub || !it->typeParams.empty())) {
                modReach.put(sym.name.clone(alloc), keel::u8{1});
                worklist.push_back(sym.name.clone(alloc));
            } else if (sym.kind == NkSymbolKind::StructType) {
                for (const auto &f : it->structFields) collectIdentRefsExpr(f.defaultExpr.get(), refs);
                for (const auto &m : it->structMethods) collectIdentRefsExpr(m.fnLit.get(), refs);
                markSeed(refs);
            } else if (sym.kind == NkSymbolKind::ModuleConst) {
                collectIdentRefsExpr(it->expr.get(), refs);
                for (const auto &ex : it->exprs) collectIdentRefsExpr(ex.get(), refs);
                markSeed(refs);
            }
        }
        for (keel::usize wi = 0; wi < worklist.size(); ++wi) {
            const NkSymbolId *sid = mod.allTopSymbols.get(worklist[wi].as_ref());
            if (!sid || mod.symbols[*sid].declStmtIdx == kNkInvalidId) continue;
            const NkStmt *it = mod.parse.module.items[mod.symbols[*sid].declStmtIdx].get();
            if (!it || !it->expr) continue;
            keel::HashMap<keel::String, keel::u8> refs;
            collectIdentRefsExpr(it->expr.get(), refs);
            markSeed(refs);
        }
        for (keel::usize i = 0; i < nItems; ++i) {
            NkStmt *it = mod.parse.module.items[i].get();
            if (!it || it->kind != NkStmtKind::FnDef || it->isPub || !it->typeParams.empty()) continue;
            keel::usize j = i;
            bool blocked = false;
            bool usesEarlierScriptVar = false;
            while (j < nItems && mod.parse.module.items[j]
                   && mod.parse.module.items[j]->kind == NkStmtKind::FnDef
                   && !mod.parse.module.items[j]->isPub
                   && mod.parse.module.items[j]->typeParams.empty()) {
                NkStmt *cand = mod.parse.module.items[j].get();
                if (modReach.contains(cand->name.as_ref())) blocked = true;
                keel::HashMap<keel::String, keel::u8> refs;
                collectIdentRefsExpr(cand->expr.get(), refs);
                for (const auto &kv : refs) {
                    if (const keel::u32 *sidx = scriptVars.get(kv.key.as_ref())) {
                        if (*sidx < keel::as<keel::u32>(i)) usesEarlierScriptVar = true;
                        else blocked = true;
                    }
                }
                ++j;
            }
            if (!blocked && usesEarlierScriptVar) {
                for (keel::usize k = i; k < j; ++k) {
                    NkStmt *cand = mod.parse.module.items[k].get();
                    cand->isLocal = true;
                    if (const NkSymbolId *sid = mod.allTopSymbols.get(cand->name.as_ref()))
                        mod.symbols[*sid].kind = NkSymbolKind::LocalFn;
                }
            }
            i = j - 1u;
        }
    }

    // Partition moduleConstInitOrder vs scriptMainItems.
    for (keel::usize i = 0; i < nItems; ++i) {
        const NkStmt *it = mod.parse.module.items[i].get();
        if (!it || it->kind == NkStmtKind::Empty) continue;
        if (it->kind == NkStmtKind::FnDef && it->isLocal) {
            mod.scriptMainItems.push_back(keel::as<keel::u32>(i));
            continue;
        }
        if (isTopPureDefKind(it->kind)) continue;
        if (it->kind == NkStmtKind::PubConst) {
            mod.moduleConstInitOrder.push_back(keel::as<keel::u32>(i));
        } else if (it->kind == NkStmtKind::AssignOrAlias) {
            const NkSymbol *s = findTopSymbol(modId, it->name.as_ref());
            if (s && s->kind == NkSymbolKind::TypeAlias) continue;
            if (s && s->kind == NkSymbolKind::ModuleConst) mod.moduleConstInitOrder.push_back(keel::as<keel::u32>(i));
            else mod.scriptMainItems.push_back(keel::as<keel::u32>(i));
        } else if (it->kind == NkStmtKind::Assign && it->targets.size() == 1u
                   && it->targets[0].kind == NkAssignTargetKind::LValue
                   && it->targets[0].lvalue && it->targets[0].lvalue->kind == NkExprKind::Ident) {
            const NkSymbol *s = findTopSymbol(modId, it->targets[0].lvalue->strVal.as_ref());
            if (s && s->kind == NkSymbolKind::ModuleConst) mod.moduleConstInitOrder.push_back(keel::as<keel::u32>(i));
            else mod.scriptMainItems.push_back(keel::as<keel::u32>(i));
        } else {
            mod.scriptMainItems.push_back(keel::as<keel::u32>(i));
        }
    }

    checkStructValueCycles(modId);
}

} // namespace numkit
