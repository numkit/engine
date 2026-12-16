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
    stepAction_ = initialAction;
    stepDepth_ = 0;
    lastLine_ = 0;
}

bool DebugController::checkLine(keel::u16 line, keel::u16 col, keel::i32 callDepth)
{
    if (line == 0 || line == lastLine_)
        return true;

    lastLine_ = line;

    if (auto *frame = currentFrame()) {
        frame->line = line;
        frame->col = col;
    }

    DebugContext ctx = makeContext(line, col);
    DebugAction action = DebugAction::Continue;

    if (bpm_ && bpm_->shouldBreak(line)) {
        action = observer_->onBreakpoint(ctx);
    } else {
        switch (stepAction_) {
        case DebugAction::StepInto:
            action = observer_->onLine(ctx);
            break;
        case DebugAction::StepOver:
            if (callDepth <= stepDepth_)
                action = observer_->onLine(ctx);
            break;
        case DebugAction::StepOut:
            if (callDepth < stepDepth_)
                action = observer_->onLine(ctx);
            break;
        case DebugAction::Continue:
        case DebugAction::Stop:
            break;
        }
    }

    applyAction(action, callDepth);
    return action != DebugAction::Stop;
}

void DebugController::pushFrame(DebugCallFrame frame)
{
    callStack_.push_back(keel::move(frame));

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
    lastLine_ = 0;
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
