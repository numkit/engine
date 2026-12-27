// src/debug/debug_session.cpp
// Pure language-agnostic DebugSession delegating to IDebugSessionBackend.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/fs.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/lang_backend.hpp>

#include "debug/debug_session_internal.hpp"
#include <numkit/engine/spi/engine_impl.hpp>
#include <numkit/engine/spi/session_context.hpp>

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

    keel::StringRef base = trimmed;
    const keel::StringRef origExt = keel::path_extension(trimmed);
    keel::Array<keel::StringRef> exts;
    if (!origExt.empty()) {
        base.remove_suffix(origExt.size());
        exts.push_back(origExt);
    } else {
        for (const auto &b : ei.languageBackends) {
            if (b) b->collectFileExtensions(exts);
        }
    }

    keel::String relBase;
    keel::StringRef tail = base;
    keel::usize dot = tail.find('.');
    while (dot != keel::kInvalidIndex) {
        relBase.push_back('+');
        relBase.append(tail.substr(0u, dot));
        relBase.push_back('/');
        tail = tail.substr(dot + 1u);
        dot = tail.find('.');
    }
    relBase.append(tail);

    const keel::String *curDir = ei.session->currentScriptDir();
    keel::String actualCwd = ei.session->fsContext().cwd().clone();
    if (actualCwd.empty()) {
        if (auto *nfs = ei.session->findVirtualFS("native"))
            actualCwd = nfs->cwd();
    }
    keel::Array<keel::StringRef> dirs;
    if (curDir && !curDir->empty()) dirs.push_back(curDir->as_ref());
    if (!actualCwd.empty()) dirs.push_back(actualCwd.as_ref());
    for (const auto &d : engine_.path()) {
        if (!d.empty()) dirs.push_back(d.as_ref());
    }

    for (keel::StringRef ext : exts) {
        keel::String relFile = relBase.clone();
        relFile.append(ext);
        for (keel::StringRef dir : dirs) {
            keel::String cand = keel::path_join(dir, relFile);
            try {
                auto rp = ei.session->resolvePath(cand);
                if (rp.fs && rp.fs->exists(rp.path)) {
                    outFsName = rp.fs->name();
                    outCanonicalPath = rp.fs->canonicalPath(rp.path.as_ref());
                    if (!outCanonicalPath.empty()) return true;
                }
            } catch (const keel::Exception &) {
            }
        }
    }
    return false;
}

bool EngineDebugPathResolver::sameResolvedFile(keel::StringRef fsName,
                                               keel::StringRef pathA,
                                               keel::StringRef pathB) const noexcept
{
    if (pathA == pathB) return true;
    auto &ei = engineImpl(engine_);
    const keel::StringRef effFs = fsName.empty() ? keel::StringRef("native") : fsName;
    VirtualFS *vfs = ei.session->findVirtualFS(effFs);
    return vfs && vfs->sameFile(pathA, pathB);
}

} // namespace debug_detail

DebugSession::Impl::Impl(Engine &eng)
    : engine(eng)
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

void DebugSession::Impl::applyErrorState(DebugErrorState &&err)
{
    cancelled = err.cancelled;
    if (err.cancelled || !err.hasError) {
        clearErrorState();
        return;
    }
    errorMsg = keel::move(err.message);
    errorId = keel::move(err.id);
    errorLine = err.line;
    errorCol = err.col;
    errorFile = keel::move(err.file);
    errorContext = keel::move(err.context);
    errorStack = keel::move(err.stack);
}

void DebugSession::Impl::deactivate()
{
    auto &eimpl = engineImpl(engine);
    eimpl.session->setDebugHook(nullptr);
    engine.swapOutputFunc(keel::move(savedOutputFunc));
    savedOutputFunc = nullptr;
    engine.swapClearScreenFunc(keel::move(savedClearScreenFunc));
    savedClearScreenFunc = nullptr;
    controller.setPaused(false);
    active = false;
    selectedDepth = 0;
    ws.unbindFrame();
}

