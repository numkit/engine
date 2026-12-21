// src/compiler/compile_host.hpp
//
// Narrow host interface between Compiler and runtime subsystems.
// Keeps src/compiler/ completely decoupled from Engine, CodeRegistry, and Environment.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/memory.h>
#include <keel/optional.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/fusion_rule.hpp>

namespace numkit {

struct ASTNode;
struct BytecodeChunk;
struct UserFunction;
class Value;

class CompileScopeView
{
public:
    virtual ~CompileScopeView() = default;
    virtual const Value *lookup(keel::StringRef name) const = 0;
    virtual bool copyScopeGlobalNames(keel::Array<keel::String> &) const { return false; }
};

class CompileHost
{
public:
    virtual ~CompileHost() = default;

    // Allocator & unique synthetic name generation
    virtual keel::Allocator *allocator() const noexcept = 0;
    virtual keel::i32 nextAnonFuncId() noexcept = 0;

    // Workspace / constant / reserved name queries
    virtual bool isReservedName(keel::StringRef name) const = 0;
    virtual const Value *lookupWorkspaceVar(keel::StringRef name) const = 0;
    virtual const Value *lookupConstantVar(keel::StringRef name) const = 0;
    virtual bool hasWorkspaceVar(keel::StringRef name) const = 0;
    virtual bool hasWorkspaceLocalVar(keel::StringRef name) const = 0;
    virtual void copyWorkspaceGlobalNames(keel::Array<keel::String> &out) const = 0;

    // Function / class / callable introspection
    virtual bool hasFunction(keel::StringRef name) const = 0;
    virtual bool hasCallableName(keel::StringRef name) const = 0;
    virtual bool isKnownLeafName(keel::StringRef name) const = 0;
    virtual bool hasExternalFunction(keel::StringRef name) const = 0;
    virtual bool hasBuiltinClass(keel::StringRef name) const = 0;
    virtual bool hasBuiltinClassCtor(keel::StringRef name) const = 0;
    virtual bool hasClassCtor(keel::StringRef name) const = 0;
    virtual bool hasOrLoadUserFunctionInWorkspace(keel::StringRef name) = 0;

    // Variable-declaring command hooks (global, persistent, etc.)
    virtual bool isVarDeclCommand(keel::StringRef name) const = 0;
    virtual void extractVarDeclCommandNames(keel::StringRef cmdName,
                                            keel::ArrayRef<keel::StringRef> rawArgs,
                                            keel::Array<keel::String> &out) const = 0;

    // Optimization / fusion / debug gate
    virtual bool isDebugActive() const noexcept = 0;
    virtual bool fusionEnabled() const = 0;
    virtual const keel::Array<FusionRule> &fusionRules() const = 0;
    virtual keel::Optional<TreeFusionMatch> tryMatchTreeFusion(const ASTNode *node) const = 0;

    // Script origin, chunk registry & function/class registration
    virtual void captureCurrentOrigin(UserFunction &uf) const = 0;
    virtual bool inScriptScope() const noexcept = 0;
    virtual keel::i32 enterGlobalCompileScope() noexcept = 0;
    virtual void leaveGlobalCompileScope(keel::i32 savedDepth) noexcept = 0;
    virtual const BytecodeChunk *findCompiledChunk(keel::StringRef name) const noexcept = 0;
    virtual void publishWorkspaceChunk(keel::String name, keel::Arc<BytecodeChunk> chunk) = 0;
    virtual const BytecodeChunk *tryPublishWorkspaceChunk(keel::String name,
                                                          keel::Arc<BytecodeChunk> chunk) = 0;
    virtual void publishCurrentScopeChunk(keel::String name, keel::Arc<BytecodeChunk> chunk) = 0;
    virtual void adoptUserFunction(keel::StringRef name, UserFunction uf,
                                   bool scriptScope = false) = 0;
    virtual void registerClassDef(const ASTNode *classNode) = 0;
};

class GlobalCompileScopeGuard
{
public:
    explicit GlobalCompileScopeGuard(CompileHost &host) noexcept
        : host_(host)
        , savedDepth_(host.enterGlobalCompileScope())
    {}
    ~GlobalCompileScopeGuard() noexcept
    {
        host_.leaveGlobalCompileScope(savedDepth_);
    }
    GlobalCompileScopeGuard(const GlobalCompileScopeGuard &) = delete;
    GlobalCompileScopeGuard &operator=(const GlobalCompileScopeGuard &) = delete;

private:
    CompileHost &host_;
    keel::i32 savedDepth_;
};

} // namespace numkit
