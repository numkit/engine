// src/compiler/compiler.hpp
//
// Stateless bytecode compiler service delegating per-chunk compilation to
// stack-allocated ChunkCompiler instances and querying runtime via CompileHost.
#pragma once

#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/ast.hpp>
#include "compiler/bytecode.hpp"
#include "compiler/compile_host.hpp"

namespace numkit {

struct UserFunction;

struct CompileContext
{
    const CompileScopeView *inheritedScope = nullptr;
};

struct CompileOrigin
{
    bool known = false;
    keel::String fsName;
    keel::String scriptDir;
    keel::String scriptFile;
    keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs;

    CompileOrigin clone() const
    {
        return CompileOrigin{known, fsName.clone(), scriptDir.clone(),
                             scriptFile.clone(), fileSubfuncs};
    }
};

class Compiler
{
public:
    explicit Compiler(CompileHost &host) noexcept : host_(host) {}

    BytecodeChunk compile(const ASTNode *ast,
                          keel::Arc<const keel::String> sourceCode = nullptr,
                          const CompileContext &ctx = {}) const;

    BytecodeChunk compileFunction(const ASTNode *funcDef,
                                  keel::Arc<const keel::String> sourceCode = nullptr,
                                  const CompileOrigin &origin = {}) const;

    void registerFunction(const ASTNode *funcDef,
                          keel::Arc<const keel::String> sourceCode = nullptr) const;

    void registerFunctionAs(keel::StringRef qualifiedName,
                            const ASTNode *funcDef,
                            keel::Arc<const keel::String> sourceCode = nullptr) const;

    void registerFunctionAs(keel::StringRef qualifiedName,
                            const ASTNode *funcDef,
                            keel::StringRef fsName,
                            keel::StringRef scriptDir,
                            keel::StringRef scriptFile,
                            keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs = nullptr,
                            keel::Arc<const keel::String> sourceCode = nullptr) const;

    const BytecodeChunk *ensureClassMethodCompiled(const UserFunction &uf) const;

    static keel::String disassemble(const BytecodeChunk &chunk);

private:
    CompileHost &host_;
};

} // namespace numkit
