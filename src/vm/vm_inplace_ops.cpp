// src/vm.cpp
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/complex.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/optional.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/thread_pool.h>
#include <keel/utf8.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/coercions.hpp>
#include <keel/vmath.h>
#include <keel/vmath_fused.h>

#include "vm/vm_internal.hpp"

namespace numkit {


static bool mapDoubleBinOp(OpCode op, bool hasScalarOperand, bool rhsIsScalar,
                           keel::vmath::BinaryOp &out) noexcept
{
    switch (op) {
    case OpCode::ADD:   out = keel::vmath::BinaryOp::Add; return true;
    case OpCode::SUB:   out = keel::vmath::BinaryOp::Sub; return true;
    case OpCode::EMUL:  out = keel::vmath::BinaryOp::Mul; return true;
    case OpCode::ERDIV: out = keel::vmath::BinaryOp::Div; return true;
    case OpCode::MUL:
        if (!hasScalarOperand) return false;
        out = keel::vmath::BinaryOp::Mul;
        return true;
    case OpCode::RDIV:
        if (!rhsIsScalar) return false;
        out = keel::vmath::BinaryOp::Div;
        return true;
    default:
        return false;
    }
}

bool tryInPlaceBinaryOp(Value &dst, OpCode op,
                               const Value &lhs, const Value &rhs,
                               keel::Allocator *mr)
{
    if (!vm::hasHeap(dst) || vm::heapRefCount(dst) != 1 || vm::heapDims(dst).numel() == 0)
        return false;

    const bool lhsScalar = isArithScalar(lhs);
    const bool rhsScalar = isArithScalar(rhs);
    keel::vmath::BinaryOp bop{};

    if (vm::isHeapDouble(dst)) {
        if (!mapDoubleBinOp(op, lhsScalar || rhsScalar, rhsScalar, bop))
            return false;

        if (vm::isHeapDouble(lhs) && vm::isHeapDouble(rhs)) {
            if (vm::heapDims(dst) == vm::heapDims(lhs) && vm::heapDims(dst) == vm::heapDims(rhs)) {
                const keel::usize n = vm::heapDims(dst).numel();
                const keel::f64 *a = vm::doubleDataFast(lhs);
                const keel::f64 *b = vm::doubleDataFast(rhs);
                keel::f64 *o = vm::doubleDataMutFast(dst);
                switch (bop) {
                case keel::vmath::BinaryOp::Add: keel::vmath::add<keel::f64>(a, b, o, n); return true;
                case keel::vmath::BinaryOp::Sub: keel::vmath::sub<keel::f64>(a, b, o, n); return true;
                case keel::vmath::BinaryOp::Mul: keel::vmath::mul<keel::f64>(a, b, o, n); return true;
                case keel::vmath::BinaryOp::Div: keel::vmath::div<keel::f64>(a, b, o, n); return true;
                }
            }
            // 2D implicit-expansion broadcast into pre-allocated matching dst buffer
            if (vm::heapDims(dst).ndim() <= 2 && vm::heapDims(lhs).ndim() <= 2 && vm::heapDims(rhs).ndim() <= 2
                && vm::doubleDataFast(dst) != vm::doubleDataFast(lhs)
                && vm::doubleDataFast(dst) != vm::doubleDataFast(rhs)) {
                const keel::usize ar = vm::heapDims(lhs).rows(), ac = vm::heapDims(lhs).cols();
                const keel::usize br = vm::heapDims(rhs).rows(), bc = vm::heapDims(rhs).cols();
                if ((ar == br || ar == 1 || br == 1) && (ac == bc || ac == 1 || bc == 1)) {
                    const keel::usize outR = (ar == 0 || br == 0) ? 0 : keel::max(ar, br);
                    const keel::usize outC = (ac == 0 || bc == 0) ? 0 : keel::max(ac, bc);
                    if (outR > 0 && outC > 0
                        && vm::heapDims(dst).rows() == outR && vm::heapDims(dst).cols() == outC) {
                        keel::vmath::broadcast_2d_colmajor<keel::f64>(bop,
                                                                      vm::doubleDataFast(lhs), ar, ac,
                                                                      vm::doubleDataFast(rhs), br, bc,
                                                                      vm::doubleDataMutFast(dst), outR, outC);
                        return true;
                    }
                }
            }
            return false;
        }

        if (lhsScalar && vm::isHeapDouble(rhs) && vm::heapDims(dst) == vm::heapDims(rhs)) {
            const keel::usize n = vm::heapDims(dst).numel();
            const keel::f64 sv = asScalar(lhs);
            keel::vmath::broadcast_2d_colmajor<keel::f64>(bop, &sv, 1, 1,
                                                          vm::doubleDataFast(rhs), n, 1,
                                                          vm::doubleDataMutFast(dst), n, 1);
            return true;
        }

        if (vm::isHeapDouble(lhs) && rhsScalar && vm::heapDims(dst) == vm::heapDims(lhs)) {
            const keel::usize n = vm::heapDims(dst).numel();
            const keel::f64 sv = asScalar(rhs);
            keel::vmath::broadcast_2d_colmajor<keel::f64>(bop, vm::doubleDataFast(lhs), n, 1,
                                                          &sv, 1, 1,
                                                          vm::doubleDataMutFast(dst), n, 1);
            return true;
        }

        return false;
    }

    // ── SINGLE in-place fast path ───────────────────────────────────────
    if (vm::isHeapType(dst, ValueType::SINGLE)) {
        const bool lhsSingleS = vm::isHeapType(lhs, ValueType::SINGLE) && lhs.isScalar();
        const bool rhsSingleS = vm::isHeapType(rhs, ValueType::SINGLE) && rhs.isScalar();
        const bool anyS = lhsScalar || rhsScalar || lhsSingleS || rhsSingleS;
        const bool rS   = rhsScalar || rhsSingleS;
        if (!mapDoubleBinOp(op, anyS, rS, bop))
            return false;

        if (vm::isHeapType(lhs, ValueType::SINGLE) && vm::isHeapType(rhs, ValueType::SINGLE)
            && vm::heapDims(dst) == vm::heapDims(lhs) && vm::heapDims(dst) == vm::heapDims(rhs)) {
            const keel::usize n = vm::heapDims(dst).numel();
            const keel::f32 *a = lhs.data<keel::f32>();
            const keel::f32 *b = rhs.data<keel::f32>();
            keel::f32 *o = dst.dataMut<keel::f32>();
            switch (bop) {
            case keel::vmath::BinaryOp::Add: keel::vmath::add<keel::f32>(a, b, o, n); return true;
            case keel::vmath::BinaryOp::Sub: keel::vmath::sub<keel::f32>(a, b, o, n); return true;
            case keel::vmath::BinaryOp::Mul: keel::vmath::mul<keel::f32>(a, b, o, n); return true;
            case keel::vmath::BinaryOp::Div: keel::vmath::div<keel::f32>(a, b, o, n); return true;
            }
        }
        if ((lhsScalar || lhsSingleS) && vm::isHeapType(rhs, ValueType::SINGLE)
            && vm::heapDims(dst) == vm::heapDims(rhs)) {
            const keel::usize n = vm::heapDims(dst).numel();
            const keel::f32 sv = lhsSingleS ? lhs.data<keel::f32>()[0] : keel::as<keel::f32>(asScalar(lhs));
            keel::vmath::broadcast_2d_colmajor<keel::f32>(bop, &sv, 1u, 1u,
                                                          rhs.data<keel::f32>(), n, 1u,
                                                          dst.dataMut<keel::f32>(), n, 1u);
            return true;
        }
        if (vm::isHeapType(lhs, ValueType::SINGLE) && (rhsScalar || rhsSingleS)
            && vm::heapDims(dst) == vm::heapDims(lhs)) {
            const keel::usize n = vm::heapDims(dst).numel();
            const keel::f32 sv = rhsSingleS ? rhs.data<keel::f32>()[0] : keel::as<keel::f32>(asScalar(rhs));
            keel::vmath::broadcast_2d_colmajor<keel::f32>(bop, lhs.data<keel::f32>(), n, 1u,
                                                          &sv, 1u, 1u,
                                                          dst.dataMut<keel::f32>(), n, 1u);
            return true;
        }
        return false;
    }

    // ── COMPLEX / COMPLEX_SINGLE (incl. mixed real/complex) in-place fast path
    if (vm::isHeapType(dst, ValueType::COMPLEX) || vm::isHeapType(dst, ValueType::COMPLEX_SINGLE)) {
        if (!lhs.isComplex() && !rhs.isComplex())
            return false;
        const bool isSglCx = vm::isHeapType(dst, ValueType::COMPLEX_SINGLE);
        auto isCxCompatible = [isSglCx](const Value &v) noexcept -> bool {
            if (isSglCx) {
                return v.type() == ValueType::COMPLEX_SINGLE || v.type() == ValueType::SINGLE
                    || v.type() == ValueType::COMPLEX || vm::isDoubleScalar(v) || vm::isHeapDouble(v);
            }
            return v.type() == ValueType::COMPLEX || vm::isDoubleScalar(v) || vm::isHeapDouble(v);
        };
        if (!isCxCompatible(lhs) || !isCxCompatible(rhs))
            return false;

        const bool lSc = lhs.isScalar();
        const bool rSc = rhs.isScalar();
        if (!mapDoubleBinOp(op, lSc || rSc, rSc, bop))
            return false;

        struct CxScalarBuf {
            keel::c64 c64Val{};
            keel::c32 c32Val{};
            keel::f32 f32Val = 0.0f;
        };
        auto bindCxOperand = [isSglCx](const Value &v, CxScalarBuf &buf,
                                       const void *&ptr, keel::vmath::MixedOperandTag &tag) noexcept {
            if (v.type() == ValueType::COMPLEX_SINGLE) {
                if (v.isScalar()) {
                    buf.c32Val = v.data<keel::c32>()[0];
                    ptr = &buf.c32Val;
                } else {
                    ptr = v.data<keel::c32>();
                }
                tag = keel::vmath::MixedOperandTag::Complex32;
            } else if (v.type() == ValueType::COMPLEX) {
                if (v.isScalar()) {
                    buf.c64Val = v.data<keel::c64>()[0];
                    ptr = &buf.c64Val;
                } else {
                    ptr = v.data<keel::c64>();
                }
                tag = keel::vmath::MixedOperandTag::Complex;
            } else if (v.type() == ValueType::SINGLE) {
                if (v.isScalar()) {
                    buf.f32Val = v.data<keel::f32>()[0];
                    ptr = &buf.f32Val;
                } else {
                    ptr = v.data<keel::f32>();
                }
                tag = keel::vmath::MixedOperandTag::Single;
            } else if (vm::isDoubleScalar(v)) {
                if (isSglCx) {
                    buf.c32Val = keel::c32(keel::as<keel::f32>(vm::scalarVal(v)), 0.0f);
                    ptr = &buf.c32Val;
                    tag = keel::vmath::MixedOperandTag::Complex32;
                } else {
                    buf.c64Val = keel::c64(vm::scalarVal(v), 0.0);
                    ptr = &buf.c64Val;
                    tag = keel::vmath::MixedOperandTag::Complex;
                }
            } else {
                ptr = vm::doubleDataFast(v);
                tag = keel::vmath::MixedOperandTag::Double;
            }
        };

        CxScalarBuf scA{}, scB{};
        const void *pa = nullptr, *pb = nullptr;
        keel::vmath::MixedOperandTag ta{}, tb{};
        bindCxOperand(lhs, scA, pa, ta);
        bindCxOperand(rhs, scB, pb, tb);

        auto runBcast = [&](keel::usize ar, keel::usize ac, keel::usize br, keel::usize bc,
                            keel::usize outR, keel::usize outC) -> bool {
            const bool anyImag = isSglCx
                ? keel::vmath::broadcast_mixed_complex32_2d(
                      bop, pa, ta, ar, ac, pb, tb, br, bc, dst.dataMut<keel::c32>(), outR, outC)
                : keel::vmath::broadcast_mixed_complex_2d(
                      bop, pa, ta, ar, ac, pb, tb, br, bc, dst.dataMut<keel::c64>(), outR, outC);
            if (!anyImag)
                dst = coerce::narrowComplex(keel::move(dst), mr);
            return true;
        };

        if (!lSc && !rSc && vm::heapDims(dst) == lhs.dims() && vm::heapDims(dst) == rhs.dims()) {
            const keel::usize n = vm::heapDims(dst).numel();
            return runBcast(n, 1u, n, 1u, n, 1u);
        }
        if (lSc && !rSc && vm::heapDims(dst) == rhs.dims()) {
            const keel::usize n = vm::heapDims(dst).numel();
            return runBcast(1u, 1u, n, 1u, n, 1u);
        }
        if (!lSc && rSc && vm::heapDims(dst) == lhs.dims()) {
            const keel::usize n = vm::heapDims(dst).numel();
            return runBcast(n, 1u, 1u, 1u, n, 1u);
        }
        if (!lSc && !rSc && vm::heapDims(dst).ndim() <= 2
            && lhs.dims().ndim() <= 2 && rhs.dims().ndim() <= 2
            && dst.rawData() != lhs.rawData() && dst.rawData() != rhs.rawData()) {
            const keel::usize ar = lhs.dims().rows(), ac = lhs.dims().cols();
            const keel::usize br = rhs.dims().rows(), bc = rhs.dims().cols();
            if ((ar == br || ar == 1u || br == 1u) && (ac == bc || ac == 1u || bc == 1u)) {
                const keel::usize outR = (ar == 0u || br == 0u) ? 0u : keel::max(ar, br);
                const keel::usize outC = (ac == 0u || bc == 0u) ? 0u : keel::max(ac, bc);
                if (outR > 0u && outC > 0u
                    && vm::heapDims(dst).rows() == outR && vm::heapDims(dst).cols() == outC) {
                    return runBcast(ar, ac, br, bc, outR, outC);
                }
            }
        }
    }

    return false;
}

static Value allocOrReuseLikeTyped(Value &dst, const Dims &targetDims, ValueType vt, keel::Allocator *mr)
{
    if (vm::isHeapType(dst, vt) && vm::heapRefCount(dst) == 1 && vm::heapDims(dst) == targetDims)
        return keel::move(dst);
    if (targetDims.ndim() <= 2)
        return Value::matrixUninit(targetDims.rows(), targetDims.cols(), vt, mr);
    if (targetDims.ndim() == 3)
        return Value::matrix3dUninit(targetDims.rows(), targetDims.cols(), targetDims.pages(),
                                     vt, mr);
    keel::usize buf[Dims::kMaxRank];
    const keel::i32 nd = targetDims.ndim();
    for (keel::i32 i = 0; i < nd; ++i)
        buf[i] = targetDims.dim(i);
    return Value::matrixNDUninit(buf, nd, vt, mr);
}

// Single-pass IEEE-exact two-step MAC (`out = acc ± mulA * mulB`, no FMA) with dst reuse.
bool tryVectorMulAddSub(Value &dst, bool isPlus, bool isElemwise,
                               const Value &acc, const Value &mulA, const Value &mulB,
                               keel::Allocator *mr)
{
    const bool accS = isArithScalar(acc);
    const bool aS   = isArithScalar(mulA);
    const bool bS   = isArithScalar(mulB);

    const bool accH = vm::isHeapDouble(acc);
    const bool aH   = vm::isHeapDouble(mulA);
    const bool bH   = vm::isHeapDouble(mulB);

    if ((accS || accH) && (aS || aH) && (bS || bH)) {
        // Matrix '*' requires at least one of (mulA, mulB) to be scalar
        if (!isElemwise && !aS && !bS)
            return false;

        const Dims *shape = nullptr;
        if (accH) shape = &vm::heapDims(acc);
        if (aH) {
            if (shape && !(*shape == vm::heapDims(mulA))) return false;
            shape = &vm::heapDims(mulA);
        }
        if (bH) {
            if (shape && !(*shape == vm::heapDims(mulB))) return false;
            shape = &vm::heapDims(mulB);
        }
        if (!shape || shape->numel() <= 1)
            return false;

        const keel::usize n = shape->numel();
        const keel::f64 accVal = accS ? asScalar(acc) : 0.0;
        const keel::f64 aVal   = aS   ? asScalar(mulA) : 0.0;
        const keel::f64 bVal   = bS   ? asScalar(mulB) : 0.0;
        const keel::f64 *accPtr = accH ? vm::doubleDataFast(acc)  : nullptr;
        const keel::f64 *aPtr   = aH   ? vm::doubleDataFast(mulA) : nullptr;
        const keel::f64 *bPtr   = bH   ? vm::doubleDataFast(mulB) : nullptr;

        Value outVal = allocOrReuseLikeTyped(dst, *shape, ValueType::DOUBLE, mr);
        keel::vmath::fused_fma_sign<keel::f64>(
            accPtr, accVal, aPtr, aVal, bPtr, bVal, isPlus, vm::doubleDataMutFast(outVal), n);

        dst = keel::move(outVal);
        return true;
    }

    // ── SINGLE MAC (`out = acc ± mulA * mulB`) with dst reuse ───────────
    if (!acc.isComplex() && !mulA.isComplex() && !mulB.isComplex()
        && (vm::isHeapType(acc, ValueType::SINGLE) || vm::isHeapType(mulA, ValueType::SINGLE)
            || vm::isHeapType(mulB, ValueType::SINGLE))) {
        auto isSglCompatible = [](const Value &v) noexcept -> bool {
            return isArithScalar(v) || vm::isHeapType(v, ValueType::SINGLE);
        };
        if (isSglCompatible(acc) && isSglCompatible(mulA) && isSglCompatible(mulB)) {
            const bool accSc = acc.isScalar();
            const bool aSc   = mulA.isScalar();
            const bool bSc   = mulB.isScalar();
            if (!isElemwise && !aSc && !bSc)
                return false;

            const Dims *shape = nullptr;
            if (!accSc) shape = &vm::heapDims(acc);
            if (!aSc) {
                if (shape && !(*shape == vm::heapDims(mulA))) return false;
                shape = &vm::heapDims(mulA);
            }
            if (!bSc) {
                if (shape && !(*shape == vm::heapDims(mulB))) return false;
                shape = &vm::heapDims(mulB);
            }
            if (!shape || shape->numel() <= 1)
                return false;

            auto readF32Sc = [](const Value &v) noexcept -> keel::f32 {
                return vm::isHeapType(v, ValueType::SINGLE) ? v.data<keel::f32>()[0]
                                                       : keel::as<keel::f32>(asScalar(v));
            };
            const keel::usize n   = shape->numel();
            const keel::f32 accSv = accSc ? readF32Sc(acc)  : 0.0f;
            const keel::f32 aSv   = aSc   ? readF32Sc(mulA) : 0.0f;
            const keel::f32 bSv   = bSc   ? readF32Sc(mulB) : 0.0f;
            const keel::f32 *accP = (!accSc && vm::isHeapType(acc, ValueType::SINGLE))  ? acc.data<keel::f32>()  : nullptr;
            const keel::f32 *aP   = (!aSc   && vm::isHeapType(mulA, ValueType::SINGLE)) ? mulA.data<keel::f32>() : nullptr;
            const keel::f32 *bP   = (!bSc   && vm::isHeapType(mulB, ValueType::SINGLE)) ? mulB.data<keel::f32>() : nullptr;
            if ((!accSc && !accP) || (!aSc && !aP) || (!bSc && !bP))
                return false;

            Value outVal = allocOrReuseLikeTyped(dst, *shape, ValueType::SINGLE, mr);
            keel::vmath::fused_fma_sign<keel::f32>(
                accP, accSv, aP, aSv, bP, bSv, isPlus, outVal.dataMut<keel::f32>(), n);
            dst = keel::move(outVal);
            return true;
        }
    }

    // ── COMPLEX_SINGLE / Mixed Single-Complex MAC (`out = acc ± mulA * mulB`)
    if (acc.type() == ValueType::COMPLEX_SINGLE || mulA.type() == ValueType::COMPLEX_SINGLE
        || mulB.type() == ValueType::COMPLEX_SINGLE) {
        auto isCx32Compatible = [](const Value &v) noexcept -> bool {
            return v.type() == ValueType::COMPLEX_SINGLE || v.type() == ValueType::SINGLE
                || isArithScalar(v) || (v.type() == ValueType::COMPLEX && v.isScalar());
        };
        if (isCx32Compatible(acc) && isCx32Compatible(mulA) && isCx32Compatible(mulB)) {
            const bool accSc = acc.isScalar();
            const bool aSc   = mulA.isScalar();
            const bool bSc   = mulB.isScalar();
            if (!isElemwise && !aSc && !bSc)
                return false;

            const Dims *shape = nullptr;
            if (!accSc) shape = &vm::heapDims(acc);
            if (!aSc) {
                if (shape && !(*shape == vm::heapDims(mulA))) return false;
                shape = &vm::heapDims(mulA);
            }
            if (!bSc) {
                if (shape && !(*shape == vm::heapDims(mulB))) return false;
                shape = &vm::heapDims(mulB);
            }
            if (!shape || shape->numel() <= 1)
                return false;

            auto readCx32Sc = [](const Value &v) noexcept -> keel::c32 {
                if (v.isComplex()) return coerce::toComplexSingle(v);
                if (v.type() == ValueType::SINGLE) return keel::c32(v.data<keel::f32>()[0], 0.0f);
                return keel::c32(keel::as<keel::f32>(asScalar(v)), 0.0f);
            };
            const keel::usize n    = shape->numel();
            const keel::c32 accSv  = accSc ? readCx32Sc(acc)  : keel::c32{};
            const keel::c32 aSv    = aSc   ? readCx32Sc(mulA) : keel::c32{};
            const keel::c32 bSv    = bSc   ? readCx32Sc(mulB) : keel::c32{};
            const keel::c32 *accCx = (!accSc && acc.type() == ValueType::COMPLEX_SINGLE) ? acc.data<keel::c32>() : nullptr;
            const keel::f32 *accRe = (!accSc && acc.type() == ValueType::SINGLE)         ? acc.data<keel::f32>()        : nullptr;
            const keel::c32 *aCx   = (!aSc   && mulA.type() == ValueType::COMPLEX_SINGLE)? mulA.data<keel::c32>(): nullptr;
            const keel::f32 *aRe   = (!aSc   && mulA.type() == ValueType::SINGLE)        ? mulA.data<keel::f32>()       : nullptr;
            const keel::c32 *bCx   = (!bSc   && mulB.type() == ValueType::COMPLEX_SINGLE)? mulB.data<keel::c32>(): nullptr;
            const keel::f32 *bRe   = (!bSc   && mulB.type() == ValueType::SINGLE)        ? mulB.data<keel::f32>()       : nullptr;

            Value outVal = allocOrReuseLikeTyped(dst, *shape, ValueType::COMPLEX_SINGLE, mr);
            const bool anyImag = keel::vmath::fused_fma_mixed_cx<keel::c32>(
                accCx, accRe, accSv, aCx, aRe, aSv, bCx, bRe, bSv,
                isPlus, outVal.dataMut<keel::c32>(), n);
            if (!anyImag)
                outVal = coerce::narrowComplex(keel::move(outVal), mr);
            dst = keel::move(outVal);
            return true;
        }
    }

    // ── COMPLEX / Mixed Real-Complex MAC (`out = acc ± mulA * mulB`) ────
    if (acc.type() == ValueType::COMPLEX || mulA.type() == ValueType::COMPLEX
        || mulB.type() == ValueType::COMPLEX) {
        auto isCxCompatible = [](const Value &v) noexcept -> bool {
            return v.type() == ValueType::COMPLEX || isArithScalar(v) || vm::isHeapDouble(v);
        };
        if (isCxCompatible(acc) && isCxCompatible(mulA) && isCxCompatible(mulB)) {
            const bool accSc = acc.isScalar();
            const bool aSc   = mulA.isScalar();
            const bool bSc   = mulB.isScalar();
            if (!isElemwise && !aSc && !bSc)
                return false;

            const Dims *shape = nullptr;
            if (!accSc) shape = &vm::heapDims(acc);
            if (!aSc) {
                if (shape && !(*shape == vm::heapDims(mulA))) return false;
                shape = &vm::heapDims(mulA);
            }
            if (!bSc) {
                if (shape && !(*shape == vm::heapDims(mulB))) return false;
                shape = &vm::heapDims(mulB);
            }
            if (!shape || shape->numel() <= 1)
                return false;

            auto readCxSc = [](const Value &v) noexcept -> keel::c64 {
                return v.type() == ValueType::COMPLEX ? v.data<keel::c64>()[0] : keel::c64(asScalar(v), 0.0);
            };
            const keel::usize n    = shape->numel();
            const keel::c64 accSv  = accSc ? readCxSc(acc)  : keel::c64{};
            const keel::c64 aSv    = aSc   ? readCxSc(mulA) : keel::c64{};
            const keel::c64 bSv    = bSc   ? readCxSc(mulB) : keel::c64{};
            const keel::c64 *accCx = (!accSc && acc.type() == ValueType::COMPLEX) ? acc.data<keel::c64>()    : nullptr;
            const keel::f64 *accRe = (!accSc && !acc.isComplex())                 ? vm::doubleDataFast(acc) : nullptr;
            const keel::c64 *aCx   = (!aSc   && mulA.type() == ValueType::COMPLEX)? mulA.data<keel::c64>()   : nullptr;
            const keel::f64 *aRe   = (!aSc   && !mulA.isComplex())                ? vm::doubleDataFast(mulA): nullptr;
            const keel::c64 *bCx   = (!bSc   && mulB.type() == ValueType::COMPLEX)? mulB.data<keel::c64>()   : nullptr;
            const keel::f64 *bRe   = (!bSc   && !mulB.isComplex())                ? vm::doubleDataFast(mulB): nullptr;

            Value outVal = allocOrReuseLikeTyped(dst, *shape, ValueType::COMPLEX, mr);
            const bool anyImag = keel::vmath::fused_fma_mixed_cx<keel::c64>(
                accCx, accRe, accSv, aCx, aRe, aSv, bCx, bRe, bSv,
                isPlus, outVal.dataMut<keel::c64>(), n);
            if (!anyImag)
                outVal = coerce::narrowComplex(keel::move(outVal), mr);
            dst = keel::move(outVal);
            return true;
        }
    }

    return false;
}


// ============================================================
// Internal dispatch — Value directly, scalar fast paths
// ============================================================

void VM::rollbackLvalDetaches()
{
    while (!lvalDetaches_.empty()) {
        LvalDetach d = keel::move(lvalDetaches_.back());
        lvalDetaches_.pop_back();
        if (d.containerRegAbs < regStack_.size() && d.valRegAbs < regStack_.size()) {
            Value &cont = regStack_[d.containerRegAbs];
            Value &val = regStack_[d.valRegAbs];
            if (d.kind == LvalDetach::Kind::Field) {
                if (cont.isStruct() && !structs::isArray(cont))
                    structs::fieldMut(cont, d.fieldName) = keel::move(val);
            } else {
                if (cont.isCell() && d.cellLinearIdx < cont.numel())
                    cells::atMut(cont, d.cellLinearIdx) = keel::move(val);
            }
        }
    }
}


} // namespace numkit
