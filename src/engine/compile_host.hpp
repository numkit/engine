// src/engine/compile_host.hpp
#pragma once

#include "compiler/compile_host.hpp"

namespace numkit {

class CodeRegistry;
class Engine;

class EngineCompileHost final : public CompileHost
{
public:
    EngineCompileHost(Engine &eng, CodeRegistry &codeReg) noexcept
        : eng_(eng)
        , codeReg_(codeReg)
    {}

    keel::Allocator *allocator() const noexcept override;
    keel::i32 nextAnonFuncId() noexcept override;

    bool isReservedName(keel::StringRef name) const override;
    const Value *lookupWorkspaceVar(keel::StringRef name) const override;
    const Value *lookupConstantVar(keel::StringRef name) const override;
    bool hasWorkspaceVar(keel::StringRef name) const override;
    bool hasWorkspaceLocalVar(keel::StringRef name) const override;
    void copyWorkspaceGlobalNames(keel::Array<keel::String> &out) const override;

    bool hasFunction(keel::StringRef name) const override;
    bool hasCallableName(keel::StringRef name) const override;
    bool isKnownLeafName(keel::StringRef name) const override;
    bool hasExternalFunction(keel::StringRef name) const override;
    bool hasBuiltinClass(keel::StringRef name) const override;
    bool hasBuiltinClassCtor(keel::StringRef name) const override;
    bool hasClassCtor(keel::StringRef name) const override;
    bool hasOrLoadUserFunctionInWorkspace(keel::StringRef name) override;

    bool isVarDeclCommand(keel::StringRef name) const override;
    void extractVarDeclCommandNames(keel::StringRef cmdName,
                                    keel::ArrayRef<keel::StringRef> rawArgs,
                                    keel::Array<keel::String> &out) const override;

    bool isDebugActive() const noexcept override;
    bool fusionEnabled() const override;
    const keel::Array<FusionRule> &fusionRules() const override;
    keel::Optional<TreeFusionMatch> tryMatchTreeFusion(const ASTNode *node) const override;

    void captureCurrentOrigin(UserFunction &uf) const override;
    bool inScriptScope() const noexcept override;
    keel::i32 enterGlobalCompileScope() noexcept override;
    void leaveGlobalCompileScope(keel::i32 savedDepth) noexcept override;
    const BytecodeChunk *findCompiledChunk(keel::StringRef name) const noexcept override;
    void publishWorkspaceChunk(keel::String name, keel::Arc<BytecodeChunk> chunk) override;
    const BytecodeChunk *tryPublishWorkspaceChunk(keel::String name,
                                                  keel::Arc<BytecodeChunk> chunk) override;
    void publishCurrentScopeChunk(keel::String name, keel::Arc<BytecodeChunk> chunk) override;
    void adoptUserFunction(keel::StringRef name, UserFunction uf,
                           bool scriptScope = false) override;
    void registerClassDef(const ASTNode *classNode) override;

private:
    Engine &eng_;
    CodeRegistry &codeReg_;
};

} // namespace numkit
