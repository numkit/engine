// src/engine/code_registry.hpp
//
// Runtime bytecode chunk store shared between Compiler (producer) and VM (consumer).
// Owns workspace-scope and script-local compiled BytecodeChunks plus call-cache epoch.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "compiler/bytecode.hpp"

namespace numkit {

class CodeRegistry
{
public:
    using ChunkMap = keel::HashMap<keel::String, keel::Arc<BytecodeChunk>>;

    // Temporarily force global/workspace scope while lazily compiling global
    // m-files or embedded builtin .m sources during an active script.
    class GlobalScopeGuard
    {
    public:
        explicit GlobalScopeGuard(CodeRegistry &reg) noexcept
            : reg_(reg)
            , savedDepth_(reg.scriptDepth_)
        {
            reg_.scriptDepth_ = 0;
        }
        ~GlobalScopeGuard() noexcept { reg_.scriptDepth_ = savedDepth_; }

        GlobalScopeGuard(const GlobalScopeGuard &) = delete;
        GlobalScopeGuard &operator=(const GlobalScopeGuard &) = delete;

    private:
        CodeRegistry &reg_;
        keel::i32 savedDepth_;
    };

    keel::u64 epoch() const noexcept { return epoch_; }
    void bumpEpoch() noexcept { ++epoch_; }

    void putWorkspace(keel::String name, keel::Arc<BytecodeChunk> chunk);
    const BytecodeChunk *tryInsertWorkspace(keel::String name, keel::Arc<BytecodeChunk> chunk);
    void putInCurrentScope(keel::String name, keel::Arc<BytecodeChunk> chunk);

    const BytecodeChunk *find(keel::StringRef name) const noexcept;
    keel::Arc<BytecodeChunk> findArc(keel::StringRef name) const noexcept;

    void stampOrigin(keel::StringRef qualifiedName,
                     keel::StringRef fsName,
                     keel::StringRef scriptDir,
                     keel::StringRef scriptFile);

    void erase(keel::StringRef name);
    void eraseForClass(keel::StringRef className);
    void clearWorkspace() { workspaceChunks_.clear(); }

    void beginScriptScope();
    void endScriptScope();
    bool inScriptScope() const noexcept { return scriptDepth_ > 0; }
    keel::i32 enterGlobalScope() noexcept
    {
        const keel::i32 prev = scriptDepth_;
        scriptDepth_ = 0;
        return prev;
    }
    void leaveGlobalScope(keel::i32 prev) noexcept { scriptDepth_ = prev; }
    void promoteScriptLocalsToWorkspace();

    const ChunkMap *workspaceMapPtr() const noexcept { return &workspaceChunks_; }
    const ChunkMap *scriptLocalMapPtr() const noexcept { return &scriptLocalChunks_; }

private:
    friend class GlobalScopeGuard;

    ChunkMap workspaceChunks_;
    ChunkMap scriptLocalChunks_;
    keel::Array<ChunkMap> savedScriptLocalChunks_;
    keel::i32 scriptDepth_ = 0;
    keel::u64 epoch_ = 1;
};

} // namespace numkit
