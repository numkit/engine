// src/vm/vm_tiled_analyze.cpp
//
// Static bytecode analysis, abstract register typing, micro-op lowering, and
// scalar dry-run bounds verification for 2D slice loops (`vm_tiled_loop.cpp`).
// Contains zero thread-pool dispatch code.

#include <keel/algo.h>
#include <keel/core.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/small_array.h>
#include "vm/vm_tiled_internal.hpp"

namespace numkit::tiled_detail {

bool analyzeTiledSliceLoop(const BytecodeChunk &chunk,
                           const Instruction *forInitIp,
                           const Instruction &forInitInstr,
                           keel::f64 start,
                           keel::f64 step,
                           keel::usize count,
                           const Value *R,
                           TiledLoopPlan &plan)
{
    if (forInitInstr.d < 3 || chunk.numRegisters > kMaxFrameRegs)
        return false;
    if (!keel::is_finite(start) || !keel::is_finite(step) || step == 0.0)
        return false;

    const Instruction *bodyBegin = forInitIp + 1;
    const Instruction *forNextIp = forInitIp + forInitInstr.d - 1;
    const Instruction *codeEnd   = chunk.code.data() + chunk.code.size();
    if (forNextIp >= codeEnd || forNextIp <= bodyBegin)
        return false;
    if (forNextIp->op != OpCode::FOR_NEXT || forNextIp->a != forInitInstr.a)
        return false;

    const keel::usize bodyLen = keel::as<keel::usize>(forNextIp - bodyBegin);
    if (bodyLen == 0 || bodyLen > kMaxBodyOps)
        return false;

    plan.vReg = forInitInstr.a;
    const keel::u16 vReg = plan.vReg;

    // ── Step 1: Discover slice mode (Row vs Col) and 2D matrix registers ──
    plan.mode = SliceMode::None;
    plan.numMats = 0;
    keel::i8 regToMatSlot[kMaxFrameRegs];
    keel::fill_n(regToMatSlot, kMaxFrameRegs, keel::i8{-1});

    auto registerMat = [&](keel::u16 reg, bool isRead, bool isWrite) -> bool {
        if (reg == vReg || reg >= chunk.numRegisters)
            return false;
        if (!vm::isHeapDouble(R[reg]) || vm::heapDims(R[reg]).ndim() != 2)
            return false;
        keel::i8 slot = regToMatSlot[reg];
        if (slot < 0) {
            if (plan.numMats >= kMaxMats)
                return false;
            slot = keel::as<keel::i8>(plan.numMats++);
            regToMatSlot[reg] = slot;
            plan.matRegs[keel::as<keel::usize>(slot)] = reg;
        }
        const keel::usize uSlot = keel::as<keel::usize>(slot);
        if (isRead)  plan.matRead[uSlot] = true;
        if (isWrite) plan.matWritten[uSlot] = true;
        return true;
    };

    bool anyWrite = false;
    for (const Instruction *pc = bodyBegin; pc < forNextIp; ++pc) {
        switch (pc->op) {
        case OpCode::ROW_GET:
            if (plan.mode == SliceMode::Col) return false;
            plan.mode = SliceMode::Row;
            if (!registerMat(pc->b, true, false)) return false;
            break;
        case OpCode::ROW_SET:
            if (plan.mode == SliceMode::Col) return false;
            plan.mode = SliceMode::Row;
            anyWrite = true;
            if (!registerMat(pc->a, false, true)) return false;
            break;
        case OpCode::COL_GET:
            if (plan.mode == SliceMode::Row) return false;
            plan.mode = SliceMode::Col;
            if (!registerMat(pc->b, true, false)) return false;
            break;
        case OpCode::COL_SET:
            if (plan.mode == SliceMode::Row) return false;
            plan.mode = SliceMode::Col;
            anyWrite = true;
            if (!registerMat(pc->a, false, true)) return false;
            break;
        default:
            break;
        }
    }

    if (plan.mode == SliceMode::None || plan.numMats == 0)
        return false;

    // Verify consistent transverse dimension (W in Row mode, H in Col mode)
    plan.indepLen = (plan.mode == SliceMode::Row)
                    ? vm::heapDims(R[plan.matRegs[0]]).cols()
                    : vm::heapDims(R[plan.matRegs[0]]).rows();
    const keel::usize indepLen = plan.indepLen;
    if (indepLen < 64 || indepLen * count < 16384)
        return false;

    for (keel::usize m = 0; m < plan.numMats; ++m) {
        const Dims &md = vm::heapDims(R[plan.matRegs[m]]);
        if (md.rows() < 2 || md.cols() < 2)
            return false;
        const keel::usize mIndep = (plan.mode == SliceMode::Row) ? md.cols() : md.rows();
        if (mIndep != indepLen)
            return false;
    }

    // ── Step 2: Classify all registers & lower body to compact MicroInstrs ──
    for (keel::usize m = 0; m < plan.numMats; ++m)
        plan.kind[plan.matRegs[m]] = RegKind::Mat2D;
    plan.kind[vReg] = RegKind::Scalar;

    auto ensureReadKind = [&](keel::u16 r) -> RegKind {
        if (r >= chunk.numRegisters)
            return RegKind::Untouched;
        if (plan.kind[r] == RegKind::Mat2D)
            return RegKind::Untouched;
        if (plan.kind[r] != RegKind::Untouched)
            return plan.kind[r];
        // Read before written in body -> inspect pre-loop R[r]
        const Value &v = R[r];
        if (isArithScalarVal(v)) {
            plan.kind[r] = RegKind::Scalar;
            plan.preloadScalar[r] = true;
            return RegKind::Scalar;
        }
        if (vm::isHeapDouble(v) && vm::heapDims(v).ndim() == 2) {
            const bool shapeOk = (plan.mode == SliceMode::Row)
                                 ? (vm::heapDims(v).rows() == 1 && vm::heapDims(v).cols() == indepLen)
                                 : (vm::heapDims(v).cols() == 1 && vm::heapDims(v).rows() == indepLen);
            if (shapeOk) {
                plan.kind[r] = RegKind::Vec;
                plan.preloadVec[r] = true;
                return RegKind::Vec;
            }
        }
        return RegKind::Untouched;
    };

    auto setWriteKind = [&](keel::u16 r, RegKind k) -> bool {
        if (r >= chunk.numRegisters || plan.kind[r] == RegKind::Mat2D)
            return false;
        if (plan.kind[r] != RegKind::Untouched && plan.kind[r] != k)
            return false; // type/shape must stay invariant across loop iterations
        plan.kind[r] = k;
        plan.writtenInBody[r] = true;
        if (k == RegKind::Vec)
            anyWrite = true;
        return true;
    };

    // Run two passes of abstract typing over the body: pass 0 discovers types of written
    // registers; pass 1 verifies fixed-point type stability across loop back-edge and emits prog.
    for (keel::usize pass = 0; pass < 2; ++pass) {
        plan.prog.clear();
        for (const Instruction *pc = bodyBegin; pc < forNextIp; ++pc) {
            const Instruction &ins = *pc;
            switch (ins.op) {
            case OpCode::NOP:
            case OpCode::FUSE_EWISE:
                break;

            case OpCode::ASSERT_DEF: {
                if (ins.a >= chunk.numRegisters)
                    return false;
                if (!plan.writtenInBody[ins.a] && (R[ins.a].isUnset() || R[ins.a].isDeleted()))
                    return false;
                break;
            }

            case OpCode::LOAD_CONST: {
                if (ins.d < 0 || keel::as<keel::usize>(ins.d) >= chunk.constants.size())
                    return false;
                const Value &cv = chunk.constants[keel::as<keel::usize>(ins.d)];
                if (!isArithScalarVal(cv))
                    return false;
                if (!setWriteKind(ins.a, RegKind::Scalar))
                    return false;
                if (pass == 1) {
                    MicroInstr mi{};
                    mi.op = MicroOp::LoadConst;
                    mi.a = ins.a;
                    mi.imm = getArithScalarVal(cv);
                    plan.prog.push_back(mi);
                }
                break;
            }

            case OpCode::MOVE: {
                RegKind sk = ensureReadKind(ins.b);
                if (sk != RegKind::Scalar && sk != RegKind::Vec)
                    return false;
                if (!setWriteKind(ins.a, sk))
                    return false;
                if (pass == 1 && ins.a != ins.b) {
                    MicroInstr mi{};
                    mi.op = (sk == RegKind::Scalar) ? MicroOp::MoveS : MicroOp::MoveV;
                    mi.a = ins.a;
                    mi.b = ins.b;
                    plan.prog.push_back(mi);
                }
                break;
            }

            case OpCode::NEG_S:
            case OpCode::NEG:
            case OpCode::UPLUS: {
                RegKind sk = ensureReadKind(ins.b);
                if (ins.op == OpCode::NEG_S && sk != RegKind::Scalar)
                    return false;
                if (sk != RegKind::Scalar && sk != RegKind::Vec)
                    return false;
                if (!setWriteKind(ins.a, sk))
                    return false;
                if (pass == 1) {
                    MicroInstr mi{};
                    if (ins.op == OpCode::UPLUS)
                        mi.op = (sk == RegKind::Scalar) ? MicroOp::UPlusS : MicroOp::UPlusV;
                    else
                        mi.op = (sk == RegKind::Scalar) ? MicroOp::NegS : MicroOp::NegV;
                    mi.a = ins.a;
                    mi.b = ins.b;
                    plan.prog.push_back(mi);
                }
                break;
            }

            case OpCode::ADD_SS:
            case OpCode::SUB_SS:
            case OpCode::MUL_SS:
            case OpCode::RDIV_SS: {
                if (ensureReadKind(ins.b) != RegKind::Scalar || ensureReadKind(ins.c) != RegKind::Scalar)
                    return false;
                if (!setWriteKind(ins.a, RegKind::Scalar))
                    return false;
                if (pass == 1) {
                    MicroInstr mi{};
                    mi.op = (ins.op == OpCode::ADD_SS) ? MicroOp::AddSS
                          : (ins.op == OpCode::SUB_SS) ? MicroOp::SubSS
                          : (ins.op == OpCode::MUL_SS) ? MicroOp::MulSS
                                                       : MicroOp::DivSS;
                    mi.a = ins.a;
                    mi.b = ins.b;
                    mi.c = ins.c;
                    plan.prog.push_back(mi);
                }
                break;
            }

            case OpCode::ADD:
            case OpCode::SUB:
            case OpCode::EMUL:
            case OpCode::ERDIV:
            case OpCode::MUL:
            case OpCode::RDIV: {
                if (ins.op == OpCode::MUL && ins.e != 0u)
                    return false;
                RegKind lk = ensureReadKind(ins.b);
                RegKind rk = ensureReadKind(ins.c);
                if ((lk != RegKind::Scalar && lk != RegKind::Vec)
                    || (rk != RegKind::Scalar && rk != RegKind::Vec))
                    return false;
                if (ins.op == OpCode::MUL && lk == RegKind::Vec && rk == RegKind::Vec)
                    return false;
                if (ins.op == OpCode::RDIV && rk != RegKind::Scalar)
                    return false;
                RegKind outK = (lk == RegKind::Vec || rk == RegKind::Vec) ? RegKind::Vec : RegKind::Scalar;
                if (!setWriteKind(ins.a, outK))
                    return false;
                if (pass == 1) {
                    MicroInstr mi{};
                    mi.a = ins.a;
                    mi.b = ins.b;
                    mi.c = ins.c;
                    const bool isAdd = (ins.op == OpCode::ADD);
                    const bool isSub = (ins.op == OpCode::SUB);
                    const bool isMul = (ins.op == OpCode::EMUL || ins.op == OpCode::MUL);
                    if (lk == RegKind::Scalar && rk == RegKind::Scalar) {
                        mi.op = isAdd ? MicroOp::AddSS : isSub ? MicroOp::SubSS : isMul ? MicroOp::MulSS : MicroOp::DivSS;
                    } else if (lk == RegKind::Vec && rk == RegKind::Vec) {
                        mi.op = isAdd ? MicroOp::AddVV : isSub ? MicroOp::SubVV : isMul ? MicroOp::MulVV : MicroOp::DivVV;
                    } else if (lk == RegKind::Scalar && rk == RegKind::Vec) {
                        mi.op = isAdd ? MicroOp::AddSV : isSub ? MicroOp::SubSV : isMul ? MicroOp::MulSV : MicroOp::DivSV;
                    } else {
                        mi.op = isAdd ? MicroOp::AddVS : isSub ? MicroOp::SubVS : isMul ? MicroOp::MulVS : MicroOp::DivVS;
                    }
                    plan.prog.push_back(mi);
                }
                break;
            }

            case OpCode::MULADD:
            case OpCode::MULSUB:
            case OpCode::EMULADD:
            case OpCode::EMULSUB: {
                if ((ins.op == OpCode::MULADD || ins.op == OpCode::MULSUB) && ins.d != 0)
                    return false;
                RegKind ak = ensureReadKind(ins.b);
                RegKind mk1 = ensureReadKind(ins.c);
                RegKind mk2 = ensureReadKind(ins.e);
                if ((ak != RegKind::Scalar && ak != RegKind::Vec)
                    || (mk1 != RegKind::Scalar && mk1 != RegKind::Vec)
                    || (mk2 != RegKind::Scalar && mk2 != RegKind::Vec))
                    return false;
                const bool isEwise = (ins.op == OpCode::EMULADD || ins.op == OpCode::EMULSUB);
                if (!isEwise && mk1 == RegKind::Vec && mk2 == RegKind::Vec)
                    return false;
                RegKind outK = (ak == RegKind::Vec || mk1 == RegKind::Vec || mk2 == RegKind::Vec)
                               ? RegKind::Vec : RegKind::Scalar;
                if (!setWriteKind(ins.a, outK))
                    return false;
                if (pass == 1) {
                    MicroInstr mi{};
                    mi.flags = (ins.op == OpCode::MULADD || ins.op == OpCode::EMULADD) ? 1u : 0u;
                    mi.a = ins.a;
                    mi.b = ins.b;
                    if (ak == RegKind::Scalar && mk1 == RegKind::Scalar && mk2 == RegKind::Scalar) {
                        mi.op = MicroOp::MacSSS;
                        mi.c = ins.c;
                        mi.e = ins.e;
                    } else if (ak == RegKind::Vec && mk1 == RegKind::Vec && mk2 == RegKind::Vec) {
                        mi.op = MicroOp::MacVVV;
                        mi.c = ins.c;
                        mi.e = ins.e;
                    } else if (ak == RegKind::Vec && mk1 == RegKind::Scalar && mk2 == RegKind::Vec) {
                        mi.op = MicroOp::MacVSV;
                        mi.c = ins.c;
                        mi.e = ins.e;
                    } else if (ak == RegKind::Vec && mk1 == RegKind::Vec && mk2 == RegKind::Scalar) {
                        mi.op = MicroOp::MacVSV;
                        mi.c = ins.e; // normalize scalar into c, vec into e
                        mi.e = ins.c;
                    } else if (ak == RegKind::Scalar && mk1 == RegKind::Vec && mk2 == RegKind::Vec) {
                        mi.op = MicroOp::MacSVV;
                        mi.c = ins.c;
                        mi.e = ins.e;
                    } else if (ak == RegKind::Scalar && mk1 == RegKind::Scalar && mk2 == RegKind::Vec) {
                        mi.op = MicroOp::MacSSV;
                        mi.c = ins.c;
                        mi.e = ins.e;
                    } else if (ak == RegKind::Scalar && mk1 == RegKind::Vec && mk2 == RegKind::Scalar) {
                        mi.op = MicroOp::MacSSV;
                        mi.c = ins.e;
                        mi.e = ins.c;
                    } else {
                        // Vec +/- (Scalar * Scalar)
                        mi.op = MicroOp::MacSSV;
                        return false;
                    }
                    plan.prog.push_back(mi);
                }
                break;
            }

            case OpCode::CALL_BUILTIN: {
                const FastBuiltinId bid = static_cast<FastBuiltinId>(ins.d);
                if (ins.c == 1 && isSupportedBuiltin1(bid)) {
                    RegKind xk = ensureReadKind(ins.b);
                    if (xk != RegKind::Scalar && xk != RegKind::Vec)
                        return false;
                    if (!setWriteKind(ins.a, xk))
                        return false;
                    if (pass == 1) {
                        MicroInstr mi{};
                        mi.op = (xk == RegKind::Scalar) ? MicroOp::Builtin1S : MicroOp::Builtin1V;
                        mi.flags = keel::as<keel::u8>(keel::to_underlying(bid));
                        mi.a = ins.a;
                        mi.b = ins.b;
                        plan.prog.push_back(mi);
                    }
                } else if (ins.c == 2 && isSupportedBuiltin2(bid)) {
                    RegKind lk = ensureReadKind(ins.b);
                    RegKind rk = ensureReadKind(keel::as<keel::u16>(ins.b + 1));
                    if ((lk != RegKind::Scalar && lk != RegKind::Vec)
                        || (rk != RegKind::Scalar && rk != RegKind::Vec))
                        return false;
                    RegKind outK = (lk == RegKind::Vec || rk == RegKind::Vec) ? RegKind::Vec : RegKind::Scalar;
                    if (!setWriteKind(ins.a, outK))
                        return false;
                    if (pass == 1) {
                        MicroInstr mi{};
                        mi.flags = keel::as<keel::u8>(keel::to_underlying(bid));
                        mi.a = ins.a;
                        mi.b = ins.b;
                        mi.c = keel::as<keel::u16>(ins.b + 1);
                        mi.op = (lk == RegKind::Scalar && rk == RegKind::Scalar) ? MicroOp::Builtin2SS
                              : (lk == RegKind::Vec && rk == RegKind::Vec)       ? MicroOp::Builtin2VV
                              : (lk == RegKind::Scalar && rk == RegKind::Vec)    ? MicroOp::Builtin2SV
                                                                                 : MicroOp::Builtin2VS;
                        plan.prog.push_back(mi);
                    }
                } else {
                    return false;
                }
                break;
            }

            case OpCode::ROW_GET:
            case OpCode::COL_GET: {
                if (ensureReadKind(ins.c) != RegKind::Scalar)
                    return false;
                if (!setWriteKind(ins.a, RegKind::Vec))
                    return false;
                if (pass == 1) {
                    MicroInstr mi{};
                    mi.op = MicroOp::SliceGet;
                    mi.a = ins.a;
                    mi.b = keel::as<keel::u16>(regToMatSlot[ins.b]);
                    mi.c = ins.c;
                    plan.prog.push_back(mi);
                }
                break;
            }

            case OpCode::ROW_SET:
            case OpCode::COL_SET: {
                if (ensureReadKind(ins.b) != RegKind::Scalar)
                    return false;
                RegKind vk = ensureReadKind(ins.c);
                if (vk != RegKind::Vec && vk != RegKind::Scalar)
                    return false;
                if (pass == 1) {
                    MicroInstr mi{};
                    mi.op = (vk == RegKind::Vec) ? MicroOp::SliceSetV : MicroOp::SliceSetS;
                    mi.a = keel::as<keel::u16>(regToMatSlot[ins.a]);
                    mi.b = ins.b;
                    mi.c = ins.c;
                    plan.prog.push_back(mi);
                }
                break;
            }

            default:
                return false;
            }
        }
    }

    if (!anyWrite || plan.prog.empty())
        return false;

    // Assign compact Vec slot IDs [0 .. numVecSlots) to every RegKind::Vec register
    keel::i16 regToVecSlot[kMaxFrameRegs];
    keel::fill_n(regToVecSlot, kMaxFrameRegs, keel::i16{-1});
    plan.numVecSlots = 0;

    for (keel::usize r = 0; r < chunk.numRegisters; ++r) {
        if (plan.kind[r] == RegKind::Vec) {
            if (plan.numVecSlots >= kMaxVecSlots)
                return false;
            regToVecSlot[r] = keel::as<keel::i16>(plan.numVecSlots);
            plan.vecSlotRegs[plan.numVecSlots] = keel::as<keel::u16>(r);
            ++plan.numVecSlots;
        }
    }

    // Remap Vec register operands in MicroInstrs to compact Vec slot IDs [0 .. numVecSlots)
    for (keel::usize i = 0; i < plan.prog.size(); ++i) {
        MicroInstr &mi = plan.prog[i];
        switch (mi.op) {
        case MicroOp::MoveV:
        case MicroOp::NegV:
        case MicroOp::UPlusV:
        case MicroOp::Builtin1V:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.b = keel::as<keel::u16>(regToVecSlot[mi.b]);
            break;
        case MicroOp::AddVV:
        case MicroOp::SubVV:
        case MicroOp::MulVV:
        case MicroOp::DivVV:
        case MicroOp::Builtin2VV:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.b = keel::as<keel::u16>(regToVecSlot[mi.b]);
            mi.c = keel::as<keel::u16>(regToVecSlot[mi.c]);
            break;
        case MicroOp::AddSV:
        case MicroOp::SubSV:
        case MicroOp::MulSV:
        case MicroOp::DivSV:
        case MicroOp::Builtin2SV:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.c = keel::as<keel::u16>(regToVecSlot[mi.c]);
            break;
        case MicroOp::AddVS:
        case MicroOp::SubVS:
        case MicroOp::MulVS:
        case MicroOp::DivVS:
        case MicroOp::Builtin2VS:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.b = keel::as<keel::u16>(regToVecSlot[mi.b]);
            break;
        case MicroOp::MacVVV:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.b = keel::as<keel::u16>(regToVecSlot[mi.b]);
            mi.c = keel::as<keel::u16>(regToVecSlot[mi.c]);
            mi.e = keel::as<keel::u16>(regToVecSlot[mi.e]);
            break;
        case MicroOp::MacVSV:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.b = keel::as<keel::u16>(regToVecSlot[mi.b]);
            mi.e = keel::as<keel::u16>(regToVecSlot[mi.e]);
            break;
        case MicroOp::MacSVV:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.c = keel::as<keel::u16>(regToVecSlot[mi.c]);
            mi.e = keel::as<keel::u16>(regToVecSlot[mi.e]);
            break;
        case MicroOp::MacSSV:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            mi.e = keel::as<keel::u16>(regToVecSlot[mi.e]);
            break;
        case MicroOp::SliceGet:
            mi.a = keel::as<keel::u16>(regToVecSlot[mi.a]);
            break;
        case MicroOp::SliceSetV:
            mi.c = keel::as<keel::u16>(regToVecSlot[mi.c]);
            break;
        default:
            break;
        }
    }

    // ── Step 3: Scalar dry-run across all `count` iterations to prove 100% bounds validity ──
    for (keel::usize m = 0; m < plan.numMats; ++m) {
        const Dims &md = vm::heapDims(R[plan.matRegs[m]]);
        plan.matRows[m] = md.rows();
        plan.matSliceLim[m] = (plan.mode == SliceMode::Row) ? md.rows() : md.cols();
    }

    for (keel::usize r = 0; r < chunk.numRegisters; ++r) {
        if (plan.preloadScalar[r])
            plan.initScalars[r] = getArithScalarVal(R[r]);
    }

    keel::mem_copy(plan.finalScalars, plan.initScalars, chunk.numRegisters * sizeof(keel::f64));

    auto validOneBasedIdx = [](keel::f64 v, keel::usize lim) noexcept -> bool {
        if (!keel::is_finite(v) || v < 1.0)
            return false;
        const keel::usize u = keel::as<keel::usize>(v);
        return keel::as<keel::f64>(u) == v && u <= lim;
    };

    for (keel::usize iter = 0; iter < count; ++iter) {
        plan.finalScalars[vReg] = start + keel::as<keel::f64>(iter) * step;
        for (keel::usize pc = 0; pc < plan.prog.size(); ++pc) {
            const MicroInstr &mi = plan.prog[pc];
            switch (mi.op) {
            case MicroOp::LoadConst:  plan.finalScalars[mi.a] = mi.imm; break;
            case MicroOp::MoveS:      plan.finalScalars[mi.a] = plan.finalScalars[mi.b]; break;
            case MicroOp::NegS:       plan.finalScalars[mi.a] = -plan.finalScalars[mi.b]; break;
            case MicroOp::UPlusS:     plan.finalScalars[mi.a] = plan.finalScalars[mi.b]; break;
            case MicroOp::AddSS:      plan.finalScalars[mi.a] = plan.finalScalars[mi.b] + plan.finalScalars[mi.c]; break;
            case MicroOp::SubSS:      plan.finalScalars[mi.a] = plan.finalScalars[mi.b] - plan.finalScalars[mi.c]; break;
            case MicroOp::MulSS:      plan.finalScalars[mi.a] = plan.finalScalars[mi.b] * plan.finalScalars[mi.c]; break;
            case MicroOp::DivSS:      plan.finalScalars[mi.a] = plan.finalScalars[mi.b] / plan.finalScalars[mi.c]; break;
            case MicroOp::MacSSS: {
                const keel::f64 pr = plan.finalScalars[mi.c] * plan.finalScalars[mi.e];
                plan.finalScalars[mi.a] = mi.flags ? (plan.finalScalars[mi.b] + pr) : (plan.finalScalars[mi.b] - pr);
                break;
            }
            case MicroOp::Builtin1S:
                plan.finalScalars[mi.a] = evalBuiltin1(static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags)),
                                                       plan.finalScalars[mi.b]);
                break;
            case MicroOp::Builtin2SS:
                plan.finalScalars[mi.a] = evalBuiltin2(static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags)),
                                                       plan.finalScalars[mi.b], plan.finalScalars[mi.c]);
                break;
            case MicroOp::SliceGet:
                if (!validOneBasedIdx(plan.finalScalars[mi.c], plan.matSliceLim[mi.b]))
                    return false;
                break;
            case MicroOp::SliceSetV:
            case MicroOp::SliceSetS:
                if (!validOneBasedIdx(plan.finalScalars[mi.b], plan.matSliceLim[mi.a]))
                    return false;
                break;
            default:
                break;
            }
        }
    }

    return true;
}

} // namespace numkit::tiled_detail
