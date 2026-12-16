// src/debug/debugger.hpp
//
// Concrete DebugController implementing common::DebugHook, plus DebugObserver
// and read-only DebugContext.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/string.h>
#include "common/debug_hook.hpp"

namespace numkit {

struct DebugContext
{
    keel::u16 line = 0;
    keel::u16 col = 0;
    const keel::String *functionName = nullptr;
    const keel::String *sourceCode = nullptr;
    const keel::Array<DebugCallFrame> *callStack = nullptr;

    const DebugCallFrame *currentFrame() const
    {
        return (callStack && !callStack->empty()) ? &callStack->back() : nullptr;
    }

    const Value *getVariable(keel::StringRef name) const;
    keel::Array<keel::String> variableNames() const;
};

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

class DebugController final : public DebugHook
{
public:
    explicit DebugController(DebugObserver *observer, BreakpointManager *bpm)
        : observer_(observer)
        , bpm_(bpm)
    {}

    void reset(DebugAction initialAction = DebugAction::StepInto) override;
    bool checkLine(keel::u16 line, keel::u16 col, keel::i32 callDepth) override;

    void pushFrame(DebugCallFrame frame) override;
    void popFrame() override;

    keel::Array<DebugCallFrame> &callStack() noexcept override { return callStack_; }
    const keel::Array<DebugCallFrame> &callStack() const noexcept override { return callStack_; }
    DebugCallFrame *currentFrame() noexcept override { return callStack_.empty() ? nullptr : &callStack_.back(); }

    DebugContext makeContext(keel::u16 line, keel::u16 col) const;
    DebugContext makeContext() const;

    void setResumeAction(DebugAction action, keel::i32 callDepth) override;
    void setLastLine(keel::u16 line) noexcept override { lastLine_ = line; }

    bool isPaused() const noexcept override { return paused_; }
    void setPaused(bool paused) noexcept override { paused_ = paused; }
    void requestAction(DebugAction action) noexcept override
    {
        requestedAction_ = action;
        hasRequestedAction_ = true;
    }
    bool hasRequestedAction() const noexcept override { return hasRequestedAction_; }
    DebugAction takeRequestedAction() noexcept override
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

} // namespace numkit
