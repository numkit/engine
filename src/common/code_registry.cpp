// src/common/code_registry.cpp
#include "common/code_registry.hpp"
#include <keel/format.h>

namespace numkit {

void CodeRegistry::putWorkspace(keel::String name, keel::Arc<BytecodeChunk> chunk)
{
    workspaceChunks_.put(keel::move(name), keel::move(chunk));
}

const BytecodeChunk *CodeRegistry::tryInsertWorkspace(keel::String name,
                                                      keel::Arc<BytecodeChunk> chunk)
{
    auto ins = workspaceChunks_.try_insert(keel::move(name), keel::move(chunk));
    return ins.value ? ins.value->get() : nullptr;
}

void CodeRegistry::putInCurrentScope(keel::String name, keel::Arc<BytecodeChunk> chunk)
{
    if (scriptDepth_ > 0)
        scriptLocalChunks_.put(keel::move(name), keel::move(chunk));
    else
        workspaceChunks_.put(keel::move(name), keel::move(chunk));
}

const BytecodeChunk *CodeRegistry::find(keel::StringRef name) const noexcept
{
    if (const auto *c = scriptLocalChunks_.get(name))
        return c->get();
    if (const auto *c = workspaceChunks_.get(name))
        return c->get();
    return nullptr;
}

keel::Arc<BytecodeChunk> CodeRegistry::findArc(keel::StringRef name) const noexcept
{
    if (const auto *c = scriptLocalChunks_.get(name))
        return *c;
    if (const auto *c = workspaceChunks_.get(name))
        return *c;
    return {};
}

void CodeRegistry::stampOrigin(keel::StringRef qualifiedName,
                               keel::StringRef fsName,
                               keel::StringRef scriptDir,
                               keel::StringRef scriptFile)
{
    auto stampMap = [&](ChunkMap &tbl) {
        const keel::String prefix = keel::format("{}>", qualifiedName);
        for (auto [k, ch] : tbl) {
            if (ch && (k == qualifiedName
                || (k.size() > prefix.size() && k.starts_with(prefix)))) {
                ch->originKnown = true;
                ch->originFs.assign(fsName);
                ch->originDir.assign(scriptDir);
                ch->originFile.assign(scriptFile);
            }
        }
    };
    stampMap(workspaceChunks_);
    stampMap(scriptLocalChunks_);
}

void CodeRegistry::erase(keel::StringRef name)
{
    workspaceChunks_.remove(name);
    const keel::String prefix = keel::format("{}>", name);
    keel::Array<keel::String> toRemove;
    for (auto [k, ch] : workspaceChunks_) {
        keel::unused(ch);
        if (k.size() > prefix.size() && k.starts_with(prefix))
            toRemove.push_back(k.clone());
    }
    for (const auto &k : toRemove)
        workspaceChunks_.remove(k);
}

void CodeRegistry::eraseForClass(keel::StringRef className)
{
    const keel::String prefix = keel::format("{}>", className);
    keel::Array<keel::String> toRemove;
    for (auto [k, ch] : workspaceChunks_) {
        keel::unused(ch);
        if (k.size() > prefix.size() && k.starts_with(prefix))
            toRemove.push_back(k.clone());
    }
    for (const auto &k : toRemove)
        workspaceChunks_.remove(k);
}

void CodeRegistry::beginScriptScope()
{
    savedScriptLocalChunks_.push_back(keel::move(scriptLocalChunks_));
    scriptLocalChunks_.clear();
    ++scriptDepth_;
}

void CodeRegistry::endScriptScope()
{
    if (scriptDepth_ == 0)
        return;
    --scriptDepth_;
    if (savedScriptLocalChunks_.empty()) {
        scriptLocalChunks_.clear();
        return;
    }
    scriptLocalChunks_ = keel::move(savedScriptLocalChunks_.back());
    savedScriptLocalChunks_.pop_back();
}

void CodeRegistry::promoteScriptLocalsToWorkspace()
{
    for (auto [k, ch] : scriptLocalChunks_)
        workspaceChunks_.put(k.clone(), keel::move(ch));
    scriptLocalChunks_.clear();
}

} // namespace numkit
