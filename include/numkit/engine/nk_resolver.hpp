#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/string.h>
#include <numkit/engine/nk_parser.hpp>
#include <numkit/engine/nk_sema.hpp>

namespace numkit::sys {
class FsContext;
} // namespace numkit::sys

namespace numkit {

enum class NkModuleKind : keel::u8 { NkSource, StdBuiltin, MFileFunction, MFileClass };

struct NkMFileSig
{
    keel::String primaryName;
    bool isClassDef = false;
    bool hasVarargin = false;
    keel::i32 maxOutputs = 1;
    keel::Array<keel::String> paramNames;
    keel::Array<keel::String> argBlockFields;
    keel::Array<keel::String> staticMethods;
};

struct NkVirtualSourceMap
{
    keel::HashMap<keel::String, keel::String> files;

    void add(keel::StringRef path, keel::StringRef content)
    {
        files.put(keel::String::from(path), keel::String::from(content));
    }

    [[nodiscard]] const keel::String *find(keel::StringRef path) const noexcept
    {
        return files.get(path);
    }
};

struct NkResolveOptions
{
    bool denyWarnings = false;
    bool isEntryScript = true;
    bool isRepl = false;
    bool allowInternalModuleAccess = false;
    keel::String entryVirtualPath;
    const sys::FsContext *fs = nullptr;
    const NkVirtualSourceMap *virtualFiles = nullptr;
};

struct NkResolvedModule
{
    NkModuleId id = kNkInvalidId;
    NkModuleKind kind = NkModuleKind::NkSource;
    keel::String canonicalPath;
    keel::String source;
    NkParseResult parse;
    NkMFileSig mfileSig;
    keel::Array<NkSymbol> symbols;
    keel::HashMap<keel::String, NkSymbolId> exports;
    keel::HashMap<keel::String, NkSymbolId> allTopSymbols;
    keel::Array<keel::u32> moduleConstInitOrder;
    keel::Array<keel::u32> scriptMainItems;
    keel::HashMap<keel::u64, NkResolvedExprInfo> exprInfo;

    [[nodiscard]] const NkResolvedExprInfo *findExpr(const NkExpr *e) const noexcept
    {
        if (!e)
            return nullptr;
        return exprInfo.get(keel::as<keel::u64>(reinterpret_cast<keel::usize>(e)));
    }
};

struct NkResolvedProgram
{
    NkTypePool types;
    keel::Array<NkResolvedModule> modules;
    keel::Array<NkMonomorphInst> monomorphs;
    NkModuleId entryModuleId = 0u;
    keel::Array<NkDiagnostic> diagnostics;

    [[nodiscard]] bool hasErrors() const noexcept
    {
        for (const auto &d : diagnostics) {
            if (d.severity == NkDiagSeverity::Error)
                return true;
        }
        return false;
    }

    [[nodiscard]] bool ok() const noexcept { return !hasErrors(); }
};

[[nodiscard]] NkResolvedProgram resolveNkSource(keel::StringRef source,
                                                const NkResolveOptions &opts = {},
                                                keel::Allocator *alloc = nullptr);

[[nodiscard]] NkResolvedProgram resolveNkFile(keel::StringRef entryPath,
                                              const NkResolveOptions &opts = {},
                                              keel::Allocator *alloc = nullptr);

} // namespace numkit
