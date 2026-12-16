// src/engine/engine_eval.cpp
// Script eval/evalSafe execution, scope sync, and debug resume.
#include <keel/array.h>
#include <keel/number.h>
#include <keel/algo.h>
#include <keel/exception.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/utf8.h>
#include <keel/time.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/struct_ops.hpp>
#include "engine/script_batcher.hpp"
#include "compiler/compiler.hpp"
#include "debug/debugger.hpp"
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"
#include <numkit/engine/lexer.hpp>
#include <numkit/engine/parser.hpp>
#include "vm/vm.hpp"

namespace numkit {

// ============================================================
// eval
// ============================================================

// Compile one AST subtree into a chunk and run it on the VM, syncing
// modified registers to workspaceEnv before returning. Used by eval() when
// executing a single statement (or a whole single-expression chunk).
Value Engine::runOneChunk(const ASTNode *ast, keel::Arc<const keel::String> src)
{
    session_->clearAllCalled = false;
    vm_->clearLastVarMap();

    auto chunk = compiler_->compile(ast, src);

    // Register this chunk's OWN `global X` declarations (NOT the inherited
    // globalNames seed — iterating that would resurrect a global cleared
    // earlier in the same chunk, e.g. `clear global g`) as base-workspace
    // membership (workspaceEnv_->globals_, the single source of truth) so the
    // next chunk's compile can see them and reads/writes route through
    // globalsEnv_. A freshly declared global with no value yet IS [] (matches
    // the reference engine: visible to who/exist, reads
    // as an empty matrix). Idempotent.
    auto updateTopLevelGlobals = [&]() {
        for (auto &g : chunk.ownGlobalDecls) {
            workspaceEnv_->declareGlobal(g);
            if (!globalsEnv_->get(g))
                globalsEnv_->set(g, Value::Empty);
        }
    };

    try {
        Value result = vm_->execute(chunk);
        syncVMToWorkspace();
        updateTopLevelGlobals();
        return result;
    } catch (const DebugStopException &) {
        syncVMToWorkspace();
        updateTopLevelGlobals();
        throw;
    } catch (...) {
        syncVMToWorkspace();
        updateTopLevelGlobals();
        throw;
    }
}

// When the eval-builtin's caller captures the result (`r = eval(...)`),
// the reference engine suppresses any "ans = ..." or lhs-display the inner code would
// otherwise emit. We honour that by flipping `suppressOutput=true` on
// each top-level statement before the VM gets to it — the VM
// already gates DISPLAY emission on that flag, so this single hook
// covers ASSIGN, EXPR_STMT, FIELD_ASSIGN, CELL_ASSIGN, etc. Side-effect
// prints inside called functions (disp, fprintf, ...) are unaffected:
// those originate inside CALL nodes whose own statement-level suppress
// flag we don't touch.
static void markTopLevelSuppressed(ASTNode *ast)
{
    if (!ast) return;
    if (ast->type == NodeType::BLOCK) {
        ASTNode *lastExec = nullptr;
        for (auto &c : ast->children) {
            if (!c) continue;
            c->suppressOutput = true;
            if (c->type != NodeType::FUNCTION_DEF)
                lastExec = c.get();
        }
        if (lastExec)
            lastExec->captureResult = true;
    } else {
        ast->suppressOutput = true;
        ast->captureResult = true;
    }
}

// Reference engine (probed R2025b): a statement like `N-1` / `x -1` / `a/2` —
// IDENT, glued - or /, operand — lexes as a COMMAND_CALL (the `which -all`
// idiom), but when the head names a WORKSPACE VARIABLE the statement is the
// binary subtraction/division (x=5; x -1 -> 4). The parser cannot see
// variables, so rewrite such top-level nodes into real BINARY_OP ASTs here,
// BEFORE compiling — both backends then run the plain expression path with
// correct statement-value/ans semantics. (bugs: eval-family sibling found
// it via eval('N/2').)
void Engine::rewriteVarHeadedCommands(ASTNode *root)
{
    if (!root) return;
    keel::Array<ASTNode *> stmts;
    if (root->type == NodeType::BLOCK) {
        for (auto &c : root->children)
            if (c) stmts.push_back(c.get());
    } else {
        stmts.push_back(root);
    }
    for (ASTNode *node : stmts) {
        if (!node || node->type != NodeType::COMMAND_CALL)
            continue;
        if (node->children.size() != 1
            || node->children[0]->type != NodeType::STRING_LITERAL)
            continue;
        const keel::String &name = node->strValue;
        const keel::String &arg = node->children[0]->strValue;
        if (arg.size() < 2 || (arg[0] != '-' && arg[0] != '/'))
            continue;
        if (!keel::is_ascii_alnum(arg[1]) && arg[1] != '.')
            continue;
        if (!getVariable(name) && !isReservedName(name))
            continue;
        const keel::StringRef tail = arg.substr(1);
        keel::f64 parsedNum = 0.0;
        bool isNum = false;
        if (!tail.empty() && tail != ".") {
            auto parsed = keel::parse_f64(tail);
            if (parsed.is_ok()) {
                parsedNum = parsed.value();
                isNum = true;
            }
        }
        bool isIdent = !tail.empty()
                       && (keel::is_ascii_alpha(tail[0])
                           || tail[0] == '_');
        if (isIdent)
            for (char c : tail)
                if (!(keel::is_ascii_alnum(c) || c == '_'))
                    { isIdent = false; break; }
        if (!isNum && !isIdent) continue;
        const keel::i32 ln = node->line, cl = node->col;
        const bool suppress = node->suppressOutput;
        const bool capture = node->captureResult;
        auto ident = keel::make_unique<ASTNode>(NodeType::IDENTIFIER);
        ident->strValue = name.clone();
        ident->line = ln; ident->col = cl;
        ASTNodePtr operand;
        if (isNum) {
            operand = keel::make_unique<ASTNode>(NodeType::NUMBER_LITERAL);
            operand->numValue = parsedNum;
        } else {
            operand = keel::make_unique<ASTNode>(NodeType::IDENTIFIER);
            operand->strValue = keel::String::from(tail);
        }
        operand->line = ln; operand->col = cl;
        // Replicate parseExpressionStatement's shape: the statement
        // becomes EXPR_STMT(BINARY_OP) so the expr-statement compiler
        // binds/displays/returns the value like any expression
        // statement (a bare BINARY_OP statement skips that path and
        // yields an empty chunk result).
        auto bin = keel::make_unique<ASTNode>(NodeType::BINARY_OP);
        bin->strValue.assign((arg[0] == '-') ? "-" : "/");
        bin->line = ln; bin->col = cl;
        bin->children.push_back(keel::move(ident));
        bin->children.push_back(keel::move(operand));
        node->type = NodeType::EXPR_STMT;
        node->strValue.clear();
        node->children.clear();
        node->children.push_back(keel::move(bin));
        node->suppressOutput = suppress;
        node->captureResult = capture;
    }
}
Value Engine::eval(keel::StringRef code, bool suppressTopLevelDisplay)
{
    return evalBaseImpl_(code, suppressTopLevelDisplay, nullptr);
}

Value Engine::evalBaseImpl_(keel::StringRef code, bool suppressTopLevelDisplay,
                            keel::String *outFileEntry)
{
    struct EvalTimeoutGuard {
        Engine &e;
        bool topLevel;
        explicit EvalTimeoutGuard(Engine &eng) noexcept
            : e(eng), topLevel(eng.evalEntryDepth_ == 0)
        {
            ++e.evalEntryDepth_;
            if (topLevel) {
                const keel::u64 ms = e.timeoutMs_.load(keel::MemoryOrder::Acquire);
                if (ms > 0) {
                    const keel::u64 now = keel::monotonic_ns();
                    const keel::u64 delta = (ms > (keel::Limits<keel::u64>::kMax / 1000000ULL))
                                                ? keel::Limits<keel::u64>::kMax
                                                : (ms * 1000000ULL);
                    e.deadlineNs_ = (now > keel::Limits<keel::u64>::kMax - delta)
                                        ? keel::Limits<keel::u64>::kMax
                                        : (now + delta);
                    e.timeoutCheckTick_ = 0;
                } else {
                    e.deadlineNs_ = 0;
                }
            }
        }
        ~EvalTimeoutGuard()
        {
            --e.evalEntryDepth_;
            if (topLevel) {
                e.deadlineNs_ = 0;
                if (e.hasPendingFinalizers())
                    e.drainUnreferencedFinalizers();
            }
        }
    } _timeoutGuard{*this};

    checkCancelledNow();
    auto src = keel::make_arc<const keel::String>(keel::String::from(code));
    if (callerDepth() == 0)
        session_->lastErrorStack.clear();
    refreshStaleMFiles();
    if (vm_)
        vm_->flushWorkspaceFrame();

    auto ast = parseCode_(*src);
    if (outFileEntry)
        *outFileEntry = keel::String::from(primaryEntryPointOfAst(ast.get()));
    if (suppressTopLevelDisplay)
        markTopLevelSuppressed(ast.get());

    bool hasFunc = false, hasStmt = false;
    if (ast && ast->type == NodeType::BLOCK) {
        for (auto &c : ast->children) {
            if (!c) continue;
            if (c->type == NodeType::FUNCTION_DEF) hasFunc = true;
            else hasStmt = true;
        }
    }
    const bool isScript = hasFunc && hasStmt;
    if (isScript)
        beginScript(ast.get(), src);
    struct ScriptEndGuard {
        Engine &e;
        bool armed;
        ~ScriptEndGuard() {
            if (armed) {
                e.promoteScriptLocalsToWorkspace();
                e.endScript();
            }
        }
    } _scriptGuard{*this, isScript};

    const bool splittable = (!debug_ || !debug_->observer) && ast
                            && ast->type == NodeType::BLOCK
                            && ast->children.size() > 1;
    if (splittable) {
        if (!isScript) {
            for (auto &c : ast->children) {
                if (c && c->type == NodeType::FUNCTION_DEF)
                    compiler_->registerFunction(c.get(), src);
            }
        }
        return executeBatchedTopLevelBlock(*this, *ast, src, callerDepth() == 0);
    }

    rewriteVarHeadedCommands(ast.get());
    return runOneChunk(ast.get(), src);
}

Value Engine::evalStatement(ASTNode *stmt,
                            keel::Arc<const keel::String> src)
{
    if (!stmt)
        return Value();
    rewriteVarHeadedCommands(stmt);
    return runOneChunk(stmt, keel::move(src));
}

// ============================================================
// Unified exception struct & call stack introspection
// ============================================================
Value makeExceptionStruct(keel::StringRef message,
                          keel::StringRef identifier,
                          keel::ArrayRef<CallStackFrame> stack,
                          keel::Allocator *mr)
{
    Value err = structs::create(mr);
    structs::fieldMut(err, "identifier") = identifier.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, mr)
                                                 : Value::fromString(identifier, mr);
    structs::fieldMut(err, "message") = message.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, mr)
                                           : Value::fromString(message, mr);
    Value st = structs::createArray(stack.size(), 1, mr);
    for (keel::usize i = 0; i < stack.size(); ++i) {
        structs::setField(st, i, "file", Value::fromString(stack[i].file, mr));
        structs::setField(st, i, "name", Value::fromString(stack[i].name, mr));
        structs::setField(st, i, "line", Value::scalar(keel::as<keel::f64>(stack[i].line), mr));
    }
    structs::fieldMut(err, "stack") = keel::move(st);
    structs::fieldMut(err, "cause") = cells::create(0, 1, mr);
    return err;
}

