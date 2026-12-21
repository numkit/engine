// src/vm/vm.hpp
// Opaque VM facade — exposes execution, re-entrancy, and debugger inspection
// without leaking register, fiber, or opcode-dispatch internals.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/types.hpp>

namespace numkit {

struct BytecodeChunk;
class CodeRegistry;
class Engine;
class Environment;
struct VmContinuation;
struct VmImpl;

class VM
{
public:
    VM(Engine &engine, const CodeRegistry &codeReg);
    ~VM();
    VM(const VM &) = delete;
    VM &operator=(const VM &) = delete;

    Value execute(const BytecodeChunk &chunk, const Value *args = nullptr,
                  keel::usize nargs = 0);
    Value executeInScope(const BytecodeChunk &chunk, Environment *scope,
                         keel::HashMap<keel::String, Value> *callerDynVars);

    ExecStatus startExecution(const BytecodeChunk &chunk,
                              const Value *args = nullptr,
                              keel::usize nargs = 0,
                              DebugAction initialAction = DebugAction::StepInto);
    ExecStatus resumeExecution();
    void abortPausedExecution();
    bool isPaused() const;
    Value takeResult();
    bool lastChunkReturnedEarly() const noexcept;
    void requestCallerFrameReturn() noexcept;

    keel::Array<Value> callReentrant(const BytecodeChunk &chunk,
                                     keel::ArrayRef<Value> args,
                                     keel::usize nargout,
                                     keel::StringRef ownerClass = {},
                                     bool isCtor = false,
                                     const Value *ctorSeed = nullptr);

    bool pushCallbackFrame(const Value &handle, keel::ArrayRef<Value> args,
                           keel::usize nargout, keel::Arc<VmContinuation> cont);
    void writeRegAtOffset(keel::usize regOffset, Value val);

    struct PausedState;
    keel::UniquePtr<PausedState> savePausedState();
    void restorePausedState(keel::UniquePtr<PausedState> state);

    const keel::Array<keel::Pair<keel::String, Value>> &lastVarMap() const;
    void clearLastVarMap();
    void applyFrameOverlay(keel::usize depthFromTop,
                           const keel::HashMap<keel::String, Value> &overlay);

    struct FrameView
    {
        const BytecodeChunk *chunk = nullptr;
        Value *registers = nullptr;
        keel::HashMap<keel::String, Value> *dynVars = nullptr;
        bool wasReentrantEval = false;
    };
    FrameView currentFrameView();
    keel::usize frameCount() const;
    FrameView frameViewAt(keel::usize depthFromTop);

    keel::i32 callDepth() const;
    keel::Array<CallStackFrame> captureCallStack() const;

    keel::StringRef currentMethodClass() const;
    bool currentMethodIsCtor() const;
    keel::i64 currentFunctionNargin() const;
    keel::i64 currentFunctionNargout() const;
    keel::i32 currentFrameMaxInputArgs() const;

    Environment *callerEnvAtDepth(keel::i32 n);
    void assignInCallerFrame(keel::i32 n, keel::StringRef name, const Value &val);

    void setStopOnError(bool b);
    bool atErrorPause() const noexcept;
    const keel::String &errorPauseMessage() const noexcept;

    void writeToFrameMatchingEnv(Environment *env, keel::StringRef name,
                                 const Value &val);
    void syncFrameToEnv(Environment *env);
    void syncEnvRemovalsToFrame(Environment *env);
    bool hasActiveFrameNamed(keel::StringRef funcName) const;
    void flushWorkspaceFrame();

    keel::ArrayRef<keel::String> currentFrameCallerArgNames() const;
    keel::String currentBuiltinCallArgName(keel::usize argIndex1Based) const;
    keel::HashMap<keel::String, Value> snapshotFrameVars(Environment *frameEnv);

private:
    keel::UniquePtr<VmImpl> impl_;
};

} // namespace numkit
