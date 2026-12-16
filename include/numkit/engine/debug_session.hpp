// include/numkit/engine/debug_session.hpp
//
// DebugSession: owns compilation + VM state for pausable debug execution.
//
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/value/value.hpp>

namespace numkit {

class Engine;
class Environment;
struct BytecodeChunk;

enum class DebugAction : keel::u8 {
    Continue,
    StepOver,
    StepInto,
    StepOut,
    Stop
};

enum class ExecStatus : keel::u8 { Completed, Paused };

struct StackFrame
{
    keel::String file;
    keel::String functionName;
    keel::u16 line = 0;
    keel::u16 col = 0;

    const BytecodeChunk *chunk = nullptr;
    const Value *registers = nullptr;
    Environment *env = nullptr;

    struct VarEntry
    {
        keel::String name;
        const Value *value;
    };
    keel::Array<VarEntry> variables() const;

    StackFrame clone(keel::Allocator *alloc = nullptr) const
    {
        StackFrame cp;
        cp.file = file.clone(alloc);
        cp.functionName = functionName.clone(alloc);
        cp.line = line;
        cp.col = col;
        cp.chunk = chunk;
        cp.registers = registers;
        cp.env = env;
        return cp;
    }
};

class DebugSession
{
public:
    explicit DebugSession(Engine &engine);
    ~DebugSession();

    DebugSession(const DebugSession &) = delete;
    DebugSession &operator=(const DebugSession &) = delete;

    void setBreakpoints(keel::ArrayRef<keel::u16> lines);
    template <keel::usize N>
    void setBreakpoints(const keel::u16 (&lines)[N])
    {
        setBreakpoints(keel::ArrayRef<keel::u16>(lines, N));
    }

    ExecStatus start(keel::StringRef code);
    ExecStatus resume(DebugAction action);
    void stop();

    void setStopOnError(bool enabled);
    bool atErrorPause() const;
    keel::String errorPauseMessage() const;

    bool frameUp();
    bool frameDown();
    keel::usize selectedFrame() const;
    keel::usize frameCount() const;

    struct WatchResult
    {
        keel::String expr;
        keel::String result;
    };
    void addWatch(keel::StringRef expr);
    void removeWatch(keel::usize index);
    void clearWatches();
    const keel::Array<keel::String> &watchExpressions() const;
    keel::Array<WatchResult> evalWatches();

    struct Variable
    {
        keel::String name;
        const Value *value = nullptr;

        Variable clone(keel::Allocator *alloc = nullptr) const
        {
            return Variable{name.clone(alloc), value};
        }
    };

    struct Snapshot
    {
        keel::u16 line = 0;
        keel::u16 col = 0;
        keel::String functionName;
        keel::Array<Variable> variables;
        keel::Array<StackFrame> callStack;
        keel::Arc<keel::Array<Value>> ownedValues;
    };

    Snapshot snapshot() const;
    keel::String eval(keel::StringRef code);
    keel::String takeOutput();
    bool takeClearScreen() noexcept;

    const keel::String &errorMessage() const;
    keel::i32 errorLine() const;
    bool isActive() const;

private:
    struct Impl;
    Engine &engine_;
    keel::UniquePtr<Impl> impl_;
};

} // namespace numkit
