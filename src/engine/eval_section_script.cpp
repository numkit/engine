// src/engine/eval_section_script.cpp
// Safe evaluation, section execution, debug chunk recompilation, and single-fiber script compilation.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "common/code_registry.hpp"
#include "common/debug_hook.hpp"
#include "common/environment.hpp"
#include "common/user_function.hpp"
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include "vm/vm.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

const UserFunction *findUserFunctionForDebugRecompile(EngineImpl &ei, keel::StringRef name)
{
    if (const UserFunction *uf = ei.funcs->lookupUserFunctionLocal(name))
        return uf;
    const keel::usize gt = name.find('>');
    if (gt != keel::kInvalidIndex) {
        const keel::StringRef clsName = name.substr(0u, gt);
        const keel::StringRef memName = name.substr(gt + 1u);
        if (const auto *dp = ei.classes->state().classDefs.get(clsName)) {
            const ClassDefDesc &desc = **dp;
            if (desc.ctor && desc.ctor->name == name)
                return desc.ctor.get();
            if (const auto *mp = desc.methods.get(memName))
                return mp->get();
            if (memName.starts_with("get.")) {
                if (const auto *gp = desc.getters.get(memName.substr(4u)))
                    return gp->get();
            }
            if (memName.starts_with("set.")) {
                if (const auto *sp = desc.setters.get(memName.substr(4u)))
                    return sp->get();
            }
            if (const auto *st = desc.statics.get(memName); st && st->uf)
                return st->uf.get();
        }
    }
    return nullptr;
}

bool isFunctionOrClassAst(const ASTNode *ast) noexcept
{
    if (!ast)
        return false;
    if (ast->type == NodeType::FUNCTION_DEF || ast->type == NodeType::CLASSDEF_DEF)
        return true;
    if (ast->type == NodeType::BLOCK) {
        bool hasFunc = false;
        bool hasClass = false;
        bool hasStmt = false;
        for (const auto &c : ast->children) {
            if (!c)
                continue;
            if (c->type == NodeType::FUNCTION_DEF)
                hasFunc = true;
            else if (c->type == NodeType::CLASSDEF_DEF)
                hasClass = true;
            else
                hasStmt = true;
        }
        return hasClass || (hasFunc && !hasStmt);
    }
    return false;
}

keel::Arc<BytecodeChunk> compileScriptChunkInScope(
    EngineImpl &ei,
    const ASTNode *astRaw,
    keel::Arc<const keel::String> srcArc,
    keel::StringRef fsName,
    keel::StringRef scriptDir,
    keel::StringRef scriptFile,
    Environment *callerScope,
    const keel::HashMap<keel::String, Value> *callerVars,
    bool &outOpenedScriptScope)
{
    outOpenedScriptScope = false;
    ASTNodePtr ast = cloneNode(astRaw);
    if (!ast)
        return {};

    bool hasLocalFuncs = false;
    if (ast->type == NodeType::BLOCK) {
        for (const auto &c : ast->children) {
            if (c && c->type == NodeType::FUNCTION_DEF) {
                hasLocalFuncs = true;
                break;
            }
        }
    }

    ei.session->pushScriptOrigin(fsName, scriptDir, scriptFile);
    if (hasLocalFuncs) {
        ei.eval->beginScript(nullptr, nullptr);
        outOpenedScriptScope = true;
    }

    BytecodeChunk compiled;
    try {
        if (hasLocalFuncs && ast->type == NodeType::BLOCK) {
            for (const auto &c : ast->children) {
                if (c && c->type == NodeType::FUNCTION_DEF)
                    ei.compiler->registerFunction(c.get(), srcArc);
            }
        }
        ei.eval->rewriteVarHeadedCommands(ast.get());

        struct ScriptScopeView final : CompileScopeView
        {
            Environment *env = nullptr;
            const keel::HashMap<keel::String, Value> *vars = nullptr;

            ScriptScopeView(Environment *e, const keel::HashMap<keel::String, Value> *v) noexcept
                : env(e), vars(v)
            {}

            const Value *lookup(keel::StringRef nm) const override
            {
                if (vars) {
                    if (const Value *vp = vars->get(nm))
                        return vp;
                }
                return env ? env->get(nm) : nullptr;
            }

            bool copyScopeGlobalNames(keel::Array<keel::String> &out) const override
            {
                if (!env)
                    return false;
                for (const auto &g : env->globalNames())
                    out.push_back(g.clone());
                return true;
            }
        } scopeView{callerScope, callerVars};

        CompileContext cctx{&scopeView};
        compiled = ei.compiler->compile(ast.get(), keel::move(srcArc), cctx);
    } catch (...) {
        if (outOpenedScriptScope) {
            ei.eval->endScript();
            outOpenedScriptScope = false;
        }
        ei.session->popScriptOrigin();
        throw;
    }
    ei.session->popScriptOrigin();
    compiled.originKnown = true;
    compiled.originFs = keel::String::from(fsName);
    compiled.originDir = keel::String::from(scriptDir);
    compiled.originFile = keel::String::from(scriptFile);
    compiled.name = keel::String::from("<script>");
    return keel::make_arc<BytecodeChunk>(keel::move(compiled));
}

} // namespace

