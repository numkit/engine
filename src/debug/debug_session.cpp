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

#include "common/bytecode.hpp"
#include "compiler/compiler.hpp"
#include "debug/debug_workspace.hpp"
#include "debug/debugger.hpp"
#include "engine/engine_impl.hpp"
#include "common/environment.hpp"
#include "engine/eval_driver.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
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

class EngineDebugPathResolver final : public DebugPathResolver
{
public:
    explicit EngineDebugPathResolver(Engine &eng) noexcept : engine_(eng) {}

    keel::u64 resolutionEpoch() const noexcept override
    {
        auto &ei = engineImpl(engine_);
        keel::u64 h = ei.callCacheEpoch();
        const keel::String &cwd = ei.session->fsContext().cwd();
        h ^= keel::fnv1a64_chars(cwd.data(), cwd.size()) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
        if (const keel::String *sdir = ei.session->currentScriptDir(); sdir && !sdir->empty())
            h ^= keel::fnv1a64_chars(sdir->data(), sdir->size()) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
        return h == 0u ? 1u : h;
    }

    bool resolveBreakpointFile(keel::StringRef rawFile,
                               keel::String &outFsName,
                               keel::String &outCanonicalPath) const override
    {
        outFsName.clear();
        outCanonicalPath.clear();
        const keel::StringRef trimmed = rawFile.trim();
        if (trimmed.empty())
            return false;

        auto &ei = engineImpl(engine_);
        const bool hasPathSyntax = trimmed.find('/') != keel::kInvalidIndex
                                   || trimmed.find('\\') != keel::kInvalidIndex
                                   || trimmed.find(':') != keel::kInvalidIndex;
        if (hasPathSyntax) {
            try {
                auto rp = ei.session->resolvePath(trimmed);
                if (rp.fs) {
                    outFsName = rp.fs->name();
                    outCanonicalPath = rp.fs->canonicalPath(rp.path.as_ref());
                    return !outCanonicalPath.empty();
                }
            } catch (const keel::Exception &) {
                return false;
            }
            return false;
        }

        // Short name (e.g. `helper`, `helper.m`, `pkg.helper`): search current script dir, cwd, and mPath.
        keel::StringRef base = trimmed;
        if (base.size() >= 2u && base[base.size() - 2u] == '.'
            && (base.back() == 'm' || base.back() == 'M')) {
            base.remove_suffix(2u);
        }
        keel::String relFile;
        keel::StringRef tail = base;
        keel::usize dot = tail.find('.');
        while (dot != keel::kInvalidIndex) {
            relFile.push_back('+');
            relFile.append(tail.substr(0u, dot));
            relFile.push_back('/');
            tail = tail.substr(dot + 1u);
            dot = tail.find('.');
        }
        relFile.append(tail);
        relFile.append(".m");

        const keel::String *curDir = ei.session->currentScriptDir();
        keel::StringRef curDirRef = curDir ? curDir->as_ref() : keel::StringRef{};
        keel::String actualCwd = ei.session->fsContext().cwd().clone();
        if (actualCwd.empty()) {
            if (auto *nfs = ei.session->findVirtualFS("native"))
                actualCwd = nfs->cwd();
        }
        keel::Array<keel::StringRef> dirs;
        if (!curDirRef.empty())
            dirs.push_back(curDirRef);
        if (!actualCwd.empty() && actualCwd.as_ref() != curDirRef)
            dirs.push_back(actualCwd.as_ref());
        for (const auto &p : ei.mfiles->path())
            dirs.push_back(p.as_ref());

        for (keel::StringRef dir : dirs) {
            keel::String cand = keel::String::from(dir);
            if (!cand.empty() && cand.back() != '/' && cand.back() != '\\')
                cand.push_back('/');
            cand.append(relFile);
            try {
                auto rp = ei.session->resolvePath(cand);
                if (rp.fs && rp.fs->exists(rp.path.as_ref())) {
                    outFsName = rp.fs->name();
                    outCanonicalPath = rp.fs->canonicalPath(rp.path.as_ref());
                    return !outCanonicalPath.empty();
                }
            } catch (const keel::Exception &) {
                continue;
            }
        }
        return false;
    }

