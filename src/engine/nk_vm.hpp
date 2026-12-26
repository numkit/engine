// src/engine/nk_vm.hpp
// Pausable non-recursive .nk register bytecode VM with borrow pinning, LIFO defers,
// standard library bridges, .m interop, and DebugHook integration.
#pragma once

#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "common/nk_bytecode.hpp"
#include "common/nk_payloads.hpp"
#include "common/environment.hpp"
#include <numkit/engine/debug_session.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

struct NkCompiledProgram;
struct NkTaskRegistry;
struct EngineImpl;

struct NkRefCell
{
    enum class Kind : keel::u8 { DirectPtr, GlobalSlot, FieldPath, PinMatElem, PinListElem, PinDictElem, WriteBackTemp };
    Kind kind = Kind::DirectPtr;
    Value *directPtr = nullptr;
    Value *rootVarPtr = nullptr;
    bool directInRegStack = false;
    bool rootInRegStack = false;
    keel::usize directStackOffset = 0u;
    keel::usize rootStackOffset = 0u;
    keel::usize frameIdx = 0u;
    keel::u16 regIdx = 0u;
    NkModuleId modId = kNkInvalidId;
    keel::u32 globalSlot = 0u;
    keel::usize matLinearIdx = 0u;
    Value dictKey;
    keel::Array<NkFieldPathStep> steps;
    keel::Array<keel::u16> stepIdxVals;
    keel::Arc<NkStructStorage> pinnedStruct;
    keel::Arc<NkListStorage> pinnedList;
    keel::Arc<NkDictStorage> pinnedDict;
    keel::Arc<NkElemBuffer> pinnedElemBuf;
    keel::Arc<NkBoxCell> pinnedBox;
    DataBuffer *pinnedMatBuf = nullptr;
};

struct NkBorrowRecord
{
    keel::u32 depthId = 0u;
    keel::Arc<NkRefCell> cell;
    keel::u16 tempSlotReg = 0u;
    bool isWriteBack = false;
    bool isWriteBackStrMat = false;
};

struct NkDeferEntry
{
    keel::u32 handlerPc = 0u;
    keel::u16 scopeDepth = 0u;
    keel::u16 borrowDepth = 0u;
};

struct NkTryHandler
{
    keel::u32 catchPc = 0u;
    keel::u16 catchReg = 0u;
    keel::u16 scopeDepth = 0u;
    keel::u16 borrowDepth = 0u;
    keel::usize deferCount = 0u;
    bool isLocalToDefer = false;
    keel::usize deferDepth = 0u;
};

struct NkUnwindState
{
    enum class Mode : keel::u8 { None, Return, Jump, Exception };
    Mode mode = Mode::None;
    keel::u32 targetPc = 0u;
    keel::u32 targetScope = 0u;
    keel::u16 retBase = 0u;
    keel::u32 retCount = 0u;
    bool hasError = false;
    bool isCancelSignal = false;
    Value errorVal;
};

struct NkFrame
{
    const NkChunk *chunk = nullptr;
    keel::u32 pc = 0u;
    keel::usize regBase = 0u;
    keel::u32 retDstBase = 0u;
    keel::u32 retRequested = 0u;
    bool isTopLevel = false;
    keel::Array<keel::Arc<NkCaptureSlot>> activeCaptures;
    keel::Array<NkDeferEntry> defers;
    keel::Array<NkTryHandler> tries;
    keel::Array<NkBorrowRecord> borrows;
    NkUnwindState unwind;
    keel::Array<NkUnwindState> savedDeferUnwinds;
    bool inDefer = false;
};

struct NkModuleGlobals
{
    keel::Array<Value> slots;
    bool initialized = false;
};

struct EngineImpl;
struct NkTaskRegistry;

class NkVm
{
public:
    explicit NkVm(EngineImpl &eng) noexcept;
    ~NkVm();

    NkVm(const NkVm &) = delete;
    NkVm &operator=(const NkVm &) = delete;

    Value executeProgram(const NkCompiledProgram &prog, bool allowInternal = false);
    Value executeProgram(keel::Arc<const NkCompiledProgram> progArc, bool allowInternal = false);
    void cancelAndJoinBackgroundTasks() noexcept;
    void initAsWorkerFrom(const NkCompiledProgram &prog, keel::ArrayRef<NkModuleGlobals> parentGlobals,
                          keel::Atomic<bool> *cancelFlag, bool allowInternal = false);
    [[nodiscard]] bool isWorkerVm() const noexcept { return isWorkerVm_; }
    [[nodiscard]] keel::ArrayRef<NkModuleGlobals> moduleGlobalsRef() const noexcept { return modGlobals_.as_ref(); }
    [[nodiscard]] bool allowInternal() const noexcept { return allowInternal_; }
    ExecStatus startDebug(const NkCompiledProgram &prog, DebugAction initialAction);
    ExecStatus startDebug(keel::Arc<const NkCompiledProgram> progArc, DebugAction initialAction);
    ExecStatus resumeDebug(DebugAction action);
    void syncEntryGlobalsToWorkspace();
    void abortDebug();
    [[nodiscard]] bool isPaused() const noexcept { return paused_; }
    [[nodiscard]] bool isWaitingForMVm() const noexcept { return waitingForMVm_; }
    void completePausedMCall(const Value &val);
    [[nodiscard]] Value takeResult() { Value r = result_; result_ = Value(); return r; }

