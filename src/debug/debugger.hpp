// src/debug/debugger.hpp
//
// Concrete DebugController implementing common::DebugHook, plus DebugObserver
// and read-only DebugContext.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/string.h>
#include <numkit/engine/spi/debug_hook.hpp>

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
    explicit DebugController(DebugObserver *observer, BreakpointManager *bpm,
                             const DebugPathResolver *pathResolver = nullptr)
        : observer_(observer)
        , bpm_(bpm)
        , pathResolver_(pathResolver)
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
    keel::i32 lastTriggeredBreakpointId() const noexcept { return lastTriggeredBpId_; }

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
    struct SavedLineState
    {
        keel::u16 line = 0;
        keel::i32 callDepth = -1;
        const IDebugCodeUnit *chunk = nullptr;
    };

    DebugObserver *observer_;
    BreakpointManager *bpm_;
    const DebugPathResolver *pathResolver_ = nullptr;
    keel::Array<DebugCallFrame> callStack_;
    keel::Array<SavedLineState> savedLineStack_;
    DebugAction stepAction_ = DebugAction::Continue;
    keel::i32 stepDepth_ = 0;
    keel::u16 lastLine_ = 0;
    keel::i32 lastCallDepth_ = -1;
    const IDebugCodeUnit *lastChunk_ = nullptr;
    keel::i32 lastTriggeredBpId_ = 0;
    const IDebugCodeUnit *cachedBpChunk_ = nullptr;
    keel::String cachedBpFile_;
    keel::String cachedBpRootFile_;
    bool cachedBpIsRoot_ = false;
    keel::u64 cachedBpRev_ = 0u;
    keel::u64 cachedBpResolverEpoch_ = 0u;
    keel::Array<BreakpointManager::ResolvedLine> cachedChunkBps_;
    bool paused_ = false;
    bool hasRequestedAction_ = false;
    DebugAction requestedAction_ = DebugAction::Continue;

    void applyAction(DebugAction action, keel::i32 callDepth);
    keel::i32 matchingBreakpointId(const DebugCallFrame *frame, keel::u16 line, bool isRootFrame);
};

} // namespace numkit
