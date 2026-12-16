// src/vm/vm_tiled_loop.cpp
//
// General-purpose column-tiled / row-tiled parallel SIMD recurrence loop executor
// for 2D slice loops (`FOR_INIT_RANGE .. FOR_NEXT` with `ROW_GET`/`ROW_SET` or
// `COL_GET`/`COL_SET` and elementwise/scalar register operations).
//
// Partitions the independent transverse axis (columns `[0, W)` for row-slice loops,
// rows `[0, H)` for column-slice loops) into cache-resident 32-lane SIMD strips
// executed across worker threads via `keel::parallel_for`. For row-slice loops on
// column-major `H x W` matrices, each worker maintains a 2-way (`blockId & 1`)
// `64 x 32` L1/L2 block transpose cache with a 64-bit `dirtyMask`, turning strided
// `O(H)` row gathers/scatters into contiguous 32-double AVX2/AVX-512 register ops
// while preserving 100% IEEE-754 bit-exactness (`max|d| = 0`).

#include <keel/algo.h>
#include <keel/array.h>
#include <keel/bits.h>
#include <keel/core.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/small_array.h>
#include <keel/thread_pool.h>
#include "vm/vm.hpp"
#include "vm/vm_internal.hpp"
#include "vm/vm_tiled_internal.hpp"
#include <numkit/core/engine.hpp>

