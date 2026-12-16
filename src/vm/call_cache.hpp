// src/vm/call_cache.hpp
//
// Inline call-target caches shared cleanly across VM dispatch:
//   - ChunkCallCache: per-BytecodeChunk call site resolution cache (owned per VmFiber
//     so an active dispatchLoop()'s reference stays valid across nested re-entrancy).
//   - VmCallCache: round-robin caches for indirect function-handle & OOP method lookups.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "compiler/bytecode.hpp"
#include "engine/code_registry.hpp"
#include <numkit/engine/types.hpp>
#include <numkit/sys/plugin.hpp>

namespace numkit {

struct CallCacheEntry
{
    const BytecodeChunk *userChunk = nullptr;
    const ExternalFunc *extFunc = nullptr;
    keel::u64 epoch = 0u;
    keel::Arc<BytecodeChunk> ownerArc;
    bool isFeval = false;
};

class ChunkCallCache
{
public:
    keel::Array<CallCacheEntry> &forChunk(const BytecodeChunk *chunk)
    {
        if (chunk == lastChunk_ && map_.size() == lastMapSize_ && lastVec_ != nullptr)
            return *lastVec_;
        keel::Array<CallCacheEntry> *vec = &map_.get_or_insert(chunk);
        lastChunk_ = chunk;
        lastMapSize_ = map_.size();
        lastVec_ = vec;
        return *vec;
    }

    void clear() noexcept
    {
        map_.clear();
        lastChunk_ = nullptr;
        lastMapSize_ = 0u;
        lastVec_ = nullptr;
    }

private:
    keel::HashMap<const BytecodeChunk *, keel::Array<CallCacheEntry>> map_;
    const BytecodeChunk *lastChunk_ = nullptr;
    keel::usize lastMapSize_ = 0u;
    keel::Array<CallCacheEntry> *lastVec_ = nullptr;
};

struct FuncHandleCacheSlot
{
    keel::u64 epoch = 0u;
    const keel::HashMap<keel::String, keel::String> *subfuncs = nullptr;
    const CodeRegistry::ChunkMap *compiledMap = nullptr;
    const CodeRegistry::ChunkMap *scriptLocalMap = nullptr;
    keel::String name;
    const BytecodeChunk *chunk = nullptr;
    keel::Arc<BytecodeChunk> ownerArc;
};

struct MethodCacheSlot
{
    keel::u64 epoch = 0u;
    keel::String className;
    keel::String methodName;
    keel::String ownerClass;
    const BytecodeChunk *chunk = nullptr;
    bool allowDeletedHandle = false;
};

class VmCallCache
{
public:
    const FuncHandleCacheSlot *findFuncHandle(
        keel::u64 epoch,
        const CodeRegistry::ChunkMap *compiledMap,
        const CodeRegistry::ChunkMap *scriptLocalMap,
        const keel::HashMap<keel::String, keel::String> *subfuncs,
        keel::StringRef funcName) const noexcept
    {
        for (const FuncHandleCacheSlot &slot : fhSlots_) {
            if (slot.chunk != nullptr
                && slot.epoch == epoch
                && slot.compiledMap == compiledMap
                && slot.scriptLocalMap == scriptLocalMap
                && slot.subfuncs == subfuncs
                && slot.name.as_ref() == funcName) {
                return &slot;
            }
        }
        return nullptr;
    }

    void recordFuncHandle(
        keel::u64 epoch,
        const CodeRegistry::ChunkMap *compiledMap,
        const CodeRegistry::ChunkMap *scriptLocalMap,
        const keel::HashMap<keel::String, keel::String> *subfuncs,
        keel::StringRef funcName,
        const BytecodeChunk *chunk,
        keel::Arc<BytecodeChunk> ownerArc)
    {
        FuncHandleCacheSlot &slot = fhSlots_[fhCursor_++ & 3u];
        slot.epoch = epoch;
        slot.subfuncs = subfuncs;
        slot.compiledMap = compiledMap;
        slot.scriptLocalMap = scriptLocalMap;
        slot.name = keel::String::from(funcName);
        slot.chunk = chunk;
        slot.ownerArc = keel::move(ownerArc);
    }

    const MethodCacheSlot *findMethod(keel::u64 epoch,
                                      keel::StringRef className,
                                      keel::StringRef methodName) const noexcept
    {
        for (const MethodCacheSlot &ms : methodSlots_) {
            if (ms.chunk != nullptr
                && ms.epoch == epoch
                && ms.className.as_ref() == className
                && ms.methodName.as_ref() == methodName) {
                return &ms;
            }
        }
        return nullptr;
    }

    void recordMethod(keel::u64 epoch,
                      keel::StringRef className,
                      keel::StringRef methodName,
                      keel::StringRef ownerClass,
                      const BytecodeChunk *chunk,
                      bool allowDeletedHandle)
    {
        MethodCacheSlot &ms = methodSlots_[methodCursor_++ & 3u];
        ms.epoch = epoch;
        ms.className = keel::String::from(className);
        ms.methodName = keel::String::from(methodName);
        ms.ownerClass = keel::String::from(ownerClass);
        ms.chunk = chunk;
        ms.allowDeletedHandle = allowDeletedHandle;
    }

    void clear() noexcept
    {
        for (FuncHandleCacheSlot &s : fhSlots_)
            s = FuncHandleCacheSlot{};
        for (MethodCacheSlot &m : methodSlots_)
            m = MethodCacheSlot{};
        fhCursor_ = 0u;
        methodCursor_ = 0u;
    }

private:
    FuncHandleCacheSlot fhSlots_[4];
    keel::u32 fhCursor_ = 0u;
    MethodCacheSlot methodSlots_[4];
    keel::u32 methodCursor_ = 0u;
};

} // namespace numkit