Value makeMExceptionObject(keel::StringRef message,
                           keel::StringRef identifier,
                           keel::ArrayRef<CallStackFrame> stack,
                           keel::Allocator *mr)
{
    keel::Allocator *alloc = mr ? mr : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(alloc, alloc);
    st->props.put(keel::String::from("identifier", alloc),
                  identifier.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, alloc)
                                     : Value::fromString(identifier, alloc));
    st->props.put(keel::String::from("message", alloc),
                  message.empty() ? Value::matrix(0u, 0u, ValueType::CHAR, alloc)
                                  : Value::fromString(message, alloc));
    Value stk = structs::createArray(stack.size(), 1, alloc);
    for (keel::usize i = 0; i < stack.size(); ++i) {
        structs::setField(stk, i, "file", Value::fromString(stack[i].file, alloc));
        structs::setField(stk, i, "name", Value::fromString(stack[i].name, alloc));
        structs::setField(stk, i, "line", Value::scalar(keel::as<keel::f64>(stack[i].line), alloc));
    }
    st->props.put(keel::String::from("stack", alloc), keel::move(stk));
    st->props.put(keel::String::from("cause", alloc), cells::create(0, 1, alloc));
    return objects::create("MException", keel::move(st), /*isHandle=*/false, mr);
}

keel::Array<CallStackFrame> Engine::captureCallStack() const
{
    return vm_ ? vm_->captureCallStack() : keel::Array<CallStackFrame>{};
}

