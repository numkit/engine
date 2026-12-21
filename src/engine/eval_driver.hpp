// src/engine/eval_driver.hpp
//
// Execution, compilation, callable resolution, and workspace/frame sync driver
// coordinated over EngineImpl subsystems.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/function_ref.h>
#include <keel/hash_map.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/debug_session.hpp>
#include <numkit/engine/engine.hpp>

namespace numkit {

class Environment;
struct ASTNode;
struct BytecodeChunk;
struct EngineImpl;
struct UserFunction;

struct ResolvedCallable
{
    enum class Kind : keel::u8 { None, UserFunc, External, ClassCtor };
    Kind kind = Kind::None;
    const UserFunction *userFunc = nullptr;
    const ExternalFunc *extFunc = nullptr;
    const BuiltinClass *builtinClass = nullptr;
};

struct ResolvedHandle
{
    enum class Kind : keel::u8 { None, CompiledChunk, UserFunc, External, ClassCtor };
    Kind kind = Kind::None;
    const BytecodeChunk *chunk = nullptr;
    const UserFunction *userFunc = nullptr;
    const ExternalFunc *extFunc = nullptr;
    const BuiltinClass *builtinClass = nullptr;
};

class EvalDriver
{
public:
    explicit EvalDriver(EngineImpl &eng) noexcept : eng_(eng) {}

    Value eval(keel::StringRef code, bool suppressTopLevelDisplay = false);
    Value eval(keel::StringRef code, Environment *scope, bool suppressTopLevelDisplay = false);
    Value evalFileSource(keel::StringRef code, Environment *scope = nullptr, bool suppressEntryDisplay = false);
    void evalMulti(keel::StringRef code, Environment *scope, keel::usize nargout,
                   keel::MutArrayRef<Value> outs, bool suppressTopLevelDisplay = false);
    Engine::EvalResult evalSafe(keel::StringRef code);
    Engine::EvalResult evalFileSourceSafe(keel::StringRef code, bool suppressEntryDisplay = false);
    Engine::EvalResult evalSectionSafe(keel::StringRef snippet, keel::i32 firstLine,
                                       keel::StringRef fullFileContext = {});

    Value evalBaseImpl(keel::StringRef code, bool suppressTopLevelDisplay, keel::String *outFileEntry,
                       bool *outReturnedEarly = nullptr);
    Value evalScopeImpl(keel::StringRef code, Environment *scope, bool suppressTopLevelDisplay,
                        keel::String *outFileEntry, bool *outReturnedEarly = nullptr);
    Value evalInline(keel::StringRef code, Environment *scope, bool suppressTopLevelDisplay,
                     bool &outReturnedEarly);
    void requestCallerReturnFromEval();
    Engine::EvalResult evalSafeImpl(keel::StringRef code, bool asFile, bool suppressEntryDisplay);

    Value evalStatement(ASTNode *stmt, keel::Arc<const keel::String> src,
                        bool *outReturnedEarly = nullptr);
    Value runAstInScope(ASTNode *ast, const keel::Arc<const keel::String> &src, Environment *scope,
                        bool *outReturnedEarly = nullptr);
    Value runOneChunk(const ASTNode *ast, keel::Arc<const keel::String> src,
                      bool *outReturnedEarly = nullptr);
    void rewriteVarHeadedCommands(ASTNode *root);
    keel::UniquePtr<ASTNode> parseCode(keel::StringRef code, keel::i32 initialLine = 1);
    void registerLocalFunctionsFromContext(keel::StringRef fullFileContext);
    keel::Arc<BytecodeChunk> ensureUnfusedChunkForDebug(const BytecodeChunk &chunk) const;
    keel::Arc<BytecodeChunk> compileNestedScriptMFile(
        keel::StringRef name, Environment *callerScope,
        const keel::HashMap<keel::String, Value> *callerVars,
        keel::String &outLeafName, bool &outOpenedScriptScope) const;
    keel::Arc<BytecodeChunk> compileRunScriptFile(
        keel::StringRef userPath, Environment *callerScope,
        const keel::HashMap<keel::String, Value> *callerVars,
        bool &outNotScript, bool &outOpenedScriptScope) const;

    ExecStatus debugResume(DebugAction action);
    keel::Array<CallStackFrame> captureCallStack() const;
    void syncVMToWorkspace();
    void syncVMToScope(Environment *scope);
    void writeThroughScopeVar(Environment *env, keel::StringRef name, const Value &val);
    void syncScopeClearAll(Environment *env);

    bool isUserCodeHandle(const Value &handle) const;
    Value callFunctionHandle(const Value &handle, keel::ArrayRef<Value> args, Environment *env = nullptr);
    keel::Array<Value> callFunctionHandleMulti(const Value &handle, keel::ArrayRef<Value> args,
                                               keel::usize nout, Environment *env = nullptr);

    ResolvedCallable resolveCallable(keel::StringRef name, const Environment *env,
                                     const keel::HashMap<keel::String, keel::String> *fileSubfuncs = nullptr);
    ResolvedHandle resolveFuncHandle(keel::StringRef name, const Environment *env,
                                     const keel::HashMap<keel::String, keel::String> *fileSubfuncs = nullptr,
                                     bool includeCompiled = true);

    Environment *callerEnv(keel::usize depth = 0u) const noexcept;
    keel::i32 callerDepth() const;
    bool isInsideFunctionCall() const;
    void assignToCaller(keel::i32 n, keel::StringRef name, Value val);
    void assignInBase(keel::StringRef name, Value val);
    void syncFrameToEnv(Environment *env);
    void syncEnvRemovalsToFrame(Environment *env);
    void syncEnv(Environment *env);
    void forEachEnvVar(Environment *env, keel::FunctionRef<void(keel::StringRef, const Value &)> fn) const;
    const Value *getEnvVar(Environment *env, keel::StringRef name) const;
    void setEnvVar(Environment *env, keel::StringRef name, Value val);
    keel::String inputName(keel::i32 k);
    keel::String currentBuiltinArgName(keel::usize k) const;
    keel::i64 currentFunctionNargin() const;
    keel::i64 currentFunctionNargout() const;
    keel::i64 queryFunctionArity(const Value &target, bool isNargout);

    void beginScript(const ASTNode *ast, keel::Arc<const keel::String> sourceCode = nullptr);
    void endScript();
    void promoteScriptLocalsToWorkspace();

private:
    EngineImpl &eng_;
};

} // namespace numkit
