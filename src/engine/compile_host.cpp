// src/engine/compile_host.cpp
#include <keel/core.h>
#include "engine/compile_host.hpp"
#include "common/user_function.hpp"
#include "engine/code_registry.hpp"
#include "engine/engine_internal.hpp"
#include "engine/environment.hpp"
#include <numkit/engine/engine.hpp>

namespace numkit {

keel::Allocator *EngineCompileHost::allocator() const noexcept
{
    return eng_.allocator();
}

keel::i32 EngineCompileHost::nextAnonFuncId() noexcept
{
    return eng_.anonNameCounter_.fetch_add(1, keel::MemoryOrder::Relaxed);
}

bool EngineCompileHost::isReservedName(keel::StringRef name) const
{
    return eng_.isReservedName(name);
}

const Value *EngineCompileHost::lookupWorkspaceVar(keel::StringRef name) const
{
    return eng_.getVariable(name);
}

const Value *EngineCompileHost::lookupConstantVar(keel::StringRef name) const
{
    return eng_.constantsEnv_->get(name);
}

bool EngineCompileHost::hasWorkspaceVar(keel::StringRef name) const
{
    return eng_.workspaceEnv_->get(name) != nullptr;
}

bool EngineCompileHost::hasWorkspaceLocalVar(keel::StringRef name) const
{
    return eng_.workspaceEnv_->getLocal(name) != nullptr;
}

void EngineCompileHost::copyWorkspaceGlobalNames(keel::Array<keel::String> &out) const
{
    for (const auto &g : eng_.workspaceEnv_->globalNames())
        out.push_back(g.clone());
}

bool EngineCompileHost::hasFunction(keel::StringRef name) const
{
    return eng_.hasFunction(name);
}

bool EngineCompileHost::hasCallableName(keel::StringRef name) const
{
    return eng_.hasCallableName(name);
}

bool EngineCompileHost::isKnownLeafName(keel::StringRef name) const
{
    return eng_.isKnownLeafName(name);
}

bool EngineCompileHost::hasExternalFunction(keel::StringRef name) const
{
    return eng_.hasExternalFunction(name);
}

bool EngineCompileHost::hasBuiltinClass(keel::StringRef name) const
{
    return eng_.findClass(name) != nullptr;
}

bool EngineCompileHost::hasBuiltinClassCtor(keel::StringRef name) const
{
    const BuiltinClass *kls = eng_.findClass(name);
    return kls && kls->construct;
}

bool EngineCompileHost::hasClassCtor(keel::StringRef name) const
{
    return eng_.classCtor(name) != nullptr;
}

bool EngineCompileHost::hasOrLoadUserFunctionInWorkspace(keel::StringRef name)
{
    return eng_.lookupUserFunction(name, eng_.workspaceEnv_.get()) != nullptr;
}

bool EngineCompileHost::isVarDeclCommand(keel::StringRef name) const
{
    return eng_.isVarDeclCommand(name);
}

void EngineCompileHost::extractVarDeclCommandNames(keel::StringRef cmdName,
                                                   keel::ArrayRef<keel::StringRef> rawArgs,
                                                   keel::Array<keel::String> &out) const
{
    eng_.extractVarDeclCommandNames(cmdName, rawArgs, out);
}

bool EngineCompileHost::isDebugActive() const noexcept
{
    return EngineAccess::debugController(eng_) != nullptr;
}

bool EngineCompileHost::fusionEnabled() const
{
    return eng_.fusionEnabled();
}

const keel::Array<FusionRule> &EngineCompileHost::fusionRules() const
{
    return eng_.fusionRules();
}

keel::Optional<TreeFusionMatch> EngineCompileHost::tryMatchTreeFusion(const ASTNode *node) const
{
    return eng_.tryMatchTreeFusion(node);
}

void EngineCompileHost::captureCurrentOrigin(UserFunction &uf) const
{
    eng_.captureScriptOrigin(uf);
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
    eng_.adoptUserFunction(name, keel::move(uf), scriptScope);
}

void EngineCompileHost::registerClassDef(const ASTNode *classNode)
{
    eng_.registerClassDef(classNode);
}

} // namespace numkit
