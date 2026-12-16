// src/debug/debug_session.cpp
//
// DebugSession: owns compilation + VM state for pausable debug execution.

#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/array.h>
#include <numkit/engine/debug_session.hpp>

#include "compiler/bytecode.hpp"
#include "compiler/compiler.hpp"
#include "debug/debug_workspace.hpp"
#include "debug/debugger.hpp"
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/lexer.hpp>
#include <numkit/engine/parser.hpp>

namespace numkit {

namespace {

class SessionObserver final : public DebugObserver
{
public:
    DebugAction onLine(const DebugContext &) override { return DebugAction::Stop; }
    DebugAction onBreakpoint(const DebugContext &) override { return DebugAction::Stop; }
    void onError(const DebugContext &, keel::StringRef) override {}
    void onFunctionEntry(const DebugContext &) override {}
    void onFunctionExit(const DebugContext &) override {}
};

} // namespace

struct DebugSession::Impl
{
    Engine &engine;
    bool active = false;
    keel::UniquePtr<BytecodeChunk> chunk;
    ASTNodePtr ast;
    keel::String errorMsg;
    keel::i32 errorLine = 0;
    keel::Arc<SessionObserver> observer;
    DebugWorkspace ws;
    keel::usize selectedDepth = 0;
    keel::Array<keel::String> watches;
    bool stopOnError = false;
    Value lastEvalValue;
    keel::String outputBuf;
    Engine::OutputFunc savedOutputFunc;
    bool clearScreenPending = false;
    Engine::ClearScreenFunc savedClearScreenFunc;

    explicit Impl(Engine &eng)
        : engine(eng)
        , chunk(keel::make_unique<BytecodeChunk>())
        , observer(keel::make_arc<SessionObserver>())
    {}

    void deactivate()
    {
        if (!active)
            return;
        active = false;
        if (auto *ctl = EngineAccess::debugController(engine))
            ctl->setPaused(false);
        EngineAccess::setDebugObserver(engine, nullptr);
        if (auto *vm = engineImpl(engine).vm.get()) {
            vm->abortPausedExecution();
            vm->setStopOnError(false);
        }
        engineImpl(engine).eval->endScript();
        engine.setOutputFunc(keel::move(savedOutputFunc));
        savedOutputFunc = nullptr;
        engine.setClearScreenFunc(keel::move(savedClearScreenFunc));
        savedClearScreenFunc = nullptr;
        ast.reset();
    }

    keel::String frameFocusLine() const
    {
        auto *ctl = EngineAccess::debugController(engine);
        if (!ctl || ctl->callStack().empty())
            return {};
        const auto &stack = ctl->callStack();
        keel::usize depth = selectedDepth < stack.size() ? selectedDepth : stack.size() - 1;
        const auto &sf = stack[stack.size() - 1 - depth];
        keel::StringRef fn = sf.functionName.empty()
                                 ? keel::StringRef("<script>")
                                 : sf.functionName.as_ref();
        return keel::format("In {} (line {})", fn, sf.line);
    }