void Engine::recordLastError(keel::StringRef msg, keel::StringRef id,
                             keel::ArrayRef<CallStackFrame> stack)
{
    keel::String formatted;
    keel::StringRef useMsg = msg;
    if (!stack.empty()) {
        const CallStackFrame &top = stack[0];
        if (!top.name.empty() && top.name != "<script>" && top.name != "<eval>"
            && top.line > 0 && !msg.starts_with("Error ")) {
            keel::StringRef stem;
            if (!top.file.empty()) {
                keel::usize slash = keel::kInvalidIndex;
                for (keel::usize i = top.file.size(); i > 0u; --i) {
                    if (top.file[i - 1u] == '/' || top.file[i - 1u] == '\\') { slash = i - 1u; break; }
                }
                stem = (slash == keel::kInvalidIndex) ? top.file.as_ref() : top.file.as_ref().substr(slash + 1u);
                const keel::usize dot = stem.rfind('.');
                if (dot != keel::kInvalidIndex && dot > 0u) stem = stem.substr(0, dot);
            }
            const bool addStem = !stem.empty() && stem != top.name.as_ref()
                                 && top.name.find('>') == keel::kInvalidIndex;
            formatted = addStem
                ? keel::format("Error using {}>{} (line {})\n{}", stem, top.name, top.line, msg)
                : keel::format("Error using {} (line {})\n{}", top.name, top.line, msg);
            useMsg = formatted.as_ref();
        }
    }
    session_->lastErrorStruct = makeExceptionStruct(useMsg, id, stack, keel::default_allocator());
}