    bool sameResolvedFile(keel::StringRef fsName,
                          keel::StringRef pathA,
                          keel::StringRef pathB) const noexcept override
    {
        auto &ei = engineImpl(engine_);
        const keel::StringRef effFs = fsName.empty() ? keel::StringRef("native") : fsName;
        VirtualFS *vfs = ei.session->findVirtualFS(effFs);
        return vfs && vfs->sameFile(pathA, pathB);
    }

private:
    Engine &engine_;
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
    keel::i32 errorCol = 0;
    keel::String errorId;
    keel::String errorFile;
    keel::String errorContext;
    keel::Array<StackFrame> errorStack;
    bool cancelled = false;
    SessionObserver observer;
    EngineDebugPathResolver pathResolver;
    DebugController controller;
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
        , pathResolver(eng)
        , controller(&observer, &engineImpl(eng).session->breakpoints(), &pathResolver)
    {}

    void clearErrorState()
    {
        errorMsg.clear();
        errorLine = 0;
        errorCol = 0;
        errorId.clear();
        errorFile.clear();
        errorContext.clear();
        errorStack.clear();
    }

    void captureRuntimeError(const Error *mle, keel::StringRef whatMsg)
    {
        auto &eimpl = engineImpl(engine);
        errorMsg.assign(whatMsg);
        if (mle) {
            errorLine = mle->line();
            errorCol = mle->col();
            errorId.assign(mle->identifier().as_ref());
            errorContext.assign(mle->context().as_ref());
        } else {
            errorLine = 0;
            errorCol = 0;
            errorId.clear();
            errorContext.clear();
        }
        auto rawStack = eimpl.session->takeLastErrorStack();
        errorStack.clear();
        errorStack.reserve(rawStack.size());
        for (keel::usize i = 0u; i < rawStack.size(); ++i) {
            StackFrame sf;
            sf.file = rawStack[i].file.clone();
            sf.functionName = rawStack[i].name.clone();
            sf.line = (rawStack[i].line > 0 && rawStack[i].line <= 65535)
                          ? keel::as<keel::u16>(rawStack[i].line)
                          : 0;
            sf.col = (rawStack[i].col > 0 && rawStack[i].col <= 65535)
                         ? keel::as<keel::u16>(rawStack[i].col)
                         : 0;
            errorStack.push_back(keel::move(sf));
        }
        if (!errorStack.empty() && !errorStack[0u].file.empty()) {
            errorFile = errorStack[0u].file.clone();
        } else if (const keel::String *sf = eimpl.session->currentScriptFile(); sf && !sf->empty()) {
            errorFile = sf->clone();
        } else {
            errorFile.clear();
        }
    }

    void deactivate()
    {
        if (!active)
            return;
        active = false;
        auto &impl = engineImpl(engine);
        controller.setPaused(false);
        if (impl.session->debugHook() == &controller)
            impl.session->setDebugHook(nullptr);
        if (auto *vm = impl.vm.get()) {
            vm->abortPausedExecution();
            vm->setStopOnError(false);
        }
        impl.eval->endScript();
        engine.setOutputFunc(keel::move(savedOutputFunc));
        savedOutputFunc = nullptr;
        engine.setClearScreenFunc(keel::move(savedClearScreenFunc));
        savedClearScreenFunc = nullptr;
        ast.reset();
    }

    keel::String frameFocusLine() const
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

    keel::String formatDbStack() const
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

    ExecStatus skipFalseConditionalBreakpoints(ExecStatus status, bool running)
    {
        if (!running)
            return status;

        auto &eimpl = engineImpl(engine);
        while (status == ExecStatus::Paused) {
            if (controller.callStack().empty())
                break;
            keel::String cond = eimpl.session->breakpoints().conditionForId(
                controller.lastTriggeredBreakpointId());
            if (cond.empty())
                break;

            ws.bindVMFrame(*eimpl.vm, engine, 0);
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

            if (!ws.overlay().empty()) {
                eimpl.vm->applyFrameOverlay(0u, ws.overlay());
                ws.clearOverlay();
            }
            status = eimpl.eval->debugResume(DebugAction::Continue);
        }
        return status;
    }

