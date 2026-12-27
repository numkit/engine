// src/debug/debug_session_inspect.cpp
// Pure language-agnostic DebugSession frame navigation, watches, snapshots,
// scoped eval, output, and error inspection.
#include <keel/format.h>
#include "debug/debug_session_internal.hpp"
#include <numkit/engine/spi/engine_impl.hpp>
#include <numkit/engine/spi/session_context.hpp>

namespace numkit {

keel::String DebugSession::Impl::frameFocusLine() const
{
    if (controller.callStack().empty())
        return {};
    const auto &stack = controller.callStack();
    keel::usize depth = selectedDepth < stack.size() ? selectedDepth : stack.size() - 1;
    const auto &sf = stack[stack.size() - 1 - depth];
    keel::StringRef fn = sf.functionName.empty()
                             ? keel::StringRef("<script>")
                             : sf.functionName.as_ref();
    return keel::format("In {} (line {})", fn, sf.line);
}

keel::String DebugSession::Impl::formatDbStack() const
{
    const auto &stack = controller.callStack();
    keel::String out;
    for (keel::usize i = 0; i < stack.size(); ++i) {
        const auto &sf = stack[stack.size() - 1 - i];
        out.append((i == selectedDepth) ? "> " : "  ");
        keel::StringRef fn = sf.functionName.empty()
                                 ? keel::StringRef("<script>")
                                 : sf.functionName.as_ref();
        keel::format_into(out, "In {} (line {})\n", fn, sf.line);
    }
    if (!out.empty() && out.back() == '\n')
        out.pop_back();
    return out;
}

keel::String DebugSession::Impl::runInDebugScope(keel::StringRef code, bool applyChanges)
{
    if (!backend)
        return keel::String::from("Error: no active debug session");

    keel::Array<keel::String> visibleNames = ws.allNames();
    bool hasVal = false;
    Value evalVal;
    keel::String out = backend->evalInPausedScope(
        code,
        applyChanges,
        selectedDepth,
        visibleNames.as_ref(),
        [this](keel::StringRef name) -> const Value * { return ws.get(name); },
        [this](keel::StringRef name, const Value &v) { ws.set(name, v); },
        [this](keel::StringRef name) { ws.remove(name); },
        [this]() { ws.clearAll(); },
        evalVal,
        hasVal,
        controller);
    if (hasVal)
        lastEvalValue = keel::move(evalVal);
    return out;
}

bool DebugSession::atErrorPause() const
{
    return impl_->active && impl_->backend && impl_->backend->atErrorPause();
}

keel::String DebugSession::errorPauseMessage() const
{
    return (impl_->active && impl_->backend) ? impl_->backend->errorPauseMessage() : keel::String{};
}

bool DebugSession::frameUp()
{
    if (!impl_->active) return false;
    const keel::usize n = impl_->controller.callStack().size();
    if (n == 0u || impl_->selectedDepth + 1u >= n) return false;
    ++impl_->selectedDepth;
    impl_->bindCurrentFrame();
    return true;
}

bool DebugSession::frameDown()
{
    if (!impl_->active || impl_->selectedDepth == 0u) return false;
    --impl_->selectedDepth;
    impl_->bindCurrentFrame();
    return true;
}

keel::usize DebugSession::selectedFrame() const { return impl_->selectedDepth; }
keel::usize DebugSession::frameCount() const { return impl_->controller.callStack().size(); }

void DebugSession::addWatch(keel::StringRef expr)
{
    impl_->watches.push_back(keel::String::from(expr));
}

void DebugSession::removeWatch(keel::usize index)
{
    if (index < impl_->watches.size())
        impl_->watches.remove_at(index);
}

void DebugSession::clearWatches() { impl_->watches.clear(); }

const keel::Array<keel::String> &DebugSession::watchExpressions() const
{
    return impl_->watches;
}

keel::Array<DebugSession::WatchResult> DebugSession::evalWatches()
{
    keel::Array<WatchResult> out;
    out.reserve(impl_->watches.size());
    for (const auto &expr : impl_->watches) {
        out.push_back({expr.clone(),
                       impl_->active ? impl_->runInDebugScope(expr, /*applyChanges=*/false)
                                     : keel::String{}});
    }
    return out;
}

DebugSession::Snapshot DebugSession::snapshot() const
{
    Snapshot snap;
    const auto &stack = impl_->controller.callStack();
    if (stack.empty())
        return snap;

    keel::usize depth = impl_->selectedDepth;
    if (depth >= stack.size())
        depth = stack.size() - 1;
    const auto &frame = stack[stack.size() - 1 - depth];
    snap.line = frame.line;
    snap.col = frame.col;
    snap.functionName = frame.functionName.clone();

    auto names = impl_->ws.names();
    snap.ownedValues = keel::make_arc<keel::Array<Value>>();
    snap.ownedValues->reserve(names.size());
    for (auto &name : names) {
        if (auto *val = impl_->ws.get(name)) {
            snap.ownedValues->push_back(*val);
            snap.variables.push_back({keel::move(name), &snap.ownedValues->back()});
        }
    }

    snap.callStack.reserve(stack.size());
    for (const auto &df : stack)
        snap.callStack.push_back(df.toPublicFrame());
    return snap;
}

keel::String DebugSession::eval(keel::StringRef code)
{
    if (!impl_->active)
        return keel::String::from("Error: no active debug session");

    {
        keel::StringRef cmd = code.trim_left();
        while (!cmd.empty() && (cmd.back() == ' ' || cmd.back() == '\t'
                                || cmd.back() == '\r' || cmd.back() == '\n'
                                || cmd.back() == ';'))
            cmd.remove_suffix(1);
        if (cmd == "dbup")
            return frameUp() ? impl_->frameFocusLine()
                             : keel::String::from("Already at the top of the stack.");
        if (cmd == "dbdown")
            return frameDown() ? impl_->frameFocusLine()
                               : keel::String::from("Already at the bottom of the stack.");
        if (cmd == "dbstack")
            return impl_->formatDbStack();
    }

    return impl_->runInDebugScope(code, /*applyChanges=*/true);
}

keel::String DebugSession::takeOutput()
{
    keel::String out = keel::move(impl_->outputBuf);
    impl_->outputBuf.clear();
    return out;
}

bool DebugSession::takeClearScreen() noexcept
{
    const bool pending = impl_->clearScreenPending;
    impl_->clearScreenPending = false;
    return pending;
}

const keel::String &DebugSession::errorMessage() const { return impl_->errorMsg; }
keel::i32 DebugSession::errorLine() const { return impl_->errorLine; }
keel::i32 DebugSession::errorCol() const { return impl_->errorCol; }
const keel::String &DebugSession::errorId() const { return impl_->errorId; }
const keel::String &DebugSession::errorFile() const { return impl_->errorFile; }
const keel::String &DebugSession::errorContext() const { return impl_->errorContext; }
const keel::Array<StackFrame> &DebugSession::errorStack() const { return impl_->errorStack; }
bool DebugSession::isActive() const { return impl_->active; }

} // namespace numkit
