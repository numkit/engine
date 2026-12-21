// src/engine/vm_host.cpp
#include "vm/vm_host.hpp"
#include "common/code_registry.hpp"
#include "common/debug_hook.hpp"
#include "common/environment.hpp"
#include "compiler/compiler.hpp"
#include "engine/class_system.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"

namespace numkit {

VmHost::VmHost(Engine &engine, const CodeRegistry &codeReg) noexcept
    : eng_(engine)
    , pluginCtx_(&engine)
    , alloc_(engine.allocator())
    , code_(codeReg)
{}

void VmHost::checkCancelled() const
{
    engineImpl(eng_).session->checkCancelled();
}

keel::i32 VmHost::maxRecursionDepth() const noexcept
{
    return engineImpl(eng_).session->maxRecursionDepth();
}

Environment &VmHost::workspaceEnv() const
{
    return engineImpl(eng_).session->workspaceEnv();
}

Environment &VmHost::constantsEnv() const
{
    return engineImpl(eng_).session->constantsEnv();
}

bool VmHost::isReservedName(keel::StringRef name) const
{
    return engineImpl(eng_).session->isReservedName(name);
}

Environment &VmHost::globalsEnv() const
{
    return engineImpl(eng_).session->globalsEnv();
}

const keel::Arc<Environment> &VmHost::globalsEnvPtr() const
{
    return engineImpl(eng_).session->globalsEnvArc();
}

keel::HashMap<keel::String, Value> &VmHost::persistentBucket(keel::StringRef funcName)
{
    return engineImpl(eng_).funcs->persistentBucket(funcName);
}

const keel::Arc<keel::HashMap<keel::String, Value>> &
VmHost::persistentBucketPtr(keel::StringRef funcName)
{
    return engineImpl(eng_).funcs->persistentBucketPtr(funcName);
}

DebugHook *VmHost::debugHook() const noexcept
{
    return engineImpl(eng_).session->debugHook();
}

bool VmHost::hasPendingFinalizers() const noexcept
{
    return engineImpl(eng_).classes->hasPendingFinalizers();
}

void VmHost::drainUnreferencedFinalizers()
{
    engineImpl(eng_).classes->drainUnreferencedFinalizers();
}

bool VmHost::fusionEnabled() const
{
    return engineImpl(eng_).session->fusionEnabled();
}

const keel::Array<FusionRule> &VmHost::fusionRules() const
{
    return engineImpl(eng_).session->fusionRules();
}

bool VmHost::execTreeFusion(keel::usize planId, const Value *operands, keel::usize nOperands,
                            Value &out, keel::Allocator *mr) const
{
    return engineImpl(eng_).session->execTreeFusion(planId, operands, nOperands, out, mr);
}

void VmHost::noteFusionHit()
{
    engineImpl(eng_).session->noteFusionHit();
}

bool VmHost::hasTieredJitHook() const noexcept
{
    return engineImpl(eng_).session->hasTieredJitHook();
}

bool VmHost::hasTieredJitSlowHook() const noexcept
{
    return static_cast<bool>(engineImpl(eng_).session->tieredJitHook());
}

bool VmHost::invokeTieredJit(keel::StringRef funcName, keel::StringRef sourceText,
                             keel::u64 sourceFp, keel::ArrayRef<Value> args,
                             keel::usize nargout, keel::MutArrayRef<Value> outs) const
{
    const auto &ses = *engineImpl(eng_).session;
    if (const auto &fast = ses.tieredJitFastHook())
        return fast(eng_, funcName, sourceText, sourceFp, args, nargout, outs);
    if (const auto &slow = ses.tieredJitHook())
        return slow(eng_, funcName, sourceText, args, nargout, outs);
    return false;
}

bool VmHost::invokeTieredJitTransposed(keel::StringRef funcName, keel::StringRef sourceText,
                                       keel::ArrayRef<Value> args, keel::usize nargout,
                                       keel::MutArrayRef<Value> outs) const
{
    const auto &slow = engineImpl(eng_).session->tieredJitHook();
    return slow ? slow(eng_, funcName, sourceText, args, nargout, outs) : false;
}

const BuiltinClass *VmHost::findClass(keel::StringRef name) const
{
    return engineImpl(eng_).classes->findClass(name);
}

const ExternalFunc *VmHost::findExternal(keel::StringRef name, const Environment *env) const
{
    return engineImpl(eng_).mfiles->findExternal(name, env);
}

bool VmHost::hasExternalFunction(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->hasExternalFunction(name);
}

bool VmHost::hasFunction(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->hasFunction(name);
}

keel::String VmHost::formatUndefinedFunctionError(keel::StringRef funcName, keel::StringRef baseMsg) const
{
    return engineImpl(eng_).funcs->formatUndefinedFunctionError(funcName, baseMsg);
}

CallbackBuiltin *VmHost::callbackBuiltin(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->callbackBuiltin(name);
}

const UserFunction *VmHost::lookupUserFunction(keel::StringRef name, const Environment *env) const
{
    return engineImpl(eng_).mfiles->lookupUserFunction(name, env);
}

const UserFunction *VmHost::lookupUserFunctionLocal(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->lookupUserFunctionLocal(name);
}

VmResolvedCallable VmHost::resolveCallable(
    keel::StringRef name, const Environment *env,
    const keel::HashMap<keel::String, keel::String> *fileSubfuncs) const
{
    const auto r = engineImpl(eng_).eval->resolveCallable(name, env, fileSubfuncs);
    static_assert(keel::as<keel::u8>(ResolvedCallable::Kind::None) == 0u);
    return {
        static_cast<VmResolvedCallable::Kind>(r.kind),
        r.userFunc,
        r.extFunc,
        r.builtinClass,
    };
}

VmResolvedHandle VmHost::resolveFuncHandle(
    keel::StringRef name, const Environment *env,
    const keel::HashMap<keel::String, keel::String> *fileSubfuncs,
    bool includeCompiled) const
{
    const auto r = engineImpl(eng_).eval->resolveFuncHandle(name, env, fileSubfuncs, includeCompiled);
    return {
        static_cast<VmResolvedHandle::Kind>(r.kind),
        r.chunk,
        r.userFunc,
        r.extFunc,
        r.builtinClass,
    };
}

sys::BinaryOpFn VmHost::findBinaryOpFn(keel::StringRef op) const noexcept
{
    if (const auto *fn = engineImpl(eng_).session->state().binaryOpFns.get(op))
        return *fn;
    return nullptr;
}

sys::UnaryOpFn VmHost::findUnaryOpFn(keel::StringRef op) const noexcept
{
    if (const auto *fn = engineImpl(eng_).session->state().unaryOpFns.get(op))
        return *fn;
    return nullptr;
}

Value VmHost::callMtimesTransposed(const Value &a, keel::u8 trA, const Value &b, keel::u8 trB,
                                   keel::Allocator *mr) const
{
    return engineImpl(eng_).session->callMtimesTransposed(a, trA, b, trB, mr);
}

Value VmHost::callMtimesAccumulate(Value &acc, bool isAdd, const Value &a, keel::u8 trA,
                                   const Value &b, keel::u8 trB, keel::Allocator *mr) const
{
    return engineImpl(eng_).session->callMtimesAccumulate(acc, isAdd, a, trA, b, trB, mr);
}

bool VmHost::tryObjectSubsref(Value &self, keel::ArrayRef<Value> args, keel::usize nargout,
                              Value &out, Environment *env) const
{
    return engineImpl(eng_).classes->tryObjectSubsref(self, args, nargout, out, env);
}

const UserFunction *VmHost::classCtor(keel::StringRef className) const
{
    return engineImpl(eng_).classes->classCtor(className);
}

const UserFunction *VmHost::classGetter(keel::StringRef className, keel::StringRef prop) const
{
    return engineImpl(eng_).classes->classGetter(className, prop);
}

const UserFunction *VmHost::classSetter(keel::StringRef className, keel::StringRef prop) const
{
    return engineImpl(eng_).classes->classSetter(className, prop);
}

void VmHost::enforceCtorAccess(keel::StringRef className) const
{
    engineImpl(eng_).classes->enforceCtorAccess(className);
}

void VmHost::enforceMethodAccess(keel::StringRef className, keel::StringRef method) const
{
    engineImpl(eng_).classes->enforceMethodAccess(className, method);
}

void VmHost::enforcePropGetAccess(keel::StringRef className, keel::StringRef prop) const
{
    engineImpl(eng_).classes->enforcePropGetAccess(className, prop);
}

void VmHost::enforcePropSetAccess(keel::StringRef className, keel::StringRef prop) const
{
    engineImpl(eng_).classes->enforcePropSetAccess(className, prop);
}

const BytecodeChunk *VmHost::ensureClassMethodChunk(const UserFunction &uf) const
{
    return engineImpl(eng_).classes->ensureClassMethodChunk(uf);
}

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

keel::Arc<BytecodeChunk> VmHost::ensureUnfusedChunkForDebug(const BytecodeChunk &chunk) const
{
    auto &ei = engineImpl(eng_);
    if (!ei.compiler || !ei.session->debugHook() || !chunk.hasBlockFusion || chunk.name.empty())
        return {};
    const UserFunction *uf = findUserFunctionForDebugRecompile(ei, chunk.name.as_ref());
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
    BytecodeChunk recompiled = ei.compiler->compileFunction(&fn, effSrc, origin);
    recompiled.name = chunk.name.clone();
    recompiled.originKnown = origin.known;
    recompiled.originFs = origin.fsName.clone();
    recompiled.originDir = origin.scriptDir.clone();
    recompiled.originFile = origin.scriptFile.clone();
    recompiled.fileSubfuncs = origin.fileSubfuncs;

    auto newArc = keel::make_arc<BytecodeChunk>(keel::move(recompiled));
    if (ei.codeReg) {
        if (const auto *scriptMap = ei.codeReg->scriptLocalMapPtr();
            ei.codeReg->inScriptScope() && scriptMap && scriptMap->contains(chunk.name)) {
            ei.codeReg->putInCurrentScope(chunk.name.clone(), newArc);
        } else {
            ei.codeReg->putWorkspace(chunk.name.clone(), newArc);
        }
    }
    ei.bumpCallCacheEpoch();
    return newArc;
}

bool VmHost::isScriptMFile(keel::StringRef name, const Environment *env,
                           keel::String *outLeafName) const
{
    auto &ei = engineImpl(eng_);
    if (env && env->hasAnyActiveImports())
        return false;
    if (const auto *ce = ei.mfiles->state().mFileCache.get(name); ce && ce->isScript) {
        if (outLeafName)
            *outLeafName = ce->scriptLeafName.clone();
        return true;
    }
    return false;
}

keel::Arc<BytecodeChunk> VmHost::compileNestedScriptMFile(
    keel::StringRef name,
    Environment *callerScope,
    const keel::HashMap<keel::String, Value> *callerVars,
    keel::String &outLeafName,
    bool &outOpenedScriptScope) const
{
    outOpenedScriptScope = false;
    auto &ei = engineImpl(eng_);
    ei.mfiles->refreshStaleMFiles();
    const auto *ce = ei.mfiles->state().mFileCache.get(name);
    if (!ce || !ce->isScript || !ce->sourceCode)
        return {};
    outLeafName = ce->scriptLeafName.clone();
    auto ast = ei.eval->parseCode(ce->sourceCode->as_ref());
    if (!ast)
        return {};
    return compileScriptChunkInScope(
        ei, ast.get(), ce->sourceCode,
        ce->originFs.as_ref(), ce->originDir.as_ref(), ce->originFile.as_ref(),
        callerScope, callerVars, outOpenedScriptScope);
}

keel::Arc<BytecodeChunk> VmHost::compileRunScriptFile(
    keel::StringRef userPath,
    Environment *callerScope,
    const keel::HashMap<keel::String, Value> *callerVars,
    bool &outNotScript,
    bool &outOpenedScriptScope) const
{
    outNotScript = false;
    outOpenedScriptScope = false;
    auto &ei = engineImpl(eng_);
    auto rp = ei.session->resolvePath(userPath);
    if ((!rp.fs || !rp.fs->exists(rp.path.as_ref())) && !userPath.ends_with(".m")) {
        auto rpM = ei.session->resolvePath(keel::format("{}.m", userPath).as_ref());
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
    auto ast = ei.eval->parseCode(srcArc->as_ref());
    if (!ast || isFunctionOrClassAst(ast.get())) {
        outNotScript = true;
        return {};
    }
    return compileScriptChunkInScope(
        ei, ast.get(), keel::move(srcArc),
        rp.fs->name().as_ref(), scriptDir.as_ref(), canonPath.as_ref(),
        callerScope, callerVars, outOpenedScriptScope);
}

Value VmHost::constructChecked(const BuiltinClass *cls, keel::ArrayRef<Value> args, CallContext &ctx) const
{
    return engineImpl(eng_).classes->constructChecked(cls, args, ctx);
}

Value VmHost::makeDefaultInstance(keel::StringRef className) const
{
    return engineImpl(eng_).classes->makeDefaultInstance(className);
}

Value VmHost::superConstruct(keel::StringRef base, const Value &seed, keel::ArrayRef<Value> args) const
{
    return engineImpl(eng_).classes->superConstruct(base, seed, args);
}

keel::Array<Value> VmHost::superMethod(keel::StringRef base, keel::StringRef method,
                                       keel::ArrayRef<Value> args, keel::usize nout) const
{
    return engineImpl(eng_).classes->superMethod(base, method, args, nout);
}

bool VmHost::shouldBypassCustomSubs(keel::StringRef className) const
{
    return engineImpl(eng_).classes->shouldBypassCustomSubs(className);
}

bool VmHost::tryObjectSubsasgn(Value &self, keel::ArrayRef<Value> idxAndVal, Environment *env) const
{
    return engineImpl(eng_).classes->tryObjectSubsasgn(self, idxAndVal, env);
}

bool VmHost::tryObjectSubscriptAssign(keel::ArrayRef<Value> idxArgs, const Value &rhs,
                                      Environment *env, Value &out) const
{
    return engineImpl(eng_).classes->tryObjectSubscriptAssign(idxArgs, rhs, env, out);
}

bool VmHost::tryObjectBinaryOp(keel::StringRef op, const Value &lhs, const Value &rhs,
                               Environment *env, Value &out) const
{
    return engineImpl(eng_).classes->tryObjectBinaryOp(op, lhs, rhs, env, out);
}

bool VmHost::tryObjectUnaryOp(keel::StringRef op, const Value &operand,
                              Environment *env, Value &out) const
{
    return engineImpl(eng_).classes->tryObjectUnaryOp(op, operand, env, out);
}

const BytecodeChunk *VmHost::resolveBinaryOpChunk(keel::StringRef op, const Value &lhs,
                                                  const Value &rhs, keel::String &ownerClassOut) const
{
    return engineImpl(eng_).classes->resolveBinaryOpChunk(op, lhs, rhs, ownerClassOut);
}

const BytecodeChunk *VmHost::resolveUnaryOpChunk(keel::StringRef op, const Value &operand,
                                                 keel::String &ownerClassOut) const
{
    return engineImpl(eng_).classes->resolveUnaryOpChunk(op, operand, ownerClassOut);
}

const BytecodeChunk *VmHost::resolveSubsrefChunk(const Value &self, keel::ArrayRef<Value> idx,
                                                 keel::String &ownerClassOut,
                                                 keel::Array<Value> &argsOut) const
{
    return engineImpl(eng_).classes->resolveSubsrefChunk(self, idx, ownerClassOut, argsOut);
}

const BytecodeChunk *VmHost::resolveSubsasgnChunk(const Value &self, keel::ArrayRef<Value> idxAndVal,
                                                  keel::String &ownerClassOut,
                                                  keel::Array<Value> &argsOut) const
{
    return engineImpl(eng_).classes->resolveSubsasgnChunk(self, idxAndVal, ownerClassOut, argsOut);
}

const BytecodeChunk *VmHost::resolveSubsStructChunk(const Value &self, const Value &S, bool isAssign,
                                                    const Value &rhsVal, keel::String &ownerClassOut,
                                                    keel::Array<Value> &argsOut) const
{
    return engineImpl(eng_).classes->resolveSubsStructChunk(self, S, isAssign, rhsVal, ownerClassOut, argsOut);
}

keel::Array<Value> VmHost::evalSubsrefChain(const Value &obj, const Value &S, keel::usize nout,
                                            bool bypassCustom, Environment *env) const
{
    return engineImpl(eng_).classes->evalSubsrefChain(obj, S, nout, bypassCustom, env);
}

Value VmHost::evalSubsasgnChain(Value obj, const Value &S, const Value &rhsVal,
                                bool bypassCustom, Environment *env) const
{
    return engineImpl(eng_).classes->evalSubsasgnChain(keel::move(obj), S, rhsVal, bypassCustom, env);
}

Value VmHost::objectPropGet(const Value &obj, keel::StringRef name, Environment *env) const
{
    return engineImpl(eng_).classes->objectPropGet(obj, name, env);
}

void VmHost::objectPropSet(Value &objSlot, keel::StringRef name, const Value &rhs, Environment *env) const
{
    engineImpl(eng_).classes->objectPropSet(objSlot, name, rhs, env);
}

void VmHost::objectElemPropSet(Value &objSlot, keel::usize linearIdx, keel::StringRef name,
                               const Value &rhs, Environment *env) const
{
    engineImpl(eng_).classes->objectElemPropSet(objSlot, linearIdx, name, rhs, env);
}

bool VmHost::prepareObjectArrayStore(Value &dst, const Value &rhs) const
{
    return engineImpl(eng_).classes->prepareObjectArrayStore(dst, rhs);
}

void VmHost::objectStoreSlice(Value &dst, keel::ArrayRef<keel::Array<keel::usize>> perDim,
                              const Value &val, Environment *env) const
{
    engineImpl(eng_).classes->objectStoreSlice(dst, perDim, val, env);
}

void VmHost::displayObject(keel::StringRef name, const Value &obj) const
{
    engineImpl(eng_).classes->displayObject(name, obj);
}

keel::usize VmHost::scriptOriginDepth() const
{
    return engineImpl(eng_).session->scriptOriginDepth();
}

const keel::String *VmHost::currentScriptOrigin() const
{
    return engineImpl(eng_).session->currentScriptOrigin();
}

const keel::String *VmHost::currentScriptDir() const
{
    return engineImpl(eng_).session->currentScriptDir();
}

const keel::String *VmHost::currentScriptFile() const
{
    return engineImpl(eng_).session->currentScriptFile();
}

void VmHost::pushScriptOrigin(keel::StringRef fsName, keel::StringRef scriptDir, keel::StringRef scriptFile)
{
    engineImpl(eng_).session->pushScriptOrigin(fsName, scriptDir, scriptFile);
}

void VmHost::truncateScriptOrigins(keel::usize depth)
{
    engineImpl(eng_).session->truncateScriptOrigins(depth);
}

void VmHost::beginScriptScope() const
{
    engineImpl(eng_).eval->beginScript(nullptr, nullptr);
}

void VmHost::endScriptScope() const
{
    engineImpl(eng_).eval->endScript();
}

DisplayFormat VmHost::displayFormat() const noexcept
{
    return engineImpl(eng_).session->displayFormat();
}

void VmHost::outputText(keel::StringRef s)
{
    engineImpl(eng_).session->outputText(s);
}

Value VmHost::lastError() const
{
    return engineImpl(eng_).session->lastError();
}

void VmHost::setLastError(const Value &errStruct)
{
    engineImpl(eng_).session->setLastError(errStruct);
}

const keel::Array<CallStackFrame> &VmHost::lastErrorStack() const
{
    return engineImpl(eng_).session->lastErrorStack();
}

void VmHost::setLastErrorStack(keel::Array<CallStackFrame> stack) const
{
    engineImpl(eng_).session->setLastErrorStack(keel::move(stack));
}

keel::Array<CallStackFrame> VmHost::takeLastErrorStack() const
{
    return engineImpl(eng_).session->takeLastErrorStack();
}

void VmHost::recordLastError(keel::StringRef msg, keel::StringRef id,
                             keel::ArrayRef<CallStackFrame> stack) const
{
    engineImpl(eng_).session->recordLastError(msg, id, stack);
}

Value VmHost::takePendingThrowCause() const
{
    auto &ses = engineImpl(eng_).session->state();
    Value out = keel::move(ses.pendingThrowCause);
    ses.pendingThrowCause = Value();
    return out;
}

} // namespace numkit