Engine::EvalResult EvalDriver::evalSafeImpl(keel::StringRef code, bool asFile, bool suppressEntryDisplay)
{
    Engine::EvalResult r;
    auto fillErrorFile = [&]() {
        if (!r.errorStack.empty() && !r.errorStack[0].file.empty()) {
            r.errorFile = r.errorStack[0].file.clone();
        } else if (const keel::String *sf = eng_.session->currentScriptFile(); sf && !sf->empty()) {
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
        r.errorStack = eng_.session->takeLastErrorStack();
        fillErrorFile();
    } catch (const keel::Exception &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorStack = eng_.session->takeLastErrorStack();
        fillErrorFile();
    } catch (...) {
        r.ok = false;
        r.errorMessage.assign("Unknown exception");
        r.errorStack = eng_.session->takeLastErrorStack();
        fillErrorFile();
    }
    return r;
}

Engine::EvalResult EvalDriver::evalSafe(keel::StringRef code)
{
    return evalSafeImpl(code, /*asFile=*/false, /*suppressEntryDisplay=*/false);
}

Engine::EvalResult EvalDriver::evalFileSourceSafe(keel::StringRef code, bool suppressEntryDisplay)
{
    return evalSafeImpl(code, /*asFile=*/true, suppressEntryDisplay);
}

void EvalDriver::registerLocalFunctionsFromContext(keel::StringRef fullFileContext)
{
    if (fullFileContext.empty() || !eng_.compiler)
        return;
    ASTNodePtr ctxAst;
    try {
        Lexer lexer(fullFileContext, 1);
        auto tokens = lexer.tokenize();
        Parser parser(keel::move(tokens));
        ctxAst = parser.parse();
    } catch (...) {
        return;
    }
    if (!ctxAst || ctxAst->type != NodeType::BLOCK)
        return;
    bool hasFunc = false;
    bool hasStmt = false;
    for (const auto &c : ctxAst->children) {
        if (!c)
            continue;
        if (c->type == NodeType::FUNCTION_DEF)
            hasFunc = true;
        else
            hasStmt = true;
    }
    if (!hasFunc || !hasStmt)
        return;
    auto ctxSrc = keel::make_arc<const keel::String>(keel::String::from(fullFileContext));
    for (const auto &c : ctxAst->children) {
        if (c && c->type == NodeType::FUNCTION_DEF)
            eng_.compiler->registerFunction(c.get(), ctxSrc);
    }
}

Engine::EvalResult EvalDriver::evalSectionSafe(keel::StringRef snippet, keel::i32 firstLine,
                                               keel::StringRef fullFileContext)
{
    Engine::EvalResult r;
    auto fillErrorFile = [&]() {
        if (!r.errorStack.empty() && !r.errorStack[0].file.empty()) {
            r.errorFile = r.errorStack[0].file.clone();
        } else if (const keel::String *sf = eng_.session->currentScriptFile(); sf && !sf->empty()) {
            r.errorFile = sf->clone();
        }
    };
    const keel::i32 effLine = (firstLine >= 1) ? firstLine : 1;
    try {
        eng_.session->checkCancelledNow();
        if (callerDepth() == 0)
            eng_.session->clearLastErrorStack();
        eng_.mfiles->refreshStaleMFiles();
        if (eng_.vm)
            eng_.vm->flushWorkspaceFrame();

        auto ast = parseCode(snippet, effLine);
        auto src = keel::make_arc<const keel::String>(keel::String::from(snippet));
        const bool hasContext = !fullFileContext.empty();
        if (hasContext)
            beginScript(ast.get(), src);
        struct SectionScriptGuard
        {
            EvalDriver &ed;
            bool armed;
            ~SectionScriptGuard()
            {
                if (armed)
                    ed.endScript();
            }
        } secGuard{*this, hasContext};
        if (hasContext)
            registerLocalFunctionsFromContext(fullFileContext);
        rewriteVarHeadedCommands(ast.get());

        auto &sess = *eng_.session;
        sess.resetClearAllFlag();
        eng_.vm->clearLastVarMap();
        auto chunk = eng_.compiler->compile(ast.get(), src);
        chunk.sourceBaseLine = keel::as<keel::u32>(effLine);

        auto updateTopLevelGlobals = [&]() {
            for (auto &g : chunk.ownGlobalDecls) {
                sess.workspaceEnv().declareGlobal(g);
                if (!sess.globalsEnv().get(g))
                    sess.globalsEnv().set(g, Value::Empty);
            }
        };

        try {
            r.value = eng_.vm->execute(chunk);
            syncVMToWorkspace();
            updateTopLevelGlobals();
        } catch (...) {
            syncVMToWorkspace();
            updateTopLevelGlobals();
            throw;
        }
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
        r.errorStack = eng_.session->takeLastErrorStack();
        fillErrorFile();
    } catch (const keel::Exception &e) {
        r.ok = false;
        r.errorMessage.assign(e.what());
        r.errorStack = eng_.session->takeLastErrorStack();
        fillErrorFile();
    } catch (...) {
        r.ok = false;
        r.errorMessage.assign("Unknown exception");
        r.errorStack = eng_.session->takeLastErrorStack();
        fillErrorFile();
    }
    return r;
}

keel::Arc<BytecodeChunk> EvalDriver::ensureUnfusedChunkForDebug(const BytecodeChunk &chunk) const
{
    if (!eng_.compiler || !eng_.session->debugHook() || !chunk.hasBlockFusion || chunk.name.empty())
        return {};
    const UserFunction *uf = findUserFunctionForDebugRecompile(eng_, chunk.name.as_ref());
    if (!uf || !uf->body)
        return {};

    ASTNode fn(NodeType::FUNCTION_DEF);
    fn.strValue = uf->name.clone();
    fn.paramNames = uf->params.clone();
    fn.returnNames = uf->returns.clone();
    fn.line = uf->defLine;
    fn.col = uf->defCol;
    fn.endLine = uf->defEndLine;
    fn.children.push_back(cloneNode(uf->body.get()));

    CompileOrigin origin{
        chunk.originKnown || uf->originKnown,
        chunk.originKnown ? chunk.originFs.clone() : uf->sourceFs.clone(),
        chunk.originKnown ? chunk.originDir.clone() : uf->sourceDir.clone(),
        chunk.originKnown ? chunk.originFile.clone() : uf->sourceFile.clone(),
        uf->fileSubfuncs ? uf->fileSubfuncs : chunk.fileSubfuncs,
    };
    keel::Arc<const keel::String> effSrc = uf->sourceCode ? uf->sourceCode : chunk.sourceCode;
    BytecodeChunk recompiled = eng_.compiler->compileFunction(&fn, effSrc, origin);
    recompiled.name = chunk.name.clone();
    recompiled.originKnown = origin.known;
    recompiled.originFs = origin.fsName.clone();
    recompiled.originDir = origin.scriptDir.clone();
    recompiled.originFile = origin.scriptFile.clone();
    recompiled.fileSubfuncs = origin.fileSubfuncs;

    auto newArc = keel::make_arc<BytecodeChunk>(keel::move(recompiled));
    if (eng_.codeReg) {
        if (const auto *scriptMap = eng_.codeReg->scriptLocalMapPtr();
            eng_.codeReg->inScriptScope() && scriptMap && scriptMap->contains(chunk.name)) {
            eng_.codeReg->putInCurrentScope(chunk.name.clone(), newArc);
        } else {
            eng_.codeReg->putWorkspace(chunk.name.clone(), newArc);
        }
    }
    eng_.bumpCallCacheEpoch();
    return newArc;
}

keel::Arc<BytecodeChunk> EvalDriver::compileNestedScriptMFile(
    keel::StringRef name,
    Environment *callerScope,
    const keel::HashMap<keel::String, Value> *callerVars,
    keel::String &outLeafName,
    bool &outOpenedScriptScope) const
{
    outOpenedScriptScope = false;
    eng_.mfiles->refreshStaleMFiles();
    const auto *ce = eng_.mfiles->state().mFileCache.get(name);
    if (!ce || !ce->isScript || !ce->sourceCode)
        return {};
    outLeafName = ce->scriptLeafName.clone();
    auto ast = eng_.eval->parseCode(ce->sourceCode->as_ref());
    if (!ast)
        return {};
    return compileScriptChunkInScope(
        eng_, ast.get(), ce->sourceCode,
        ce->originFs.as_ref(), ce->originDir.as_ref(), ce->originFile.as_ref(),
        callerScope, callerVars, outOpenedScriptScope);
}

keel::Arc<BytecodeChunk> EvalDriver::compileRunScriptFile(
    keel::StringRef userPath,
    Environment *callerScope,
    const keel::HashMap<keel::String, Value> *callerVars,
    bool &outNotScript,
    bool &outOpenedScriptScope) const
{
    outNotScript = false;
    outOpenedScriptScope = false;
    auto rp = eng_.session->resolvePath(userPath);
    if ((!rp.fs || !rp.fs->exists(rp.path.as_ref())) && !userPath.ends_with(".m")) {
        auto rpM = eng_.session->resolvePath(keel::format("{}.m", userPath).as_ref());
        if (rpM.fs && rpM.fs->exists(rpM.path.as_ref()))
            rp = keel::move(rpM);
    }
    if (!rp.fs || !rp.fs->exists(rp.path.as_ref()))
        throw numkit::Error(keel::format("run: file not found: {}", userPath).c_str());

    const keel::String canonPath = rp.fs->canonicalPath(rp.path.as_ref());
    keel::String scriptDir;
    {
        keel::StringRef rpPath = canonPath.as_ref();
        keel::usize slash = keel::kInvalidIndex;
        for (keel::usize i = rpPath.size(); i > 0u; --i) {
            if (rpPath[i - 1u] == '/' || rpPath[i - 1u] == '\\') {
                slash = i - 1u;
                break;
            }
        }
        if (slash == 0u)
            scriptDir.push_back(rpPath[0u]);
        else if (slash != keel::kInvalidIndex)
            scriptDir.assign(rpPath.substr(0u, slash));
    }

    auto srcArc = keel::make_arc<const keel::String>(rp.fs->readFile(rp.path.as_ref()));
    auto ast = eng_.eval->parseCode(srcArc->as_ref());
    if (!ast || isFunctionOrClassAst(ast.get())) {
        outNotScript = true;
        return {};
    }
    return compileScriptChunkInScope(
        eng_, ast.get(), keel::move(srcArc),
        rp.fs->name().as_ref(), scriptDir.as_ref(), canonPath.as_ref(),
        callerScope, callerVars, outOpenedScriptScope);
}

} // namespace numkit