    keel::String runInDebugScope(keel::StringRef code, bool applyChanges)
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
                engine.setOutputFunc([this](keel::StringRef s) { outputBuf.append(s); });
            if (prevEvalClear) {
                engine.setClearScreenFunc(keel::move(prevEvalClear));
            } else {
                engine.setClearScreenFunc([this]() {
                    outputBuf.clear();
                    clearScreenPending = true;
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
};

DebugSession::DebugSession(Engine &engine)
    : impl_(keel::make_unique<Impl>(engine))
{}

DebugSession::~DebugSession()
{
    stop();
}

void DebugSession::setBreakpoints(keel::ArrayRef<keel::u16> lines)
{
    auto &bpm = engineImpl(impl_->engine).session->breakpoints();
    bpm.clearAll();
    for (auto line : lines) {
        if (line > 0)
            bpm.addBreakpoint(line);
    }
}

void DebugSession::setFileBreakpoints(keel::ArrayRef<FileBreakpoint> bps)
{
    keel::Array<BreakpointManager::FileSpec> specs;
    specs.reserve(bps.size());
    for (const auto &bp : bps) {
        if (bp.line == 0)
            continue;
        specs.push_back(BreakpointManager::FileSpec{
            bp.file.as_ref(),
            bp.line,
            bp.condition.as_ref(),
        });
    }
    engineImpl(impl_->engine).session->breakpoints().replaceIdeBreakpoints(specs.as_ref());
}

bool DebugSession::hasActiveBreakpoints() const
{
    return engineImpl(impl_->engine).session->breakpoints().hasAnyEnabled();
}

bool DebugSession::hasFileBreakpoints() const
{
    return engineImpl(impl_->engine).session->breakpoints().hasAnyFileScopedEnabled();
}

bool DebugSession::wasCancelled() const
{
    return impl_->cancelled;
}

ExecStatus DebugSession::start(keel::StringRef code, bool forceStepFirstLine)
{
    return startSection(code, 1u, {}, forceStepFirstLine);
}

ExecStatus DebugSession::startSection(keel::StringRef code, keel::u32 firstLine,
                                      keel::StringRef fullFileContext,
                                      bool forceStepFirstLine)
{
    stop();

    auto &eimpl = engineImpl(impl_->engine);
    impl_->clearErrorState();
    eimpl.session->clearLastErrorStack();
    impl_->cancelled = false;
    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    impl_->ws.reset();

    impl_->savedOutputFunc = impl_->engine.swapOutputFunc(
        [this](keel::StringRef s) { impl_->outputBuf.append(s); });
    impl_->savedClearScreenFunc = impl_->engine.swapClearScreenFunc([this]() {
        impl_->outputBuf.clear();
        impl_->clearScreenPending = true;
    });
    eimpl.session->setDebugHook(&impl_->controller);
    impl_->active = true;

    const keel::u32 effFirstLine = keel::max<keel::u32>(1u, firstLine);

    try {
        if (!eimpl.vm)
            throw Error("debugger requires the VM backend", 0, 0, "", "", "numkit:debug:requiresVM");

        eimpl.mfiles->refreshStaleMFiles();
        eimpl.vm->flushWorkspaceFrame();

        impl_->ast = eimpl.eval->parseCode(code, keel::as<keel::i32>(effFirstLine));

        auto src = keel::make_arc<const keel::String>(keel::String::from(code));
        eimpl.eval->beginScript(impl_->ast.get(), src);
        eimpl.session->resetClearAllFlag();
        eimpl.vm->clearLastVarMap();

        if (!fullFileContext.empty()) {
            eimpl.eval->registerLocalFunctionsFromContext(fullFileContext);
        } else if (const keel::StringRef entry = primaryEntryPointOfAst(impl_->ast.get()); !entry.empty()) {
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

        eimpl.eval->rewriteVarHeadedCommands(impl_->ast.get());

        auto *compiler = eimpl.compiler.get();
        *impl_->chunk = compiler->compile(impl_->ast.get(), src);
        impl_->chunk->sourceBaseLine = effFirstLine;

        for (const auto &g : impl_->chunk->ownGlobalDecls) {
            eimpl.session->workspaceEnv().declareGlobal(g);
            if (!eimpl.session->globalsEnv().get(g))
                eimpl.session->globalsEnv().set(g, Value::Empty);
        }

        const bool stopErr = impl_->stopOnError || eimpl.session->stopOnError();
        eimpl.vm->setStopOnError(stopErr);

        const bool runToStop = stopErr || eimpl.session->breakpoints().hasAnyEnabled();
        const DebugAction initial = (!forceStepFirstLine && runToStop)
                                        ? DebugAction::Continue
                                        : DebugAction::StepInto;

        ExecStatus status = eimpl.vm->startExecution(*impl_->chunk, nullptr, 0, initial);
        status = impl_->skipFalseConditionalBreakpoints(status, initial == DebugAction::Continue);

        if (status == ExecStatus::Paused) {
            impl_->selectedDepth = 0;
            impl_->controller.setPaused(true);
            impl_->ws.bindVMFrame(*eimpl.vm, impl_->engine, impl_->selectedDepth);
        } else {
            eimpl.eval->syncVMToWorkspace();
            impl_->deactivate();
        }
        return status;
    } catch (const Error &e) {
        eimpl.eval->syncVMToWorkspace();
        if (e.identifier() == "numkit:interrupted" || impl_->engine.isCancelRequested()) {
            impl_->cancelled = true;
            impl_->clearErrorState();
        } else {
            impl_->captureRuntimeError(&e, e.what());
        }
        impl_->deactivate();
        return ExecStatus::Completed;
    } catch (const keel::Exception &e) {
        eimpl.eval->syncVMToWorkspace();
        if (impl_->engine.isCancelRequested()) {
            impl_->cancelled = true;
            impl_->clearErrorState();
        } else {
            impl_->captureRuntimeError(nullptr, e.what());
        }
        impl_->deactivate();
        return ExecStatus::Completed;
    }
}

ExecStatus DebugSession::resume(DebugAction action)
{
    if (!impl_->active)
        return ExecStatus::Completed;

    auto &eimpl = engineImpl(impl_->engine);
    impl_->clearErrorState();
    eimpl.session->clearLastErrorStack();
    impl_->cancelled = false;
    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    impl_->controller.setPaused(false);
    keel::discard(impl_->controller.takeRequestedAction());

    if (!impl_->ws.overlay().empty()) {
        eimpl.vm->applyFrameOverlay(impl_->selectedDepth, impl_->ws.overlay());
        impl_->ws.clearOverlay();
    }
    impl_->ws.unbindFrame();

    try {
        ExecStatus status = eimpl.eval->debugResume(action);
        status = impl_->skipFalseConditionalBreakpoints(status, action == DebugAction::Continue);

        if (status == ExecStatus::Paused) {
            impl_->selectedDepth = 0;
            impl_->controller.setPaused(true);
            impl_->ws.bindVMFrame(*eimpl.vm, impl_->engine, impl_->selectedDepth);
        } else {
            eimpl.eval->syncVMToWorkspace();
            impl_->deactivate();
        }
        return status;
    } catch (const Error &e) {
        eimpl.eval->syncVMToWorkspace();
        if (e.identifier() == "numkit:interrupted" || impl_->engine.isCancelRequested()) {
            impl_->cancelled = true;
            impl_->clearErrorState();
        } else {
            impl_->captureRuntimeError(&e, e.what());
        }
        impl_->deactivate();
        return ExecStatus::Completed;
    } catch (const keel::Exception &e) {
        eimpl.eval->syncVMToWorkspace();
        if (impl_->engine.isCancelRequested()) {
            impl_->cancelled = true;
            impl_->clearErrorState();
        } else {
            impl_->captureRuntimeError(nullptr, e.what());
        }
        impl_->deactivate();
        return ExecStatus::Completed;
    }
}

void DebugSession::stop()
{
    if (!impl_->active)
        return;

    auto &eimpl = engineImpl(impl_->engine);
    if (eimpl.vm) {
        if (!impl_->ws.overlay().empty()) {
            eimpl.vm->applyFrameOverlay(impl_->selectedDepth, impl_->ws.overlay());
            impl_->ws.clearOverlay();
        }
        eimpl.vm->abortPausedExecution();
    }
    eimpl.eval->syncVMToWorkspace();
    impl_->deactivate();
    impl_->clearScreenPending = false;
    impl_->ws.reset();
}

void DebugSession::setStopOnError(bool enabled)
{
    auto &eimpl = engineImpl(impl_->engine);
    impl_->stopOnError = enabled;
    eimpl.session->setStopOnError(enabled);
    if (eimpl.vm)
        eimpl.vm->setStopOnError(enabled);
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
