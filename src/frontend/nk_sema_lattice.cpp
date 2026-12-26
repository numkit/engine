#include "frontend/nk_resolver_internal.hpp"

#include <keel/format.h>
#include <keel/math.h>

namespace numkit {

NkConstVal nkCloneConstVal(const NkConstVal &src, keel::Allocator *alloc)
{
    NkConstVal c;
    c.kind = src.kind;
    c.isAdaptableInt = src.isAdaptableInt;
    c.isAdaptableFloat = src.isAdaptableFloat;
    c.isAdaptableComplex = src.isAdaptableComplex;
    c.boolVal = src.boolVal;
    c.i64Val = src.i64Val;
    c.u64Bits = src.u64Bits;
    c.f64Real = src.f64Real;
    c.f64Imag = src.f64Imag;
    c.strVal = src.strVal.clone(alloc);
    c.enumType = src.enumType;
    return c;
}

void nkCopyDims(keel::SmallArray<NkShapeDim, 4> &dst, keel::ArrayRef<NkShapeDim> src)
{
    dst.clear();
    for (const auto &d : src) dst.push_back(d);
}

bool nkIsTopLevelBorrowRootIdent(const NkExpr *e, keel::String &outName)
{
    const NkExpr *cur = e;
    while (cur && (cur->kind == NkExprKind::FieldAccess || cur->kind == NkExprKind::Index))
        cur = cur->lhs.get();
    if (cur && cur->kind == NkExprKind::Ident) {
        outName = cur->strVal.clone();
        return true;
    }
    return false;
}

namespace {
bool isFiniteF32(keel::f64 v) noexcept
{
    if (!keel::is_finite(v)) return false;
    const keel::f32 fv = keel::as<keel::f32>(v);
    return keel::is_finite(keel::as<keel::f64>(fv));
}
} // namespace

bool nkIntRangeOf(NkTypeId intTy, bool &isSigned, keel::i64 &sMin, keel::i64 &sMax,
                  keel::u64 &uMax) noexcept
{
    switch (intTy) {
    case kNkTypeI8:  isSigned = true;  sMin = -128; sMax = 127; uMax = 0ULL; return true;
    case kNkTypeI16: isSigned = true;  sMin = -32768; sMax = 32767; uMax = 0ULL; return true;
    case kNkTypeI32: isSigned = true;  sMin = -2147483647LL - 1LL; sMax = 2147483647LL; uMax = 0ULL; return true;
    case kNkTypeI64: isSigned = true;  sMin = (-9223372036854775807LL - 1LL); sMax = 9223372036854775807LL; uMax = 0ULL; return true;
    case kNkTypeU8:  isSigned = false; sMin = 0; sMax = 0; uMax = 255ULL; return true;
    case kNkTypeU16: isSigned = false; sMin = 0; sMax = 0; uMax = 65535ULL; return true;
    case kNkTypeU32: isSigned = false; sMin = 0; sMax = 0; uMax = 4294967295ULL; return true;
    case kNkTypeU64: isSigned = false; sMin = 0; sMax = 0; uMax = 0xFFFFFFFFFFFFFFFFULL; return true;
    default: return false;
    }
}

bool nkAdaptConstLiteral(const NkConstVal &cv, NkTypeId target, const NkTypePool &pool, keel::String &outErr)
{
    if (target == kNkTypeAny) return true;
    if (cv.isAdaptableInt && (cv.kind == NkConstKind::Int || cv.kind == NkConstKind::UInt)) {
        bool isSigned = false; keel::i64 sMin = 0, sMax = 0; keel::u64 uMax = 0ULL;
        if (nkIntRangeOf(target, isSigned, sMin, sMax, uMax)) {
            if (cv.kind == NkConstKind::Int) {
                if (isSigned) {
                    if (cv.i64Val < sMin || cv.i64Val > sMax) {
                        outErr = keel::format("Integer literal {} is out of range for '{}'", cv.i64Val, pool.format(target));
                        return false;
                    }
                    return true;
                }
                if (cv.i64Val < 0 || keel::as<keel::u64>(cv.i64Val) > uMax) {
                    outErr = keel::format("Integer literal {} is out of range for '{}'", cv.i64Val, pool.format(target));
                    return false;
                }
                return true;
            }
            if (isSigned) {
                if (cv.u64Bits > keel::as<keel::u64>(sMax)) {
                    outErr = keel::format("Integer literal {} is out of range for '{}'", cv.u64Bits, pool.format(target));
                    return false;
                }
                return true;
            }
            if (cv.u64Bits > uMax) {
                outErr = keel::format("Integer literal {} is out of range for '{}'", cv.u64Bits, pool.format(target));
                return false;
            }
            return true;
        }
        if (target == kNkTypeF64 || target == kNkTypeC64) {
            const keel::u64 mag = (cv.kind == NkConstKind::UInt) ? cv.u64Bits
                : (cv.i64Val < 0 ? (keel::as<keel::u64>(-(cv.i64Val + 1)) + 1ULL) : keel::as<keel::u64>(cv.i64Val));
            if (mag > kNkMaxExactF64Int) {
                outErr = keel::String::from("Integer literal exceeds exact IEEE-754 f64 range (2^53); use explicit mat<i64>(...) or i64(...)") ;
                return false;
            }
            return true;
        }
        if (target == kNkTypeF32 || target == kNkTypeC32) {
            const keel::u64 mag = (cv.kind == NkConstKind::UInt) ? cv.u64Bits
                : (cv.i64Val < 0 ? (keel::as<keel::u64>(-(cv.i64Val + 1)) + 1ULL) : keel::as<keel::u64>(cv.i64Val));
            if (mag > kNkMaxExactF32Int) {
                outErr = keel::String::from("Integer literal exceeds exact IEEE-754 f32 range (2^24)");
                return false;
            }
            return true;
        }
    }
    if (cv.isAdaptableFloat && cv.kind == NkConstKind::Float) {
        if (target == kNkTypeF32 || target == kNkTypeC32) {
            if (!isFiniteF32(cv.f64Real)) {
                outErr = keel::String::from("Float literal overflows IEEE-754 f32 range");
                return false;
            }
            return true;
        }
        if (target == kNkTypeF64 || target == kNkTypeC64) return true;
    }
    if (cv.isAdaptableComplex && cv.kind == NkConstKind::Complex) {
        if (target == kNkTypeC32) {
            if (!isFiniteF32(cv.f64Real) || !isFiniteF32(cv.f64Imag)) {
                outErr = keel::String::from("Complex literal overflows IEEE-754 c32 range");
                return false;
            }
            return true;
        }
        if (target == kNkTypeC64) return true;
    }
    return false;
}

bool nkCanImplicitlyConvert(const NkTypePool &pool, NkTypeId from, NkTypeId to,
                            const NkConstVal *fromConst)
{
    if (from == to) return true;
    if (from == kNkTypeInvalid || to == kNkTypeInvalid) return true;
    if (from == kNkTypeNever) return true;
    if (to == kNkTypeAny || from == kNkTypeAny) return true;
    const auto &ft = pool.get(from);
    const auto &tt = pool.get(to);
    if (ft.kind == NkSemTypeKind::TypeParam || tt.kind == NkSemTypeKind::TypeParam) return true;
    if (from == kNkTypeNone) return tt.kind == NkSemTypeKind::Opt;
    if (tt.kind == NkSemTypeKind::Opt) {
        return nkCanImplicitlyConvert(pool, from, tt.elemType, fromConst);
    }
    if (fromConst && (fromConst->isAdaptableInt || fromConst->isAdaptableFloat || fromConst->isAdaptableComplex)) {
        keel::String err;
        if (nkAdaptConstLiteral(*fromConst, to, pool, err)) return true;
    }
    // Strict invariance for box<T> and ref<T> (except fn -> ref<fn> and ref -> dynamic ref)
    if (tt.kind == NkSemTypeKind::Box) return from == to;
    if (tt.kind == NkSemTypeKind::Ref) {
        if (tt.isDynamicRef) return ft.kind == NkSemTypeKind::Ref;
        if (ft.kind == NkSemTypeKind::Ref) return ft.elemType == tt.elemType;
        if (ft.kind == NkSemTypeKind::Fn && pool.get(tt.elemType).kind == NkSemTypeKind::Fn)
            return nkCanImplicitlyConvert(pool, from, tt.elemType, nullptr);
        return false;
    }
    if (ft.kind == NkSemTypeKind::Ref) return false;
    // Safe scalar numeric widening (never distinct int <-> int, never mat<Int> -> mat<f64>)
    if (pool.isScalar(from) && pool.isScalar(to)) {
        if (from == kNkTypeF32 && (to == kNkTypeF64 || to == kNkTypeC64 || to == kNkTypeC32)) return true;
        if (from == kNkTypeF64 && to == kNkTypeC64) return true;
        if (from == kNkTypeC32 && to == kNkTypeC64) return true;
        if (pool.isInt(from) && (to == kNkTypeF64 || to == kNkTypeC64)) return true;
        if ((from == kNkTypeI8 || from == kNkTypeI16 || from == kNkTypeU8 || from == kNkTypeU16)
            && (to == kNkTypeF32 || to == kNkTypeC32))
            return true;
    }
    // Gradual shape compatibility for mat<T, ...>
    if (ft.kind == NkSemTypeKind::Mat && tt.kind == NkSemTypeKind::Mat) {
        const bool elIsParam = (pool.get(ft.elemType).kind == NkSemTypeKind::TypeParam
            || pool.get(tt.elemType).kind == NkSemTypeKind::TypeParam);
        if (!elIsParam && tt.elemType != kNkTypeAny && ft.elemType != kNkTypeAny && ft.elemType != tt.elemType)
            return false;
        if (tt.dims.empty() || ft.dims.empty()) return true;
        if (ft.dims.size() != tt.dims.size()) return false;
        for (keel::usize i = 0; i < ft.dims.size(); ++i) {
            if (ft.dims[i].kind == NkShapeDimKind::Fixed && tt.dims[i].kind == NkShapeDimKind::Fixed
                && ft.dims[i].fixedVal != tt.dims[i].fixedVal)
                return false;
        }
        return true;
    }
    // mat<T, 1, 1> unpacks to scalar T on scalar boundary
    if (ft.kind == NkSemTypeKind::Mat && pool.isScalar(to)) {
        const bool is1x1 = (ft.dims.size() == 2u
            && ft.dims[0].kind == NkShapeDimKind::Fixed && ft.dims[0].fixedVal == 1
            && ft.dims[1].kind == NkShapeDimKind::Fixed && ft.dims[1].fixedVal == 1);
        if (is1x1 && nkCanImplicitlyConvert(pool, ft.elemType, to, nullptr)) return true;
    }
    if (ft.kind == NkSemTypeKind::Fn && tt.kind == NkSemTypeKind::Fn) {
        if (tt.isDynamicFn || ft.isDynamicFn) return true;
        if (ft.fnParams.size() < tt.fnParams.size()) return false;
        for (keel::usize i = tt.fnParams.size(); i < ft.fnParams.size(); ++i) {
            if (!ft.fnParams[i].hasDefault) return false;
        }
        for (keel::usize i = 0; i < tt.fnParams.size(); ++i) {
            if (ft.fnParams[i].type != tt.fnParams[i].type
                && ft.fnParams[i].type != kNkTypeAny && tt.fnParams[i].type != kNkTypeAny)
                return false;
        }
        if (ft.returnTypes.size() != tt.returnTypes.size()) return false;
        for (keel::usize i = 0; i < ft.returnTypes.size(); ++i) {
            if (!nkCanImplicitlyConvert(pool, ft.returnTypes[i], tt.returnTypes[i], nullptr))
                return false;
        }
        return true;
    }
    if (ft.kind == NkSemTypeKind::Struct && tt.kind == NkSemTypeKind::Struct)
        return ft.defIdx == tt.defIdx;
    if (ft.kind == NkSemTypeKind::Enum && tt.kind == NkSemTypeKind::Enum)
        return ft.defIdx == tt.defIdx;
    if (ft.kind == NkSemTypeKind::ExtHandle && tt.kind == NkSemTypeKind::ExtHandle) {
        if (ft.handleTag.as_ref() == tt.handleTag.as_ref()) {
            if (ft.typeArgs.size() != tt.typeArgs.size()) return false;
            for (keel::usize i = 0u; i < ft.typeArgs.size(); ++i) {
                if (ft.typeArgs[i] != tt.typeArgs[i]
                    && ft.typeArgs[i] != kNkTypeAny && tt.typeArgs[i] != kNkTypeAny)
                    return false;
            }
            return true;
        }
        if ((ft.handleTag.as_ref() == "ffi.CPtr" && tt.handleTag.as_ref() == "ffi.Ptr")
            || (ft.handleTag.as_ref() == "ffi.Ptr" && tt.handleTag.as_ref() == "ffi.CPtr"))
            return true;
        return false;
    }
    if (ft.kind == NkSemTypeKind::ExtHandle && ft.handleTag.as_ref() == "ffi.Callback"
        && tt.kind == NkSemTypeKind::Fn && !ft.typeArgs.empty()) {
        return nkCanImplicitlyConvert(pool, ft.typeArgs[0], to, nullptr);
    }
    return false;
}

NkTypeId nkCommonNumericType(const NkTypePool &pool, NkTypeId a, NkTypeId b,
                             const NkConstVal *ca, const NkConstVal *cb)
{
    if (a == b) return a;
    if (a == kNkTypeAny || b == kNkTypeAny) return kNkTypeAny;
    if (pool.get(a).kind == NkSemTypeKind::TypeParam) return a;
    if (pool.get(b).kind == NkSemTypeKind::TypeParam) return b;
    if (!pool.isNumeric(a) || !pool.isNumeric(b)) return kNkTypeInvalid;
    // Adaptable literal yields to typed peer
    keel::String err;
    if (ca && (ca->isAdaptableInt || ca->isAdaptableFloat || ca->isAdaptableComplex)
        && !(cb && (cb->isAdaptableInt || cb->isAdaptableFloat || cb->isAdaptableComplex))) {
        if (nkAdaptConstLiteral(*ca, b, pool, err)) return b;
    }
    if (cb && (cb->isAdaptableInt || cb->isAdaptableFloat || cb->isAdaptableComplex)
        && !(ca && (ca->isAdaptableInt || ca->isAdaptableFloat || ca->isAdaptableComplex))) {
        if (nkAdaptConstLiteral(*cb, a, pool, err)) return a;
    }
    if (pool.isInt(a) && pool.isInt(b)) return kNkTypeInvalid; // distinct ints forbidden
    if (a == kNkTypeC64 || b == kNkTypeC64) return kNkTypeC64;
    if (a == kNkTypeC32 || b == kNkTypeC32) {
        return (a == kNkTypeF64 || b == kNkTypeF64) ? kNkTypeC64 : kNkTypeC32;
    }
    if (a == kNkTypeF64 || b == kNkTypeF64) return kNkTypeF64;
    if (a == kNkTypeF32 || b == kNkTypeF32) {
        const NkTypeId other = (a == kNkTypeF32) ? b : a;
        if (other == kNkTypeI8 || other == kNkTypeI16 || other == kNkTypeU8 || other == kNkTypeU16)
            return kNkTypeF32;
        return kNkTypeF64;
    }
    return kNkTypeInvalid;
}

NkTypeId nkJoinTypes(NkTypePool &pool, NkTypeId a, NkTypeId b)
{
    if (a == kNkTypeNever) return b;
    if (b == kNkTypeNever) return a;
    if (a == b) return a;
    if (a == kNkTypeInvalid || b == kNkTypeInvalid) return kNkTypeInvalid;
    if (a == kNkTypeAny || b == kNkTypeAny) return kNkTypeAny;
    if (pool.get(a).kind == NkSemTypeKind::TypeParam || pool.get(b).kind == NkSemTypeKind::TypeParam)
        return pool.get(a).kind == NkSemTypeKind::TypeParam ? a : b;
    if (a == kNkTypeNone) return pool.get(b).kind == NkSemTypeKind::Opt ? b : pool.makeOpt(b);
    if (b == kNkTypeNone) return pool.get(a).kind == NkSemTypeKind::Opt ? a : pool.makeOpt(a);
    const auto &ta = pool.get(a);
    const auto &tb = pool.get(b);
    if (ta.kind == NkSemTypeKind::Opt || tb.kind == NkSemTypeKind::Opt) {
        const NkTypeId ia = (ta.kind == NkSemTypeKind::Opt) ? ta.elemType : a;
        const NkTypeId ib = (tb.kind == NkSemTypeKind::Opt) ? tb.elemType : b;
        const NkTypeId j = nkJoinTypes(pool, ia, ib);
        return (j == kNkTypeAny) ? kNkTypeAny : pool.makeOpt(j);
    }
    if (ta.kind == NkSemTypeKind::Mat && tb.kind == NkSemTypeKind::Mat) {
        if (ta.elemType == tb.elemType) {
            keel::SmallArray<NkShapeDim, 4> dims;
            if (nkJoinShapes(ta.dims.as_ref(), tb.dims.as_ref(), dims))
                return pool.makeMat(ta.elemType, dims.as_ref());
            return pool.makeMat(ta.elemType, {});
        }
        return kNkTypeAny;
    }
    const NkTypeId num = nkCommonNumericType(pool, a, b);
    if (num != kNkTypeInvalid) return num;
    return kNkTypeAny;
}

bool nkBroadcastDimsND(keel::ArrayRef<NkShapeDim> a, keel::ArrayRef<NkShapeDim> b,
                       keel::SmallArray<NkShapeDim, 4> &out, bool &outOuterWarn)
{
    out.clear();
    outOuterWarn = false;
    if (a.empty() || b.empty()) return true;
    const keel::usize n = keel::max(a.size(), b.size());
    for (keel::usize i = 0; i < n; ++i) {
        const NkShapeDim da = (i < a.size()) ? a[i] : NkShapeDim{NkShapeDimKind::Fixed, 1, 0u};
        const NkShapeDim db = (i < b.size()) ? b[i] : NkShapeDim{NkShapeDimKind::Fixed, 1, 0u};
        if (da.kind == NkShapeDimKind::Fixed && db.kind == NkShapeDimKind::Fixed) {
            if (da.fixedVal == db.fixedVal) out.push_back(da);
            else if (da.fixedVal == 1) out.push_back(db);
            else if (db.fixedVal == 1) out.push_back(da);
            else if ((da.fixedVal == 0 && db.fixedVal <= 1) || (db.fixedVal == 0 && da.fixedVal <= 1))
                out.push_back({NkShapeDimKind::Fixed, 0, 0u});
            else return false;
        } else {
            out.push_back({NkShapeDimKind::Dynamic, -1, 0u});
        }
    }
    if (a.size() == 2u && b.size() == 2u
        && a[0].kind == NkShapeDimKind::Fixed && a[1].kind == NkShapeDimKind::Fixed
        && b[0].kind == NkShapeDimKind::Fixed && b[1].kind == NkShapeDimKind::Fixed) {
        const bool aRow = (a[0].fixedVal == 1 && a[1].fixedVal > 1);
        const bool aCol = (a[0].fixedVal > 1 && a[1].fixedVal == 1);
        const bool bRow = (b[0].fixedVal == 1 && b[1].fixedVal > 1);
        const bool bCol = (b[0].fixedVal > 1 && b[1].fixedVal == 1);
        if ((aRow && bCol) || (aCol && bRow)) outOuterWarn = true;
    }
    return true;
}

bool nkJoinShapes(keel::ArrayRef<NkShapeDim> a, keel::ArrayRef<NkShapeDim> b,
                  keel::SmallArray<NkShapeDim, 4> &out)
{
    out.clear();
    if (a.empty() || b.empty() || a.size() != b.size()) return false;
    for (keel::usize i = 0; i < a.size(); ++i) {
        if (a[i] == b[i]) out.push_back(a[i]);
        else out.push_back({NkShapeDimKind::Dynamic, -1, 0u});
    }
    return true;
}

bool nkIsMat1D(const NkTypePool &pool, NkTypeId ty, bool &outDefinitelyND)
{
    outDefinitelyND = false;
    const auto &t = pool.get(ty);
    if (t.kind != NkSemTypeKind::Mat) return false;
    if (t.dims.empty()) return true; // dynamic: check at runtime
    if (t.dims.size() > 2u) { outDefinitelyND = true; return false; }
    if (t.dims.size() == 2u
        && t.dims[0].kind == NkShapeDimKind::Fixed && t.dims[1].kind == NkShapeDimKind::Fixed) {
        if (t.dims[0].fixedVal > 1 && t.dims[1].fixedVal > 1) {
            outDefinitelyND = true;
            return false;
        }
    }
    return true;
}

bool nkIsPureBuiltinCall(keel::StringRef modName, keel::StringRef fnName) noexcept
{
    if (modName.empty()) {
        const auto *f = findNkPreludeFn(fnName);
        return f && f->isPure;
    }
    const auto *f = findNkStdModuleFn(modName, fnName);
    return f && f->isPure;
}

} // namespace numkit
