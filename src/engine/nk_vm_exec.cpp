// src/engine/nk_vm_exec.cpp
// Core .nk bytecode dispatch loop (runLoop) with pausable debug hooks and .nk -> .m stepping.
#include "engine/nk_vm.hpp"
#include "engine/nk_vm_ffi.hpp"
#include "engine/nk_vm_task.hpp"
#include "common/debug_hook.hpp"
#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"

#include <keel/format.h>
#include <keel/fs.h>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

bool isTruthy(const Value &v) noexcept
{
    if (v.isNone() || v.isUnset()) return false;
    return v.toBool();
}

keel::usize nextUtf8Offset(keel::StringRef s, keel::usize off) noexcept
{
    if (off >= s.size()) return s.size();
    const keel::u8 b0 = keel::as<keel::u8>(s[off]);
    keel::usize step = 1u;
    if ((b0 & 0xE0u) == 0xC0u) step = 2u;
    else if ((b0 & 0xF0u) == 0xE0u) step = 3u;
    else if ((b0 & 0xF8u) == 0xF0u) step = 4u;
    return keel::min(off + step, s.size());
}

Value sliceMatrixAxis(const Value &src, keel::usize sIdx, keel::usize ax, bool dropLast)
{
    const Dims d = src.dims();
    const keel::u8 srcRank = keel::max<keel::u8>(2u, src.nkRank() >= 2u ? src.nkRank() : keel::as<keel::u8>(d.ndim()));
    keel::SmallArray<keel::usize, 4> shape, outShape, srcStrides;
    keel::usize st = 1u;
    for (keel::usize k = 0u; k < srcRank; ++k) {
        const keel::usize dk = nkDim(d, k);
        shape.push_back(dk);
        outShape.push_back((k == ax) ? 1u : dk);
        srcStrides.push_back(st);
        st *= dk;
    }
    keel::u8 outRank = srcRank;
    if (dropLast && srcRank >= 3u && ax == keel::as<keel::usize>(srcRank - 1u)) {
        outShape.pop_back();
        outRank = keel::as<keel::u8>(outShape.size());
    }
    Dims outDims = nkMakeDims(outShape.as_ref());
    Value out = Value::nkMatrixUninit(outDims, src.type(), outRank);
    const keel::usize outN = out.numel();
    for (keel::usize oi = 0u; oi < outN; ++oi) {
        keel::usize rem = oi, srcLin = 0u;
        for (keel::usize k = 0u; k < shape.size(); ++k) {
            const keel::usize coord = (k == ax) ? sIdx : (rem % outShape[k]);
            if (k != ax) rem /= outShape[k];
            srcLin += coord * srcStrides[k];
        }
        nkSetElem(out, oi, nkGetElem(src, srcLin));
    }
    return out;
}

struct RecSlotPayload final : NkBasePayload
{
    keel::Arc<NkCaptureSlot> slot;
    NkPayloadTag nkTag() const noexcept override { return NkPayloadTag::Closure; }
    keel::Arc<NativePayload> clone(keel::Allocator *) const override
    {
        auto cp = keel::make_arc<RecSlotPayload>(); cp->slot = slot; return cp;
    }
};

struct OriginGuard
{
    SessionContext &sess;
    bool active = false;
    ~OriginGuard() noexcept { if (active) sess.popScriptOrigin(); }
};

} // namespace

