// include/numkit/engine/lang_backend.hpp
//
// Pure language-agnostic extension contracts hosted by numkit_engine (L1).
// Concrete language modules (m_lang, nk_lang) implement these interfaces
// without referencing each other and without engine knowing either language.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/function_ref.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/types.hpp>
#include <numkit/sys/plugin.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class DebugController;
class Engine;
class Environment;
struct BuiltinClass;
class Error;

// Language-neutral signature extracted from a foreign source module.
struct ForeignModuleSig
{
    keel::String primaryName;
    bool isClassDef = false;
    bool hasVarArgs = false;
    keel::i32 maxOutputs = 1;
    keel::Array<keel::String> paramNames;
    keel::Array<keel::String> namedOptionFields;
    keel::Array<keel::String> staticMethods;
};

// Language-neutral eval outcome returned by ILanguageBackend.
struct BackendEvalResult
{
    Value value;
    bool ok = true;
    bool debugStop = false;
    keel::String errorMessage;
    keel::String errorId;
    keel::i32 errorLine = 0;
    keel::i32 errorCol = 0;
    keel::String errorFunc;
    keel::String errorFile;
    keel::String errorContext;
    keel::Array<CallStackFrame> errorStack;
};

// Reactive dependency-graph input facts (value-only, no AST headers).
struct ReactiveElemRect
{
    keel::usize r0 = 0u;
    keel::usize r1 = 0u;
    keel::usize c0 = 0u;
    keel::usize c1 = 0u;
};

struct ReactiveVarRegions
{
    bool isAll = false;
    keel::Array<ReactiveElemRect> rects;
};

struct ReactiveStatementFacts
{
    bool wildcardReads = false;
    bool isDefinition = false;
    keel::HashSet<keel::String> reads;
    keel::HashSet<keel::String> writes;
    keel::HashMap<keel::String, ReactiveVarRegions> elemReads;
    keel::HashMap<keel::String, ReactiveVarRegions> elemWrites;
    keel::HashSet<keel::String> lhsMergeBases;
};

// Opaque handle for binding a paused debug frame into DebugWorkspace.
struct DebugFrameBinding
{
    keel::HashMap<keel::String, Value *> framePtrs;
    keel::HashSet<keel::String> assignedInFrame;
    keel::HashSet<keel::String> hiddenNames;
};

struct DebugErrorState
{
    bool hasError = false;
    bool cancelled = false;
    keel::String message;
    keel::String id;
    keel::i32 line = 0;
    keel::i32 col = 0;
    keel::String file;
    keel::String context;
    keel::Array<StackFrame> stack;
};

// Per-session debugger delegate implemented by each language backend.
class IDebugSessionBackend
{
public:
    virtual ~IDebugSessionBackend() = default;

    [[nodiscard]] virtual keel::StringRef langId() const noexcept = 0;

    virtual ExecStatus startSection(keel::StringRef code, keel::u32 firstLine, keel::StringRef fullFileContext,
                                    keel::StringRef virtualPath, bool forceStepFirstLine, bool stopOnError,
                                    DebugController &controller, DebugErrorState &outErr) = 0;

    virtual ExecStatus resume(DebugAction action, const keel::HashMap<keel::String, Value> &overlay,
                              keel::usize selectedDepth, DebugController &controller, DebugErrorState &outErr) = 0;

    virtual void stop(const keel::HashMap<keel::String, Value> &overlay, keel::usize selectedDepth) = 0;

    virtual void setStopOnError(bool enabled) = 0;
    [[nodiscard]] virtual bool atErrorPause() const = 0;
    [[nodiscard]] virtual keel::String errorPauseMessage() const = 0;

    virtual void bindFrame(keel::usize depthFromTop, DebugFrameBinding &outBinding) = 0;
    [[nodiscard]] virtual keel::Array<StackFrame> callStack() const = 0;
    [[nodiscard]] virtual keel::String evalInPausedScope(
        keel::StringRef code,
        bool applyChanges,
        keel::usize selectedDepth,
        keel::ArrayRef<keel::String> visibleNames,
        keel::FunctionRef<const Value *(keel::StringRef)> readVar,
        keel::FunctionRef<void(keel::StringRef, const Value &)> writeVar,
        keel::FunctionRef<void(keel::StringRef)> removeVar,
        keel::FunctionRef<void()> clearVars,
        Value &outValue,
        bool &outHasValue,
        DebugController &controller) = 0;
};

// Per-session reactive execution delegate implemented by a language backend.
class IReactiveBackend
{
public:
    virtual ~IReactiveBackend() = default;

    virtual bool parseAndExtractFacts(keel::StringRef source,
                                      keel::Array<ReactiveStatementFacts> &outFacts,
                                      keel::String &outError) = 0;
    [[nodiscard]] virtual keel::usize statementCount() const noexcept = 0;
    virtual Value runStatement(keel::usize index) = 0;
    virtual void clear() noexcept = 0;
};

// Language backend hosted by Engine.
class ILanguageBackend
{
public:
    virtual ~ILanguageBackend() = default;

    [[nodiscard]] virtual keel::StringRef langId() const noexcept = 0;
    [[nodiscard]] virtual bool handlesExtension(keel::StringRef ext) const noexcept = 0;
    virtual void collectFileExtensions(keel::Array<keel::StringRef> &) const {}

