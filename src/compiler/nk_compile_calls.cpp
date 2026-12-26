// src/compiler/nk_compile_calls.cpp
// .nk borrow lowering, named/default arg binding, struct defaults, static methods, and self: ref calls.
#include "compiler/nk_compile_internal.hpp"
#include "common/nk_payloads.hpp"

#include <keel/format.h>

namespace numkit {

namespace {

bool isBuiltinScalarName(keel::StringRef nm, NkTypeId &outTy) noexcept
{
    outTy = lookupNkBuiltinScalarType(nm);
    return outTy != kNkTypeInvalid && outTy != kNkTypeAny && outTy != kNkTypeNone && outTy != kNkTypeErrorStruct;
}

bool isBuiltinStaticTypeName(keel::StringRef nm) noexcept
{
    return nm == "str" || nm == "f64" || nm == "i64" || nm == "mat" || nm == "list";
}

bool isMutatingCoreContainerMethod(keel::StringRef nm) noexcept
{
    return nm == "push" || nm == "pop" || nm == "insert" || nm == "removeAt"
        || nm == "swap" || nm == "clear" || nm == "remove";
}

NkTypeId extractFirstScalarTypeArg(const NkExpr *expr) noexcept
{
    if (!expr || expr->typeArgs.empty() || expr->typeArgs[0].kind != NkTypeOrDimKind::Type)
        return kNkTypeInvalid;
    const NkType *ta = expr->typeArgs[0].typeArg.get();
    if (ta && ta->kind == NkTypeKind::Named && ta->path.size() == 1u)
        return lookupNkBuiltinScalarType(ta->path[0].as_ref());
    return kNkTypeInvalid;
}

keel::Array<keel::u16> orderArgsForChunk(NkChunkBuildState &st, const NkChunk &callee,
                                         keel::ArrayRef<keel::u16> evalRegs,
                                         keel::ArrayRef<keel::String> evalNames)
{
    const keel::usize nParams = callee.numParams;
    keel::Array<keel::u16> ordered;
    ordered.resize(nParams, 0xFFFFu);
    keel::usize pos = 0u;
    for (keel::usize i = 0u; i < evalRegs.size(); ++i) {
        if (i < evalNames.size() && !evalNames[i].empty()) {
            for (keel::usize p = 0u; p < callee.paramNames.size() && p < nParams; ++p) {
                if (callee.paramNames[p].as_ref() == evalNames[i].as_ref()) {
                    ordered[p] = evalRegs[i];
                    break;
                }
            }
        } else {
            if (pos < nParams) ordered[pos++] = evalRegs[i];
        }
    }
    for (keel::usize p = 0u; p < nParams; ++p) {
        if (ordered[p] == 0xFFFFu) {
            const keel::u16 ur = st.allocReg();
            st.emit(NkOp::LoadUnset, ur);
            ordered[p] = ur;
        }
    }
    return ordered;
}

NkBorrowSlotKind inferBorrowKind(const NkCompileCtx &ctx, const NkChunkBuildState &st, const NkExpr *recv) noexcept
{
    const NkExpr *cur = recv;
    bool hasIdx = false;
    bool hasOpt = false;
    while (cur) {
        if (cur->kind == NkExprKind::Index) {
            hasIdx = true;
            cur = cur->lhs.get();
        } else if (cur->kind == NkExprKind::FieldAccess) {
            const NkTypeId bt = ctx.exprType(st, cur->lhs.get());
            if (ctx.out.types.get(bt).kind == NkSemTypeKind::Opt) hasOpt = true;
            cur = cur->lhs.get();
        } else {
            break;
        }
    }
    if (hasOpt) return NkBorrowSlotKind::WriteBackOptField;
    if (hasIdx) return NkBorrowSlotKind::PinContainerElem;
    return NkBorrowSlotKind::Direct;
}

} // namespace

void NkCompileCtx::compileStructInitWithDefaults(NkChunkBuildState &st, NkTypeId structTy,
                                                 keel::ArrayRef<keel::String> argNames,
                                                 keel::ArrayRef<keel::u16> argRegs,
                                                 keel::u16 dstReg)
{
    const NkSemType &sem = out.types.get(structTy);
    NkStructLitDesc sd;
    sd.typeId = structTy;
    if (sem.kind != NkSemTypeKind::Struct) {
        for (keel::usize i = 0u; i < argRegs.size(); ++i) {
            sd.fieldNames.push_back(i < argNames.size() ? argNames[i].clone(alloc) : keel::String{});
            sd.fieldRegs.push_back(argRegs[i]);
        }
        const keel::u32 di = keel::as<keel::u32>(st.chunk->structDescs.size());
        st.chunk->structDescs.push_back(keel::move(sd));
        st.emit(NkOp::MakeStruct, dstReg, 0u, 0u, di);
        return;
    }
    const auto &si = out.types.structInfo(sem.defIdx);
    sd.structName = si.name.clone(alloc);
    const NkStmt *defAst = nullptr;
    if (si.moduleId < resolved.modules.size() && si.defStmtIdx < resolved.modules[si.moduleId].parse.module.items.size())
        defAst = resolved.modules[si.moduleId].parse.module.items[si.defStmtIdx].get();

    const keel::usize nf = si.fields.size();
    keel::Array<keel::u16> fieldRegs;
    fieldRegs.resize(nf, 0xFFFFu);
    keel::usize pos = 0u;
    for (keel::usize i = 0u; i < argRegs.size(); ++i) {
        if (i < argNames.size() && !argNames[i].empty()) {
            for (keel::usize f = 0u; f < nf; ++f) {
                if (si.fields[f].name.as_ref() == argNames[i].as_ref()) {
                    fieldRegs[f] = argRegs[i];
                    break;
                }
            }
        } else if (pos < nf) {
            fieldRegs[pos++] = argRegs[i];
        }
    }
    for (keel::usize f = 0u; f < nf; ++f) {
        sd.fieldNames.push_back(si.fields[f].name.clone(alloc));
        if (fieldRegs[f] == 0xFFFFu) {
            const keel::u16 dr = st.allocReg();
            if (defAst && f < defAst->structFields.size() && defAst->structFields[f].defaultExpr) {
                const NkModuleId savedMod = st.modId;
                st.modId = si.moduleId;
                compileExprInto(st, defAst->structFields[f].defaultExpr.get(), dr, 1u);
                st.modId = savedMod;
            } else {
                st.emit(NkOp::LoadNone, dr);
            }
            fieldRegs[f] = dr;
        }
        sd.fieldRegs.push_back(fieldRegs[f]);
    }
    const keel::u32 di = keel::as<keel::u32>(st.chunk->structDescs.size());
    st.chunk->structDescs.push_back(keel::move(sd));
    st.emit(NkOp::MakeStruct, dstReg, 0u, 0u, di);
}

void NkCompileCtx::compileBorrowInto(NkChunkBuildState &st, const NkExpr *lv, NkBorrowSlotKind slotKind,
                                     keel::u16 outRefReg)
{
    NkBorrowDesc bd;
    bd.outRefReg = outRefReg;
    bd.slotKind = slotKind;
    if (!lv) {
        const keel::u16 tmp = st.allocReg();
        st.emit(NkOp::LoadNone, tmp);
        bd.rootReg = tmp;
        const keel::u32 di = keel::as<keel::u32>(st.chunk->borrowDescs.size());
        st.chunk->borrowDescs.push_back(keel::move(bd));
        st.emit(NkOp::MakeBorrowDirect, 0u, 0u, 0u, di);
        return;
    }
    keel::Array<const NkExpr *> chain;
    const NkExpr *cur = lv;
    while (cur && (cur->kind == NkExprKind::FieldAccess || cur->kind == NkExprKind::Index)) {
        chain.push_back(cur);
        cur = cur->lhs.get();
    }
    if (cur && cur->kind == NkExprKind::Ident) {
        const keel::u16 lr = resolveOrCaptureIdent(st, cur->strVal.as_ref(), bd.rootIsGlobal, bd.rootModId, bd.rootGlobalSlot);
        bd.rootReg = (lr == 0xFFFFu) ? compileExpr(st, cur) : lr;
    } else if (cur && cur->kind == NkExprKind::Unary && cur->unaryOp == NkUnaryOp::Deref) {
        if (cur->lhs && cur->lhs->kind == NkExprKind::Ident) {
            if (NkLocalSlot *loc = st.findLocal(cur->lhs->strVal.as_ref()); loc && loc->isRef)
                bd.rootReg = loc->reg;
            else
                bd.rootReg = compileExpr(st, cur->lhs.get());
        } else {
            bd.rootReg = compileExpr(st, cur->lhs.get());
        }
        bd.steps.push_back(NkFieldPathStep{keel::String::from("__deref__"), false, false, 0u});
    } else if (cur) {
        bd.rootReg = compileExpr(st, cur);
    }
    for (keel::usize i = chain.size(); i > 0u; --i) {
        const NkExpr *node = chain[i - 1u];
        if (node->kind == NkExprKind::FieldAccess) {
            const NkTypeId bTy = exprType(st, node->lhs.get());
            const bool isOpt = (out.types.get(bTy).kind == NkSemTypeKind::Opt);
            bd.steps.push_back(NkFieldPathStep{node->strVal.clone(alloc), isOpt, false, 0u});
        } else if (node->kind == NkExprKind::Index) {
            for (const auto &ix : node->indices) {
                const keel::u16 ir = compileExpr(st, ix.get());
                bd.indexRegs.push_back(ir);
                bd.steps.push_back(NkFieldPathStep{{}, false, true, ir});
            }
        }
    }
    NkOp op = NkOp::MakeBorrowDirect;
    if (slotKind == NkBorrowSlotKind::WriteBackOptField
        || slotKind == NkBorrowSlotKind::WriteBackStrMat
        || slotKind == NkBorrowSlotKind::WriteBackDynamicRef) {
        bd.tempSlotReg = st.allocReg();
        op = NkOp::MakeBorrowWriteBack;
    } else if (slotKind == NkBorrowSlotKind::PinContainerElem) {
        op = NkOp::MakeBorrowPinElem;
    } else if (!bd.steps.empty()) {
        op = NkOp::MakeBorrowField;
    }
    const keel::u32 di = keel::as<keel::u32>(st.chunk->borrowDescs.size());
    st.chunk->borrowDescs.push_back(keel::move(bd));
    st.emit(op, 0u, 0u, 0u, di);
    ++st.borrowDepth;
}

void NkCompileCtx::compileCallInto(NkChunkBuildState &st, const NkExpr *e, const NkBlock *trailingBlk,
                                   keel::u16 dstReg, keel::u32 nRequested)
{
    if (!e || !e->lhs) { st.emit(NkOp::LoadNone, dstReg); return; }
    const NkResolvedExprInfo *info = exprInfo(st, e);
    const NkTypeId retTy = info ? info->type : kNkTypeAny;
    const keel::u32 entryBorrow = st.borrowDepth;

    // Builtin table constructors, scalar casts, list, box, isa
    if (e->lhs->kind == NkExprKind::Ident) {
        const keel::StringRef nm = e->lhs->strVal.as_ref();
        if (nm == "mat") {
            NkMatLitDesc md;
            const NkSemType &mt = out.types.get(retTy);
            md.targetElemType = (mt.kind == NkSemTypeKind::Mat) ? mt.elemType : kNkTypeF64;
            md.isTable = true;
            for (const auto &row : e->argRows) {
                NkMatLitRowDesc rd;
                for (const auto &a : row.args) rd.elemRegs.push_back(compileExpr(st, a.value.get()));
                md.rows.push_back(keel::move(rd));
            }
            const keel::u32 di = keel::as<keel::u32>(st.chunk->matDescs.size());
            st.chunk->matDescs.push_back(keel::move(md));
            st.emit(NkOp::MakeMatTable, dstReg, 0u, 0u, di);
            return;
        }
        if (nm == "dict") {
            const NkSemType &dt = out.types.get(retTy);
            st.emit(NkOp::MakeDict, dstReg, keel::as<keel::u16>(dt.elemType), keel::as<keel::u16>(dt.valType), 0u);
            for (const auto &row : e->argRows) {
                if (row.args.size() < 2u) continue;
                const keel::u16 kr = compileExpr(st, row.args[0].value.get());
                const keel::u16 vr = compileExpr(st, row.args[1].value.get());
                NkIndexDesc id;
                id.baseReg = dstReg; id.valReg = vr; id.idxRegs.push_back(kr); id.isColon.push_back(0u);
                const keel::u32 di = keel::as<keel::u32>(st.chunk->indexDescs.size());
                st.chunk->indexDescs.push_back(keel::move(id));
                st.emit(NkOp::IndexSet, 0u, 0u, 0u, di);
            }
            return;
        }
        NkTypeId scTy = kNkTypeInvalid;
        if (!st.findLocal(nm) && isBuiltinScalarName(nm, scTy)) {
            if (!e->argRows.empty() && !e->argRows[0].args.empty()) {
                const keel::u16 sr = compileExpr(st, e->argRows[0].args[0].value.get());
                st.emit(NkOp::CastScalar, dstReg, sr, 0u, scTy);
                return;
            }
        }
        if (!st.findLocal(nm) && nm == "list") {
            NkCallDesc cd;
            cd.dstBase = dstReg; cd.typeArg = out.types.get(retTy).elemType;
            if (!e->argRows.empty())
                for (const auto &a : e->argRows[0].args) cd.argRegs.push_back(compileExpr(st, a.value.get()));
            const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
            st.chunk->callDescs.push_back(keel::move(cd));
            st.emit(NkOp::MakeList, dstReg, 0u, 0u, di);
            return;
        }
        if (!st.findLocal(nm) && nm == "box") {
            const keel::u16 ir = (!e->argRows.empty() && !e->argRows[0].args.empty())
                ? compileExpr(st, e->argRows[0].args[0].value.get()) : st.allocReg();
            st.emit(NkOp::MakeBox, dstReg, ir, 0u, out.types.get(retTy).elemType);
            return;
        }
        if (!st.findLocal(nm) && nm == "isa" && !e->lhs->typeArgs.empty()) {
            const keel::u16 ar = (!e->argRows.empty() && !e->argRows[0].args.empty())
                ? compileExpr(st, e->argRows[0].args[0].value.get()) : st.allocReg();
            if (info && info->staticIsaKnown) {
                st.emit(NkOp::LoadBool, dstReg, info->staticIsaResult ? 1u : 0u);
                return;
            }
            const NkResolvedExprInfo *tInfo = exprInfo(st, e->lhs.get());
            const NkTypeId tgt = (tInfo && tInfo->type != kNkTypeInvalid && tInfo->type != kNkTypeAny)
                ? tInfo->type : extractFirstScalarTypeArg(e->lhs.get());
            st.emit(NkOp::IsaCheck, dstReg, ar, 0u, tgt);
            return;
        }
    }

    auto emitCommitIfBorrowed = [&]() {
        if (st.borrowDepth > entryBorrow) {
            st.emit(NkOp::CommitBorrow, 0u, 0u, 0u, entryBorrow);
            st.borrowDepth = entryBorrow;
        }
    };

    NkCallDesc cd;
    cd.dstBase = dstReg;
    cd.nRequested = nRequested;
    cd.unpackedMask = info ? info->unpackedArgMask : 0ULL;
    if (!e->argRows.empty()) {
        for (const auto &a : e->argRows[0].args) {
            cd.argNames.push_back(a.name.clone(alloc));
            const NkExpr *av = a.value.get();
            bool forwardedRef = false;
            if (av && av->kind == NkExprKind::Ident
                && out.types.get(exprType(st, av)).kind == NkSemTypeKind::Ref) {
                if (NkLocalSlot *loc = st.findLocal(av->strVal.as_ref()); loc && loc->isRef) {
                    cd.argRegs.push_back(loc->reg);
                    cd.borrowArgFlags.push_back(1u);
                    forwardedRef = true;
                }
            }
            if (!forwardedRef) {
                cd.argRegs.push_back(compileExpr(st, av));
                cd.borrowArgFlags.push_back(
                    (av && av->kind == NkExprKind::Unary && av->unaryOp == NkUnaryOp::Borrow) ? 1u : 0u);
            }
        }
    }
    if (trailingBlk) {
        const keel::u32 cid = allocChunk(st.modId, "trailing", resolved.modules[st.modId].canonicalPath.as_ref());
        st.chunk = &out.chunks[st.chunkId];
        NkChunkBuildState bst;
        bst.chunkId = cid;
        bst.chunk = &out.chunks[cid]; bst.modId = st.modId;
        bst.activeMono = st.activeMono; bst.parent = &st;
        bst.isTrailingBlock = true;
        compileBlock(bst, *trailingBlk, false, 0u, 1u);
        bst.emit(NkOp::Return, 0u, 0u, 0u, 0u);
        st.chunk = &out.chunks[st.chunkId];
        NkClosureDesc cld;
        cld.chunkId = cid; cld.debugName = keel::String::from("trailing", alloc);
        for (const auto &c : bst.parentCaptures) {
            if (c.isBorrowRef) {
                NkLocalSlot *outerLoc = st.findLocal(c.name.as_ref());
                if (outerLoc && outerLoc->isRef) {
                    cld.captureRegs.push_back(c.outerReg);
                    cld.captureIsRecSlot.push_back(false);
                    cld.captureIsRefSnapshot.push_back(false);
                } else {
                    const keel::u16 br = st.allocReg();
                    NkBorrowDesc bd;
                    bd.rootReg = c.outerReg;
                    bd.outRefReg = br;
                    bd.slotKind = NkBorrowSlotKind::Direct;
                    const keel::u32 bdi = keel::as<keel::u32>(st.chunk->borrowDescs.size());
                    st.chunk->borrowDescs.push_back(keel::move(bd));
                    st.emit(NkOp::MakeBorrowDirect, 0u, 0u, 0u, bdi);
                    ++st.borrowDepth;
                    cld.captureRegs.push_back(br);
                    cld.captureIsRecSlot.push_back(false);
                    cld.captureIsRefSnapshot.push_back(false);
                }
            } else {
                cld.captureRegs.push_back(c.outerReg);
                cld.captureIsRecSlot.push_back(c.isRecSlot);
                cld.captureIsRefSnapshot.push_back(c.snapshotRefValue);
            }
        }
        const keel::u32 cdi = keel::as<keel::u32>(st.chunk->closureDescs.size());
        st.chunk->closureDescs.push_back(keel::move(cld));
        const keel::u16 tr = st.allocReg();
        st.emit(NkOp::MakeClosure, tr, 0u, 0u, cdi);
        cd.argNames.push_back({}); cd.argRegs.push_back(tr); cd.borrowArgFlags.push_back(1u);
    }

    auto emitChunkCall = [&](keel::u32 targetChunkId, bool prependSelf, keel::u16 selfReg) {
        if (targetChunkId < out.chunks.size()) {
            keel::Array<keel::u16> combinedRegs;
            keel::Array<keel::String> combinedNames;
            if (prependSelf) { combinedRegs.push_back(selfReg); combinedNames.push_back({}); }
            for (keel::usize i = 0u; i < cd.argRegs.size(); ++i) {
                combinedRegs.push_back(cd.argRegs[i]);
                combinedNames.push_back(i < cd.argNames.size() ? cd.argNames[i].clone(alloc) : keel::String{});
            }
            cd.argRegs = orderArgsForChunk(st, out.chunks[targetChunkId], combinedRegs.as_ref(), combinedNames.as_ref());
        }
        cd.targetId = targetChunkId;
        const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
        st.chunk->callDescs.push_back(keel::move(cd));
        st.emit(NkOp::CallChunk, dstReg, 0u, 0u, di);
        emitCommitIfBorrowed();
    };

    if (e->isBroadcast) {
        const keel::u16 fnReg = compileExpr(st, e->lhs.get());
        cd.targetId = fnReg;
        if (e->lhs->kind == NkExprKind::Ident || e->lhs->kind == NkExprKind::FieldAccess)
            cd.name = e->lhs->strVal.clone(alloc);
        const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
        st.chunk->callDescs.push_back(keel::move(cd));
        st.emit(NkOp::CallBroadcast, dstReg, fnReg, 0u, di);
        emitCommitIfBorrowed();
        return;
    }

    // Qualified / static / method calls
    if (e->lhs->kind == NkExprKind::FieldAccess) {
        const NkExpr *recv = e->lhs->lhs.get();
        const keel::StringRef mem = e->lhs->strVal.as_ref();

        // Static builtin type methods: str.fromUtf8, str.join, f64.parse, i64.parse, mat.fill/row/col, list.from
        if (recv && recv->kind == NkExprKind::Ident && !st.findLocal(recv->strVal.as_ref())) {
            const keel::StringRef rnm = recv->strVal.as_ref();
            if (isBuiltinStaticTypeName(rnm)) {
                cd.name = keel::format("{}.{}", rnm, mem);
                cd.typeArg = extractFirstScalarTypeArg(recv);
                const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                st.chunk->callDescs.push_back(keel::move(cd));
                st.emit(NkOp::CallBuiltin, dstReg, 0u, 0u, di);
                emitCommitIfBorrowed();
                return;
            }
            if (const NkSymbol *ts = findTopSymbol(st.modId, rnm)) {
                if (ts->kind == NkSymbolKind::StructType || (ts->kind == NkSymbolKind::TypeAlias && out.types.get(ts->type).kind == NkSemTypeKind::Struct)) {
                    const NkTypeId sTy = ts->type;
                    const keel::u32 *mc = (info && info->monomorphId != kNkInvalidId)
                        ? out.monoChunks.get(keel::as<keel::u64>(info->monomorphId))
                        : out.methodChunks.get(nkMethodKey(sTy, mem));
                    if (mc) { emitChunkCall(*mc, false, 0u); return; }
                }
            }
        }

        if (recv && recv->kind == NkExprKind::Ident && !st.findLocal(recv->strVal.as_ref())) {
            if (const NkSymbol *ms = findTopSymbol(st.modId, recv->strVal.as_ref());
                ms && ms->kind == NkSymbolKind::ModuleImport && ms->targetModuleId != kNkInvalidId) {
                const NkModuleId mId = ms->targetModuleId;
                const auto &mod = resolved.modules[mId];
                if (mod.kind == NkModuleKind::StdBuiltin) {
                    cd.modName = mod.canonicalPath.clone(alloc);
                    cd.name = keel::String::from(mem, alloc);
                    if (!e->lhs->typeArgs.empty()) cd.typeArg = retTy;
                    else if (!e->argRows.empty() && !e->argRows[0].args.empty())
                        cd.typeArg = exprType(st, e->argRows[0].args[0].value.get());
                    const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                    st.chunk->callDescs.push_back(keel::move(cd));
                    st.emit(NkOp::CallStdMod, dstReg, 0u, 0u, di);
                    emitCommitIfBorrowed();
                    return;
                }
                if (mod.kind == NkModuleKind::MFileFunction || mod.kind == NkModuleKind::MFileClass) {
                    cd.targetId = mId;
                    cd.name = keel::String::from(mem, alloc);
                    const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                    st.chunk->callDescs.push_back(keel::move(cd));
                    st.emit(NkOp::CallMFile, dstReg, 0u, 0u, di);
                    emitCommitIfBorrowed();
                    return;
                }
                if (info && info->monomorphId != kNkInvalidId) {
                    if (const keel::u32 *mc = out.monoChunks.get(keel::as<keel::u64>(info->monomorphId))) {
                        emitChunkCall(*mc, false, 0u);
                        return;
                    }
                }
                if (const keel::u32 *fc = out.modules[mId].fnChunks.get(mem)) {
                    emitChunkCall(*fc, false, 0u);
                    return;
                }
            }
        }

        const NkTypeId rawObjTy = exprType(st, recv);
        const NkSemType &rot = out.types.get(rawObjTy);
        if (rot.kind == NkSemTypeKind::ModuleNs) {
            const NkModuleId mId = rot.moduleId;
            const auto &mod = resolved.modules[mId];
            if (mod.kind == NkModuleKind::StdBuiltin) {
                cd.modName = mod.canonicalPath.clone(alloc);
                cd.name = keel::String::from(mem, alloc);
                if (!e->lhs->typeArgs.empty()) cd.typeArg = retTy;
                else if (!e->argRows.empty() && !e->argRows[0].args.empty())
                    cd.typeArg = exprType(st, e->argRows[0].args[0].value.get());
                const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                st.chunk->callDescs.push_back(keel::move(cd));
                st.emit(NkOp::CallStdMod, dstReg, 0u, 0u, di);
                emitCommitIfBorrowed();
                return;
            }
            if (mod.kind == NkModuleKind::MFileFunction || mod.kind == NkModuleKind::MFileClass) {
                cd.targetId = mId;
                cd.name = keel::String::from(mem, alloc);
                const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                st.chunk->callDescs.push_back(keel::move(cd));
                st.emit(NkOp::CallMFile, dstReg, 0u, 0u, di);
                emitCommitIfBorrowed();
                return;
            }
            if (info && info->monomorphId != kNkInvalidId) {
                if (const keel::u32 *mc = out.monoChunks.get(keel::as<keel::u64>(info->monomorphId))) {
                    emitChunkCall(*mc, false, 0u);
                    return;
                }
            }
            if (const keel::u32 *fc = out.modules[mId].fnChunks.get(mem)) {
                emitChunkCall(*fc, false, 0u);
                return;
            }
        }

        // Struct instance method (including self: ref automatic borrow)
        NkTypeId sTy = rawObjTy;
        if (rot.kind == NkSemTypeKind::Ref || rot.kind == NkSemTypeKind::Box) sTy = rot.elemType;
        if (out.types.get(sTy).kind == NkSemTypeKind::Struct) {
            const auto &si = out.types.structInfo(out.types.get(sTy).defIdx);
            bool found = false, takesSelf = false, takesSelfRef = false;
            for (const auto &md : si.methods) {
                if (md.name.as_ref() == mem) {
                    found = true; takesSelf = md.takesSelf; takesSelfRef = md.takesSelfRef; break;
                }
            }
            const keel::u32 *mc = (info && info->monomorphId != kNkInvalidId)
                ? out.monoChunks.get(keel::as<keel::u64>(info->monomorphId))
                : out.methodChunks.get(nkMethodKey(sTy, mem));
            if (found && mc) {
                keel::u16 selfReg = 0u;
                if (takesSelf) {
                    if (takesSelfRef) {
                        if (rot.kind == NkSemTypeKind::Ref) selfReg = compileExpr(st, recv);
                        else {
                            selfReg = st.allocReg();
                            compileBorrowInto(st, recv, inferBorrowKind(*this, st, recv), selfReg);
                        }
                    } else {
                        selfReg = compileExpr(st, recv);
                        if (rot.kind == NkSemTypeKind::Box) {
                            const keel::u16 dr = st.allocReg();
                            st.emit(NkOp::DerefRead, dr, selfReg);
                            selfReg = dr;
                        }
                    }
                }
                emitChunkCall(*mc, takesSelf, selfReg);
                return;
            }
        }

        keel::u16 selfReg = 0xFFFFu;
        if (recv && isMutatingCoreContainerMethod(mem)) {
            if (recv->kind == NkExprKind::Ident) {
                if (NkLocalSlot *loc = st.findLocal(recv->strVal.as_ref())) {
                    selfReg = loc->reg;
                } else if (out.modules[st.modId].globalSlots.contains(recv->strVal.as_ref())) {
                    selfReg = st.allocReg();
                    compileBorrowInto(st, recv, NkBorrowSlotKind::Direct, selfReg);
                } else {
                    selfReg = compileExpr(st, recv);
                }
            } else if (recv->kind == NkExprKind::FieldAccess || recv->kind == NkExprKind::Index
                       || (recv->kind == NkExprKind::Unary && recv->unaryOp == NkUnaryOp::Deref)) {
                selfReg = st.allocReg();
                compileBorrowInto(st, recv, inferBorrowKind(*this, st, recv), selfReg);
            } else {
                selfReg = compileExpr(st, recv);
            }
        } else {
            selfReg = compileExpr(st, recv);
        }
        cd.name = keel::String::from(mem, alloc);
        cd.targetId = selfReg;
        if (!e->lhs->typeArgs.empty()) cd.typeArg = retTy;
        const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
        st.chunk->callDescs.push_back(keel::move(cd));
        st.emit(NkOp::CallMethod, dstReg, selfReg, 0u, di);
        emitCommitIfBorrowed();
        return;
    }

    // Direct identifier calls
    if (e->lhs->kind == NkExprKind::Ident) {
        const keel::StringRef nm = e->lhs->strVal.as_ref();
        if (!st.findLocal(nm)) {
            if (const NkSymbol *sym = findTopSymbol(st.modId, nm)) {
                if (sym->kind == NkSymbolKind::ModuleImport && sym->targetModuleId != kNkInvalidId) {
                    const auto &dep = resolved.modules[sym->targetModuleId];
                    if (dep.kind == NkModuleKind::MFileFunction || dep.kind == NkModuleKind::MFileClass) {
                        cd.targetId = sym->targetModuleId;
                        cd.name = dep.mfileSig.primaryName.clone(alloc);
                        const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                        st.chunk->callDescs.push_back(keel::move(cd));
                        st.emit(NkOp::CallMFile, dstReg, 0u, 0u, di);
                        emitCommitIfBorrowed();
                        return;
                    }
                }
                if ((sym->kind == NkSymbolKind::StructType || sym->kind == NkSymbolKind::TypeAlias)
                    && out.types.get(retTy).kind == NkSemTypeKind::Struct) {
                    compileStructInitWithDefaults(st, retTy, cd.argNames.as_ref(), cd.argRegs.as_ref(), dstReg);
                    emitCommitIfBorrowed();
                    return;
                }
                if (sym->kind == NkSymbolKind::ModuleFn) {
                    if (info && info->monomorphId != kNkInvalidId) {
                        if (const keel::u32 *mc = out.monoChunks.get(keel::as<keel::u64>(info->monomorphId))) {
                            emitChunkCall(*mc, false, 0u);
                            return;
                        }
                    }
                    if (const keel::u32 *fc = out.modules[st.modId].fnChunks.get(nm)) {
                        emitChunkCall(*fc, false, 0u);
                        return;
                    }
                }
            }
            if (findNkPreludeFn(nm) != nullptr) {
                cd.name = keel::String::from(nm, alloc);
                cd.typeArg = extractFirstScalarTypeArg(e->lhs.get());
                const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
                st.chunk->callDescs.push_back(keel::move(cd));
                st.emit(NkOp::CallBuiltin, dstReg, 0u, 0u, di);
                emitCommitIfBorrowed();
                return;
            }
        }
    }

    const keel::u16 fnReg = compileExpr(st, e->lhs.get());
    cd.targetId = fnReg;
    const keel::u32 di = keel::as<keel::u32>(st.chunk->callDescs.size());
    st.chunk->callDescs.push_back(keel::move(cd));
    st.emit(NkOp::CallValue, dstReg, fnReg, 0u, di);
    emitCommitIfBorrowed();
}

} // namespace numkit
