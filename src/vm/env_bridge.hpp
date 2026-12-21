// src/vm/env_bridge.hpp
// Tier 2 VM bridge: scope/workspace synchronization, globals/persistents,
// caller-frame inspection, and dynamic variable resolution.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/optional.h>
#include <keel/string.h>
#include "common/bytecode.hpp"
#include "vm/kernels.hpp"
#include "vm/vm_host.hpp"
#include <numkit/value/value.hpp>

namespace numkit {
struct CallFrame;
class Environment;
struct VmFiber;
struct VmImpl;
}

namespace numkit::vm_env {

// Scope & workspace sync (env_sync.cpp)
bool whoVisible(const VmHost &host, keel::StringRef name, const BytecodeChunk &chunk);
void exportChunkGlobalsAndPersistents(VmHost &host, Environment &globalsEnv,
                                      const BytecodeChunk &chunk, const Value *R,
                                      keel::u32 nregs, bool isTopLevel);
void importChunkGlobalsAndPersistents(VmHost &host, Environment &globalsEnv,
                                      const BytecodeChunk &chunk, Value *R,
                                      keel::u32 nregs, bool isTopLevel, bool seedMissing);
void exportFiberGlobals(VmHost &host, const VmFiber &fib);
void importFiberGlobals(VmHost &host, VmFiber &fib);
void rebuildLocalVarMap(keel::Array<keel::Pair<keel::String, Value>> &out,
                        const BytecodeChunk &chunk, const Value *R, keel::u32 nregs,
                        const keel::HashMap<keel::String, Value> *dynVars = nullptr);
void syncNestedScriptFrameToCaller(VmImpl &vm, const CallFrame &scriptFrame, CallFrame &caller);
void exportTopLevelVariables(VmImpl &vm);

vm_kernels::CallEnvRef makeCallEnvRef(VmImpl &vm) noexcept;
Environment *currentCallEnv(VmImpl &vm);
Environment *materializeFrameEnv(VmImpl &vm, CallFrame &f, const Value *frameRegs);
Environment *callerEnvAtDepth(VmImpl &vm, keel::i32 n);
void assignInCallerFrame(VmImpl &vm, keel::i32 n, keel::StringRef name, const Value &val);
void writeToFrameMatchingEnv(VmImpl &vm, Environment *env, keel::StringRef name,
                             const Value &val);
void syncFrameToEnv(VmImpl &vm, Environment *env);
void syncEnvRemovalsToFrame(VmImpl &vm, Environment *env);
void flushWorkspaceFrame(VmImpl &vm);
keel::HashMap<keel::String, Value> snapshotFrameVars(VmImpl &vm, Environment *frameEnv);
void applyFrameOverlay(VmImpl &vm, keel::usize depthFromTop,
                       const keel::HashMap<keel::String, Value> &overlay);

// Dynamic variable & workspace opcodes (workspace_ops.cpp)
keel::Optional<Value> lookupDynamicVar(const VmImpl &vm, const BytecodeChunk &chunk,
                                       const CallFrame &frame, const Value *R,
                                       keel::StringRef name, bool checkParentFunc);
const Value *findDynLocalVar(const VmImpl &vm, const BytecodeChunk &chunk,
                             const CallFrame &frame, const Value *R,
                             const keel::String &name);
void execWho(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk);
void execWhos(VmImpl &vm, const Instruction &I, Value *R, const BytecodeChunk &chunk);
void execClearDyn(VmImpl &vm, const Instruction &I, Value *R,
                  CallFrame &frame, const BytecodeChunk &chunk);
void execExistVar(VmImpl &vm, const Instruction &I, Value *R,
                  CallFrame &frame, const BytecodeChunk &chunk);
bool execAssertDef(VmImpl &vm, const Instruction &I, Value *&R,
                   CallFrame &frame, const Instruction *ip, const BytecodeChunk &chunk);

} // namespace numkit::vm_env