    struct PausedState;
    keel::UniquePtr<PausedState> savePausedState();
    void restorePausedState(keel::UniquePtr<PausedState> state);
    void registerTempCallbackName(keel::String name) { registeredCbNames_.push_back(keel::move(name)); }

    // Frame inspection for DebugSession / DebugWorkspace
    [[nodiscard]] keel::usize frameCount() const noexcept { return frames_.size(); }
    [[nodiscard]] const NkChunk *frameChunkAt(keel::usize depthFromTop) const noexcept;
    [[nodiscard]] keel::u32 framePcAt(keel::usize depthFromTop) const noexcept;
    [[nodiscard]] Value *frameRegPtr(keel::usize depthFromTop, keel::u16 reg) noexcept;
    [[nodiscard]] const NkCompiledProgram *activeProgram() const noexcept { return prog_; }
    [[nodiscard]] keel::Array<NkModuleGlobals> &moduleGlobals() noexcept { return modGlobals_; }

    // Callable invocation (used by callbacks / broadcast / toolboxes / .m bridge)
    keel::Array<Value> invokeChunkSync(const NkCompiledProgram &prog, keel::u32 chunkId,
                                       keel::ArrayRef<Value> args, keel::u32 nRequested,
                                       keel::ArrayRef<keel::Arc<NkCaptureSlot>> captures = {});
    keel::Array<Value> invokeValueSync(const Value &fnVal, keel::ArrayRef<Value> args,
                                       keel::u32 nRequested);

    // Runtime ops (nk_vm_ops.cpp, nk_vm_index.cpp)
    [[nodiscard]] Value evalBinaryOp(NkOp op, const Value &a, const Value &b, bool scalarEqOnly = false) const;
    [[nodiscard]] Value evalUnaryOp(NkOp op, const Value &a) const;
    [[nodiscard]] Value evalCastScalar(const Value &v, NkTypeId targetTy) const;
    [[nodiscard]] Value evalCoerceImplicit(const Value &v, NkTypeId targetTy) const;
    [[nodiscard]] Value evalBitcast(const Value &v, NkTypeId targetTy) const;
    [[nodiscard]] bool evalIsaCheck(const Value &v, NkTypeId targetTy) const;
    [[nodiscard]] Value evalMakeMatLit(const NkMatLitDesc &desc, const Value *regs) const;
    [[nodiscard]] Value evalEndLength(const Value &base, keel::u16 axis1) const;
    [[nodiscard]] Value evalIndexGet(const Value &base, keel::ArrayRef<Value> idxs,
                                     keel::ArrayRef<keel::u8> isColon, bool forceScalar, bool forceSlice) const;
    void evalIndexSet(Value &base, keel::ArrayRef<Value> idxs,
                      keel::ArrayRef<keel::u8> isColon, const Value &rhs) const;
    [[nodiscard]] Value evalGetField(const Value &base, keel::StringRef field) const;
    void evalSetField(Value &base, keel::StringRef field, const Value &val) const;

