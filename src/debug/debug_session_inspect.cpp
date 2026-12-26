// src/debug/debug_session_inspect.cpp
// DebugSession frame navigation, watches, snapshots, scoped eval, output, and error inspection.
#include "debug/debug_session_internal.hpp"
#include <keel/exception.h>
#include <keel/format.h>
#include "common/environment.hpp"
#include "compiler/nk_compile.hpp"
#include "engine/engine_impl.hpp"
#include "engine/func_registry.hpp"
#include "engine/nk_vm.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/nk_resolver.hpp>
#include <numkit/engine/nk_runtime.hpp>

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
    if (isNkSession && !(eimpl.vm && eimpl.vm->isPaused())) {
        keel::StringRef trimmed = code.trim();
        if (trimmed.empty()) return {};
        // Fast path: direct variable read
        if (const Value *direct = ws.get(trimmed)) {
            lastEvalValue = *direct;
            return nkFormatValue(*direct, true);
        }
        // Full .nk snippet evaluation with paused-state preservation
        auto savedState = eimpl.nkVm->savePausedState();
        keel::Array<DebugCallFrame> savedCallStack = controller.callStack().clone();
        keel::u16 savedLine = controller.currentFrame() ? controller.currentFrame()->line : 0;
        eimpl.session->setDebugHook(nullptr);
        keel::String evalOut;
        auto prevOut = engine.swapOutputFunc([&evalOut](keel::StringRef s) { evalOut.append(s); });

        // Capture live workspace variables by name (lossless Value pass-through for mat/struct/list/dict)
        const auto allNms = ws.allNames();
        auto capMap = keel::make_arc<keel::HashMap<keel::String, Value>>();
        for (const auto &nm : allNms) {
            if (const Value *vp = ws.get(nm)) capMap->put(nm.clone(), *vp);
        }
        const keel::String getName = keel::String::from("__nk_dbg_get__");
        eimpl.funcs->registerDynamicFunction(getName.as_ref(),
            [capMap](keel::ArrayRef<Value> cArgs, keel::usize nout, keel::MutArrayRef<Value> outs, CallContext &) {
                if (nout == 0u) return;
                if (!cArgs.empty()) {
                    if (const Value *vp = capMap->get(cArgs[0].toString().as_ref())) { outs[0] = *vp; return; }
                }
                outs[0] = Value::none();
            });
        struct DbgCleanup {
            EngineImpl &ei;
            keel::String g;
            ~DbgCleanup() noexcept { ei.funcs->state().externalFuncs.remove(g.as_ref()); }
        } cleanup{eimpl, getName.clone()};

        const keel::usize eqPos = trimmed.find('=');
        const bool isAssign = (eqPos != keel::npos)
            && (eqPos + 1u < trimmed.size() && trimmed[eqPos + 1u] != '=')
            && (eqPos == 0u || (trimmed[eqPos - 1u] != '=' && trimmed[eqPos - 1u] != '!' && trimmed[eqPos - 1u] != '<' && trimmed[eqPos - 1u] != '>'));
        keel::Array<keel::Pair<keel::String, Value>> updatedVars;
        Value evalAnsVal;
        bool hasAnsVal = false;
        try {
            NkVirtualSourceMap vfs;
            vfs.add("__nk_dbg_get__.m", "function y = __nk_dbg_get__(k)\nend\n");
            keel::String codeBuf;
            if (!allNms.empty()) {
                codeBuf.append("__nk_get = use(\"./__nk_dbg_get__\");\n");
                for (const auto &nm : allNms) {
                    if (nm == "__nk_get" || nm == "__nk_dbg_ans") continue;
                    keel::format_into(codeBuf, "{} = __nk_get(\"{}\");\n", nm, nm);
                }
            }
            if (isAssign) {
                codeBuf.append(trimmed);
                if (!trimmed.ends_with(";")) codeBuf.push_back(';');
                codeBuf.push_back('\n');
            } else {
                keel::StringRef exprNoSemi = trimmed;
                if (exprNoSemi.ends_with(";")) exprNoSemi.remove_suffix(1u);
                keel::format_into(codeBuf, "__nk_dbg_ans = {};\nprint(__nk_dbg_ans);\n", exprNoSemi);
            }
            NkResolveOptions ro;
            ro.allowInternalModuleAccess = true;
            ro.entryVirtualPath = keel::String::from("__nk_dbg_eval__.nk");
            ro.fs = &eimpl.session->fsContext();
            ro.virtualFiles = &vfs;
            NkResolvedProgram resolved = resolveNkSource(codeBuf.as_ref(), ro, eimpl.mr);
            if (resolved.hasErrors()) {
                for (const auto &d : resolved.diagnostics) {
                    if (d.severity == NkDiagSeverity::Error) {
                        evalOut = keel::format("Error: {}", d.message);
                        break;
                    }
                }
            } else {
                auto compiled = keel::make_arc<NkCompiledProgram>(compileNkProgram(keel::move(resolved), eimpl.mr));
                keel::discard(eimpl.nkVm->executeProgram(compiled, true));
                const auto &entryMod = compiled->modules[compiled->entryModuleId];
                const auto &gSlots = eimpl.nkVm->moduleGlobals()[compiled->entryModuleId].slots;
                if (!isAssign) {
                    if (const keel::u32 *ansSlot = entryMod.globalSlots.get("__nk_dbg_ans");
                        ansSlot && *ansSlot < gSlots.size()) {
                        evalAnsVal = gSlots[*ansSlot];
                        hasAnsVal = true;
                    }
                }
                if (applyChanges) {
                    for (const auto &[nm, slot] : entryMod.globalSlots) {
                        if (nm == "__nk_dbg_ans" || nm == "__nk_get" || slot >= gSlots.size()) continue;
                        updatedVars.push_back(keel::Pair<keel::String, Value>{nm.clone(), gSlots[slot]});
                    }
                }
            }
        } catch (const keel::Exception &e) {
            evalOut = keel::format("Error: {}", e.what());
        }

        if (prevOut) engine.setOutputFunc(keel::move(prevOut));
        eimpl.nkVm->restorePausedState(keel::move(savedState));
        eimpl.session->setDebugHook(&controller);
        controller.callStack() = savedCallStack.clone();
        controller.setLastLine(savedLine);
        controller.setPaused(true);
        ws.bindNkFrame(*eimpl.nkVm, engine, selectedDepth);
        if (hasAnsVal) lastEvalValue = evalAnsVal;
        for (const auto &uv : updatedVars) {
            ws.set(uv.first.as_ref(), uv.second);
            lastEvalValue = uv.second;
        }
        while (!evalOut.empty() && (evalOut.back() == '\n' || evalOut.back() == ' ')) evalOut.pop_back();
        return evalOut;
    }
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
    if (impl_->isNkSession) {
        if (!impl_->active || !eimpl.nkVm || impl_->selectedDepth + 1 >= eimpl.nkVm->frameCount()) return false;
        ++impl_->selectedDepth;
        impl_->ws.bindNkFrame(*eimpl.nkVm, impl_->engine, impl_->selectedDepth);
        return true;
    }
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
    if (impl_->isNkSession) {
        if (!impl_->active || !eimpl.nkVm || impl_->selectedDepth == 0) return false;
        --impl_->selectedDepth;
        impl_->ws.bindNkFrame(*eimpl.nkVm, impl_->engine, impl_->selectedDepth);
        return true;
    }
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
    if (impl_->isNkSession) return (impl_->active && eimpl.nkVm) ? eimpl.nkVm->frameCount() : 0;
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