    virtual void onAttached(Engine &) {}
    virtual void shutdown() noexcept {}

    // Primary evaluation entry points.
    virtual Value eval(keel::StringRef, Environment *, bool) { return Value::Empty; }
    virtual BackendEvalResult evalSafe(keel::StringRef)
    { return {Value::Empty, false, false, keel::String::from("evalSafe not implemented for language backend"), {}, 0, 0, {}, {}, {}, {}}; }
    virtual BackendEvalResult evalFileSourceSafe(keel::StringRef code, bool) { return evalSafe(code); }
    virtual BackendEvalResult evalSectionSafe(keel::StringRef code, keel::u32, keel::StringRef) { return evalSafe(code); }

    // Callable handles & host bridges.
    [[nodiscard]] virtual bool isUserCodeHandle(const Value &) const noexcept { return false; }
    virtual void syncEnvRemovalsToFrame(Environment *) {}
    virtual Value callFunctionHandle(const Value &, keel::ArrayRef<Value>, Environment *) { return Value::Empty; }
    virtual keel::Array<Value> callFunctionHandleMulti(const Value &, keel::ArrayRef<Value>, keel::usize, Environment *) { return {}; }

    // External resolution & class system hooks.
    [[nodiscard]] virtual const ExternalFunc *findExternal(keel::StringRef, const Environment *) const { return nullptr; }
    [[nodiscard]] virtual bool hasCallable(keel::StringRef) const { return false; }
    virtual void registerClass(BuiltinClass) {}
    [[nodiscard]] virtual const BuiltinClass *findClass(keel::StringRef) const { return nullptr; }
    virtual void adoptBuiltinSource(keel::StringRef) {}
    virtual void adoptBuiltinClassSource(keel::StringRef) {}
    virtual void reinstallBuiltinSources() {}
    virtual void adoptPausableLoop(keel::StringRef, const keel::Arc<sys::PausableLoopPlanner> &) {}
    [[nodiscard]] virtual Value isValidHandleObject(const Value &) const { return Value::logicalScalar(false); }
    virtual keel::usize collectHandleCycles() { return 0u; }
    virtual bool tryApplyBinaryOp(keel::StringRef, const Value &, const Value &, Value &) { return false; }
    virtual bool tryApplyUnaryOp(keel::StringRef, const Value &, Value &) { return false; }
    virtual bool tryObjectSubsref(Value &, keel::ArrayRef<Value>, keel::usize, Value &, Environment *) { return false; }

    // Search path & file cache lifecycle.
    virtual bool tryAddPath(keel::StringRef) { return false; }
    virtual bool tryRmPath(keel::StringRef) { return false; }
    [[nodiscard]] virtual const keel::Array<keel::String> *customSearchPath() const noexcept { return nullptr; }
    virtual void onSearchPathChanged() {}
    virtual void rehashFiles() {}
    virtual void refreshStaleFiles() {}

    // Caller frame / environment inspection hooks.
    [[nodiscard]] virtual Environment *callerEnv(keel::usize) const noexcept { return nullptr; }
    [[nodiscard]] virtual keel::i32 callerDepth() const { return 0; }
    virtual void assignToCaller(keel::i32, keel::StringRef, Value) {}
    virtual void syncEnv(Environment *) {}
    virtual void forEachEnvVar(Environment *, keel::FunctionRef<void(keel::StringRef, const Value &)>) const {}
    [[nodiscard]] virtual const Value *getEnvVar(Environment *, keel::StringRef) const { return nullptr; }
    virtual void setEnvVar(Environment *, keel::StringRef, Value) {}

    // Fusion counters (optional).
    [[nodiscard]] virtual keel::usize fusionHits() const noexcept { return 0u; }
    virtual void resetFusionHits() noexcept {}

    // Cross-language foreign module interop.
    virtual bool inspectModuleExports(keel::StringRef, keel::StringRef, ForeignModuleSig &) const { return false; }
    virtual bool invokeModuleFunction(keel::StringRef, keel::StringRef, keel::ArrayRef<Value>, keel::usize, keel::Array<Value> &) { return false; }
    virtual bool tryInvokeObjectMethod(Value &, keel::StringRef, keel::ArrayRef<Value>, keel::usize, keel::Array<Value> &) { return false; }

    // Cross-language callable debug stepping (used when one VM steps into another VM's callable).
    [[nodiscard]] virtual bool isDebugPaused() const noexcept { return false; }
    virtual bool tryStartDebugCallable(keel::StringRef, keel::ArrayRef<Value>, keel::usize, DebugAction, ExecStatus &) { return false; }
    virtual ExecStatus resumeDebugCallable(DebugAction) { return ExecStatus::Completed; }
    virtual Value takeDebugCallableResult() { return Value::Empty; }
    virtual void bindPausedDebugFrame(keel::usize, DebugFrameBinding &) {}

    // Factories for DebugSession & ReactiveSession delegates.
    virtual keel::UniquePtr<IDebugSessionBackend> createDebugSessionBackend(Engine &) { return nullptr; }
    virtual keel::UniquePtr<IReactiveBackend> createReactiveBackend(Engine &) { return nullptr; }
};

} // namespace numkit