void Engine::setLastError(const Value &errStruct)
{
    session_->lastErrorStruct = errStruct;
}

Value Engine::lastError() const
{
    if (session_->lastErrorStruct.isStruct())
        return session_->lastErrorStruct;
    return makeExceptionStruct("", "", {}, keel::default_allocator());
}

// ============================================================
// evalSafe / evalFileSourceSafe
// ============================================================
Engine::EvalResult Engine::evalSafeImpl_(keel::StringRef code, bool asFile, bool suppressEntryDisplay)
{
    EvalResult r;
    auto fillErrorFile = [&]() {
        if (!r.errorStack.empty() && !r.errorStack[0].file.empty()) {
            r.errorFile = r.errorStack[0].file.clone();
        } else if (const keel::String *sf = currentScriptFile(); sf && !sf->empty()) {
            r.errorFile = sf->clone();
        }
    };
    try {
        r.value = asFile
            ? evalFileSource(code, nullptr, suppressEntryDisplay)
            : eval(code);
    } catch (const DebugStopException &) {
        r.ok = false;
        r.debugStop = true;
    } catch (const Error &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorId = keel::String::from(e.identifier().as_ref());
        r.errorLine = e.line();
        r.errorCol = e.col();
        r.errorFunc = keel::String::from(e.funcName().as_ref());
        r.errorContext = keel::String::from(e.context().as_ref());
        r.errorStack = takeLastErrorStack();
        fillErrorFile();
    } catch (const keel::Exception &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorStack = takeLastErrorStack();
        fillErrorFile();
    } catch (...) {
        r.ok = false;
        r.errorMessage.assign("Unknown exception");
        r.errorStack = takeLastErrorStack();
        fillErrorFile();
    }
    return r;
}

Engine::EvalResult Engine::evalSafe(keel::StringRef code)
{
    return evalSafeImpl_(code, /*asFile=*/false, /*suppressEntryDisplay=*/false);
}

Engine::EvalResult Engine::evalFileSourceSafe(keel::StringRef code, bool suppressEntryDisplay)
{
    return evalSafeImpl_(code, /*asFile=*/true, suppressEntryDisplay);
}

