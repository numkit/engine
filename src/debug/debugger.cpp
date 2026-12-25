// src/debug/debugger.cpp
//
// Concrete DebugController and DebugContext implementation.
#include <keel/core.h>
#include <keel/algo.h>
#include <keel/array.h>
#include "common/bytecode.hpp"
#include "debug/debugger.hpp"

namespace numkit {

const Value *DebugContext::getVariable(keel::StringRef name) const
{
    auto *frame = currentFrame();
    if (!frame)
        return nullptr;

    auto vars = frame->variables();
    for (const auto &v : vars)
        if (v.name == name)
            return v.value;
    return nullptr;
}

keel::Array<keel::String> DebugContext::variableNames() const
{
    keel::Array<keel::String> result;
    auto *frame = currentFrame();
    if (!frame)
        return result;

    for (auto &v : frame->variables())
        result.push_back(keel::move(v.name));

    keel::sort(result.begin(), result.end());
    return result;
}

void DebugController::reset(DebugAction initialAction)
{
    callStack_.clear();
    savedLineStack_.clear();
    stepAction_ = initialAction;
    stepDepth_ = 0;
    lastLine_ = 0;
    lastCallDepth_ = -1;
    lastChunk_ = nullptr;
    lastTriggeredBpId_ = 0;
    cachedBpChunk_ = nullptr;
    cachedBpFile_.clear();
    cachedBpRootFile_.clear();
    cachedBpIsRoot_ = false;
    cachedBpRev_ = 0u;
    cachedBpResolverEpoch_ = 0u;
    cachedChunkBps_.clear();
}

keel::i32 DebugController::matchingBreakpointId(const DebugCallFrame *frame, keel::u16 line,
                                                bool isRootFrame)
{
    if (!bpm_ || line == 0)
        return 0;

    const BytecodeChunk *chunk = frame ? frame->chunk : nullptr;
    const keel::StringRef frameFile = frame ? frame->file.as_ref() : keel::StringRef{};
    const keel::StringRef rootFile = callStack_.empty() ? keel::StringRef{} : callStack_.front().file.as_ref();
    const keel::u64 rev = bpm_->revision();
    const keel::u64 resolverEpoch = pathResolver_ ? pathResolver_->resolutionEpoch() : 0u;
    const keel::StringRef frameFs = (chunk && chunk->originKnown && !chunk->originFs.empty())
                                        ? chunk->originFs.as_ref()
                                        : keel::StringRef("native");

    if (cachedBpRev_ != rev || cachedBpResolverEpoch_ != resolverEpoch
        || cachedBpChunk_ != chunk || cachedBpIsRoot_ != isRootFrame
        || cachedBpFile_.as_ref() != frameFile || cachedBpRootFile_.as_ref() != rootFile) {
        cachedBpChunk_ = chunk;
        cachedBpFile_.assign(frameFile);
        cachedBpRootFile_.assign(rootFile);
        cachedBpIsRoot_ = isRootFrame;
        cachedBpRev_ = rev;
        cachedBpResolverEpoch_ = resolverEpoch;
        bpm_->resolveForChunk(chunk, frameFile, rootFile, isRootFrame,
                              cachedChunkBps_, frameFs, pathResolver_);
    }

    for (const auto &rl : cachedChunkBps_) {
        if (rl.execLine == line)
            return rl.bpId;
    }
    return 0;
}

bool DebugController::checkLine(keel::u16 line, keel::u16 col, keel::i32 callDepth)
{
    DebugCallFrame *frame = currentFrame();
    const BytecodeChunk *curChunk = frame ? frame->chunk : nullptr;
    const bool stepOutReached = (stepAction_ == DebugAction::StepOut && callDepth < stepDepth_);
    if (line == 0
        || (!stepOutReached && line == lastLine_ && callDepth == lastCallDepth_ && curChunk == lastChunk_))
        return true;

    lastLine_ = line;
    lastCallDepth_ = callDepth;
    lastChunk_ = curChunk;
    lastTriggeredBpId_ = 0;

    if (frame) {
        frame->line = line;
        frame->col = col;
    }

    DebugContext ctx = makeContext(line, col);
    DebugAction action = DebugAction::Continue;

    const bool isRootFrame = (callStack_.size() <= 1);
    const keel::i32 hitBpId = matchingBreakpointId(frame, line, isRootFrame);
    bool shouldPause = false;
    if (hitBpId > 0) {
        lastTriggeredBpId_ = hitBpId;
        action = observer_->onBreakpoint(ctx);
        shouldPause = true;
    } else {
        switch (stepAction_) {
        case DebugAction::StepInto:
            action = observer_->onLine(ctx);
            shouldPause = true;
            break;
        case DebugAction::StepOver:
            if (callDepth <= stepDepth_) {
                action = observer_->onLine(ctx);
                shouldPause = true;
            }
            break;
        case DebugAction::StepOut:
            if (callDepth < stepDepth_) {
                action = observer_->onLine(ctx);
                shouldPause = true;
            }
            break;
        case DebugAction::Continue:
        case DebugAction::Stop:
            break;
        }
    }

    if (!shouldPause)
        return true;

    applyAction(action, callDepth);
    return action != DebugAction::Stop;
}

void DebugController::pushFrame(DebugCallFrame frame)
{
    if (!callStack_.empty()) {
        savedLineStack_.push_back(SavedLineState{lastLine_, lastCallDepth_, lastChunk_});
    }
    callStack_.push_back(keel::move(frame));
    lastLine_ = 0;
    lastCallDepth_ = -1;
    lastChunk_ = nullptr;
    cachedBpRev_ = 0u;

    DebugContext ctx = makeContext();
    observer_->onFunctionEntry(ctx);
}

void DebugController::popFrame()
{
    if (callStack_.empty())
        return;

    DebugContext ctx = makeContext();
    observer_->onFunctionExit(ctx);

    callStack_.pop_back();
    if (!savedLineStack_.empty()) {
        const SavedLineState prev = savedLineStack_.back();
        savedLineStack_.pop_back();
        lastLine_ = prev.line;
        lastCallDepth_ = prev.callDepth;
        lastChunk_ = prev.chunk;
    } else {
        lastLine_ = 0;
        lastCallDepth_ = -1;
        lastChunk_ = nullptr;
    }
    cachedBpRev_ = 0u;
}

DebugContext DebugController::makeContext(keel::u16 line, keel::u16 col) const
{
    DebugContext ctx;
    ctx.line = line;
    ctx.col = col;
    ctx.callStack = &callStack_;
    if (!callStack_.empty()) {
        ctx.functionName = &callStack_.back().functionName;
        if (callStack_.back().chunk && callStack_.back().chunk->sourceCode)
            ctx.sourceCode = callStack_.back().chunk->sourceCode.get();
    }
    return ctx;
}

DebugContext DebugController::makeContext() const
{
    if (callStack_.empty())
        return makeContext(0, 0);
    const auto &frame = callStack_.back();
    return makeContext(frame.line, frame.col);
}

void DebugController::setResumeAction(DebugAction action, keel::i32 callDepth)
{
    applyAction(action, callDepth);
}

void DebugController::applyAction(DebugAction action, keel::i32 callDepth)
{
    switch (action) {
    case DebugAction::Continue:
        stepAction_ = DebugAction::Continue;
        break;
    case DebugAction::StepInto:
        stepAction_ = DebugAction::StepInto;
        break;
    case DebugAction::StepOver:
        stepAction_ = DebugAction::StepOver;
        stepDepth_ = callDepth;
        break;
    case DebugAction::StepOut:
        stepAction_ = DebugAction::StepOut;
        stepDepth_ = callDepth;
        break;
    case DebugAction::Stop:
        stepAction_ = DebugAction::Stop;
        break;
    }
}

} // namespace numkit
