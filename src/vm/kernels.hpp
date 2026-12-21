// src/vm/kernels.hpp
// Tier 1 VM kernels: stateless value/register execution functions (no VmImpl or fiber access).
#pragma once

#include <keel/core.h>
#include <keel/ref.h>
#include "common/opcode.hpp"
#include "vm/vm_host.hpp"
#include <numkit/value/value.hpp>

namespace numkit {
class Environment;
struct ForState;
}

namespace numkit::vm_kernels {

struct CallEnvRef
{
    Environment *(*resolve)(void *) = nullptr;
    void *ctx = nullptr;
    Environment *get() const { return resolve ? resolve(ctx) : nullptr; }
};

// In-place & vector fused arithmetic (inplace_ops.cpp)
bool tryInPlaceBinaryOp(Value &dst, OpCode op, const Value &lhs, const Value &rhs,
                        keel::Allocator *mr);
bool tryVectorMulAddSub(Value &dst, bool isPlus, bool isElemwise,
                        const Value &acc, const Value &mulA, const Value &mulB,
                        keel::Allocator *mr);

// Scalar/slow arithmetic, builtin fast paths, & loop iteration (kernels_arith.cpp)
keel::StringRef binaryOpString(OpCode op) noexcept;
keel::StringRef unaryOpString(OpCode op) noexcept;
Value binarySlowPath(VmHost &host, CallEnvRef callEnv, OpCode op,
                     const Value &lhs, const Value &rhs);
Value unarySlowPath(VmHost &host, CallEnvRef callEnv, OpCode op,
                    const Value &operand);
void mulTransposed(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R);
void powScalar(VmHost &host, CallEnvRef callEnv, keel::u16 dst,
               keel::f64 base, keel::f64 exp, OpCode fallbackOp,
               keel::u16 lhsReg, keel::u16 rhsReg, Value *R);
void eqIdentical(VmHost &host, const Instruction &I, Value *R);
bool fuseEwise(VmHost &host, bool hasDebugger, const Instruction &I, Value *R);
void mulAddSubSlow(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R);
void colonOp(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R);
keel::f64 colonScalar(const Value &v, keel::Allocator *alloc);
Value evalColonRangeValue(VmHost &host, Environment *env,
                          const Value *ops, keel::usize nops);
void loadEnd(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R);
void indexDeleteOp(VmHost &host, const Instruction &I, Value *R);
void callBuiltin(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R);
void forSetVar(VmHost &host, Value &varReg, const ForState &fs);

// Concatenation & 2D binary-op slice assignment (cat_slice_ops.cpp)
void catOp(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R, const BytecodeChunk &chunk);
bool slice2DBinOpSet(VmHost &host, const Instruction &I, Value *R);

// Indirect indexing & display (indirect_index.cpp)
void indirectIndex(VmHost &host, CallEnvRef callEnv, const Instruction &I, Value *R);
void indirectIndexTarget(VmHost &host, CallEnvRef callEnv, const Value &mv,
                         keel::u16 dstReg, keel::u16 argBase, keel::u16 na, Value *R);
void indirectIndexSpan(VmHost &host, CallEnvRef callEnv, const Value &mv,
                       keel::u16 dstReg, const Value *AB, keel::usize na, Value *R);
void displayNamedValue(VmHost &host, const Value &val, keel::StringRef name);
void displayValue(VmHost &host, const Instruction &I, Value *R,
                  const BytecodeChunk &chunk);

// Tiled cache-blocked vector/matrix slice loop (tiled_loop.cpp)
bool tryTiledSliceLoop(VmHost &host, const BytecodeChunk &chunk,
                       const Instruction *forInitIp, const Instruction &forInitInstr,
                       keel::f64 start, keel::f64 step, keel::usize count, Value *R);

} // namespace numkit::vm_kernels
