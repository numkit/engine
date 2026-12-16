// src/common/debug_hook.hpp
//
// Narrow VM/session debugger SPI, call-frame descriptor, and breakpoint manager.
// Concrete DebugController + DebugObserver implementations live in src/debug/.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/hash_map.h>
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

class BreakpointManager
{
public:
    struct Breakpoint
    {
        keel::i32 id = 0;
        keel::u16 line = 0;
        bool enabled = true;
        keel::String condition;
    };

    keel::i32 addBreakpoint(keel::u16 line);
    keel::i32 addBreakpoint(keel::u16 line, keel::StringRef condition);
    void removeBreakpoint(keel::i32 id);
    void enableBreakpoint(keel::i32 id, bool enabled);
    void clearAll();
    bool shouldBreak(keel::u16 line) const;
    keel::String conditionForLine(keel::u16 line) const;
    const keel::Array<Breakpoint> &breakpoints() const { return breakpoints_; }

private:
    keel::Array<Breakpoint> breakpoints_;
    keel::i32 nextId_ = 1;
    mutable keel::HashMap<keel::u16, keel::usize> lineIndex_;
    mutable bool indexDirty_ = true;
    void rebuildIndex() const;
};

class DebugHook
{
public:
    virtual ~DebugHook() = default;

    virtual void reset(DebugAction initialAction = DebugAction::StepInto) = 0;
    virtual bool checkLine(keel::u16 line, keel::u16 col, keel::i32 callDepth) = 0;

    virtual void pushFrame(DebugCallFrame frame) = 0;
    virtual void popFrame() = 0;

    virtual keel::Array<DebugCallFrame> &callStack() noexcept = 0;
    virtual const keel::Array<DebugCallFrame> &callStack() const noexcept = 0;
    virtual DebugCallFrame *currentFrame() noexcept = 0;

    virtual void setResumeAction(DebugAction action, keel::i32 callDepth) = 0;
    virtual void setLastLine(keel::u16 line) noexcept = 0;

    virtual bool isPaused() const noexcept = 0;
    virtual void setPaused(bool paused) noexcept = 0;
    virtual void requestAction(DebugAction action) noexcept = 0;
    virtual bool hasRequestedAction() const noexcept = 0;
    virtual DebugAction takeRequestedAction() noexcept = 0;
};

class DebugStopException : public keel::Exception
{
public:
    DebugStopException()
        : keel::Exception("Execution stopped by debugger", keel::Error{keel::ErrorCode::Unknown, 0})
    {}
};

} // namespace numkit
