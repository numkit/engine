// src/engine/compile_host.cpp
#include <keel/core.h>
#include "engine/compile_host.hpp"
#include "common/user_function.hpp"
#include "engine/class_system.hpp"
#include "common/code_registry.hpp"
#include "engine/engine_impl.hpp"
#include "common/environment.hpp"
#include "engine/func_registry.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include <numkit/engine/engine.hpp>

namespace numkit {

keel::Allocator *EngineCompileHost::allocator() const noexcept
{
    return eng_.allocator();
}

keel::i32 EngineCompileHost::nextAnonFuncId() noexcept
{
    return engineImpl(eng_).session->anonNameCounter_.fetch_add(1, keel::MemoryOrder::Relaxed);
}

bool EngineCompileHost::isReservedName(keel::StringRef name) const
{
    return engineImpl(eng_).session->isReservedName(name);
}

const Value *EngineCompileHost::lookupWorkspaceVar(keel::StringRef name) const
{
    return engineImpl(eng_).session->getVariable(name);
}

const Value *EngineCompileHost::lookupConstantVar(keel::StringRef name) const
{
    return engineImpl(eng_).session->constantsEnv().get(name);
}

bool EngineCompileHost::hasWorkspaceVar(keel::StringRef name) const
{
    return engineImpl(eng_).session->workspaceEnv().get(name) != nullptr;
}

bool EngineCompileHost::hasWorkspaceLocalVar(keel::StringRef name) const
{
    return engineImpl(eng_).session->workspaceEnv().getLocal(name) != nullptr;
}

void EngineCompileHost::copyWorkspaceGlobalNames(keel::Array<keel::String> &out) const
{
    for (const auto &g : engineImpl(eng_).session->workspaceEnv().globalNames())
        out.push_back(g.clone());
}

bool EngineCompileHost::hasFunction(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->hasFunction(name);
}

bool EngineCompileHost::hasCallableName(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->hasCallableName(name);
}

bool EngineCompileHost::isKnownLeafName(keel::StringRef name) const
{
    return engineImpl(eng_).mfiles->isKnownLeafName(name);
}

bool EngineCompileHost::hasExternalFunction(keel::StringRef name) const
{
    return engineImpl(eng_).funcs->hasExternalFunction(name);
}

bool EngineCompileHost::hasBuiltinClass(keel::StringRef name) const
{
    return engineImpl(eng_).classes->findClass(name) != nullptr;
}

bool EngineCompileHost::hasBuiltinClassCtor(keel::StringRef name) const
{
    const BuiltinClass *kls = engineImpl(eng_).classes->findClass(name);
    return kls && kls->construct;
}

bool EngineCompileHost::hasClassCtor(keel::StringRef name) const
{
    return engineImpl(eng_).classes->classCtor(name) != nullptr;
}

bool EngineCompileHost::hasOrLoadUserFunctionInWorkspace(keel::StringRef name)
{
    auto &ei = engineImpl(eng_);
    return ei.mfiles->lookupUserFunction(name, &ei.session->workspaceEnv()) != nullptr;
}

bool EngineCompileHost::isVarDeclCommand(keel::StringRef name) const
{
    return engineImpl(eng_).session->isVarDeclCommand(name);
}

void EngineCompileHost::extractVarDeclCommandNames(keel::StringRef cmdName,
                                                   keel::ArrayRef<keel::StringRef> rawArgs,
                                                   keel::Array<keel::String> &out) const
{
    engineImpl(eng_).session->extractVarDeclCommandNames(cmdName, rawArgs, out);
}

bool EngineCompileHost::isDebugActive() const noexcept
{
    return engineImpl(eng_).session->debugController() != nullptr;
}

bool EngineCompileHost::fusionEnabled() const
{
    return engineImpl(eng_).session->fusionEnabled();
}

const keel::Array<FusionRule> &EngineCompileHost::fusionRules() const
{
    return engineImpl(eng_).session->fusionRules();
}

keel::Optional<TreeFusionMatch> EngineCompileHost::tryMatchTreeFusion(const ASTNode *node) const
{
    return engineImpl(eng_).session->tryMatchTreeFusion(node);
}

void EngineCompileHost::captureCurrentOrigin(UserFunction &uf) const
{
    engineImpl(eng_).session->captureScriptOrigin(uf);
}

bool EngineCompileHost::inScriptScope() const noexcept
{
    return codeReg_.inScriptScope();
}

keel::i32 EngineCompileHost::enterGlobalCompileScope() noexcept
{
    return codeReg_.enterGlobalScope();
}

void EngineCompileHost::leaveGlobalCompileScope(keel::i32 savedDepth) noexcept
{
    codeReg_.leaveGlobalScope(savedDepth);
}

const BytecodeChunk *EngineCompileHost::findCompiledChunk(keel::StringRef name) const noexcept
{
    return codeReg_.find(name);
}

void EngineCompileHost::publishWorkspaceChunk(keel::String name, keel::Arc<BytecodeChunk> chunk)
{
    codeReg_.putWorkspace(keel::move(name), keel::move(chunk));
}

const BytecodeChunk *EngineCompileHost::tryPublishWorkspaceChunk(keel::String name,
                                                                 keel::Arc<BytecodeChunk> chunk)
{
    return codeReg_.tryInsertWorkspace(keel::move(name), keel::move(chunk));
}

void EngineCompileHost::publishCurrentScopeChunk(keel::String name,
                                                 keel::Arc<BytecodeChunk> chunk)
{
    codeReg_.putInCurrentScope(keel::move(name), keel::move(chunk));
}

void EngineCompileHost::adoptUserFunction(keel::StringRef name, UserFunction uf, bool scriptScope)
{
    engineImpl(eng_).funcs->adoptUserFunction(name, keel::move(uf), scriptScope);
}

void EngineCompileHost::registerClassDef(const ASTNode *classNode)
{
    engineImpl(eng_).classes->registerClassDef(classNode);
}

} // namespace numkit
