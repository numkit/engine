// src/debug/debug_session_inspect.cpp
// DebugSession frame navigation, watches, snapshots, scoped eval, output, and error inspection.
#include "debug/debug_session_internal.hpp"
#include <keel/exception.h>
#include <keel/format.h>
#include "common/environment.hpp"
#include "engine/engine_impl.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"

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
    auto &eimpl = engineImpl(engine);
    keel::Array<DebugCallFrame> savedCallStack = controller.callStack().clone();
    keel::u16 savedLine = controller.currentFrame() ? controller.currentFrame()->line : 0;
    auto savedVMState = eimpl.vm->savePausedState();

    auto &genv = engine.workspaceEnv();
    keel::HashMap<keel::String, Value> preEvalEnv;
    for (auto &n : genv.localNames()) {
        if (auto *v = genv.getLocal(n))
            preEvalEnv.put(keel::move(n), *v);
    }
    keel::HashSet<keel::String> preEvalGlobals = genv.globalNames().clone();
    keel::Array<Import> preEvalImports = genv.activeImports().clone();

    eimpl.session->setDebugHook(nullptr);

    keel::HashSet<keel::String> injectedNames;
    genv.clearAll();
    for (const auto &imp : preEvalImports)
        genv.pushImport(imp.clone());

    for (auto &name : ws.allNames()) {
        auto *val = ws.get(name);
        if (val) {
            genv.set(name, *val);
            injectedNames.insert(keel::move(name));
        }
    }

    keel::String evalOutput;
    auto prevEvalOut = engine.swapOutputFunc(
        [&evalOutput](keel::StringRef s) { evalOutput.append(s); });
    auto prevEvalClear = engine.swapClearScreenFunc(
        applyChanges
            ? Engine::ClearScreenFunc([this, &evalOutput]() {
                  evalOutput.clear();
                  clearScreenPending = true;
              })
            : Engine::ClearScreenFunc([]() {}));
    lastEvalValue = Value();
    keel::HashSet<keel::String> touchedNames;
    {
        Environment::WriteLogGuard writeGuard(genv, &touchedNames);
        try {
            lastEvalValue = engine.eval(code);
        } catch (const keel::Exception &e) {
            evalOutput = keel::format("Error: {}", e.what());
        }
    }

    engineImpl(engine).vm->restorePausedState(keel::move(savedVMState));

    auto doRestore = [&]() {
        genv.clearAll();
        for (auto [n, v] : preEvalEnv)
            genv.set(n, v);
        for (const auto &g : preEvalGlobals)
            genv.declareGlobal(g);
        for (const auto &imp : preEvalImports)
            genv.pushImport(imp.clone());
        engineImpl(engine).session->resetClearAllFlag();

        if (prevEvalOut)
            engine.setOutputFunc(keel::move(prevEvalOut));
        else
            engine.setOutputFunc([this](keel::StringRef s) {
                if (liveOutputFunc) {
                    liveOutputFunc(s);
                } else {
                    outputBuf.append(s);
                }
            });
        if (prevEvalClear) {
            engine.setClearScreenFunc(keel::move(prevEvalClear));
        } else {
            engine.setClearScreenFunc([this]() {
                outputBuf.clear();
                if (liveClearScreenFunc) {
                    liveClearScreenFunc();
                } else {
                    clearScreenPending = true;
                }
            });
        }
        eimpl.session->setDebugHook(&controller);
        controller.callStack() = savedCallStack.clone();
        controller.setLastLine(savedLine);
        controller.setPaused(true);
    };

    if (applyChanges) try {
        ws.bindVMFrame(*engineImpl(engine).vm, engine, selectedDepth);

        auto wsNames = genv.localNames();
        keel::HashSet<keel::String> nowNames;
        nowNames.reserve(wsNames.size());
        for (auto &wn : wsNames)
            nowNames.insert(keel::move(wn));

        auto isTransientPseudo = [](keel::StringRef n) {
            return n == "nargin" || n == "nargout";
        };

        for (const auto &name : injectedNames) {
            if (!nowNames.contains(name)) {
                ws.remove(name);
            } else if (touchedNames.contains(name) && !isTransientPseudo(name)) {
                const Value *vp = genv.getLocal(name);
                if (!vp || vp->isUnset() || vp->isDeleted())
                    ws.remove(name);
                else
                    ws.set(name, *vp);
            }
        }
        for (const auto &name : touchedNames) {
            if (injectedNames.contains(name) || isTransientPseudo(name))
                continue;
            if (const Value *vp = genv.getLocal(name); vp && !vp->isUnset() && !vp->isDeleted())
                ws.set(name, *vp);
        }

        if (auto *gs = genv.globalsEnv()) {
            for (const auto &g : genv.globalNames()) {
                if (preEvalGlobals.contains(g) || injectedNames.contains(g))
                    continue;
                if (auto *gv = gs->get(g)) {
                    if (!gv->isUnset() && !gv->isDeleted())
                        ws.set(g, *gv);
                }
            }
        }
    } catch (const keel::Exception &e) {
        doRestore();
        return keel::format("Error: applying console changes: {}", e.what());
    }

    doRestore();

    while (!evalOutput.empty()
           && (evalOutput.back() == '\n' || evalOutput.back() == ' '))
        evalOutput.pop_back();

    return evalOutput;
}

