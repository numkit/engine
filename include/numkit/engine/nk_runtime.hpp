// include/numkit/engine/nk_runtime.hpp
//
// Public execution facade for .nk source files and snippets.
#pragma once

#include <keel/core.h>
#include <keel/string.h>
#include <numkit/engine/engine.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

struct NkVirtualSourceMap;

struct NkExecOptions
{
    bool denyWarnings = false;
    bool isRepl = false;
    bool allowInternalModuleAccess = false;
    bool suppressEntryDisplay = true;
    keel::String entryVirtualPath;
    const NkVirtualSourceMap *virtualFiles = nullptr;
};

[[nodiscard]] Value evalNkSource(Engine &engine, keel::StringRef source,
                                 const NkExecOptions &opts = {});

[[nodiscard]] Value evalNkFile(Engine &engine, keel::StringRef filePath,
                               const NkExecOptions &opts = {});

[[nodiscard]] Engine::EvalResult evalNkSourceSafe(Engine &engine, keel::StringRef source,
                                                  const NkExecOptions &opts = {});

[[nodiscard]] Engine::EvalResult evalNkFileSafe(Engine &engine, keel::StringRef filePath,
                                                const NkExecOptions &opts = {});

[[nodiscard]] bool isNkFilePath(keel::StringRef path) noexcept;

} // namespace numkit