    keel::String formatDbStack() const
    {
        auto *ctl = EngineAccess::debugController(engine);
        if (!ctl)
            return {};
        const auto &stack = ctl->callStack();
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

    ExecStatus skipFalseConditionalBreakpoints(ExecStatus status, bool running)
    {
        if (!running)
            return status;

        while (status == ExecStatus::Paused) {
            auto *ctl = EngineAccess::debugController(engine);
            if (!ctl || ctl->callStack().empty())
                break;
            keel::u16 line = ctl->currentFrame()->line;
            keel::String cond = EngineAccess::breakpoints(engine).conditionForLine(line);
            if (cond.empty())
                break;

            ws.bindVMFrame(*engineImpl(engine).vm, engine, 0);
            bool hold = true;
            try {
                runInDebugScope(cond, /*applyChanges=*/false);
                hold = lastEvalValue.toBool();
            } catch (...) {
                hold = true;
            }
            ws.unbindFrame();
            if (hold)
                break;

            engineImpl(engine).vm->setFrameDynVars(ws.overlay().empty() ? nullptr : &ws.overlay());
            status = EngineAccess::debugResume(engine, DebugAction::Continue);
        }
        return status;
    }

    keel::String runInDebugScope(keel::StringRef code, bool applyChanges)
    {
        auto *ctl = EngineAccess::debugController(engine);
        keel::Array<StackFrame> savedCallStack;
        keel::u16 savedLine = 0;
        if (ctl) {
            savedCallStack = ctl->callStack().clone();
            if (ctl->currentFrame())
                savedLine = ctl->currentFrame()->line;
        }
        auto savedVMState = engineImpl(engine).vm->savePausedState();

        auto &genv = engine.workspaceEnv();
        keel::HashMap<keel::String, Value> preEvalEnv;
        for (auto &n : genv.localNames()) {
            if (auto *v = genv.getLocal(n))
                preEvalEnv.put(keel::move(n), *v);
        }
        keel::HashSet<keel::String> preEvalGlobals = genv.globalNames().clone();
        keel::Array<Import> preEvalImports = genv.activeImports().clone();

        EngineAccess::setDebugObserver(engine, nullptr);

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
                engine.setOutputFunc([this](keel::StringRef s) { outputBuf.append(s); });
            if (prevEvalClear) {
                engine.setClearScreenFunc(keel::move(prevEvalClear));
            } else {
                engine.setClearScreenFunc([this]() {
                    outputBuf.clear();
                    clearScreenPending = true;
                });
            }
            EngineAccess::setDebugObserver(engine, observer);
            if (auto *c = EngineAccess::debugController(engine)) {
                c->callStack() = savedCallStack.clone();
                c->setLastLine(savedLine);
                c->setPaused(true);
            }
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
};

DebugSession::DebugSession(Engine &engine)
    : engine_(engine)
    , impl_(keel::make_unique<Impl>(engine))
{}

DebugSession::~DebugSession()
{
    stop();
}

void DebugSession::setBreakpoints(keel::ArrayRef<keel::u16> lines)
{
    auto &bpm = EngineAccess::breakpoints(engine_);
    bpm.clearAll();
    for (auto line : lines) {
        if (line > 0)
            bpm.addBreakpoint(line);
    }
}

ExecStatus DebugSession::start(keel::StringRef code)
{
    stop();

    impl_->errorMsg.clear();
    impl_->errorLine = 0;
    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    impl_->ws.reset();

    impl_->savedOutputFunc = engine_.swapOutputFunc(
        [this](keel::StringRef s) { impl_->outputBuf.append(s); });
    impl_->savedClearScreenFunc = engine_.swapClearScreenFunc([this]() {
        impl_->outputBuf.clear();
        impl_->clearScreenPending = true;
    });
    EngineAccess::setDebugObserver(engine_, impl_->observer);
    impl_->active = true;

    try {
        if (!engineImpl(engine_).vm)
            throw Error("debugger requires the VM backend", 0, 0, "", "", "numkit:debug:requiresVM");

        Lexer lexer(code);
        auto tokens = lexer.tokenize();
        Parser parser(keel::move(tokens));
        impl_->ast = parser.parse();

        if (const keel::StringRef entry = primaryEntryPointOfAst(impl_->ast.get()); !entry.empty()) {
            auto callStmt = makeNode(NodeType::EXPR_STMT, 0, 0);
            callStmt->suppressOutput = false;
            auto ident = makeNode(NodeType::IDENTIFIER, 0, 0);
            ident->strValue = keel::String::from(entry);
            callStmt->children.push_back(keel::move(ident));
            if (impl_->ast->type != NodeType::BLOCK) {
                auto blk = makeNode(NodeType::BLOCK, 0, 0);
                blk->children.push_back(keel::move(impl_->ast));
                impl_->ast = keel::move(blk);
            }
            impl_->ast->children.push_back(keel::move(callStmt));
        }

        auto src = keel::make_arc<const keel::String>(keel::String::from(code));
        engineImpl(engine_).eval->beginScript(impl_->ast.get(), src);
        engineImpl(engine_).vm->clearLastVarMap();

        auto *compiler = EngineAccess::compilerPtr(engine_);
        *impl_->chunk = compiler->compile(impl_->ast.get(), src);

        const bool stopErr = impl_->stopOnError || EngineAccess::stopOnError(engine_);
        engineImpl(engine_).vm->setStopOnError(stopErr);

        const bool runToStop = stopErr || !EngineAccess::breakpoints(engine_).breakpoints().empty();
        const DebugAction initial = runToStop ? DebugAction::Continue : DebugAction::StepInto;

        ExecStatus status = engineImpl(engine_).vm->startExecution(*impl_->chunk, nullptr, 0, initial);
        status = impl_->skipFalseConditionalBreakpoints(status, initial == DebugAction::Continue);

        if (status == ExecStatus::Paused) {
            impl_->selectedDepth = 0;
            if (auto *ctl = EngineAccess::debugController(engine_))
                ctl->setPaused(true);
            impl_->ws.bindVMFrame(*engineImpl(engine_).vm, engine_, impl_->selectedDepth);
        } else {
            engineImpl(engine_).eval->syncVMToWorkspace();
            impl_->deactivate();
        }
        return status;
    } catch (const Error &e) {
        engineImpl(engine_).eval->syncVMToWorkspace();
        impl_->errorMsg.assign(e.what());
        impl_->errorLine = e.line();
        impl_->deactivate();
        return ExecStatus::Completed;
    } catch (const keel::Exception &e) {
        engineImpl(engine_).eval->syncVMToWorkspace();
        impl_->errorMsg.assign(e.what());
        impl_->deactivate();
        return ExecStatus::Completed;
    }
}

ExecStatus DebugSession::resume(DebugAction action)
{
    if (!impl_->active)
        return ExecStatus::Completed;

    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    if (auto *ctl = EngineAccess::debugController(engine_)) {
        ctl->setPaused(false);
        keel::discard(ctl->takeRequestedAction());
    }

    engineImpl(engine_).vm->setFrameDynVars(impl_->ws.overlay().empty() ? nullptr : &impl_->ws.overlay());
    impl_->ws.unbindFrame();

    try {
        ExecStatus status = EngineAccess::debugResume(engine_, action);
        status = impl_->skipFalseConditionalBreakpoints(status, action == DebugAction::Continue);

        if (status == ExecStatus::Paused) {
            impl_->selectedDepth = 0;
            if (auto *ctl = EngineAccess::debugController(engine_))
                ctl->setPaused(true);
            impl_->ws.bindVMFrame(*engineImpl(engine_).vm, engine_, impl_->selectedDepth);
        } else {
            engineImpl(engine_).eval->syncVMToWorkspace();
            impl_->deactivate();
        }
        return status;
    } catch (const Error &e) {
        engineImpl(engine_).eval->syncVMToWorkspace();
        impl_->errorMsg.assign(e.what());
        impl_->errorLine = e.line();
        impl_->deactivate();
        return ExecStatus::Completed;
    } catch (const keel::Exception &e) {
        engineImpl(engine_).eval->syncVMToWorkspace();
        impl_->errorMsg.assign(e.what());
        impl_->deactivate();
        return ExecStatus::Completed;
    }
}

void DebugSession::stop()
{
    if (!impl_->active)
        return;

    EngineAccess::abortPausedExecution(engine_);
    engineImpl(engine_).eval->syncVMToWorkspace();
    impl_->deactivate();
    impl_->clearScreenPending = false;
    impl_->ws.reset();
}

void DebugSession::setStopOnError(bool enabled)
{
    impl_->stopOnError = enabled;
    EngineAccess::setStopOnError(engine_, enabled);
    if (engineImpl(engine_).vm)
        engineImpl(engine_).vm->setStopOnError(enabled);
}

bool DebugSession::atErrorPause() const
{
    return impl_->active && engineImpl(engine_).vm && engineImpl(engine_).vm->atErrorPause();
}

keel::String DebugSession::errorPauseMessage() const
{
    return engineImpl(engine_).vm ? engineImpl(engine_).vm->errorPauseMessage().clone() : keel::String{};
}

bool DebugSession::frameUp()
{
    if (!impl_->active || !engineImpl(engine_).vm)
        return false;
    if (impl_->selectedDepth + 1 >= engineImpl(engine_).vm->frameCount())
        return false;
    ++impl_->selectedDepth;
    impl_->ws.bindVMFrame(*engineImpl(engine_).vm, engine_, impl_->selectedDepth);
    return true;
}

bool DebugSession::frameDown()
{
    if (!impl_->active || impl_->selectedDepth == 0)
        return false;
    --impl_->selectedDepth;
    impl_->ws.bindVMFrame(*engineImpl(engine_).vm, engine_, impl_->selectedDepth);
    return true;
}

keel::usize DebugSession::selectedFrame() const
{
    return impl_->selectedDepth;
}

keel::usize DebugSession::frameCount() const
{
    return (impl_->active && engineImpl(engine_).vm) ? engineImpl(engine_).vm->frameCount() : 0;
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
    auto *ctl = EngineAccess::debugController(engine_);
    if (!ctl)
        return snap;

    const auto &stack = ctl->callStack();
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

    snap.callStack = stack.clone();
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

bool DebugSession::isActive() const
{
    return impl_->active;
}

} // namespace numkit