// ============================================================
// VM → workspaceEnv sync
// ============================================================
ExecStatus Engine::debugResume(DebugAction action)
{
    if (!vm_)
        throw Error("debugger requires the VM backend", 0, 0, "",
                    "", "numkit:debug:requiresVM");
    if (!vm_->isPaused())
        return ExecStatus::Completed;

    if (debug_->controller)
        debug_->controller->setResumeAction(action, vm_->callDepth());

    ExecStatus status = vm_->resumeExecution();

    if (status == ExecStatus::Completed)
        syncVMToWorkspace();

    return status;
}

void Engine::syncVMToWorkspace()
{
    if (session_->clearAllCalled) {
        workspaceEnv_->clearAll();
        syncScopeClearAll_(workspaceEnv_.get());
        session_->clearAllCalled = false;
    }
    for (const auto &[name, val] : vm_->lastVarMap()) {
        if (val.isUnset() || val.isDeleted()) {
            workspaceEnv_->remove(name);
            writeThroughScopeVar_(workspaceEnv_.get(), name, val);
        } else {
            Value *gsVal = workspaceEnv_->isGlobal(name) ? globalsEnv_->get(name) : nullptr;
            const Value &finalVal = gsVal ? *gsVal : val;
            workspaceEnv_->set(name, finalVal);
            writeThroughScopeVar_(workspaceEnv_.get(), name, finalVal);
        }
    }
}

void Engine::syncVMToScope(Environment *scope)
{
    if (!scope || scope == workspaceEnv_.get()) {
        syncVMToWorkspace();
        return;
    }
    if (session_->clearAllCalled) {
        scope->clearAll();
        syncScopeClearAll_(scope);
        session_->clearAllCalled = false;
    }
    for (const auto &[name, val] : vm_->lastVarMap()) {
        if (val.isUnset() || val.isDeleted()) {
            scope->remove(name);
            writeThroughScopeVar_(scope, name, val);
            continue;
        }
        scope->set(name, val);
        writeThroughScopeVar_(scope, name, val);
    }
}

Value Engine::runAstInScope_(ASTNode *ast, const keel::Arc<const keel::String> &src, Environment *scope)
{
    auto callerSnapshot = vm_->snapshotFrameVars(scope);
    scope->forEachLocal([&](const keel::String &n, const Value &v) {
        if (v.isUnset() || v.isDeleted()) return;
        callerSnapshot.try_insert(n.clone(), v);
    });
    keel::HashMap<keel::String, Value> *callerDynPtr =
        callerSnapshot.empty() ? nullptr : &callerSnapshot;

    bool prevClearAll = session_->clearAllCalled;
    struct ScopedEvalGuard {
        Engine *eng;
        bool prevClearAll;
        ~ScopedEvalGuard() {
            eng->session_->clearAllCalled = prevClearAll;
        }
    } guard{this, prevClearAll};

    session_->clearAllCalled = false;
    vm_->clearLastVarMap();

    struct EnvCompileScopeView final : CompileScopeView
    {
        Environment *env = nullptr;
        const keel::HashMap<keel::String, Value> *callerDynVars = nullptr;

        EnvCompileScopeView(Environment *e,
                            const keel::HashMap<keel::String, Value> *d) noexcept
            : env(e)
            , callerDynVars(d)
        {}

        const Value *lookup(keel::StringRef name) const override
        {
            if (callerDynVars) {
                if (const Value *v = callerDynVars->get(name))
                    return v;
            }
            return env ? env->get(name) : nullptr;
        }
    } scopeView{scope, callerDynPtr};

    CompileContext cctx{&scopeView};
    auto chunk = compiler_->compile(ast, src, cctx);

    Value result;
    try {
        result = vm_->executeInScope(chunk, scope, callerDynPtr);
        syncVMToScope(scope);
    } catch (...) {
        syncVMToScope(scope);
        throw;
    }
    return result;
}

Value Engine::eval(keel::StringRef code, Environment *scope,
                   bool suppressTopLevelDisplay)
{
    return evalScopeImpl_(code, scope, suppressTopLevelDisplay, nullptr);
}

