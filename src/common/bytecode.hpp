// src/common/bytecode.hpp
//
// Compiled BytecodeChunk container and variable-to-register mapping.
#pragma once

#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/core.h>
#include <keel/hash.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include "common/opcode.hpp"
#include <numkit/value/value.hpp>

namespace numkit {

struct VarRegEntry
{
    keel::String name;
    keel::u16 reg = 0;

    VarRegEntry clone(keel::Allocator *alloc = nullptr) const;
};

struct CachedSourceFingerprint
{
    mutable keel::Atomic<keel::u64> val{0u};

    CachedSourceFingerprint() noexcept = default;
    explicit CachedSourceFingerprint(keel::u64 v) noexcept : val(v) {}
    CachedSourceFingerprint(const CachedSourceFingerprint &o) noexcept
        : val(o.val.load(keel::MemoryOrder::Relaxed)) {}
    CachedSourceFingerprint &operator=(const CachedSourceFingerprint &o) noexcept
    {
        val.store(o.val.load(keel::MemoryOrder::Relaxed), keel::MemoryOrder::Relaxed);
        return *this;
    }
    CachedSourceFingerprint(CachedSourceFingerprint &&o) noexcept
        : val(o.val.load(keel::MemoryOrder::Relaxed)) {}
    CachedSourceFingerprint &operator=(CachedSourceFingerprint &&o) noexcept
    {
        val.store(o.val.load(keel::MemoryOrder::Relaxed), keel::MemoryOrder::Relaxed);
        return *this;
    }
};

struct BytecodeChunk
{
    keel::Array<Instruction> code;

    keel::Array<Value> constants;
    keel::Array<keel::String> strings;

    keel::String name;
    keel::String parentFuncName;
    keel::u32 numRegisters = 0;
    keel::u16 numParams = 0;
    keel::u16 numReturns = 0;
    keel::Array<keel::String> paramNames;
    keel::Array<keel::String> returnNames;

    keel::Array<keel::u16> capturedRegisters;
    keel::Array<VarRegEntry> varMap;
    keel::HashSet<keel::String> assignedVars;

    keel::Array<keel::String> globalNames;
    keel::Array<keel::String> ownGlobalDecls;
    keel::Array<keel::String> persistentNames;

    keel::Array<keel::u16> upvalueParamRegs;
    keel::HashMap<keel::String, keel::u16> upvalueBoxRegs;
    keel::HashMap<keel::u32, keel::Array<keel::String>> callSiteArgNames;

    keel::Array<SourceLoc> sourceMap;
    keel::Arc<const keel::String> sourceCode;
    CachedSourceFingerprint sourceCodeFp;
    keel::u32 sourceBaseLine = 1u;
    bool hasBlockFusion = false;
    bool isAnonymous = false;

    keel::u64 sourceFingerprint() const noexcept
    {
        keel::u64 cached = sourceCodeFp.val.load(keel::MemoryOrder::Relaxed);
        if (cached != 0u || !sourceCode || sourceCode->empty())
            return cached;
        keel::u64 h = keel::fnv1a64_chars(sourceCode->data(), sourceCode->size());
        if (h == 0u)
            h = 1u;
        sourceCodeFp.val.store(h, keel::MemoryOrder::Relaxed);
        return h;
    }

    keel::u16 narginReg = kInvalidReg;
    keel::u16 nargoutReg = kInvalidReg;
    keel::u16 vararginReg = kInvalidReg;
    keel::u16 firstReturnReg = kInvalidReg;
    bool mayUseInputname = false;
    bool hasArgumentsBlock = false;
    bool hasArgumentsExtra = false;
    keel::u16 argumentsFixedParams = 0;
    keel::u16 argumentsExtraReg = kInvalidReg;

    bool originKnown = false;
    keel::String originFs;
    keel::String originDir;
    keel::String originFile;
    keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs;

    BytecodeChunk clone(keel::Allocator *alloc = nullptr) const;
};

} // namespace numkit
