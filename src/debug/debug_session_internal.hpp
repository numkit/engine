// src/debug/debug_session_internal.hpp
// Shared private state for DebugSession lifecycle and inspection translation units.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "common/bytecode.hpp"
#include "common/nk_bytecode.hpp"
#include "debug/debug_workspace.hpp"
#include "debug/debugger.hpp"
#include <numkit/engine/m_ast.hpp>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>

namespace numkit {

namespace debug_detail {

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

    keel::u64 resolutionEpoch() const noexcept override;
    bool resolveBreakpointFile(keel::StringRef rawFile,
                               keel::String &outFsName,
                               keel::String &outCanonicalPath) const override;
    bool sameResolvedFile(keel::StringRef fsName,
                          keel::StringRef pathA,
                          keel::StringRef pathB) const noexcept override;

private:
    Engine &engine_;
};

} // namespace debug_detail

struct DebugSession::Impl
{
    Engine &engine;
    bool active = false;
    bool isNkSession = false;
    keel::UniquePtr<BytecodeChunk> chunk;
    keel::UniquePtr<NkCompiledProgram> nkProg;
    ASTNodePtr ast;
    keel::String errorMsg;
    keel::i32 errorLine = 0;
    keel::i32 errorCol = 0;
    keel::String errorId;
    keel::String errorFile;
    keel::String errorContext;
    keel::Array<StackFrame> errorStack;
    bool cancelled = false;
    debug_detail::SessionObserver observer;
    debug_detail::EngineDebugPathResolver pathResolver;
    DebugController controller;
    DebugWorkspace ws;
    keel::usize selectedDepth = 0;
    keel::Array<keel::String> watches;
    bool stopOnError = false;
    Value lastEvalValue;
    keel::String outputBuf;
    Engine::OutputFunc savedOutputFunc;
    Engine::OutputFunc liveOutputFunc;
    bool clearScreenPending = false;
    Engine::ClearScreenFunc savedClearScreenFunc;
    Engine::ClearScreenFunc liveClearScreenFunc;

    explicit Impl(Engine &eng);

    void clearErrorState();
    void captureRuntimeError(const Error *mle, keel::StringRef whatMsg);
    void deactivate();
    keel::String frameFocusLine() const;
    keel::String formatDbStack() const;
    ExecStatus skipFalseConditionalBreakpoints(ExecStatus status, bool running);
    keel::String runInDebugScope(keel::StringRef code, bool applyChanges);
};

} // namespace numkit
