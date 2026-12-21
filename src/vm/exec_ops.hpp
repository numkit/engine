// src/vm/exec_ops.hpp
// Tier 3 VM opcode executors: frame-aware handlers with explicit FrameStep returns.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/string.h>
#include "common/bytecode.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>

namespace numkit {
struct CallCacheEntry;
struct CallFrame;
class DebugHook;
struct VmImpl;
}

namespace numkit::vm_exec {

enum class FrameStep : keel::u8 { Next, ReloadRegs, Jump, EnterFrame };

// Cold dispatch & loop/return helpers (dispatch_cold.cpp)
FrameStep execColdOpcode(VmImpl &vm, const Instruction &I, const Instruction *&ip,
                         Value *&R, CallFrame &frame, const BytecodeChunk &chunk,
                         keel::Array<CallCacheEntry> &resolvedFuncs);
bool execForInit(VmImpl &vm, const Instruction &I, Value *R);
bool execForInitRange(VmImpl &vm, const Instruction &I, Value *R,
                      const BytecodeChunk &chunk, const Instruction *ip,
                      DebugHook *dbgCtl);
void execRetMulti(VmImpl &vm, const Instruction &I, Value *R);
void execRetVarargout(VmImpl &vm, const Instruction &I, Value *R);
bool execCallTransposedTry(VmImpl &vm, const Instruction &I, Value *&R,
                           CallFrame &frame, keel::Array<CallCacheEntry> &resolvedFuncs);

// Index read ops (index_get_ops.cpp)
bool execRowGet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execColGet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execIndexGetSlow(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execIndexGet2DSlow(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execRowGetSlow(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execColGetSlow(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execIndexGetND(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);

// Index write ops (index_set_ops.cpp)
bool execIndexSet2D(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execRowSet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execColSet(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execIndexSet1DSlow(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execIndexSet2DSlow(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);
bool execIndexSet2DValues(VmImpl &vm, keel::u16 dstReg, const Value &ri, const Value &ci,
                          const Value &val, Value *R, CallFrame &frame, const Instruction *ip);
bool execIndexSetND(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);

// Cell ops (cell_ops.cpp)
bool execCellOp(VmImpl &vm, const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip);

// Overload & subsref/field ops (subs_field_ops.cpp)
bool tryBinaryOpFrame(VmImpl &vm, keel::u16 dst, OpCode op, keel::u16 lhsReg, keel::u16 rhsReg,
                      CallFrame &frame, const Instruction *ip);
bool tryUnaryOpFrame(VmImpl &vm, keel::u16 dst, OpCode op, keel::u16 operandReg,
                     CallFrame &frame, const Instruction *ip);
bool tryObjectSubsrefFrame(VmImpl &vm, keel::u16 dst, keel::u16 selfReg,
                           keel::ArrayRef<Value> idx, CallFrame &frame, const Instruction *ip);
bool tryObjectSubsrefFrameObj(VmImpl &vm, const Value &self, keel::u16 dst,
                              keel::ArrayRef<Value> idx, CallFrame &frame, const Instruction *ip);
bool tryObjectSubsasgnFrame(VmImpl &vm, keel::u16 objReg, keel::ArrayRef<Value> idxAndVal,
                            CallFrame &frame, const Instruction *ip);
bool tryObjectSubsStructFrame(VmImpl &vm, const Value &self, keel::u16 dstOrRootReg,
                              const Value &S, bool isAssign, const Value &rhsVal,
                              keel::u16 nout, CallFrame &frame, const Instruction *ip);
FrameStep execObjChainSubs(VmImpl &vm, const Instruction &I, Value *R,
                           CallFrame &frame, const Instruction *ip);
bool execFieldGet(VmImpl &vm, keel::u16 dstReg, keel::u16 objReg, keel::StringRef fname,
                  Value *R, CallFrame &frame, const Instruction *ip);
void execFieldGetOrCreate(VmImpl &vm, keel::u16 dstReg, keel::u16 objReg,
                          keel::StringRef fname, Value *R);
bool execFieldSet(VmImpl &vm, keel::u16 objReg, keel::u16 valReg, keel::StringRef fname,
                  Value *R, CallFrame &frame, const Instruction *ip);

// Struct elements, upvalues, super calls & throw (struct_oop_ops.cpp)
void execStructAndUpvalOp(VmImpl &vm, const Instruction &I, Value *R,
                          CallFrame &frame, const BytecodeChunk &chunk);
void execCallSuperCtor(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk);
void execCallSuperMethod(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk);
[[noreturn]] void execThrowOp(VmImpl &vm, const Instruction &I, const Value *R);

// Named & indirect/method calls (call_named.cpp, call_indirect.cpp)
bool execCallNamedSingleSpan(VmImpl &vm, keel::u16 dstReg, keel::i32 funcIdx,
                             keel::u16 nargoutVal, const Value *AB, keel::usize NF,
                             Value *&R, CallFrame &frame, const Instruction *ip,
                             keel::Array<CallCacheEntry> &resolvedFuncs);
bool execCallNamedZeroArg(VmImpl &vm, keel::u16 dstReg, keel::i32 funcIdx,
                          keel::u16 nargoutVal, Value *&R, CallFrame &frame,
                          const Instruction *ip);
bool execCallNamedMultiSpan(VmImpl &vm, keel::u16 outBase, keel::i32 funcIdx,
                            keel::u16 nout, const Value *AB, keel::usize NF,
                            Value *R, CallFrame &frame, const Instruction *ip,
                            keel::Array<CallCacheEntry> &resolvedFuncs, bool packCsl = false);
bool execCallIndirect(VmImpl &vm, const Instruction &I, Value *R,
                      CallFrame &frame, const Instruction *ip);
bool execCallIndirectTarget(VmImpl &vm, const Value &target, keel::u16 dstReg,
                            keel::u16 argBase, keel::u16 na, Value *R,
                            CallFrame &frame, const Instruction *ip, keel::u16 nout = 1);
bool execCallIndirectSpan(VmImpl &vm, const Value &target, keel::u16 dstReg,
                          const Value *AB, keel::usize na, Value *R,
                          CallFrame &frame, const Instruction *ip, keel::u16 nout = 1);
bool execCallIndirectMulti(VmImpl &vm, const Instruction &I, Value *R,
                           CallFrame &frame, const Instruction *ip);
bool execCallIndirectFlatten(VmImpl &vm, const Instruction &I, Value *R,
                             CallFrame &frame, const Instruction *ip);
bool dispatchFuncHandle(VmImpl &vm, const Value &fh, const Value *userArgs,
                        keel::usize na, keel::u16 outBase, keel::u16 nout,
                        bool isMulti, Value *R, CallFrame &frame, const Instruction *ip);
bool execCallMethod(VmImpl &vm, const Instruction &I, Value *R,
                    CallFrame &frame, const Instruction *ip);
bool execCallMethodMulti(VmImpl &vm, const Instruction &I, Value *R,
                         CallFrame &frame, const Instruction *ip);

// Error formatting & enrichment (error.cpp)
keel::String describeInstruction(const Instruction &instr, const BytecodeChunk &chunk);
void enrichError(VmImpl &vm, Error &mle, const Instruction *ip, const BytecodeChunk &chunk);
Error buildEnrichedError(VmImpl &vm, const keel::Exception &ex,
                         const Instruction *ip, const BytecodeChunk &chunk);
[[noreturn]] void enrichAndThrow(VmImpl &vm, const keel::Exception &ex,
                                 const Instruction *ip, const BytecodeChunk &chunk);

} // namespace numkit::vm_exec
