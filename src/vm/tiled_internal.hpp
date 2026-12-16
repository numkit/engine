// src/vm/vm_tiled_internal.hpp
// Internal types, micro-op definitions, and static analysis interface shared
// between vm_tiled_analyze.cpp and vm_tiled_loop.cpp.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/math.h>
#include <keel/small_array.h>
#include "compiler/bytecode.hpp"
#include <numkit/value/value.hpp>
#include <numkit/value/vm_fast.hpp>

namespace numkit::tiled_detail {

inline constexpr keel::usize kMaxFrameRegs = 512;
inline constexpr keel::usize kMaxBodyOps   = 128;
inline constexpr keel::usize kMaxMats      = 12;
inline constexpr keel::usize kMaxVecSlots  = 48;
inline constexpr keel::usize kTileW        = 32;
inline constexpr keel::usize kBlkR         = 64;

enum class SliceMode : keel::u8
{
    None = 0,
    Row  = 1,
    Col  = 2,
};

enum class RegKind : keel::u8
{
    Untouched = 0,
    Scalar    = 1,
    Vec       = 2,
    Mat2D     = 3,
};

enum class MicroOp : keel::u8
{
    LoadConst,
    MoveS,
    MoveV,
    NegS,
    NegV,
    UPlusS,
    UPlusV,
    AddSS,
    SubSS,
    MulSS,
    DivSS,
    AddVV,
    SubVV,
    MulVV,
    DivVV,
    AddSV,
    SubSV,
    MulSV,
    DivSV,
    AddVS,
    SubVS,
    MulVS,
    DivVS,
    MacSSS,   // dst = acc + a * b (cFlags bit0 = isPlus)
    MacVVV,   // dst = acc +/- a * b
    MacVSV,   // dst = acc +/- s * v
    MacSVV,   // dst = s   +/- a * b
    MacSSV,   // dst = sAcc +/- sA * vB
    Builtin1S,
    Builtin1V,
    Builtin2SS,
    Builtin2VV,
    Builtin2SV,
    Builtin2VS,
    SliceGet, // a=dstVecSlot, b=matSlot, c=idxScalarSlot
    SliceSetV,// a=matSlot,    b=idxScalarSlot, c=srcVecSlot
    SliceSetS,// a=matSlot,    b=idxScalarSlot, c=srcScalarSlot
};

struct MicroInstr
{
    MicroOp op = MicroOp::LoadConst;
    keel::u8 flags = 0; // Mac*: 1 = plus, 0 = minus; Builtin*: FastBuiltinId
    keel::u16 a = 0;
    keel::u16 b = 0;
    keel::u16 c = 0;
    keel::u16 e = 0;
    keel::f64 imm = 0.0;
};

struct TiledLoopPlan
{
    SliceMode mode = SliceMode::None;
    keel::u16 vReg = 0;
    keel::usize indepLen = 0;
    keel::u16 matRegs[kMaxMats] = {};
    bool matRead[kMaxMats] = {};
    bool matWritten[kMaxMats] = {};
    keel::usize numMats = 0;
    keel::usize matSliceLim[kMaxMats] = {};
    keel::usize matRows[kMaxMats] = {};
    RegKind kind[kMaxFrameRegs] = {};
    bool writtenInBody[kMaxFrameRegs] = {};
    bool preloadVec[kMaxFrameRegs] = {};
    bool preloadScalar[kMaxFrameRegs] = {};
    keel::u16 vecSlotRegs[kMaxVecSlots] = {};
    keel::usize numVecSlots = 0;
    keel::f64 initScalars[kMaxFrameRegs] = {};
    keel::f64 finalScalars[kMaxFrameRegs] = {};
    keel::SmallArray<MicroInstr, 64> prog;
};

inline bool isArithScalarVal(const Value &v) noexcept
{
    return vm::isDoubleScalar(v) || vm::isLogicalScalar(v);
}

inline keel::f64 getArithScalarVal(const Value &v) noexcept
{
    return vm::fastScalarVal(v);
}

inline bool isSupportedBuiltin1(FastBuiltinId id) noexcept
{
    switch (id) {
    case FastBuiltinId::Abs:
    case FastBuiltinId::Floor:
    case FastBuiltinId::Ceil:
    case FastBuiltinId::Round:
    case FastBuiltinId::Fix:
    case FastBuiltinId::Exp:
    case FastBuiltinId::Sign:
        return true;
    default:
        return false;
    }
}

inline bool isSupportedBuiltin2(FastBuiltinId id) noexcept
{
    return id == FastBuiltinId::Max || id == FastBuiltinId::Min;
}

inline keel::f64 evalBuiltin1(FastBuiltinId id, keel::f64 v) noexcept
{
    switch (id) {
    case FastBuiltinId::Abs:   return keel::abs(v);
    case FastBuiltinId::Floor: return keel::floor(v);
    case FastBuiltinId::Ceil:  return keel::ceil(v);
    case FastBuiltinId::Round: return keel::round(v);
    case FastBuiltinId::Fix:   return keel::trunc(v);
    case FastBuiltinId::Exp:   return keel::exp(v);
    case FastBuiltinId::Sign:
        return keel::is_nan(v) ? keel::Limits<keel::f64>::quiet_nan()
             : (v > 0.0) ? 1.0
             : (v < 0.0) ? -1.0
                         : 0.0;
    default:
        return v;
    }
}

inline keel::f64 evalBuiltin2(FastBuiltinId id, keel::f64 a, keel::f64 b) noexcept
{
    return (id == FastBuiltinId::Max) ? keel::fmax(a, b) : keel::fmin(a, b);
}

bool analyzeTiledSliceLoop(const BytecodeChunk &chunk,
                           const Instruction *forInitIp,
                           const Instruction &forInitInstr,
                           keel::f64 start,
                           keel::f64 step,
                           keel::usize count,
                           const Value *R,
                           TiledLoopPlan &plan);

} // namespace numkit::tiled_detail
