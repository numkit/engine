// include/numkit/engine/debug_session.hpp
//
// DebugSession: owns compilation + VM state for pausable debug execution.
//
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/function.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/value/value.hpp>

namespace numkit {

class Engine;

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

    StackFrame clone(keel::Allocator *alloc = nullptr) const
    {
        StackFrame cp;
        cp.file = file.clone(alloc);
        cp.functionName = functionName.clone(alloc);
        cp.line = line;
        cp.col = col;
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

    struct FileBreakpoint
    {
        keel::String file;
        keel::u16 line = 0;
        keel::String condition;

        FileBreakpoint clone(keel::Allocator *alloc = nullptr) const
        {
            return FileBreakpoint{file.clone(alloc), line, condition.clone(alloc)};
        }
    };

    void setBreakpoints(keel::ArrayRef<keel::u16> lines);
    template <keel::usize N>
    void setBreakpoints(const keel::u16 (&lines)[N])
    {
        setBreakpoints(keel::ArrayRef<keel::u16>(lines, N));
    }
    void setFileBreakpoints(keel::ArrayRef<FileBreakpoint> bps);
    bool hasActiveBreakpoints() const;
    bool hasFileBreakpoints() const;
    bool wasCancelled() const;

    ExecStatus start(keel::StringRef code, bool forceStepFirstLine = false);
    ExecStatus startSection(keel::StringRef snippet, keel::u32 firstLine,
                            keel::StringRef fullFileContext = {},
                            bool forceStepFirstLine = false);
    ExecStatus startLanguage(keel::StringRef langId, keel::StringRef code,
                             keel::StringRef virtualPath = {},
                             bool forceStepFirstLine = false);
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
    /// Installs live output/clear-screen hooks invoked immediately during execution.
    /// @param onOutput Callback invoked for each emitted text chunk.
    /// @param onClearScreen Callback invoked on clear screen.
    void setLiveStreamHooks(keel::Function<void(keel::StringRef)> onOutput,
                            keel::Function<void()> onClearScreen);
    /// Clears any installed live output/clear-screen hooks, reverting to buffered output.
    void clearLiveStreamHooks() noexcept;
    keel::String takeOutput();
    bool takeClearScreen() noexcept;

    const keel::String &errorMessage() const;
    keel::i32 errorLine() const;
    keel::i32 errorCol() const;
    const keel::String &errorId() const;
    const keel::String &errorFile() const;
    const keel::String &errorContext() const;
    const keel::Array<StackFrame> &errorStack() const;
    bool isActive() const;

private:
    struct Impl;
    keel::UniquePtr<Impl> impl_;
};

} // namespace numkit