bool DebugSession::atErrorPause() const
{
    const auto &eimpl = engineImpl(impl_->engine);
    return impl_->active && eimpl.vm && eimpl.vm->atErrorPause();
}

keel::String DebugSession::errorPauseMessage() const
{
    const auto &eimpl = engineImpl(impl_->engine);
    return eimpl.vm ? eimpl.vm->errorPauseMessage().clone() : keel::String{};
}

bool DebugSession::frameUp()
{
    auto &eimpl = engineImpl(impl_->engine);
    if (!impl_->active || !eimpl.vm)
        return false;
    if (impl_->selectedDepth + 1 >= eimpl.vm->frameCount())
        return false;
    if (!impl_->ws.overlay().empty()) {
        eimpl.vm->applyFrameOverlay(impl_->selectedDepth, impl_->ws.overlay());
        impl_->ws.clearOverlay();
    }
    ++impl_->selectedDepth;
    impl_->ws.bindVMFrame(*eimpl.vm, impl_->engine, impl_->selectedDepth);
    return true;
}

bool DebugSession::frameDown()
{
    auto &eimpl = engineImpl(impl_->engine);
    if (!impl_->active || !eimpl.vm || impl_->selectedDepth == 0)
        return false;
    if (!impl_->ws.overlay().empty()) {
        eimpl.vm->applyFrameOverlay(impl_->selectedDepth, impl_->ws.overlay());
        impl_->ws.clearOverlay();
    }
    --impl_->selectedDepth;
    impl_->ws.bindVMFrame(*eimpl.vm, impl_->engine, impl_->selectedDepth);
    return true;
}

keel::usize DebugSession::selectedFrame() const
{
    return impl_->selectedDepth;
}

keel::usize DebugSession::frameCount() const
{
    const auto &eimpl = engineImpl(impl_->engine);
    return (impl_->active && eimpl.vm) ? eimpl.vm->frameCount() : 0;
}

void DebugSession::addWatch(keel::StringRef expr)
{
    impl_->watches.push_back(keel::String::from(expr));
}

void DebugSession::removeWatch(keel::usize index)
{
    if (index < impl_->watches.size())
        impl_->watches.remove_at(index);
}

void DebugSession::clearWatches()
{
    impl_->watches.clear();
}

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

const keel::String &DebugSession::errorMessage() const
{
    return impl_->errorMsg;
}

keel::i32 DebugSession::errorLine() const
{
    return impl_->errorLine;
}

keel::i32 DebugSession::errorCol() const
{
    return impl_->errorCol;
}

const keel::String &DebugSession::errorId() const
{
    return impl_->errorId;
}

const keel::String &DebugSession::errorFile() const
{
    return impl_->errorFile;
}

const keel::String &DebugSession::errorContext() const
{
    return impl_->errorContext;
}

const keel::Array<StackFrame> &DebugSession::errorStack() const
{
    return impl_->errorStack;
}

bool DebugSession::isActive() const
{
    return impl_->active;
}

} // namespace numkit
