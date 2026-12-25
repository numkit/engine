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

#include "debug/debug_session_internal.hpp"
#include "compiler/compiler.hpp"
#include "compiler/nk_compile.hpp"
#include "engine/engine_impl.hpp"
#include "common/environment.hpp"
#include "engine/eval_driver.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/nk_vm.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>
#include <numkit/engine/nk_resolver.hpp>
#include <numkit/engine/nk_runtime.hpp>

namespace numkit {

namespace debug_detail {

keel::u64 EngineDebugPathResolver::resolutionEpoch() const noexcept
{
    auto &ei = engineImpl(engine_);
    keel::u64 h = ei.callCacheEpoch();
    const keel::String &cwd = ei.session->fsContext().cwd();
    h ^= keel::fnv1a64_chars(cwd.data(), cwd.size()) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
    if (const keel::String *sdir = ei.session->currentScriptDir(); sdir && !sdir->empty())
        h ^= keel::fnv1a64_chars(sdir->data(), sdir->size()) + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
    return h == 0u ? 1u : h;
}

bool EngineDebugPathResolver::resolveBreakpointFile(keel::StringRef rawFile,
                                                    keel::String &outFsName,
                                                    keel::String &outCanonicalPath) const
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

    // Short name (e.g. `helper`, `helper.m`, `helper.nk`, `pkg.helper`): search current script dir, cwd, and mPath.
    keel::StringRef base = trimmed;
    const bool wantsNk = isNkFilePath(trimmed);
    if (wantsNk) {
        base.remove_suffix(3u);
    } else if (base.size() >= 2u && base[base.size() - 2u] == '.'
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
    relFile.append(wantsNk ? ".nk" : ".m");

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

bool EngineDebugPathResolver::sameResolvedFile(keel::StringRef fsName,
                                               keel::StringRef pathA,
                                               keel::StringRef pathB) const noexcept
{
    auto &ei = engineImpl(engine_);
    const keel::StringRef effFs = fsName.empty() ? keel::StringRef("native") : fsName;
    VirtualFS *vfs = ei.session->findVirtualFS(effFs);
    return vfs && vfs->sameFile(pathA, pathB);
}

} // namespace debug_detail

DebugSession::Impl::Impl(Engine &eng)
    : engine(eng)
    , chunk(keel::make_unique<BytecodeChunk>())
    , pathResolver(eng)
    , controller(&observer, &engineImpl(eng).session->breakpoints(), &pathResolver)
{}

void DebugSession::Impl::clearErrorState()
{
    errorMsg.clear();
    errorLine = 0;
    errorCol = 0;
    errorId.clear();
    errorFile.clear();
    errorContext.clear();
    errorStack.clear();
}

void DebugSession::Impl::captureRuntimeError(const Error *mle, keel::StringRef whatMsg)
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

void DebugSession::Impl::deactivate()
{
    if (!active)
        return;
    active = false;
    auto &impl = engineImpl(engine);
    controller.setPaused(false);
    if (impl.session->debugHook() == &controller)
        impl.session->setDebugHook(nullptr);
    if (isNkSession) {
        if (impl.nkVm) impl.nkVm->abortDebug();
        nkProg.reset();
        isNkSession = false;
    } else {
        if (auto *vm = impl.vm.get()) {
            vm->abortPausedExecution();
            vm->setStopOnError(false);
        }
        impl.eval->endScript();
    }
    engine.setOutputFunc(keel::move(savedOutputFunc));
    savedOutputFunc = nullptr;
    engine.setClearScreenFunc(keel::move(savedClearScreenFunc));
    savedClearScreenFunc = nullptr;
    ast.reset();
}

ExecStatus DebugSession::Impl::skipFalseConditionalBreakpoints(ExecStatus status, bool running)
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
    if (const keel::String *sf = engineImpl(impl_->engine).session->currentScriptFile();
        sf && isNkFilePath(sf->as_ref())) {
        return startNk(code, sf->as_ref(), forceStepFirstLine);
    }
    stop();

    auto &eimpl = engineImpl(impl_->engine);
    impl_->clearErrorState();
    eimpl.session->clearLastErrorStack();
    impl_->cancelled = false;
    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    impl_->ws.reset();