Value Engine::evalScopeImpl_(keel::StringRef code, Environment *scope,
                             bool suppressTopLevelDisplay,
                             keel::String *outFileEntry)
{
    checkCancelled();
    if (!scope || scope == workspaceEnv_.get())
        return evalBaseImpl_(code, suppressTopLevelDisplay, outFileEntry);

    auto ast = parseCode_(code);
    if (outFileEntry)
        *outFileEntry = keel::String::from(primaryEntryPointOfAst(ast.get()));
    auto src = keel::make_arc<const keel::String>(keel::String::from(code));
    if (suppressTopLevelDisplay)
        markTopLevelSuppressed(ast.get());

    return runAstInScope_(ast.get(), src, scope);
}

Value Engine::evalFileSource(keel::StringRef code, Environment *scope,
                             bool suppressEntryDisplay)
{
    keel::String entry;
    Value res = evalScopeImpl_(code, scope, /*suppressTopLevelDisplay=*/false, &entry);
    if (!entry.empty()) {
        if (suppressEntryDisplay)
            entry.push_back(';');
        return eval(entry.as_ref(), scope, suppressEntryDisplay);
    }
    return res;
}

namespace {

struct EvalTempGuard
{
    Engine &eng;
    Environment *scope;
    bool isBase;
    const keel::Array<keel::String> &names;

    ~EvalTempGuard()
    {
        if (!scope) return;
        for (const auto &nm : names) {
            scope->remove(nm);
            if (!isBase)
                EngineAccess::syncEnvRemovalsToFrame(eng, scope);
        }
    }
};

} // namespace

void Engine::evalMulti(keel::StringRef code, Environment *scope, keel::usize nargout,
                       keel::MutArrayRef<Value> outs, bool suppressTopLevelDisplay)
{
    if (nargout <= 1u) {
        Value res = eval(code, scope, suppressTopLevelDisplay);
        if (!outs.empty()) outs[0] = keel::move(res);
        return;
    }

    auto ast = parseCode_(code);
    auto src = keel::make_arc<const keel::String>(keel::String::from(code));
    if (!ast || ast->type != NodeType::BLOCK || ast->children.empty())
        throw numkit::Error("Too many output arguments.");

    ASTNode *last = ast->children.back().get();
    if (!last || last->type != NodeType::EXPR_STMT || last->children.empty())
        throw numkit::Error("Too many output arguments.");

    if (suppressTopLevelDisplay)
        markTopLevelSuppressed(ast.get());

    ASTNodePtr rhs = keel::move(last->children[0]);
    if (rhs->type == NodeType::IDENTIFIER) {
        auto callNode = keel::make_unique<ASTNode>(NodeType::CALL);
        callNode->line = rhs->line;
        callNode->col = rhs->col;
        callNode->children.push_back(keel::move(rhs));
        rhs = keel::move(callNode);
    }

    keel::Array<keel::String> tmpNames;
    tmpNames.reserve(nargout);
    for (keel::usize k = 0u; k < nargout; ++k)
        tmpNames.push_back(keel::format("__nk_eval_out_{}_{}__", evalEntryDepth_, k));

    last->type = NodeType::MULTI_ASSIGN;
    last->children.clear();
    last->children.push_back(keel::move(rhs));
    last->returnNames = tmpNames.clone();
    last->lhsTargets.clear();
    last->suppressOutput = true;
    last->captureResult = false;

    const bool isBase = (!scope || scope == workspaceEnv_.get());
    Environment *targetScope = isBase ? workspaceEnv_.get() : scope;
    EvalTempGuard cleaner{*this, targetScope, isBase, tmpNames};

    if (isBase) {
        checkCancelledNow();
        if (callerDepth() == 0)
            session_->lastErrorStack.clear();
        refreshStaleMFiles();
        if (vm_)
            vm_->flushWorkspaceFrame();
        rewriteVarHeadedCommands(ast.get());
        runOneChunk(ast.get(), src);
    } else {
        checkCancelled();
        runAstInScope_(ast.get(), src, scope);
    }

    for (keel::usize k = 0u; k < nargout; ++k) {
        const Value *vp = targetScope->get(tmpNames[k]);
        if (!vp || vp->isUnset())
            throw numkit::Error("Too many output arguments.");
        if (k < outs.size())
            outs[k] = *vp;
    }
}
} // namespace numkit
