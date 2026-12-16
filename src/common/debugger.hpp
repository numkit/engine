// src/common/debugger.hpp
//
// Debugger infrastructure for the interpreter.
//
// Design principles:
//   - Zero overhead when no observer is attached
//   - Unified interface
//   - Read-only DebugContext (no mutation through debug API)
//   - No coupling to UI — observer is abstract
//   - No heap allocation for debug frames
//
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class Environment;
struct BytecodeChunk;

struct DebugCallFrame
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

    DebugCallFrame clone(keel::Allocator *alloc = nullptr) const
    {
        DebugCallFrame cp;
        cp.file = file.clone(alloc);
        cp.functionName = functionName.clone(alloc);
        cp.line = line;
        cp.col = col;
        cp.chunk = chunk;
        cp.registers = registers;
        cp.env = env;
        return cp;
    }

    StackFrame toPublicFrame(keel::Allocator *alloc = nullptr) const
    {
        StackFrame sf;
        sf.file = file.clone(alloc);
        sf.functionName = functionName.clone(alloc);
        sf.line = line;
        sf.col = col;
        return sf;
    }
};

// ============================================================
// DebugContext — read-only view of execution state
//
// Passed to observer callbacks. callStack back() = current frame.
// ============================================================
struct DebugContext
{
    keel::u16 line = 0;
    keel::u16 col = 0;
    const keel::String *functionName = nullptr;

    // Source code text for display (from BytecodeChunk).
    const keel::String *sourceCode = nullptr;

    // Call stack: front() = top-level, back() = current frame
    const keel::Array<DebugCallFrame> *callStack = nullptr;

    const DebugCallFrame *currentFrame() const
    {
        return (callStack && !callStack->empty()) ? &callStack->back() : nullptr;
    }

    const Value *getVariable(keel::StringRef name) const;
    keel::Array<keel::String> variableNames() const;
};

// ============================================================
// DebugObserver — abstract interface implemented by UI/CLI
// ============================================================
class DebugObserver
{
public:
    virtual ~DebugObserver() = default;
    virtual DebugAction onLine(const DebugContext &ctx) = 0;
    virtual DebugAction onBreakpoint(const DebugContext &ctx) = 0;
    virtual void onError(const DebugContext &ctx, keel::StringRef msg) = 0;
    virtual void onFunctionEntry(const DebugContext &ctx) = 0;
    virtual void onFunctionExit(const DebugContext &ctx) = 0;
};

// ============================================================
// BreakpointManager — tracks line breakpoints
// ============================================================
class BreakpointManager
{
public:
    struct Breakpoint
    {
        keel::i32 id = 0;
        keel::u16 line = 0;
        bool enabled = true;
        keel::String condition; // empty = unconditional; else a boolean expr
    };

    keel::i32 addBreakpoint(keel::u16 line);
    keel::i32 addBreakpoint(keel::u16 line, keel::StringRef condition);
    void removeBreakpoint(keel::i32 id);
    void enableBreakpoint(keel::i32 id, bool enabled);
    void clearAll();
    bool shouldBreak(keel::u16 line) const;
    // Condition text of the enabled breakpoint at `line` (empty if none or
    // unconditional). The manager only stores it; the debugger evaluates it.
    keel::String conditionForLine(keel::u16 line) const;
    const keel::Array<Breakpoint> &breakpoints() const { return breakpoints_; }

private:
    keel::Array<Breakpoint> breakpoints_;
    keel::i32 nextId_ = 1;
    mutable keel::HashMap<keel::u16, keel::usize> lineIndex_;
    mutable bool indexDirty_ = true;
    void rebuildIndex() const;
};

// ============================================================
// DebugController — shared step/breakpoint logic
//
// Owns the call stack and step state.
//
// Lifetime: observer and bpm must outlive the controller.
// Do not change debug observer during execution.
// ============================================================
class DebugController
{
public:
    explicit DebugController(DebugObserver *observer, BreakpointManager *bpm)
        : observer_(observer)
        , bpm_(bpm)
    {}

    // Reset for new execution.
    // Default StepInto: observer's onLine() fires on the first source line,
    // giving it a chance to choose the execution mode (Continue, StepOver, etc).
    // Pass Continue to skip the initial stop (breakpoints still work).
    void reset(DebugAction initialAction = DebugAction::StepInto);

    // Called by backend on source line change.
    // Returns false if Stop requested.
    bool checkLine(keel::u16 line, keel::u16 col, keel::i32 callDepth);

    // Call stack management
    void pushFrame(DebugCallFrame frame);
    void popFrame();

    // RAII guard: pushes frame on construction, pops on destruction (even on exception).
    // Movable (for keel::Optional), not copyable.
    class FrameGuard
    {
    public:
        FrameGuard(DebugController &ctl, DebugCallFrame frame)
            : ctl_(&ctl)
        {
            ctl_->pushFrame(keel::move(frame));
        }
        ~FrameGuard()
        {
            if (ctl_)
                ctl_->popFrame();
        }
        FrameGuard(FrameGuard &&o) noexcept
            : ctl_(o.ctl_)
        {
            o.ctl_ = nullptr;
        }
        FrameGuard &operator=(FrameGuard &&) = delete;
        FrameGuard(const FrameGuard &) = delete;
        FrameGuard &operator=(const FrameGuard &) = delete;

    private:
        DebugController *ctl_;
    };

    keel::Array<DebugCallFrame> &callStack() { return callStack_; }
    const keel::Array<DebugCallFrame> &callStack() const { return callStack_; }
    DebugCallFrame *currentFrame() { return callStack_.empty() ? nullptr : &callStack_.back(); }

    DebugContext makeContext(keel::u16 line, keel::u16 col) const;
    DebugContext makeContext() const;

    // Set action for resume after pause (called before re-entering dispatch loop)
    void setResumeAction(DebugAction action, keel::i32 callDepth);

    // Restore lastLine_ (used after debug eval to avoid re-triggering on the same line)
    void setLastLine(keel::u16 line) { lastLine_ = line; }

    bool isPaused() const noexcept { return paused_; }
    void setPaused(bool paused) noexcept { paused_ = paused; }
    void requestAction(DebugAction action) noexcept
    {
        requestedAction_ = action;
        hasRequestedAction_ = true;
    }
    bool hasRequestedAction() const noexcept { return hasRequestedAction_; }
    DebugAction takeRequestedAction() noexcept
    {
        hasRequestedAction_ = false;
        return requestedAction_;
    }

private:
    DebugObserver *observer_;
    BreakpointManager *bpm_;
    keel::Array<DebugCallFrame> callStack_;
    DebugAction stepAction_ = DebugAction::Continue;
    keel::i32 stepDepth_ = 0;
    keel::u16 lastLine_ = 0;
    bool paused_ = false;
    bool hasRequestedAction_ = false;
    DebugAction requestedAction_ = DebugAction::Continue;

    void applyAction(DebugAction action, keel::i32 callDepth);
};

struct DebugRuntimeState
{
    keel::Arc<DebugObserver> observer;
    BreakpointManager breakpoints;
    keel::UniquePtr<DebugController> controller;
    bool stopOnError = false;
};

// ============================================================
// DebugStopException
// ============================================================
class DebugStopException : public keel::Exception
{
public:
    DebugStopException()
        : keel::Exception("Execution stopped by debugger", keel::Error{keel::ErrorCode::Unknown, 0})
    {}
};

} // namespace numkit