    impl_->savedOutputFunc = impl_->engine.swapOutputFunc([this](keel::StringRef s) {
        if (impl_->liveOutputFunc) {
            impl_->liveOutputFunc(s);
        } else {
            impl_->outputBuf.append(s);
        }
    });
    impl_->savedClearScreenFunc = impl_->engine.swapClearScreenFunc([this]() {
        impl_->outputBuf.clear();
        if (impl_->liveClearScreenFunc) {
            impl_->liveClearScreenFunc();
        } else {
            impl_->clearScreenPending = true;
        }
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

ExecStatus DebugSession::startNk(keel::StringRef code, keel::StringRef virtualPath,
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
    impl_->isNkSession = true;

    impl_->savedOutputFunc = impl_->engine.swapOutputFunc([this](keel::StringRef s) {
        if (impl_->liveOutputFunc) impl_->liveOutputFunc(s);
        else impl_->outputBuf.append(s);
    });
    impl_->savedClearScreenFunc = impl_->engine.swapClearScreenFunc([this]() {
        impl_->outputBuf.clear();
        if (impl_->liveClearScreenFunc) impl_->liveClearScreenFunc();
        else impl_->clearScreenPending = true;
    });
    eimpl.session->setDebugHook(&impl_->controller);
    impl_->active = true;

    try {
        NkResolveOptions ro;
        ro.entryVirtualPath = keel::String::from(virtualPath);
        ro.fs = &eimpl.session->fsContext();
        NkResolvedProgram resolved = resolveNkSource(code, ro, eimpl.mr);
        if (resolved.hasErrors()) {
            for (const auto &d : resolved.diagnostics) {
                if (d.severity == NkDiagSeverity::Error) {
                    impl_->errorMsg = d.message.clone();
                    impl_->errorId = d.code.clone();
                    impl_->errorLine = keel::as<keel::i32>(d.line);
                    impl_->errorCol = keel::as<keel::i32>(d.col);
                    impl_->errorFile = keel::String::from(virtualPath);
                    break;
                }
            }
            impl_->deactivate();
            return ExecStatus::Completed;
        }
        impl_->nkProg = keel::make_unique<NkCompiledProgram>(compileNkProgram(keel::move(resolved), eimpl.mr));
        const bool runToStop = eimpl.session->breakpoints().hasAnyEnabled();
        const DebugAction initial = (!forceStepFirstLine && runToStop) ? DebugAction::Continue : DebugAction::StepInto;
        ExecStatus status = eimpl.nkVm->startDebug(*impl_->nkProg, initial);
        if (status == ExecStatus::Paused) {
            impl_->selectedDepth = 0;
            impl_->controller.setPaused(true);
            impl_->ws.bindNkFrame(*eimpl.nkVm, impl_->engine, impl_->selectedDepth);
        } else {
            eimpl.nkVm->syncEntryGlobalsToWorkspace();
            impl_->deactivate();
        }
        return status;
    } catch (const Error &e) {
        impl_->captureRuntimeError(&e, e.what());
        impl_->deactivate();
        return ExecStatus::Completed;
    } catch (const keel::Exception &e) {
        impl_->captureRuntimeError(nullptr, e.what());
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

    if (impl_->isNkSession) {
        if (eimpl.vm && eimpl.vm->isPaused()) {
            if (!impl_->ws.overlay().empty()) {
                eimpl.vm->applyFrameOverlay(impl_->selectedDepth, impl_->ws.overlay());
                impl_->ws.clearOverlay();
            }
            impl_->ws.unbindFrame();
            try {
                ExecStatus ms = eimpl.eval->debugResume(action);
                if (ms == ExecStatus::Paused) {
                    impl_->selectedDepth = 0;
                    impl_->controller.setPaused(true);
                    impl_->ws.bindVMFrame(*eimpl.vm, impl_->engine, impl_->selectedDepth);
                    return ExecStatus::Paused;
                }
                eimpl.nkVm->completePausedMCall(eimpl.vm->takeResult());
            } catch (const Error &e) {
                impl_->captureRuntimeError(&e, e.what());
                impl_->deactivate();
                return ExecStatus::Completed;
            }
        } else {
            impl_->ws.unbindFrame();
        }
        try {
            ExecStatus status = eimpl.nkVm->resumeDebug(action);
            if (status == ExecStatus::Paused) {
                impl_->selectedDepth = 0;
                impl_->controller.setPaused(true);
                if (eimpl.vm && eimpl.vm->isPaused())
                    impl_->ws.bindVMFrame(*eimpl.vm, impl_->engine, impl_->selectedDepth);
                else
                    impl_->ws.bindNkFrame(*eimpl.nkVm, impl_->engine, impl_->selectedDepth);
            } else {
                eimpl.nkVm->syncEntryGlobalsToWorkspace();
                impl_->deactivate();
            }
            return status;
        } catch (const Error &e) {
            impl_->captureRuntimeError(&e, e.what());
            impl_->deactivate();
            return ExecStatus::Completed;
        } catch (const keel::Exception &e) {
            impl_->captureRuntimeError(nullptr, e.what());
            impl_->deactivate();
            return ExecStatus::Completed;
        }
    }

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
    if (impl_->isNkSession) {
        if (eimpl.nkVm) eimpl.nkVm->abortDebug();
        impl_->deactivate();
        impl_->clearScreenPending = false;
        impl_->ws.reset();
        return;
    }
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

void DebugSession::setLiveStreamHooks(keel::Function<void(keel::StringRef)> onOutput,
                                      keel::Function<void()> onClearScreen)
{
    impl_->liveOutputFunc = keel::move(onOutput);
    impl_->liveClearScreenFunc = keel::move(onClearScreen);
}

void DebugSession::clearLiveStreamHooks() noexcept
{
    impl_->liveOutputFunc = nullptr;
    impl_->liveClearScreenFunc = nullptr;
}

} // namespace numkit