    // Prelude, core methods, std modules, .m interop (nk_vm_prelude.cpp, nk_vm_stdmods.cpp)
    keel::Array<Value> callBuiltin(keel::StringRef name, NkTypeId typeArg,
                                   keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                   keel::u32 nRequested);
    bool tryCallStaticBuiltin(keel::StringRef name, NkTypeId typeArg,
                              keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                              keel::u32 nRequested, keel::Array<Value> &out);
    keel::Array<Value> callStdMod(keel::StringRef modName, keel::StringRef fnName, NkTypeId typeArg,
                                  keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                  keel::u32 nRequested);
    Value evalJsonEncode(NkTypeId staticTy, keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames);
    Value evalJsonDecode(NkTypeId targetTy, keel::ArrayRef<Value> args);
    Value evalBinPack(NkTypeId staticTy, keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames);
    keel::Array<Value> evalBinUnpack(NkTypeId targetTy, keel::ArrayRef<Value> args,
                                     keel::ArrayRef<keel::String> argNames, keel::u32 nRequested);
    keel::Array<Value> callUiStdMod(keel::StringRef fnName, keel::ArrayRef<Value> args,
                                    keel::ArrayRef<keel::String> argNames, keel::u32 nRequested);
    keel::Array<Value> callUiCanvasMethod(Value &self, keel::StringRef method,
                                          keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames);
    keel::Array<Value> callMethod(Value &self, keel::StringRef method,
                                  keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                  keel::u32 nRequested, NkTypeId typeArg = kNkTypeInvalid);
    keel::Array<Value> callTaskMod(keel::StringRef fnName, NkTypeId typeArg,
                                   keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                   keel::u32 nRequested);
    keel::Array<Value> callTaskMethod(Value &self, keel::StringRef method,
                                      keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                      keel::u32 nRequested);
    keel::Array<Value> callFfiMod(keel::StringRef fnName, NkTypeId typeArg,
                                  keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                  keel::u32 nRequested);
    keel::Array<Value> callFfiMethod(Value &self, keel::StringRef method, NkTypeId typeArg,
                                     keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                     keel::u32 nRequested);
    keel::Array<Value> invokeFfiBoundFn(const Value &boundVal, keel::ArrayRef<Value> args,
                                        keel::u32 nRequested);
    keel::Array<Value> callMFile(NkModuleId mModId, keel::StringRef memName,
                                 keel::ArrayRef<Value> args, keel::ArrayRef<keel::String> argNames,
                                 keel::u32 nRequested);
    keel::Array<Value> callBroadcast(const Value &fnVal, keel::StringRef fnName,
                                     keel::u64 unpackedMask, keel::ArrayRef<Value> args,
                                     keel::u32 nRequested);
    [[nodiscard]] Value readBorrow(const Value &refVal);
    Value *unwrapRefTarget(Value &refVal) noexcept;
    void writeBorrow(Value &refVal, const Value &val);
    void commitBorrows(NkFrame &fr, keel::u32 targetDepth);
    void abortBorrows(NkFrame &fr, keel::u32 targetDepth);
    void pushBorrow(NkFrame &fr, const NkBorrowDesc &bd);
    [[nodiscard]] Value *resolveCellDirectPtr(NkRefCell &c) noexcept
    {
        return c.directInRegStack ? &regStack_[c.directStackOffset] : c.directPtr;
    }
    [[nodiscard]] Value *resolveCellRootPtr(NkRefCell &c) noexcept
    {
        return c.rootInRegStack ? &regStack_[c.rootStackOffset] : c.rootVarPtr;
    }
    void recordCellDirectPtr(NkRefCell &c, Value *ptr) noexcept
    {
        c.directPtr = ptr;
        if (ptr && !regStack_.empty() && ptr >= regStack_.data() && ptr < regStack_.data() + regStack_.size()) {
            c.directInRegStack = true;
            c.directStackOffset = keel::as<keel::usize>(ptr - regStack_.data());
        } else {
            c.directInRegStack = false;
            c.directStackOffset = 0u;
        }
    }
    void recordCellRootPtr(NkRefCell &c, Value *ptr) noexcept
    {
        c.rootVarPtr = ptr;
        if (ptr && !regStack_.empty() && ptr >= regStack_.data() && ptr < regStack_.data() + regStack_.size()) {
            c.rootInRegStack = true;
            c.rootStackOffset = keel::as<keel::usize>(ptr - regStack_.data());
        } else {
            c.rootInRegStack = false;
            c.rootStackOffset = 0u;
        }
    }
    void resetUiFrameCounters() noexcept;

private:
    void prepareProgram(const NkCompiledProgram &prog);
    void pushFrame(keel::u32 chunkId, keel::ArrayRef<Value> args, keel::u32 retDstBase,
                   keel::u32 retReq, bool isTopLevel,
                   keel::ArrayRef<keel::Arc<NkCaptureSlot>> captures = {});
    ExecStatus runLoop(bool allowPause, keel::usize stopDepth = 0u);
    void handleRuntimeException(const Value &errVal, bool isCancel);
    void beginDeferUnwind(NkFrame &fr, keel::u16 targetScope);
    keel::Array<CallStackFrame> captureCurrentStack(keel::i32 &outLine, keel::i32 &outCol) const;
    [[nodiscard]] Value *regPtr(const NkFrame &fr, keel::u16 r) noexcept { return &regStack_[fr.regBase + r]; }
    [[nodiscard]] keel::u8 effectiveRank(const Value &v) const noexcept;
    [[nodiscard]] Value marshalNkToM(const Value &v);
    [[nodiscard]] Value marshalMToNk(const Value &v, bool stampMatrix = false);
    keel::Array<Value> invokeEngineExternal(keel::StringRef name, keel::ArrayRef<Value> args,
                                            keel::u32 nRequested, bool stampOutputs = true);

    EngineImpl &eng_;
    const NkCompiledProgram *prog_ = nullptr;
    keel::Arc<const NkCompiledProgram> progArc_;
    keel::UniquePtr<NkTaskRegistry> taskReg_;
    keel::Array<NkModuleGlobals> modGlobals_;
    keel::Array<Value> regStack_;
    keel::Array<NkFrame> frames_;
    keel::Array<keel::u32> pendingInitOrder_;
    keel::usize pendingInitPos_ = 0u;
    bool paused_ = false;
    bool waitingForMVm_ = false;
    bool isWorkerVm_ = false;
    keel::Atomic<bool> *workerCancelFlag_ = nullptr;
    Environment workerEnv_;
    keel::usize pendingMReg_ = 0u;
    keel::u32 pendingMReq_ = 0u;
    bool allowInternal_ = false;
    Value result_;
    keel::Array<keel::String> registeredCbNames_;
    keel::HashMap<keel::u64, keel::u32> uiSiteCounters_;
};

[[nodiscard]] Value makeNkRefHandle(keel::Arc<NkRefCell> cell);
} // namespace numkit