ExecStatus NkVm::runLoop(bool allowPause, keel::usize stopDepth)
{
    while (frames_.size() > stopDepth) {
        NkFrame &fr = frames_.back();
        const NkChunk &ch = *fr.chunk;
        if (fr.pc >= ch.code.size()) {
            abortBorrows(fr, 0u);
            if (!isWorkerVm_) {
                if (DebugHook *dh = eng_.session->debugHook()) dh->popFrame();
            }
            const keel::usize base = fr.regBase;
            frames_.pop_back();
            regStack_.resize(base);
            continue;
        }

        if (!isWorkerVm_ && allowPause && ch.isStmtBoundary[fr.pc] != 0u) {
            if (DebugHook *dh = eng_.session->debugHook()) {
                const NkSourceLoc loc = ch.sourceMap[fr.pc];
                if (!dh->checkLine(keel::as<keel::u16>(loc.line),
                                   keel::as<keel::u16>(loc.col),
                                   keel::as<keel::i32>(frames_.size()))) {
                    return ExecStatus::Paused;
                }
            }
        }

        const NkIns ins = ch.code[fr.pc++];
        try {
            switch (ins.op) {
            case NkOp::Nop: break;
            case NkOp::LoadConst: *regPtr(fr, ins.a) = ch.consts[ins.imm]; break;
            case NkOp::LoadNone: *regPtr(fr, ins.a) = Value::none(); break;
            case NkOp::LoadUnset: *regPtr(fr, ins.a) = Value(); break;
            case NkOp::LoadBool: *regPtr(fr, ins.a) = Value::logicalScalar(ins.b != 0u); break;
            case NkOp::LoadI64Imm: *regPtr(fr, ins.a) = ch.consts[ins.imm]; break;
            case NkOp::Move:
            case NkOp::CloneValue:
                *regPtr(fr, ins.a) = *regPtr(fr, ins.b);
                break;
            case NkOp::LoadGlobal:
                *regPtr(fr, ins.a) = modGlobals_[ins.c].slots[ins.imm];
                break;
            case NkOp::StoreGlobal:
                modGlobals_[ins.c].slots[ins.imm] = *regPtr(fr, ins.a);
                break;
            case NkOp::LoadCapture: {
                const auto &cap = fr.activeCaptures[ins.imm];
                *regPtr(fr, ins.a) = cap ? cap->value : Value::none();
                break;
            }
            case NkOp::InitRecCapture: {
                if (ins.flags == 0u) {
                    auto slot = keel::make_arc<NkCaptureSlot>();
                    auto rp = keel::make_arc<RecSlotPayload>();
                    rp->slot = slot;
                    auto st = keel::make_arc<ObjectState>();
                    st->className = keel::String::from("__nk_recslot");
                    st->native = rp;
                    *regPtr(fr, ins.a) = objects::create("__nk_recslot", keel::move(st), true);
                } else {
                    const Value &slotObj = *regPtr(fr, ins.a);
                    const auto *rp = static_cast<const RecSlotPayload *>(objects::stateConst(slotObj)->native.get());
                    rp->slot->value = *regPtr(fr, ins.b);
                }
                break;
            }
            case NkOp::CastScalar:
                *regPtr(fr, ins.a) = evalCastScalar(*regPtr(fr, ins.b), ins.imm);
                break;
            case NkOp::CoerceImplicit:
                *regPtr(fr, ins.a) = evalCoerceImplicit(*regPtr(fr, ins.b), ins.imm);
                break;
            case NkOp::CheckMatType: {
                Value coerced = evalCoerceImplicit(*regPtr(fr, ins.b), ins.imm);
                if (!evalIsaCheck(coerced, ins.imm))
                    throw Error("Matrix shape/type mismatch at runtime boundary", 0, 0, "", "", "nk:shape_mismatch");
                *regPtr(fr, ins.a) = coerced;
                break;
            }
            case NkOp::IsaCheck:
                *regPtr(fr, ins.a) = Value::logicalScalar(evalIsaCheck(*regPtr(fr, ins.b), ins.imm));
                break;
            case NkOp::UnwrapOr:
                *regPtr(fr, ins.a) = regPtr(fr, ins.b)->isNone() ? *regPtr(fr, ins.c) : *regPtr(fr, ins.b);
                break;
            case NkOp::Bitcast:
                *regPtr(fr, ins.a) = evalBitcast(*regPtr(fr, ins.b), ins.imm);
                break;
            case NkOp::UnaryNeg:
            case NkOp::UnaryPos:
            case NkOp::UnaryNot:
            case NkOp::TransposeConj:
            case NkOp::TransposeNonConj:
                *regPtr(fr, ins.a) = evalUnaryOp(ins.op, *regPtr(fr, ins.b));
                break;
            case NkOp::BinAdd: case NkOp::BinSub: case NkOp::BinMul: case NkOp::BinDiv:
            case NkOp::BinLeftDiv: case NkOp::ElemMul: case NkOp::ElemDiv: case NkOp::BinPow:
            case NkOp::ElemPow: case NkOp::CmpEq: case NkOp::CmpNe: case NkOp::CmpLt:
            case NkOp::CmpLe: case NkOp::CmpGt: case NkOp::CmpGe: case NkOp::ElemAnd: case NkOp::ElemOr:
                *regPtr(fr, ins.a) = evalBinaryOp(ins.op, *regPtr(fr, ins.b), *regPtr(fr, ins.c), ins.flags != 0u);
                break;
            case NkOp::MakeRange2: {
                const Value &va = *regPtr(fr, ins.b), &vb = *regPtr(fr, ins.c);
                if (va.type() == ValueType::DOUBLE || vb.type() == ValueType::DOUBLE
                    || va.type() == ValueType::SINGLE || vb.type() == ValueType::SINGLE)
                    *regPtr(fr, ins.a) = makeNkFloatRange(nkReadF64(va), 1.0, nkReadF64(vb));
                else
                    *regPtr(fr, ins.a) = makeNkIntRange(nkRequireI64Index(va, "range"), 1, nkRequireI64Index(vb, "range"));
                break;
            }
            case NkOp::MakeRange3: {
                const Value &va = *regPtr(fr, ins.b), &vs = *regPtr(fr, ins.c);
                const Value &vb = *regPtr(fr, keel::as<keel::u16>(ins.imm));
                if (va.type() == ValueType::DOUBLE || vs.type() == ValueType::DOUBLE || vb.type() == ValueType::DOUBLE
                    || va.type() == ValueType::SINGLE || vs.type() == ValueType::SINGLE || vb.type() == ValueType::SINGLE)
                    *regPtr(fr, ins.a) = makeNkFloatRange(nkReadF64(va), nkReadF64(vs), nkReadF64(vb));
                else
                    *regPtr(fr, ins.a) = makeNkIntRange(nkRequireI64Index(va, "range"),
                                                        nkRequireI64Index(vs, "range"),
                                                        nkRequireI64Index(vb, "range"));
                break;
            }
            case NkOp::MakeColonAll: *regPtr(fr, ins.a) = makeNkIntRange(1, 1, 0); break;
            case NkOp::MakeMatLit:
            case NkOp::MakeMatTable:
                *regPtr(fr, ins.a) = evalMakeMatLit(ch.matDescs[ins.imm], &regStack_[fr.regBase]);
                break;
            case NkOp::MakeList: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                keel::Array<Value> items;
                items.reserve(cd.argRegs.size());
                for (keel::u16 ar : cd.argRegs) items.push_back(*regPtr(fr, ar));
                *regPtr(fr, ins.a) = makeNkList(cd.typeArg, keel::move(items));
                break;
            }
            case NkOp::MakeDict: *regPtr(fr, ins.a) = makeNkDict(ins.b, ins.c); break;
            case NkOp::MakeStruct: {
                const NkStructLitDesc &sd = ch.structDescs[ins.imm];
                auto fnames = keel::make_arc<keel::Array<keel::String>>();
                keel::Array<Value> fvals;
                for (keel::usize i = 0u; i < sd.fieldNames.size(); ++i) {
                    fnames->push_back(sd.fieldNames[i].clone());
                    fvals.push_back(*regPtr(fr, sd.fieldRegs[i]));
                }
                *regPtr(fr, ins.a) = makeNkStruct(sd.typeId, sd.structName.as_ref(), keel::move(fnames), keel::move(fvals));
                break;
            }
            case NkOp::MakeEnum: {
                const NkEnumLitDesc &ed = ch.enumDescs[ins.imm];
                *regPtr(fr, ins.a) = makeNkEnum(ed.typeId, ed.enumName.as_ref(), ed.variantName.as_ref(),
                                                ed.underlyingIntType, ed.signedVal, ed.unsignedBits);
                break;
            }
            case NkOp::MakeBox: *regPtr(fr, ins.a) = makeNkBox(ins.imm, *regPtr(fr, ins.b)); break;
            case NkOp::MakeClosure: {
                const NkClosureDesc &cd = ch.closureDescs[ins.imm];
                keel::Array<keel::Arc<NkCaptureSlot>> caps;
                for (keel::usize i = 0u; i < cd.captureRegs.size(); ++i) {
                    const Value &cv = *regPtr(fr, cd.captureRegs[i]);
                    if (cd.captureIsRecSlot[i] && cv.isObject() && objects::classNameRef(cv) == "__nk_recslot") {
                        caps.push_back(static_cast<const RecSlotPayload *>(objects::stateConst(cv)->native.get())->slot);
                    } else {
                        auto slot = keel::make_arc<NkCaptureSlot>();
                        const bool snapRef = (i < cd.captureIsRefSnapshot.size()) && cd.captureIsRefSnapshot[i];
                        slot->value = snapRef ? readBorrow(cv) : cv;
                        caps.push_back(keel::move(slot));
                    }
                }
                *regPtr(fr, ins.a) = makeNkClosure(cd.chunkId, cd.fnTypeId, cd.debugName.as_ref(), keel::move(caps));
                break;
            }
            case NkOp::EndLength: *regPtr(fr, ins.a) = evalEndLength(*regPtr(fr, ins.b), ins.c); break;
            case NkOp::IndexScalar: case NkOp::IndexSlice: case NkOp::IndexDynamic: {
                const NkIndexDesc &id = ch.indexDescs[ins.imm];
                keel::Array<Value> idxs;
                idxs.reserve(id.idxRegs.size());
                for (keel::usize i = 0u; i < id.idxRegs.size(); ++i)
                    idxs.push_back(id.isColon[i] ? Value::none() : *regPtr(fr, id.idxRegs[i]));
                *regPtr(fr, ins.a) = evalIndexGet(*regPtr(fr, id.baseReg), idxs.as_ref(), id.isColon.as_ref(),
                                                  ins.op == NkOp::IndexScalar, ins.op == NkOp::IndexSlice);
                break;
            }
            case NkOp::IndexSet: {
                const NkIndexDesc &id = ch.indexDescs[ins.imm];
                keel::Array<Value> idxs;
                for (keel::usize i = 0u; i < id.idxRegs.size(); ++i)
                    idxs.push_back(id.isColon[i] ? Value::none() : *regPtr(fr, id.idxRegs[i]));
                evalIndexSet(*regPtr(fr, id.baseReg), idxs.as_ref(), id.isColon.as_ref(), *regPtr(fr, id.valReg));
                break;
            }
            case NkOp::GetField:
                *regPtr(fr, ins.a) = evalGetField(*regPtr(fr, ins.b), ch.consts[ins.imm].toString().as_ref());
                break;
            case NkOp::SetField:
                evalSetField(*regPtr(fr, ins.a), ch.consts[ins.imm].toString().as_ref(), *regPtr(fr, ins.b));
                break;
            case NkOp::MakeBorrowDirect: case NkOp::MakeBorrowField:
            case NkOp::MakeBorrowPinElem: case NkOp::MakeBorrowWriteBack:
                pushBorrow(fr, ch.borrowDescs[ins.imm]);
                break;
            case NkOp::CommitBorrow: commitBorrows(fr, ins.imm); break;
            case NkOp::AbortBorrow: abortBorrows(fr, ins.imm); break;
            case NkOp::DerefRead: *regPtr(fr, ins.a) = readBorrow(*regPtr(fr, ins.b)); break;
            case NkOp::DerefWrite: writeBorrow(*regPtr(fr, ins.a), *regPtr(fr, ins.b)); break;
            case NkOp::CallChunk: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                if (isWorkerVm_) {
                    if (eng_.session->isCancelRequested())
                        throw Error("Execution interrupted", 0, 0, "", "", "numkit:interrupted");
                } else {
                    eng_.session->checkCancelled();
                }
                keel::Array<Value> args;
                args.reserve(cd.argRegs.size());
                for (keel::u16 ar : cd.argRegs) args.push_back(*regPtr(fr, ar));
                pushFrame(cd.targetId, args.as_ref(), keel::as<keel::u32>(fr.regBase + cd.dstBase), cd.nRequested, false);
                break;
            }
            case NkOp::CallValue: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                const keel::u16 dstBase = cd.dstBase;
                const keel::u32 nReq = cd.nRequested;
                keel::Array<Value> args;
                for (keel::u16 ar : cd.argRegs) args.push_back(*regPtr(fr, ar));
                Value fnV = *regPtr(fr, ins.b);
                if (fnV.isObject() && objects::classNameRef(fnV) == "__nk_recslot") {
                    fnV = static_cast<const RecSlotPayload *>(objects::stateConst(fnV)->native.get())->slot->value;
                }
                if (const auto *bp = nkTryPayload(fnV); bp && bp->nkTag() == NkPayloadTag::Closure) {
                    const auto *cl = static_cast<const NkClosurePayload *>(bp);
                    pushFrame(cl->chunkId, args.as_ref(), keel::as<keel::u32>(fr.regBase + dstBase), nReq, false, cl->captures.as_ref());
                } else if (const auto *bp = nkTryPayload(fnV); bp && bp->nkTag() == NkPayloadTag::FfiBoundFn) {
                    auto outs = invokeFfiBoundFn(fnV, args.as_ref(), nReq);
                    NkFrame &curFr = frames_.back();
                    for (keel::u32 i = 0u; i < keel::min<keel::u32>(nReq, keel::as<keel::u32>(outs.size())); ++i)
                        *regPtr(curFr, keel::as<keel::u16>(dstBase + i)) = outs[i];
                } else {
                    auto outs = invokeValueSync(fnV, args.as_ref(), nReq);
                    NkFrame &curFr = frames_.back();
                    for (keel::u32 i = 0u; i < keel::min<keel::u32>(nReq, keel::as<keel::u32>(outs.size())); ++i)
                        *regPtr(curFr, keel::as<keel::u16>(dstBase + i)) = outs[i];
                }
                break;
            }
            case NkOp::CallBuiltin: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                const keel::u16 dstBase = cd.dstBase;
                const keel::u32 nReq = cd.nRequested;
                keel::Array<Value> args;
                for (keel::u16 ar : cd.argRegs) args.push_back(*regPtr(fr, ar));
                auto outs = callBuiltin(cd.name.as_ref(), cd.typeArg, args.as_ref(), cd.argNames.as_ref(), nReq);
                NkFrame &curFr = frames_.back();
                for (keel::u32 i = 0u; i < keel::min<keel::u32>(nReq, keel::as<keel::u32>(outs.size())); ++i)
                    *regPtr(curFr, keel::as<keel::u16>(dstBase + i)) = outs[i];
                break;
            }
            case NkOp::CallStdMod: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                const keel::u16 dstBase = cd.dstBase;
                const keel::u32 nReq = cd.nRequested;
                keel::Array<Value> args;
                for (keel::u16 ar : cd.argRegs) args.push_back(*regPtr(fr, ar));
                auto outs = callStdMod(cd.modName.as_ref(), cd.name.as_ref(), cd.typeArg, args.as_ref(), cd.argNames.as_ref(), nReq);
                NkFrame &curFr = frames_.back();
                for (keel::u32 i = 0u; i < keel::min<keel::u32>(nReq, keel::as<keel::u32>(outs.size())); ++i)
                    *regPtr(curFr, keel::as<keel::u16>(dstBase + i)) = outs[i];
                break;
            }
            case NkOp::CallMethod: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                const keel::u16 dstBase = cd.dstBase;
                const keel::u32 nReq = cd.nRequested;
                keel::Array<Value> args;
                for (keel::u16 ar : cd.argRegs) args.push_back(*regPtr(fr, ar));
                Value *selfPtr = unwrapRefTarget(*regPtr(fr, ins.b));
                auto outs = callMethod(*selfPtr, cd.name.as_ref(), args.as_ref(), cd.argNames.as_ref(), nReq, cd.typeArg);
                NkFrame &curFr = frames_.back();
                for (keel::u32 i = 0u; i < keel::min<keel::u32>(nReq, keel::as<keel::u32>(outs.size())); ++i)
                    *regPtr(curFr, keel::as<keel::u16>(dstBase + i)) = outs[i];
                break;
            }
            case NkOp::CallMFile: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                const keel::u16 dstBase = cd.dstBase;
                const keel::u32 nReq = cd.nRequested;
                keel::Array<Value> args;
                for (keel::u16 ar : cd.argRegs) args.push_back(*regPtr(fr, ar));
                // Support pausable .nk -> .m stepping under DebugSession
                if (allowPause && nReq <= 1u && eng_.session->debugHook() != nullptr && eng_.vm && !eng_.vm->isPaused()) {
                    const NkCompiledModule &mod = prog_->modules[cd.targetId];
                    const keel::StringRef dirRef = keel::path_dirname(mod.canonicalPath.as_ref());
                    OriginGuard og{*eng_.session, false};
                    if (!mod.canonicalPath.empty()) {
                        eng_.session->pushScriptOrigin("native", dirRef, mod.canonicalPath.as_ref());
                        og.active = true;
                    }
                    keel::String target = cd.name.empty() ? mod.mfileSig.primaryName.clone() : cd.name.clone();
                    const auto rh = eng_.eval->resolveFuncHandle(target.as_ref(), &eng_.session->workspaceEnv());
                    const BytecodeChunk *mChunk = nullptr;
                    if (rh.kind == ResolvedHandle::Kind::CompiledChunk) mChunk = rh.chunk;
                    if (mChunk) {
                        keel::Array<Value> mArgs;
                        for (const auto &a : args) mArgs.push_back(marshalNkToM(a));
                        const ExecStatus ms = eng_.vm->startExecution(*mChunk, mArgs.data(), mArgs.size(),
                                                                      DebugAction::StepInto);
                        if (ms == ExecStatus::Paused) {
                            waitingForMVm_ = true;
                            pendingMReg_ = frames_.back().regBase + dstBase;
                            pendingMReq_ = nReq;
                            return ExecStatus::Paused;
                        }
                        if (nReq >= 1u) *regPtr(frames_.back(), dstBase) = marshalMToNk(eng_.vm->takeResult(), false);
                        break;
                    }
                }
                auto outs = callMFile(cd.targetId, cd.name.as_ref(), args.as_ref(), cd.argNames.as_ref(), nReq);
                NkFrame &curFr = frames_.back();
                for (keel::u32 i = 0u; i < keel::min<keel::u32>(nReq, keel::as<keel::u32>(outs.size())); ++i)
                    *regPtr(curFr, keel::as<keel::u16>(dstBase + i)) = outs[i];
                break;
            }
            case NkOp::CallBroadcast: {
                const NkCallDesc &cd = ch.callDescs[ins.imm];
                const keel::u16 dstBase = cd.dstBase;
                const keel::u32 nReq = cd.nRequested;
                keel::Array<Value> args;
                for (keel::u16 ar : cd.argRegs) args.push_back(*regPtr(fr, ar));
                auto outs = callBroadcast(*regPtr(fr, ins.b), cd.name.as_ref(), cd.unpackedMask, args.as_ref(), nReq);
                NkFrame &curFr = frames_.back();
                for (keel::u32 i = 0u; i < keel::min<keel::u32>(nReq, keel::as<keel::u32>(outs.size())); ++i)
                    *regPtr(curFr, keel::as<keel::u16>(dstBase + i)) = outs[i];
                break;
            }
            case NkOp::Jump: fr.pc = ins.imm; break;
            case NkOp::JumpIfFalse:
                if (ins.flags == 2u) { if (!regPtr(fr, ins.a)->isUnset()) fr.pc = ins.imm; }
                else if (!isTruthy(*regPtr(fr, ins.a))) fr.pc = ins.imm;
                break;
            case NkOp::JumpIfTrue: if (isTruthy(*regPtr(fr, ins.a))) fr.pc = ins.imm; break;
            case NkOp::JumpIfNone: if (regPtr(fr, ins.a)->isNone()) fr.pc = ins.imm; break;
            case NkOp::JumpIfNotNone: if (!regPtr(fr, ins.a)->isNone()) fr.pc = ins.imm; break;
            case NkOp::ForFastInit: {
                const NkForFastDesc &fd = ch.forDescs[ins.imm];
                *regPtr(fr, fd.stepStateReg) = Value::intScalar<keel::i64>(0);
                const Value &src = *regPtr(fr, fd.srcReg);
                keel::i64 len = 0;
                if (fd.kind == NkForFastDesc::Kind::Range) len = static_cast<const NkRangePayload *>(nkTryPayload(src))->len;
                else if (fd.kind == NkForFastDesc::Kind::List) len = keel::as<keel::i64>(static_cast<const NkListPayload *>(nkTryPayload(src))->storage->items.size());
                else if (fd.kind == NkForFastDesc::Kind::Dict) len = keel::as<keel::i64>(static_cast<const NkDictPayload *>(nkTryPayload(src))->storage->entries.size());
                else if (fd.kind == NkForFastDesc::Kind::Mat1D)
                    len = keel::as<keel::i64>(nkTryPayload(src) && nkTryPayload(src)->nkTag() == NkPayloadTag::BoxedMat
                        ? static_cast<const NkBoxedMatPayload *>(nkTryPayload(src))->numel() : src.numel());
                else if (fd.kind == NkForFastDesc::Kind::MatCol) len = keel::as<keel::i64>(src.dims().cols());
                else if (fd.kind == NkForFastDesc::Kind::MatRow) len = keel::as<keel::i64>(src.dims().rows());
                else if (fd.kind == NkForFastDesc::Kind::MatSlice)
                    len = keel::as<keel::i64>(nkDim(src.dims(), keel::as<keel::usize>(nkRequireI64Index(*regPtr(fr, fd.auxReg), "eachslice") - 1)));
                else if (fd.kind == NkForFastDesc::Kind::Channel) len = 0;
                else len = keel::as<keel::i64>(src.toString().size());
                *regPtr(fr, fd.lenStateReg) = Value::intScalar(len);
                break;
            }
            case NkOp::ForFastStep: {
                if (isWorkerVm_) {
                    if (eng_.session->isCancelRequested())
                        throw Error("Execution interrupted", 0, 0, "", "", "numkit:interrupted");
                } else {
                    eng_.session->checkCancelled();
                }
                const NkForFastDesc &fd = ch.forDescs[ins.imm];
                keel::i64 pos = nkReadI64(*regPtr(fr, fd.stepStateReg));
                const keel::i64 len = nkReadI64(*regPtr(fr, fd.lenStateReg));
                const Value &src = *regPtr(fr, fd.srcReg);
                if (fd.kind == NkForFastDesc::Kind::Channel) {
                    const auto *bp = nkTryPayload(src);
                    if (!bp || bp->nkTag() != NkPayloadTag::TaskChannel) { fr.pc = fd.exitPc; break; }
                    Value msg = static_cast<const NkTaskChannelPayload *>(bp)->state->recv();
                    if (msg.isNone()) { fr.pc = fd.exitPc; break; }
                    if (fd.var2Reg != 0xFFFFu) {
                        *regPtr(fr, fd.var1Reg) = Value::intScalar(pos + 1);
                        *regPtr(fr, fd.var2Reg) = msg;
                    } else {
                        *regPtr(fr, fd.var1Reg) = msg;
                    }
                    *regPtr(fr, fd.stepStateReg) = Value::intScalar(pos + 1);
                    break;
                }
                if (fd.kind == NkForFastDesc::Kind::Dict) {
                    const auto *dp = static_cast<const NkDictPayload *>(nkTryPayload(src));
                    while (pos < len && !dp->storage->entries[keel::as<keel::usize>(pos)].alive) ++pos;
                    if (pos >= len) { fr.pc = fd.exitPc; break; }
                    const auto &en = dp->storage->entries[keel::as<keel::usize>(pos)];
                    *regPtr(fr, fd.var1Reg) = en.key;
                    if (fd.var2Reg != 0xFFFFu) *regPtr(fr, fd.var2Reg) = en.val;
                    *regPtr(fr, fd.stepStateReg) = Value::intScalar(pos + 1);
                    break;
                }
                if (pos >= len) { fr.pc = fd.exitPc; break; }
                Value v1, v2;
                if (fd.kind == NkForFastDesc::Kind::Range) {
                    v1 = static_cast<const NkRangePayload *>(nkTryPayload(src))->at1Based(pos + 1);
                    v2 = Value::intScalar(pos + 1);
                } else if (fd.kind == NkForFastDesc::Kind::List) {
                    v1 = static_cast<const NkListPayload *>(nkTryPayload(src))->storage->items[keel::as<keel::usize>(pos)];
                    v2 = Value::intScalar(pos + 1);
                } else if (fd.kind == NkForFastDesc::Kind::Mat1D) {
                    const keel::usize idx = keel::as<keel::usize>(pos);
                    v1 = (nkTryPayload(src) && nkTryPayload(src)->nkTag() == NkPayloadTag::BoxedMat)
                        ? static_cast<const NkBoxedMatPayload *>(nkTryPayload(src))->buf->elems[idx] : nkGetElem(src, idx);
                    v2 = Value::intScalar(pos + 1);
                } else if (fd.kind == NkForFastDesc::Kind::MatCol) v1 = sliceMatrixAxis(src, keel::as<keel::usize>(pos), 1u, false);
                else if (fd.kind == NkForFastDesc::Kind::MatRow) v1 = sliceMatrixAxis(src, keel::as<keel::usize>(pos), 0u, false);
                else if (fd.kind == NkForFastDesc::Kind::MatSlice)
                    v1 = sliceMatrixAxis(src, keel::as<keel::usize>(pos), keel::as<keel::usize>(nkRequireI64Index(*regPtr(fr, fd.auxReg), "eachslice") - 1), true);
                else if (fd.kind == NkForFastDesc::Kind::Utf8Chars || fd.kind == NkForFastDesc::Kind::Utf8CharIndices) {
                    const keel::String s = src.toString();
                    const keel::usize start = keel::as<keel::usize>(pos), end = nextUtf8Offset(s.as_ref(), start);
                    *regPtr(fr, fd.var1Reg) = (fd.kind == NkForFastDesc::Kind::Utf8Chars)
                        ? nkMakeStr(s.as_ref().substr(start, end - start))
                        : Value::intScalar(keel::as<keel::i64>(start + 1u));
                    *regPtr(fr, fd.stepStateReg) = Value::intScalar(keel::as<keel::i64>(end));
                    break;
                }
                if (fd.var2Reg != 0xFFFFu && (fd.kind == NkForFastDesc::Kind::Range || fd.kind == NkForFastDesc::Kind::List || fd.kind == NkForFastDesc::Kind::Mat1D)) {
                    *regPtr(fr, fd.var1Reg) = v2;
                    *regPtr(fr, fd.var2Reg) = v1;
                } else *regPtr(fr, fd.var1Reg) = v1;
                *regPtr(fr, fd.stepStateReg) = Value::intScalar(pos + 1);
                break;
            }
            case NkOp::ForIterNext: {
                auto *ip = static_cast<NkIterPayload *>(nkTryPayloadMut(*regPtr(fr, ins.a)));
                const Value nv = ip->cursor->next();
                if (nv.isNone()) { fr.pc = ins.imm; break; }
                *regPtr(fr, ins.b) = nv;
                break;
            }
            case NkOp::PushDefer: fr.defers.push_back(NkDeferEntry{ins.imm, ins.a, ins.b}); break;
            case NkOp::RunDefersToDepth:
                if (!fr.defers.empty() && fr.defers.back().scopeDepth >= ins.imm) {
                    NkUnwindState uw;
                    uw.mode = NkUnwindState::Mode::Jump;
                    uw.targetPc = fr.pc;
                    uw.targetScope = ins.imm;
                    const NkDeferEntry de = fr.defers.back();
                    fr.defers.pop_back();
                    fr.savedDeferUnwinds.push_back(keel::move(uw));
                    fr.unwind = NkUnwindState{};
                    fr.inDefer = true;
                    fr.pc = de.handlerPc;
                }
                break;
            case NkOp::EndDefer: {
                if (!fr.savedDeferUnwinds.empty()) {
                    NkUnwindState outer = fr.savedDeferUnwinds.back();
                    fr.savedDeferUnwinds.pop_back();
                    fr.inDefer = !fr.savedDeferUnwinds.empty();
                    if (outer.mode == NkUnwindState::Mode::Exception) {
                        handleRuntimeException(outer.errorVal, outer.isCancelSignal);
                    } else if (outer.mode == NkUnwindState::Mode::Jump) {
                        if (!fr.defers.empty() && fr.defers.back().scopeDepth >= outer.targetScope) {
                            const NkDeferEntry de = fr.defers.back();
                            fr.defers.pop_back();
                            fr.savedDeferUnwinds.push_back(keel::move(outer));
                            fr.unwind = NkUnwindState{};
                            fr.inDefer = true;
                            fr.pc = de.handlerPc;
                        } else {
                            fr.pc = outer.targetPc;
                            fr.unwind = NkUnwindState{};
                        }
                    }
                } else {
                    fr.inDefer = false;
                }
                break;
            }
            case NkOp::EnterTry: {
                NkTryHandler th{ins.imm, ins.a, ins.b, ins.c, fr.defers.size(),
                                !fr.savedDeferUnwinds.empty(), fr.savedDeferUnwinds.size()};
                fr.tries.push_back(th);
                break;
            }
            case NkOp::LeaveTry: if (!fr.tries.empty()) fr.tries.pop_back(); break;
            case NkOp::Return: {
                commitBorrows(fr, 0u);
                const keel::u32 nRet = ins.imm, dstAbs = fr.retDstBase, req = fr.retRequested;
                const bool wasTop = fr.isTopLevel;
                const keel::usize base = fr.regBase;
                keel::Array<Value> rets;
                rets.reserve(nRet);
                for (keel::u32 i = 0u; i < nRet; ++i) rets.push_back(*regPtr(fr, keel::as<keel::u16>(ins.a + i)));
                if (!isWorkerVm_) {
                    if (DebugHook *dh = eng_.session->debugHook()) dh->popFrame();
                }
                frames_.pop_back();
                regStack_.resize(base);
                if (wasTop) {
                    if (!rets.empty()) result_ = rets[0];
                    if (frames_.size() <= stopDepth) return ExecStatus::Completed;
                } else {
                    for (keel::u32 i = 0u; i < keel::min(req, nRet); ++i) regStack_[dstAbs + i] = rets[i];
                }
                break;
            }
            }
        } catch (const Error &e) {
            Value savedErr;
            bool savedCancel = false;
            const bool hasSaved = nkConsumeInFlightErrorValue(savedErr, savedCancel);
            const auto *sbp = hasSaved ? nkTryPayload(savedErr) : nullptr;
            const bool matchSaved = sbp && sbp->nkTag() == NkPayloadTag::ErrorVal
                && static_cast<const NkErrorPayload *>(sbp)->id.as_ref() == e.identifier().as_ref();
            if (matchSaved) {
                const bool effCancel = (e.identifier() == "numkit:interrupted")
                    || (savedCancel && nkCurrentWorkerIsCancelled());
                handleRuntimeException(savedErr, effCancel);
            } else {
                const bool inFlightCancel = hasSaved ? savedCancel : nkConsumeInFlightCancelSignal();
                const bool isCancel = (e.identifier() == "numkit:interrupted")
                    || (inFlightCancel && nkCurrentWorkerIsCancelled());
                keel::i32 topLine = 0, topCol = 0;
                auto stack = captureCurrentStack(topLine, topCol);
                if (e.line() == 0 && topLine > 0) {
                    Error enriched(e.what(), topLine, topCol, "", "", e.identifier());
                    handleRuntimeException(makeNkErrorValue(enriched, stack.as_ref(), isCancel), isCancel);
                } else {
                    handleRuntimeException(makeNkErrorValue(e, stack.as_ref(), isCancel), isCancel);
                }
            }
        } catch (const keel::Exception &e) {
            nkClearInFlightErrorState();
            keel::i32 topLine = 0, topCol = 0;
            auto stack = captureCurrentStack(topLine, topCol);
            Error err(e.what(), topLine, topCol, "", "", "nk:runtime_error");
            handleRuntimeException(makeNkErrorValue(err, stack.as_ref(), false), false);
        }
    }
    return ExecStatus::Completed;
}

} // namespace numkit
