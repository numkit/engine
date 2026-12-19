// Internal shared declarations for src/lang/*.cpp translation units.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <numkit/value/value.hpp>

namespace numkit {
class Engine;
class PluginContext;
} // namespace numkit

namespace numkit::lang {

// ── Per-cluster installers implemented across src/lang/*.cpp ───────────────
void registerContainerBuiltins(PluginContext &ctx); // containers_builtins.cpp
void registerEvalFamily(Engine &engine);             // eval.cpp
void registerWorkspaceRuntime(Engine &engine);       // workspace.cpp
void registerWorkspaceInspectRuntime(Engine &engine);// workspace_inspect.cpp
void registerFunctionHandles(Engine &engine);        // function_handles.cpp
void registerHigherOrderBuiltins(Engine &engine);    // higher_order.cpp
void registerReflectionRuntime(Engine &engine);      // reflection.cpp
void registerDiagnosticsRuntime(Engine &engine);     // diagnostics.cpp
void registerEnvAndProcessRuntime(Engine &engine);   // env_process.cpp
void registerSessionTimerBuiltins(Engine &engine);   // session_timer.cpp
void registerDebugBuiltins(Engine &engine);          // debug_builtins.cpp
void registerHelpBuiltins(Engine &engine);           // help_builtins.cpp
void registerArgumentsRuntime(Engine &engine);       // arguments_runtime.cpp
void registerOopBuiltins(Engine &engine);            // oop_builtins.cpp

// ── Diagnostics internal helpers ───────────────────────────────────────────
void emitWarning(Engine &engine, keel::StringRef id, keel::StringRef msg);

// ── Process ops internal helpers ───────────────────────────────────────────
bool isvarname(keel::StringRef s);
void systemCmd(const Value &cmd, const Value &echoOpt, keel::MutArrayRef<Value> outs,
               keel::Allocator *mr = nullptr);
void runNative(const Value &script, keel::MutArrayRef<Value> outs,
               keel::Allocator *mr = nullptr);

} // namespace numkit::lang