void DebugSession::Impl::bindCurrentFrame()
{
    DebugFrameBinding binding;
    if (backend)
        backend->bindFrame(selectedDepth, binding);
    ws.applyBinding(keel::move(binding), engine);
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
        if (bp.line == 0) continue;
        specs.push_back(BreakpointManager::FileSpec{
            bp.file.as_ref(), bp.line, bp.condition.as_ref()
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

bool DebugSession::wasCancelled() const { return impl_->cancelled; }

ExecStatus DebugSession::start(keel::StringRef code, bool forceStepFirstLine)
{
    return startSection(code, 1u, {}, forceStepFirstLine);
}

ExecStatus DebugSession::startSection(keel::StringRef code, keel::u32 firstLine,
                                      keel::StringRef fullFileContext,
                                      bool forceStepFirstLine)
{
    const keel::String *sf = engineImpl(impl_->engine).session->currentScriptFile();
    ILanguageBackend *lang = nullptr;
    if (sf && !sf->empty())
        lang = impl_->engine.findLanguageByExtension(keel::path_extension(sf->as_ref()));
    if (!lang) lang = impl_->engine.defaultLanguageBackend();

    stop();
    auto &eimpl = engineImpl(impl_->engine);
    impl_->clearErrorState();
    eimpl.session->clearLastErrorStack();
    impl_->cancelled = false;
    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    impl_->ws.reset();

    if (!lang) {
        impl_->errorMsg = keel::String::from("No language backend registered for debugger");
        impl_->errorId = keel::String::from("numkit:debug:noBackend");
        return ExecStatus::Completed;
    }
    impl_->backend = lang->createDebugSessionBackend(impl_->engine);
    if (!impl_->backend) {
        impl_->errorMsg = keel::String::from("Language backend does not provide a debug session");
        impl_->errorId = keel::String::from("numkit:debug:noBackend");
        return ExecStatus::Completed;
    }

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

    DebugErrorState err;
    const keel::StringRef vpath = sf ? sf->as_ref() : keel::StringRef{};
    ExecStatus status = impl_->backend->startSection(
        code, keel::max<keel::u32>(1u, firstLine), fullFileContext,
        vpath, forceStepFirstLine,
        impl_->stopOnError || eimpl.session->stopOnError(),
        impl_->controller, err);

    if (status == ExecStatus::Paused) {
        impl_->selectedDepth = 0;
        impl_->controller.setPaused(true);
        impl_->bindCurrentFrame();
    } else {
        impl_->applyErrorState(keel::move(err));
        impl_->deactivate();
    }
    return status;
}

ExecStatus DebugSession::startLanguage(keel::StringRef langId, keel::StringRef code,
                                       keel::StringRef virtualPath, bool forceStepFirstLine)
{
    ILanguageBackend *lang = impl_->engine.findLanguageBackend(langId);
    stop();
    auto &eimpl = engineImpl(impl_->engine);
    impl_->clearErrorState();
    eimpl.session->clearLastErrorStack();
    impl_->cancelled = false;
    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    impl_->ws.reset();

    if (!lang) {
        impl_->errorMsg = keel::format("Language backend '{}' is not registered", langId);
        impl_->errorId = keel::String::from("numkit:debug:noBackend");
        return ExecStatus::Completed;
    }
    impl_->backend = lang->createDebugSessionBackend(impl_->engine);
    if (!impl_->backend) {
        impl_->errorMsg = keel::format("Language backend '{}' does not support debugging", langId);
        impl_->errorId = keel::String::from("numkit:debug:noBackend");
        return ExecStatus::Completed;
    }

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

    DebugErrorState err;
    ExecStatus status = impl_->backend->startSection(
        code, 1u, {}, virtualPath, forceStepFirstLine,
        impl_->stopOnError || eimpl.session->stopOnError(),
        impl_->controller, err);

    if (status == ExecStatus::Paused) {
        impl_->selectedDepth = 0;
        impl_->controller.setPaused(true);
        impl_->bindCurrentFrame();
    } else {
        impl_->applyErrorState(keel::move(err));
        impl_->deactivate();
    }
    return status;
}

ExecStatus DebugSession::resume(DebugAction action)
{
    if (!impl_->active || !impl_->backend)
        return ExecStatus::Completed;

    auto &eimpl = engineImpl(impl_->engine);
    impl_->clearErrorState();
    eimpl.session->clearLastErrorStack();
    impl_->cancelled = false;
    impl_->outputBuf.clear();
    impl_->clearScreenPending = false;
    impl_->controller.setPaused(false);
    keel::discard(impl_->controller.takeRequestedAction());

    keel::HashMap<keel::String, Value> overlayCopy = impl_->ws.overlay().clone();
    impl_->ws.clearOverlay();
    impl_->ws.unbindFrame();

    DebugErrorState err;
    ExecStatus status = impl_->backend->resume(action, overlayCopy, impl_->selectedDepth, impl_->controller, err);
    if (status == ExecStatus::Paused) {
        impl_->selectedDepth = 0;
        impl_->controller.setPaused(true);
        impl_->bindCurrentFrame();
    } else {
        impl_->applyErrorState(keel::move(err));
        impl_->deactivate();
    }
    return status;
}

void DebugSession::stop()
{
    if (!impl_->active)
        return;
    if (impl_->backend) {
        impl_->backend->stop(impl_->ws.overlay(), impl_->selectedDepth);
        impl_->ws.clearOverlay();
        impl_->backend.reset();
    }
    impl_->deactivate();
    impl_->clearScreenPending = false;
    impl_->ws.reset();
}

void DebugSession::setStopOnError(bool enabled)
{
    impl_->stopOnError = enabled;
    engineImpl(impl_->engine).session->setStopOnError(enabled);
    if (impl_->backend)
        impl_->backend->setStopOnError(enabled);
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
