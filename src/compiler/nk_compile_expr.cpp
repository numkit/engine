// src/compiler/nk_compile_expr.cpp
// .nk non-call expression lowering: literals, ops, indexing, structs, closures, if/match/try expr.
#include "compiler/nk_compile_internal.hpp"
#include "common/nk_payloads.hpp"

#include <keel/format.h>

namespace numkit {

namespace {

Value makeAdaptedIntConst(keel::u64 bits, NkTypeId ty) noexcept
{
    switch (ty) {
    case kNkTypeI8:  return Value::intScalar(keel::as<keel::i8>(keel::as<keel::i64>(bits)));
    case kNkTypeI16: return Value::intScalar(keel::as<keel::i16>(keel::as<keel::i64>(bits)));
    case kNkTypeI32: return Value::intScalar(keel::as<keel::i32>(keel::as<keel::i64>(bits)));
    case kNkTypeU8:  return Value::intScalar(keel::as<keel::u8>(bits));
    case kNkTypeU16: return Value::intScalar(keel::as<keel::u16>(bits));
    case kNkTypeU32: return Value::intScalar(keel::as<keel::u32>(bits));
    case kNkTypeU64: return Value::intScalar(bits);
    case kNkTypeF32: return Value::singleScalar(keel::as<keel::f32>(keel::as<keel::i64>(bits)));
    case kNkTypeF64: return Value::scalar(keel::as<keel::f64>(keel::as<keel::i64>(bits)));
    case kNkTypeC32: return Value::complexSingleScalar(keel::as<keel::f32>(keel::as<keel::i64>(bits)), 0.0f);
    case kNkTypeC64: return Value::complexScalar(keel::as<keel::f64>(keel::as<keel::i64>(bits)), 0.0);
    default:         return Value::intScalar(keel::as<keel::i64>(bits));
    }
}

} // namespace

keel::u16 NkCompileCtx::compileExpr(NkChunkBuildState &st, const NkExpr *e)
{
    const keel::u16 r = st.allocReg();
    compileExprInto(st, e, r, 1u);
    return r;
}

keel::u16 NkCompileCtx::resolveOrCaptureIdent(NkChunkBuildState &st, keel::StringRef nm,
                                              bool &outIsGlobal, NkModuleId &outMod, keel::u32 &outSlot)
{
    outIsGlobal = false;
    if (NkLocalSlot *loc = st.findLocal(nm)) return loc->reg;
    if (const keel::u16 *cap = st.captureIndexMap.get(nm)) return *cap;
    NkChunkBuildState *p = st.parent;
    while (p) {
        if (NkLocalSlot *pl = p->findLocal(nm)) {
            const keel::u16 cr = st.allocReg();
            const keel::u32 cIdx = keel::as<keel::u32>(st.parentCaptures.size());
            NkCaptureBinding cb;
            cb.name = keel::String::from(nm, alloc);
            cb.outerReg = pl->reg;
            cb.isRecSlot = pl->isRecFnSlot;
            if (st.isTrailingBlock) {
                cb.isBorrowRef = true;
                st.bindLocal(nm, pl->type, true, false, cr);
            } else if (pl->isRef && p->isTrailingBlock) {
                cb.snapshotRefValue = true;
            }
            st.parentCaptures.push_back(keel::move(cb));
            st.captureIndexMap.put(keel::String::from(nm, alloc), cr);
            st.emit(NkOp::LoadCapture, cr, 0u, 0u, cIdx);
            return cr;
        }
        p = p->parent;
    }
    if (const keel::u32 *g = out.modules[st.modId].globalSlots.get(nm)) {
        outIsGlobal = true;
        outMod = st.modId;
        outSlot = *g;
        return 0xFFFFu;
    }
    return 0xFFFFu;
}

void NkCompileCtx::compileExprInto(NkChunkBuildState &st, const NkExpr *e, keel::u16 dstReg, keel::u32 nRequested)
{
    if (!e) { st.emit(NkOp::LoadNone, dstReg); return; }
    st.setSpan(e->span, false);
    const NkResolvedExprInfo *info = exprInfo(st, e);
    const NkTypeId ty = info ? info->type : kNkTypeAny;

    switch (e->kind) {
    case NkExprKind::ErrorExpr:
    case NkExprKind::NoneLit:
        st.emit(NkOp::LoadNone, dstReg);
        break;
    case NkExprKind::BoolLit:
        st.emit(NkOp::LoadBool, dstReg, e->boolVal ? 1u : 0u);
        break;
    case NkExprKind::IntLit:
        st.emit(NkOp::LoadConst, dstReg, 0u, 0u, st.addConst(makeAdaptedIntConst(e->intBits, ty)));
        break;
    case NkExprKind::FloatLit:
        st.emit(NkOp::LoadConst, dstReg, 0u, 0u, st.addConst(
            (ty == kNkTypeF32) ? Value::singleScalar(keel::as<keel::f32>(e->floatVal))
            : (ty == kNkTypeC32) ? Value::complexSingleScalar(keel::as<keel::f32>(e->floatVal), 0.0f)
            : (ty == kNkTypeC64) ? Value::complexScalar(e->floatVal, 0.0)
            : Value::scalar(e->floatVal)));
        break;
    case NkExprKind::ImagLit:
        st.emit(NkOp::LoadConst, dstReg, 0u, 0u, st.addConst(
            (ty == kNkTypeC32) ? Value::complexSingleScalar(0.0f, keel::as<keel::f32>(e->floatVal))
                               : Value::complexScalar(0.0, e->floatVal)));
        break;
    case NkExprKind::StringLit:
        st.emit(NkOp::LoadConst, dstReg, 0u, 0u, st.addConst(nkMakeStr(e->strVal.as_ref(), alloc)));
        break;
    case NkExprKind::ColonAll:
        st.emit(NkOp::MakeColonAll, dstReg);
        break;
    case NkExprKind::EndSentinel:
        if (!st.endStack.empty()) {
            const auto top = st.endStack.back();
            st.emit(NkOp::EndLength, dstReg, top.first, top.second);
        } else {
            st.emit(NkOp::LoadI64Imm, dstReg, 0u, 0u, st.addConst(Value::intScalar<keel::i64>(-1)));
        }
        break;
    case NkExprKind::Ident: {
        const keel::StringRef nm = e->strVal.as_ref();
        bool isGlobal = false;
        NkModuleId gMod = 0u;
        keel::u32 gSlot = 0u;
        const keel::u16 lr = resolveOrCaptureIdent(st, nm, isGlobal, gMod, gSlot);
        if (lr != 0xFFFFu) {
            const NkLocalSlot *loc = st.findLocal(nm);
            if (loc && loc->isRef) st.emit(NkOp::DerefRead, dstReg, lr);
            else if (lr != dstReg) st.emit(NkOp::Move, dstReg, lr);
            break;
        }
        if (isGlobal) {
            st.emit(NkOp::LoadGlobal, dstReg, 0u, keel::as<keel::u16>(gMod), gSlot);
            break;
        }
        if (const NkBuiltinConstSpec *pc = findNkPreludeConst(nm)) {
            st.emit(NkOp::LoadConst, dstReg, 0u, 0u, st.addConst(Value::scalar(pc->val)));
            break;
        }
        if (info && info->monomorphId != kNkInvalidId) {
            if (const keel::u32 *mc = out.monoChunks.get(keel::as<keel::u64>(info->monomorphId))) {
                NkClosureDesc cd{*mc, ty, keel::String::from(nm, alloc), {}, {}};
                const keel::u32 di = keel::as<keel::u32>(st.chunk->closureDescs.size());
                st.chunk->closureDescs.push_back(keel::move(cd));
                st.emit(NkOp::MakeClosure, dstReg, 0u, 0u, di);
                break;
            }
        }
        if (const keel::u32 *fc = out.modules[st.modId].fnChunks.get(nm)) {
            NkClosureDesc cd{*fc, ty, keel::String::from(nm, alloc), {}, {}};
            const keel::u32 di = keel::as<keel::u32>(st.chunk->closureDescs.size());
            st.chunk->closureDescs.push_back(keel::move(cd));
            st.emit(NkOp::MakeClosure, dstReg, 0u, 0u, di);
            break;
        }
        st.emit(NkOp::LoadNone, dstReg);
        break;
    }
    case NkExprKind::ShortEnumLit: {
        const NkSemType &et = out.types.get(ty);
        if (et.kind == NkSemTypeKind::Enum) {
            const auto &ei = out.types.enumInfo(et.defIdx);
            for (const auto &ev : ei.variants) {
                if (ev.name.as_ref() == e->strVal.as_ref()) {
                    NkEnumLitDesc ed{ty, ei.name.clone(alloc), ev.name.clone(alloc),
                                     ei.underlyingIntType, ev.signedVal, ev.unsignedBits};
                    const keel::u32 di = keel::as<keel::u32>(st.chunk->enumDescs.size());
                    st.chunk->enumDescs.push_back(keel::move(ed));
                    st.emit(NkOp::MakeEnum, dstReg, 0u, 0u, di);
                    break;
                }
            }
        } else {
            NkEnumLitDesc ed{kNkTypeAny, {}, e->strVal.clone(alloc), kNkTypeI32, 0, 0ULL};
            const keel::u32 di = keel::as<keel::u32>(st.chunk->enumDescs.size());
            st.chunk->enumDescs.push_back(keel::move(ed));
            st.emit(NkOp::MakeEnum, dstReg, 0u, 0u, di);
        }
        break;
    }
    case NkExprKind::Unary: {
        if (e->unaryOp == NkUnaryOp::Borrow) {
            compileBorrowInto(st, e->lhs.get(), info ? info->borrowSlot : NkBorrowSlotKind::Direct, dstReg);
            break;
        }
        if (e->unaryOp == NkUnaryOp::Deref && e->lhs && e->lhs->kind == NkExprKind::Ident) {
            if (NkLocalSlot *loc = st.findLocal(e->lhs->strVal.as_ref()); loc && loc->isRef) {
                st.emit(NkOp::DerefRead, dstReg, loc->reg);
                break;
            }
        }
        const keel::u16 sub = compileExpr(st, e->lhs.get());
        NkOp op = NkOp::UnaryNeg;
        switch (e->unaryOp) {
        case NkUnaryOp::Neg: op = NkOp::UnaryNeg; break;
        case NkUnaryOp::Pos: op = NkOp::UnaryPos; break;
        case NkUnaryOp::Not: op = NkOp::UnaryNot; break;
        case NkUnaryOp::Deref: op = NkOp::DerefRead; break;
        case NkUnaryOp::TransposeConj: op = NkOp::TransposeConj; break;
        case NkUnaryOp::TransposeNonConj: op = NkOp::TransposeNonConj; break;
        default: break;
        }
        st.emit(op, dstReg, sub);
        break;
    }
    case NkExprKind::Binary: {
        if (e->binaryOp == NkBinaryOp::ShortAnd) {
            compileExprInto(st, e->lhs.get(), dstReg, 1u);
            const keel::u32 jFalse = st.emit(NkOp::JumpIfFalse, dstReg);
            compileExprInto(st, e->rhs.get(), dstReg, 1u);
            st.patchJump(jFalse, st.curPc());
            break;
        }
        if (e->binaryOp == NkBinaryOp::ShortOr) {
            compileExprInto(st, e->lhs.get(), dstReg, 1u);
            const keel::u32 jTrue = st.emit(NkOp::JumpIfTrue, dstReg);
            compileExprInto(st, e->rhs.get(), dstReg, 1u);
            st.patchJump(jTrue, st.curPc());
            break;
        }
        const keel::u16 l = compileExpr(st, e->lhs.get());
        const keel::u16 r = compileExpr(st, e->rhs.get());
        NkOp op = NkOp::BinAdd;
        switch (e->binaryOp) {
        case NkBinaryOp::Add: op = NkOp::BinAdd; break;
        case NkBinaryOp::Sub: op = NkOp::BinSub; break;
        case NkBinaryOp::Mul: op = NkOp::BinMul; break;
        case NkBinaryOp::Div: op = NkOp::BinDiv; break;
        case NkBinaryOp::LeftDiv: op = NkOp::BinLeftDiv; break;
        case NkBinaryOp::ElemMul: op = NkOp::ElemMul; break;
        case NkBinaryOp::ElemDiv: op = NkOp::ElemDiv; break;
        case NkBinaryOp::Pow: op = NkOp::BinPow; break;
        case NkBinaryOp::ElemPow: op = NkOp::ElemPow; break;
        case NkBinaryOp::Eq: op = NkOp::CmpEq; break;
        case NkBinaryOp::Ne: op = NkOp::CmpNe; break;
        case NkBinaryOp::Lt: op = NkOp::CmpLt; break;
        case NkBinaryOp::Le: op = NkOp::CmpLe; break;
        case NkBinaryOp::Gt: op = NkOp::CmpGt; break;
        case NkBinaryOp::Ge: op = NkOp::CmpGe; break;
        case NkBinaryOp::ElemAnd: op = NkOp::ElemAnd; break;
        case NkBinaryOp::ElemOr: op = NkOp::ElemOr; break;
        default: break;
        }
        st.emit(op, dstReg, l, r);
        break;
    }
    case NkExprKind::Range: {
        const keel::u16 a = compileExpr(st, e->lhs.get());
        if (e->mid) {
            const keel::u16 s = compileExpr(st, e->mid.get());
            const keel::u16 b = compileExpr(st, e->rhs.get());
            st.emit(NkOp::MakeRange3, dstReg, a, s, b);
        } else {
            const keel::u16 b = compileExpr(st, e->rhs.get());
            st.emit(NkOp::MakeRange2, dstReg, a, b);
        }
        break;
    }
    case NkExprKind::MatLit: {
        NkMatLitDesc md;
        const NkSemType &mt = out.types.get(ty);
        md.targetElemType = (mt.kind == NkSemTypeKind::Mat) ? mt.elemType : kNkTypeF64;
        md.isTable = false;
        for (const auto &row : e->matRows) {
            NkMatLitRowDesc rd;
            for (const auto &el : row.elems) rd.elemRegs.push_back(compileExpr(st, el.get()));
            md.rows.push_back(keel::move(rd));
        }
        const keel::u32 di = keel::as<keel::u32>(st.chunk->matDescs.size());
        st.chunk->matDescs.push_back(keel::move(md));
        st.emit(NkOp::MakeMatLit, dstReg, 0u, 0u, di);
        break;
    }
    case NkExprKind::StructLit: {
        keel::Array<keel::String> names;
        keel::Array<keel::u16> regs;
        for (const auto &f : e->structFields) {
            names.push_back(f.name.clone(alloc));
            regs.push_back(compileExpr(st, f.value.get()));
        }
        compileStructInitWithDefaults(st, ty, names.as_ref(), regs.as_ref(), dstReg);
        break;
    }
    case NkExprKind::FieldAccess: {
        NkModuleId impModId = kNkInvalidId;
        if (e->lhs && e->lhs->kind == NkExprKind::Ident && !st.findLocal(e->lhs->strVal.as_ref())) {
            if (const NkSymbol *ms = findTopSymbol(st.modId, e->lhs->strVal.as_ref());
                ms && ms->kind == NkSymbolKind::ModuleImport && ms->targetModuleId != kNkInvalidId) {
                impModId = ms->targetModuleId;
            }
        }
        const NkTypeId baseTy = exprType(st, e->lhs.get());
        const NkSemType &bt = out.types.get(baseTy);
        if (bt.kind == NkSemTypeKind::ModuleNs || impModId != kNkInvalidId) {
            const NkModuleId mId = (bt.kind == NkSemTypeKind::ModuleNs) ? bt.moduleId : impModId;
            if (const NkSymbol *sym = findTopSymbol(mId, e->strVal.as_ref())) {
                if (sym->kind == NkSymbolKind::ModuleConst) {
                    if (const keel::u32 *gs = out.modules[mId].globalSlots.get(e->strVal.as_ref())) {
                        st.emit(NkOp::LoadGlobal, dstReg, 0u, keel::as<keel::u16>(mId), *gs);
                        break;
                    }
                } else if (sym->kind == NkSymbolKind::ModuleFn) {
                    const keel::u32 cid = (info && info->monomorphId != kNkInvalidId)
                        ? (*out.monoChunks.get(keel::as<keel::u64>(info->monomorphId)))
                        : (*out.modules[mId].fnChunks.get(e->strVal.as_ref()));
                    NkClosureDesc cd{cid, ty, e->strVal.clone(alloc), {}, {}};
                    const keel::u32 di = keel::as<keel::u32>(st.chunk->closureDescs.size());
                    st.chunk->closureDescs.push_back(keel::move(cd));
                    st.emit(NkOp::MakeClosure, dstReg, 0u, 0u, di);
                    break;
                }
            }
            if (const NkBuiltinConstSpec *mc = findNkStdModuleConst(resolved.modules[mId].canonicalPath.as_ref(), e->strVal.as_ref())) {
                if (resolved.modules[mId].canonicalPath == "ffi" && e->strVal.as_ref() == "null") {
                    NkCallDesc cd;
                    cd.modName = keel::String::from("ffi", alloc);
                    cd.name = keel::String::from("__null", alloc);
                    cd.dstBase = dstReg;
                    cd.nRequested = 1u;
                    const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                    st.chunk->callDescs.push_back(keel::move(cd));
                    st.emit(NkOp::CallStdMod, dstReg, 0u, 0u, di);
                } else {
                    st.emit(NkOp::LoadConst, dstReg, 0u, 0u, st.addConst(Value::scalar(mc->val)));
                }
                break;
            }
        }
        if (out.types.get(ty).kind == NkSemTypeKind::Enum && e->lhs && e->lhs->kind == NkExprKind::Ident) {
            const NkSemType &et = out.types.get(ty);
            const auto &ei = out.types.enumInfo(et.defIdx);
            for (const auto &ev : ei.variants) {
                if (ev.name.as_ref() == e->strVal.as_ref()) {
                    NkEnumLitDesc ed{ty, ei.name.clone(alloc), ev.name.clone(alloc),
                                     ei.underlyingIntType, ev.signedVal, ev.unsignedBits};
                    const keel::u32 di = keel::as<keel::u32>(st.chunk->enumDescs.size());
                    st.chunk->enumDescs.push_back(keel::move(ed));
                    st.emit(NkOp::MakeEnum, dstReg, 0u, 0u, di);
                    return;
                }
            }
        }
        const keel::u16 br = compileExpr(st, e->lhs.get());
        st.emit(NkOp::GetField, dstReg, br, 0u, st.addConst(nkMakeStr(e->strVal.as_ref(), alloc)));
        break;
    }
    case NkExprKind::Index: {
        const keel::u16 baseReg = compileExpr(st, e->lhs.get());
        NkIndexDesc id;
        id.baseReg = baseReg;
        const keel::usize nAx = e->indices.size();
        for (keel::usize i = 0u; i < nAx; ++i) {
            const NkExpr *ix = e->indices[i].get();
            if (!ix || ix->kind == NkExprKind::ColonAll) {
                id.idxRegs.push_back(0u);
                id.isColon.push_back(1u);
            } else {
                const keel::u16 axis1 = (nAx == 1u) ? 0u : keel::as<keel::u16>(i + 1u);
                st.endStack.push_back({baseReg, axis1});
                const keel::u16 ir = compileExpr(st, ix);
                st.endStack.pop_back();
                id.idxRegs.push_back(ir);
                id.isColon.push_back(0u);
            }
        }
        const keel::u32 di = keel::as<keel::u32>(st.chunk->indexDescs.size());
        st.chunk->indexDescs.push_back(keel::move(id));
        const NkIndexMode mode = info ? info->indexMode : NkIndexMode::Dynamic;
        const NkOp op = (mode == NkIndexMode::Scalar) ? NkOp::IndexScalar
                      : (mode == NkIndexMode::Slice) ? NkOp::IndexSlice
                      : NkOp::IndexDynamic;
        st.emit(op, dstReg, 0u, 0u, di);
        break;
    }
    case NkExprKind::FnLit: {
        keel::Array<NkCaptureBinding> caps;
        const keel::u32 cid = compileFnBody(st.modId, "anon", e, kNkTypeInvalid, false, false,
                                            st.activeMono, &st, &caps, ty);
        st.chunk = &out.chunks[st.chunkId];
        NkClosureDesc cd;
        cd.chunkId = cid;
        cd.fnTypeId = ty;
        cd.debugName = keel::String::from("anon", alloc);
        for (const auto &c : caps) {
            cd.captureRegs.push_back(c.outerReg);
            cd.captureIsRecSlot.push_back(c.isRecSlot);
            cd.captureIsRefSnapshot.push_back(c.snapshotRefValue);
        }
        const keel::u32 di = keel::as<keel::u32>(st.chunk->closureDescs.size());
        st.chunk->closureDescs.push_back(keel::move(cd));
        st.emit(NkOp::MakeClosure, dstReg, 0u, 0u, di);
        break;
    }
    case NkExprKind::IfExpr: {
        keel::Array<keel::u32> endJumps;
        for (const auto &br : e->ifBranches) {
            const NkResolvedExprInfo *ci = exprInfo(st, br.cond.get());
            if (ci && ci->staticIsaKnown) {
                if (!ci->staticIsaResult) continue;
                compileBlock(st, br.body, true, dstReg, nRequested);
                for (keel::u32 jp : endJumps) st.patchJump(jp, st.curPc());
                return;
            }
            const keel::u16 cr = compileExpr(st, br.cond.get());
            const keel::u32 jNext = st.emit(NkOp::JumpIfFalse, cr);
            compileBlock(st, br.body, true, dstReg, nRequested);
            endJumps.push_back(st.emit(NkOp::Jump));
            st.patchJump(jNext, st.curPc());
        }
        if (e->hasElse) compileBlock(st, e->elseBody, true, dstReg, nRequested);
        else st.emit(NkOp::LoadNone, dstReg);
        for (keel::u32 jp : endJumps) st.patchJump(jp, st.curPc());
        break;
    }
    case NkExprKind::MatchExpr: {
        const keel::u16 scrut = compileExpr(st, e->lhs.get());
        keel::Array<keel::u32> endJumps;
        for (const auto &arm : e->matchArms) {
            if (arm.isWildcard) {
                compileBlock(st, arm.body, true, dstReg, nRequested);
                endJumps.push_back(st.emit(NkOp::Jump));
                continue;
            }
            keel::Array<keel::u32> hitJumps;
            for (const auto &pat : arm.items) {
                const keel::u16 pr = st.allocReg();
                if (pat.kind == NkMatchPatKind::NoneLit) st.emit(NkOp::LoadNone, pr);
                else if (pat.kind == NkMatchPatKind::BoolLit) st.emit(NkOp::LoadBool, pr, pat.boolVal ? 1u : 0u);
                else if (pat.kind == NkMatchPatKind::IntLit) {
                    const keel::i64 v = pat.isNegative ? -keel::as<keel::i64>(pat.intBits) : keel::as<keel::i64>(pat.intBits);
                    st.emit(NkOp::LoadConst, pr, 0u, 0u, st.addConst(Value::intScalar<keel::i64>(v)));
                } else if (pat.kind == NkMatchPatKind::StringLit) {
                    st.emit(NkOp::LoadConst, pr, 0u, 0u, st.addConst(nkMakeStr(pat.strVal.as_ref(), alloc)));
                } else {
                    const keel::StringRef vName = pat.path.empty() ? keel::StringRef{} : pat.path.back().as_ref();
                    const NkTypeId stTy = exprType(st, e->lhs.get());
                    const NkSemType &sem = out.types.get(stTy);
                    if (sem.kind == NkSemTypeKind::Enum) {
                        const auto &ei = out.types.enumInfo(sem.defIdx);
                        for (const auto &ev : ei.variants) {
                            if (ev.name.as_ref() == vName) {
                                NkEnumLitDesc ed{stTy, ei.name.clone(alloc), ev.name.clone(alloc),
                                                 ei.underlyingIntType, ev.signedVal, ev.unsignedBits};
                                const keel::u32 di = keel::as<keel::u32>(st.chunk->enumDescs.size());
                                st.chunk->enumDescs.push_back(keel::move(ed));
                                st.emit(NkOp::MakeEnum, pr, 0u, 0u, di);
                                break;
                            }
                        }
                    }
                }
                const keel::u16 eqR = st.allocReg();
                st.emitFlags(NkOp::CmpEq, 1u, eqR, scrut, pr);
                hitJumps.push_back(st.emit(NkOp::JumpIfTrue, eqR));
            }
            const keel::u32 jSkip = st.emit(NkOp::Jump);
            for (keel::u32 hj : hitJumps) st.patchJump(hj, st.curPc());
            compileBlock(st, arm.body, true, dstReg, nRequested);
            endJumps.push_back(st.emit(NkOp::Jump));
            st.patchJump(jSkip, st.curPc());
        }
        for (keel::u32 ej : endJumps) st.patchJump(ej, st.curPc());
        break;
    }
    case NkExprKind::TryExpr: {
        st.pushScope();
        const keel::u16 catchReg = st.allocReg();
        const keel::u32 enterPc = st.emit(NkOp::EnterTry, catchReg, keel::as<keel::u16>(st.scopeDepth),
                                          keel::as<keel::u16>(st.borrowDepth), 0u);
        compileBlock(st, e->body, true, dstReg, nRequested);
        st.emit(NkOp::LeaveTry);
        const keel::u32 jAfter = st.emit(NkOp::Jump);
        st.patchJump(enterPc, st.curPc());
        st.pushScope();
        if (!e->catchVar.empty() && e->catchVar.as_ref() != "_")
            st.bindLocal(e->catchVar.as_ref(), kNkTypeErrorStruct, false, false, catchReg);
        compileBlock(st, e->elseBody, true, dstReg, nRequested);
        st.popScopeMetadataOnly();
        st.patchJump(jAfter, st.curPc());
        st.popScopeMetadataOnly();
        break;
    }
    case NkExprKind::Call:
        compileCallInto(st, e, nullptr, dstReg, nRequested);
        break;
    }
}

} // namespace numkit