namespace numkit {

namespace {

using tiled_detail::MicroInstr;
using tiled_detail::MicroOp;
using tiled_detail::RegKind;
using tiled_detail::SliceMode;
using tiled_detail::TiledLoopPlan;
using tiled_detail::evalBuiltin1;
using tiled_detail::evalBuiltin2;
using tiled_detail::kBlkR;
using tiled_detail::kMaxFrameRegs;
using tiled_detail::kMaxMats;
using tiled_detail::kMaxVecSlots;
using tiled_detail::kTileW;

struct alignas(64) VecRegBuf
{
    keel::f64 lane[kTileW];
};

struct alignas(64) RowTileSlot
{
    keel::f64 data[kBlkR * kTileW]; // row-major [inR * kTileW + j]
    keel::usize loadedBlk = keel::Limits<keel::usize>::kMax;
    keel::u64 dirtyMask = 0;
};

struct RowMatCache
{
    RowTileSlot slots[2];
};

// Transpose column-major block [blkRows x tileW] (stride matH) -> row-major [kBlkR x kTileW]
// Replicates column (tileW - 1) into padded lanes [tileW .. kTileW - 1] so fixed-32 SIMD
// arithmetic always operates on valid finite normal values.
inline void loadRowBlock(RowTileSlot &slot, const keel::f64 *matBase,
                         keel::usize matH, keel::usize rStart, keel::usize blkRows,
                         keel::usize c0, keel::usize tileW) noexcept
{
    keel::usize rb = 0;
    for (; rb + 8 <= blkRows; rb += 8) {
        keel::usize jb = 0;
        for (; jb + 8 <= tileW; jb += 8) {
            const keel::f64 *srcBase = matBase + (c0 + jb) * matH + (rStart + rb);
            keel::f64 *dstBase = slot.data + rb * kTileW + jb;
            for (keel::usize jj = 0; jj < 8; ++jj) {
                const keel::f64 *sc = srcBase + jj * matH;
                for (keel::usize rr = 0; rr < 8; ++rr)
                    dstBase[rr * kTileW + jj] = sc[rr];
            }
        }
        for (; jb < tileW; ++jb) {
            const keel::f64 *sc = matBase + (c0 + jb) * matH + (rStart + rb);
            for (keel::usize rr = 0; rr < 8; ++rr)
                slot.data[(rb + rr) * kTileW + jb] = sc[rr];
        }
    }
    for (; rb < blkRows; ++rb) {
        for (keel::usize jb = 0; jb < tileW; ++jb)
            slot.data[rb * kTileW + jb] = matBase[(c0 + jb) * matH + (rStart + rb)];
    }
    if (tileW < kTileW && tileW > 0) {
        for (keel::usize r = 0; r < blkRows; ++r) {
            const keel::f64 padVal = slot.data[r * kTileW + (tileW - 1)];
            for (keel::usize j = tileW; j < kTileW; ++j)
                slot.data[r * kTileW + j] = padVal;
        }
    }
}

// Flush dirty rows of row-major [blkRows x tileW] -> column-major [blkRows x tileW] (stride matH)
inline void flushRowBlock(RowTileSlot &slot, keel::f64 *matBase,
                          keel::usize matH, keel::usize c0, keel::usize tileW) noexcept
{
    if (slot.dirtyMask == 0)
        return;
    const keel::usize rStart = slot.loadedBlk * kBlkR;
    const keel::usize blkRows = keel::min<keel::usize>(kBlkR, matH - rStart);
    const keel::u64 fullMask = (blkRows == 64) ? keel::Limits<keel::u64>::kMax : ((keel::u64{1} << blkRows) - 1);

    if ((slot.dirtyMask & fullMask) == fullMask) {
        keel::usize jb = 0;
        for (; jb + 8 <= tileW; jb += 8) {
            keel::usize rb = 0;
            for (; rb + 8 <= blkRows; rb += 8) {
                const keel::f64 *srcBase = slot.data + rb * kTileW + jb;
                keel::f64 *dstBase = matBase + (c0 + jb) * matH + (rStart + rb);
                for (keel::usize jj = 0; jj < 8; ++jj) {
                    keel::f64 *dc = dstBase + jj * matH;
                    for (keel::usize rr = 0; rr < 8; ++rr)
                        dc[rr] = srcBase[rr * kTileW + jj];
                }
            }
            for (; rb < blkRows; ++rb) {
                const keel::f64 *sr = slot.data + rb * kTileW + jb;
                for (keel::usize jj = 0; jj < 8; ++jj)
                    matBase[(c0 + jb + jj) * matH + (rStart + rb)] = sr[jj];
            }
        }
        for (; jb < tileW; ++jb) {
            keel::f64 *dc = matBase + (c0 + jb) * matH + rStart;
            for (keel::usize r = 0; r < blkRows; ++r)
                dc[r] = slot.data[r * kTileW + jb];
        }
    } else {
        for (keel::usize j = 0; j < tileW; ++j) {
            keel::f64 *dc = matBase + (c0 + j) * matH + rStart;
            keel::u64 mask = slot.dirtyMask & fullMask;
            while (mask != 0) {
                const keel::usize r = keel::as<keel::usize>(keel::countr_zero(mask));
                dc[r] = slot.data[r * kTileW + j];
                mask &= (mask - 1);
            }
        }
    }
    slot.dirtyMask = 0;
}

inline RowTileSlot &ensureRowBlock(RowMatCache &mc, keel::usize blk, bool needRead,
                                   keel::f64 *matMut, const keel::f64 *matConst,
                                   keel::usize matH, keel::usize c0, keel::usize tileW) noexcept
{
    RowTileSlot &slot = mc.slots[blk & 1u];
    if (slot.loadedBlk == blk)
        return slot;
    if (slot.dirtyMask != 0)
        flushRowBlock(slot, matMut, matH, c0, tileW);
    slot.loadedBlk = blk;
    if (needRead) {
        const keel::usize rStart = blk * kBlkR;
        const keel::usize blkRows = keel::min<keel::usize>(kBlkR, matH - rStart);
        loadRowBlock(slot, matConst, matH, rStart, blkRows, c0, tileW);
    }
    return slot;
}

} // namespace

bool VM::tryExecTiledSliceLoop(const BytecodeChunk &chunk,
                               const Instruction *forInitIp,
                               const Instruction &forInitInstr,
                               keel::f64 start,
                               keel::f64 step,
                               keel::usize count,
                               Value *R)
{
    TiledLoopPlan plan;
    if (!tiled_detail::analyzeTiledSliceLoop(chunk, forInitIp, forInitInstr,
                                             start, step, count, R, plan)) {
        return false;
    }

    host_.checkCancelled();

    const SliceMode mode = plan.mode;
    const keel::u16 vReg = plan.vReg;
    const keel::usize indepLen = plan.indepLen;
    const keel::usize numMats = plan.numMats;
    const keel::usize numVecSlots = plan.numVecSlots;

    // ── Step 4: Prepare COW-detached matrix pointers & Vec register buffers ──
    const keel::f64 *preloadVecPtrs[kMaxVecSlots] = {};
    keel::SmallArray<Value, 16> savedPreloadVals;
    for (keel::usize vs = 0; vs < numVecSlots; ++vs) {
        const keel::u16 r = plan.vecSlotRegs[vs];
        if (plan.preloadVec[r]) {
            if (plan.writtenInBody[r]) {
                // Keep a snapshot ref if R[r] will be detached/reused for post-loop output
                savedPreloadVals.push_back(R[r]);
                preloadVecPtrs[vs] = vm::doubleDataFast(savedPreloadVals.back());
            } else {
                preloadVecPtrs[vs] = vm::doubleDataFast(R[r]);
            }
        }
    }

    const keel::f64 *matConstPtrs[kMaxMats] = {};
    keel::f64 *matMutPtrs[kMaxMats] = {};
    for (keel::usize m = 0; m < numMats; ++m) {
        if (plan.matWritten[m]) {
            matMutPtrs[m] = vm::doubleDataMutFast(R[plan.matRegs[m]]);
            matConstPtrs[m] = matMutPtrs[m];
        } else {
            matConstPtrs[m] = vm::doubleDataFast(R[plan.matRegs[m]]);
        }
    }

    keel::f64 *outVecPtrs[kMaxVecSlots] = {};
    const keel::usize vecOutRows = (mode == SliceMode::Row) ? 1 : indepLen;
    const keel::usize vecOutCols = (mode == SliceMode::Row) ? indepLen : 1;
    for (keel::usize vs = 0; vs < numVecSlots; ++vs) {
        const keel::u16 r = plan.vecSlotRegs[vs];
        if (plan.writtenInBody[r]) {
            if (vm::isHeapDouble(R[r]) && vm::heapRefCount(R[r]) == 1
                && vm::heapDims(R[r]).ndim() == 2
                && vm::heapDims(R[r]).rows() == vecOutRows
                && vm::heapDims(R[r]).cols() == vecOutCols) {
                outVecPtrs[vs] = vm::doubleDataMutFast(R[r]);
            } else {
                R[r] = Value::matrixUninit(vecOutRows, vecOutCols, ValueType::DOUBLE, host_.allocator());
                outVecPtrs[vs] = vm::doubleDataMutFast(R[r]);
            }
        }
    }

    // ── Step 5: Execute independent 32-lane strips in parallel across worker threads ──
    const keel::usize numStrips = (indepLen + kTileW - 1) / kTileW;
    const MicroInstr *progPtr = plan.prog.data();
    const keel::usize progLen = plan.prog.size();
    const keel::usize nFrameRegs = chunk.numRegisters;

    auto execStripRange = [&](keel::usize stripBegin, keel::usize stripEnd) noexcept {
        keel::f64 sReg[kMaxFrameRegs];
        VecRegBuf vRegBuf[kMaxVecSlots];
        RowMatCache rowCache[kMaxMats];

        for (keel::usize stripIdx = stripBegin; stripIdx < stripEnd; ++stripIdx) {
            const keel::usize c0 = stripIdx * kTileW;
            const keel::usize tileW = keel::min<keel::usize>(kTileW, indepLen - c0);

            // Reset scalar registers to pre-loop values
            keel::mem_copy(sReg, plan.initScalars, nFrameRegs * sizeof(keel::f64));

            // Preload loop-carried Vec registers for this strip (replicating tail lane)
            for (keel::usize vs = 0; vs < numVecSlots; ++vs) {
                if (const keel::f64 *src = preloadVecPtrs[vs]) {
                    keel::mem_copy(vRegBuf[vs].lane, src + c0, tileW * sizeof(keel::f64));
                    if (tileW < kTileW) {
                        const keel::f64 padVal = vRegBuf[vs].lane[tileW - 1];
                        for (keel::usize j = tileW; j < kTileW; ++j)
                            vRegBuf[vs].lane[j] = padVal;
                    }
                } else {
                    for (keel::usize j = 0; j < kTileW; ++j)
                        vRegBuf[vs].lane[j] = 1.0;
                }
            }

            if (mode == SliceMode::Row) {
                for (keel::usize m = 0; m < numMats; ++m) {
                    rowCache[m].slots[0].loadedBlk = keel::Limits<keel::usize>::kMax;
                    rowCache[m].slots[0].dirtyMask = 0;
                    rowCache[m].slots[1].loadedBlk = keel::Limits<keel::usize>::kMax;
                    rowCache[m].slots[1].dirtyMask = 0;
                }
            }

            for (keel::usize iter = 0; iter < count; ++iter) {
                sReg[vReg] = start + keel::as<keel::f64>(iter) * step;

                for (keel::usize pc = 0; pc < progLen; ++pc) {
                    const MicroInstr &mi = progPtr[pc];
                    switch (mi.op) {
                    case MicroOp::LoadConst:
                        sReg[mi.a] = mi.imm;
                        break;
                    case MicroOp::MoveS:
                        sReg[mi.a] = sReg[mi.b];
                        break;
                    case MicroOp::MoveV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *src = vRegBuf[mi.b].lane;
                        keel::mem_copy(dst, src, kTileW * sizeof(keel::f64));
                        break;
                    }
                    case MicroOp::NegS:
                        sReg[mi.a] = -sReg[mi.b];
                        break;
                    case MicroOp::NegV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *src = vRegBuf[mi.b].lane;
                        for (keel::usize j = 0; j < kTileW; ++j)
                            dst[j] = -src[j];
                        break;
                    }
                    case MicroOp::UPlusS:
                        sReg[mi.a] = sReg[mi.b];
                        break;
                    case MicroOp::UPlusV: {
                        if (mi.a != mi.b)
                            keel::mem_copy(vRegBuf[mi.a].lane, vRegBuf[mi.b].lane, kTileW * sizeof(keel::f64));
                        break;
                    }
                    case MicroOp::AddSS: sReg[mi.a] = sReg[mi.b] + sReg[mi.c]; break;
                    case MicroOp::SubSS: sReg[mi.a] = sReg[mi.b] - sReg[mi.c]; break;
                    case MicroOp::MulSS: sReg[mi.a] = sReg[mi.b] * sReg[mi.c]; break;
                    case MicroOp::DivSS: sReg[mi.a] = sReg[mi.b] / sReg[mi.c]; break;

                    case MicroOp::AddVV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] + b[j];
                        break;
                    }
                    case MicroOp::SubVV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] - b[j];
                        break;
                    }
                    case MicroOp::MulVV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] * b[j];
                        break;
                    }
                    case MicroOp::DivVV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] / b[j];
                        break;
                    }

                    case MicroOp::AddSV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 s = sReg[mi.b];
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = s + b[j];
                        break;
                    }
                    case MicroOp::SubSV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 s = sReg[mi.b];
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = s - b[j];
                        break;
                    }
                    case MicroOp::MulSV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 s = sReg[mi.b];
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = s * b[j];
                        break;
                    }
                    case MicroOp::DivSV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 s = sReg[mi.b];
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = s / b[j];
                        break;
                    }

                    case MicroOp::AddVS: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 s = sReg[mi.c];
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] + s;
                        break;
                    }
                    case MicroOp::SubVS: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 s = sReg[mi.c];
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] - s;
                        break;
                    }
                    case MicroOp::MulVS: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 s = sReg[mi.c];
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] * s;
                        break;
                    }
                    case MicroOp::DivVS: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 s = sReg[mi.c];
                        for (keel::usize j = 0; j < kTileW; ++j) dst[j] = a[j] / s;
                        break;
                    }

                    case MicroOp::MacSSS: {
                        const keel::f64 pr = sReg[mi.c] * sReg[mi.e];
                        sReg[mi.a] = mi.flags ? (sReg[mi.b] + pr) : (sReg[mi.b] - pr);
                        break;
                    }
                    case MicroOp::MacVVV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *acc = vRegBuf[mi.b].lane;
                        const keel::f64 *a = vRegBuf[mi.c].lane;
                        const keel::f64 *b = vRegBuf[mi.e].lane;
                        if (mi.flags) {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc[j] + (a[j] * b[j]);
                        } else {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc[j] - (a[j] * b[j]);
                        }
                        break;
                    }
                    case MicroOp::MacVSV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *acc = vRegBuf[mi.b].lane;
                        const keel::f64 s = sReg[mi.c];
                        const keel::f64 *v = vRegBuf[mi.e].lane;
                        if (mi.flags) {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc[j] + (s * v[j]);
                        } else {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc[j] - (s * v[j]);
                        }
                        break;
                    }
                    case MicroOp::MacSVV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 acc = sReg[mi.b];
                        const keel::f64 *a = vRegBuf[mi.c].lane;
                        const keel::f64 *b = vRegBuf[mi.e].lane;
                        if (mi.flags) {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc + (a[j] * b[j]);
                        } else {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc - (a[j] * b[j]);
                        }
                        break;
                    }
                    case MicroOp::MacSSV: {
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 acc = sReg[mi.b];
                        const keel::f64 s = sReg[mi.c];
                        const keel::f64 *v = vRegBuf[mi.e].lane;
                        if (mi.flags) {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc + (s * v[j]);
                        } else {
                            for (keel::usize j = 0; j < kTileW; ++j) dst[j] = acc - (s * v[j]);
                        }
                        break;
                    }

                    case MicroOp::Builtin1S: {
                        const auto bid = static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags));
                        sReg[mi.a] = evalBuiltin1(bid, sReg[mi.b]);
                        break;
                    }
                    case MicroOp::Builtin1V: {
                        const auto bid = static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags));
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *src = vRegBuf[mi.b].lane;
                        for (keel::usize j = 0; j < kTileW; ++j)
                            dst[j] = evalBuiltin1(bid, src[j]);
                        break;
                    }
                    case MicroOp::Builtin2SS: {
                        const auto bid = static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags));
                        sReg[mi.a] = evalBuiltin2(bid, sReg[mi.b], sReg[mi.c]);
                        break;
                    }
                    case MicroOp::Builtin2VV: {
                        const auto bid = static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags));
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j)
                            dst[j] = evalBuiltin2(bid, a[j], b[j]);
                        break;
                    }
                    case MicroOp::Builtin2SV: {
                        const auto bid = static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags));
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 s = sReg[mi.b];
                        const keel::f64 *b = vRegBuf[mi.c].lane;
                        for (keel::usize j = 0; j < kTileW; ++j)
                            dst[j] = evalBuiltin2(bid, s, b[j]);
                        break;
                    }
                    case MicroOp::Builtin2VS: {
                        const auto bid = static_cast<FastBuiltinId>(keel::as<keel::i8>(mi.flags));
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        const keel::f64 *a = vRegBuf[mi.b].lane;
                        const keel::f64 s = sReg[mi.c];
                        for (keel::usize j = 0; j < kTileW; ++j)
                            dst[j] = evalBuiltin2(bid, a[j], s);
                        break;
                    }

                    case MicroOp::SliceGet: {
                        const keel::usize idx0 = keel::as<keel::usize>(sReg[mi.c]) - 1u;
                        keel::f64 *dst = vRegBuf[mi.a].lane;
                        if (mode == SliceMode::Row) {
                            const keel::usize blk = idx0 / kBlkR;
                            const keel::usize inR = idx0 % kBlkR;
                            RowTileSlot &slot = ensureRowBlock(rowCache[mi.b], blk, true,
                                                               matMutPtrs[mi.b], matConstPtrs[mi.b],
                                                               plan.matRows[mi.b], c0, tileW);
                            keel::mem_copy(dst, slot.data + inR * kTileW, kTileW * sizeof(keel::f64));
                        } else {
                            const keel::f64 *colBase = matConstPtrs[mi.b] + idx0 * indepLen + c0;
                            keel::mem_copy(dst, colBase, tileW * sizeof(keel::f64));
                            if (tileW < kTileW) {
                                const keel::f64 padVal = dst[tileW - 1];
                                for (keel::usize j = tileW; j < kTileW; ++j)
                                    dst[j] = padVal;
                            }
                        }
                        break;
                    }

                    case MicroOp::SliceSetV: {
                        const keel::usize idx0 = keel::as<keel::usize>(sReg[mi.b]) - 1u;
                        const keel::f64 *src = vRegBuf[mi.c].lane;
                        if (mode == SliceMode::Row) {
                            const keel::usize blk = idx0 / kBlkR;
                            const keel::usize inR = idx0 % kBlkR;
                            RowTileSlot &slot = ensureRowBlock(rowCache[mi.a], blk, plan.matRead[mi.a],
                                                               matMutPtrs[mi.a], matConstPtrs[mi.a],
                                                               plan.matRows[mi.a], c0, tileW);
                            keel::mem_copy(slot.data + inR * kTileW, src, kTileW * sizeof(keel::f64));
                            slot.dirtyMask |= (keel::u64{1} << inR);
                        } else {
                            keel::mem_copy(matMutPtrs[mi.a] + idx0 * indepLen + c0,
                                           src, tileW * sizeof(keel::f64));
                        }
                        break;
                    }

                    case MicroOp::SliceSetS: {
                        const keel::usize idx0 = keel::as<keel::usize>(sReg[mi.b]) - 1u;
                        const keel::f64 sv = sReg[mi.c];
                        if (mode == SliceMode::Row) {
                            const keel::usize blk = idx0 / kBlkR;
                            const keel::usize inR = idx0 % kBlkR;
                            RowTileSlot &slot = ensureRowBlock(rowCache[mi.a], blk, plan.matRead[mi.a],
                                                               matMutPtrs[mi.a], matConstPtrs[mi.a],
                                                               plan.matRows[mi.a], c0, tileW);
                            keel::fill_n(slot.data + inR * kTileW, kTileW, sv);
                            slot.dirtyMask |= (keel::u64{1} << inR);
                        } else {
                            keel::fill_n(matMutPtrs[mi.a] + idx0 * indepLen + c0, tileW, sv);
                        }
                        break;
                    }
                    }
                }
            }

            // Flush any remaining dirty row blocks for this strip
            if (mode == SliceMode::Row) {
                for (keel::usize m = 0; m < numMats; ++m) {
                    if (plan.matWritten[m]) {
                        flushRowBlock(rowCache[m].slots[0], matMutPtrs[m], plan.matRows[m], c0, tileW);
                        flushRowBlock(rowCache[m].slots[1], matMutPtrs[m], plan.matRows[m], c0, tileW);
                    }
                }
            }

            // Scatter final post-loop Vec register values for columns/rows [c0 .. c0 + tileW)
            for (keel::usize vs = 0; vs < numVecSlots; ++vs) {
                if (keel::f64 *outV = outVecPtrs[vs])
                    keel::mem_copy(outV + c0, vRegBuf[vs].lane, tileW * sizeof(keel::f64));
            }
        }
    };

    if (numStrips >= 2) {
        keel::parallel_for(numStrips, keel::usize{1}, execStripRange);
    } else {
        execStripRange(0, numStrips);
    }

    // Commit final post-loop scalar registers (including loop var `vReg`)
    vm::setScalarFast(R[vReg], plan.finalScalars[vReg]);
    for (keel::usize r = 0; r < chunk.numRegisters; ++r) {
        if (plan.kind[r] == RegKind::Scalar && plan.writtenInBody[r])
            vm::setScalarFast(R[r], plan.finalScalars[r]);
    }

    return true;
}

} // namespace numkit
