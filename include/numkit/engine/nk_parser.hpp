#pragma once

#include <keel/ref.h>
#include <numkit/engine/nk_ast.hpp>
#include <numkit/engine/nk_lexer.hpp>

namespace numkit {

struct NkParseResult
{
    NkModule module;
    keel::Array<NkToken> tokens;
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

[[nodiscard]] NkParseResult parseNkModule(keel::StringRef source, keel::Allocator *alloc = nullptr);

[[nodiscard]] NkParseResult parseNkTokens(keel::StringRef source,
                                          keel::Array<NkToken> &&tokens,
                                          keel::Array<NkDiagnostic> &&lexDiags,
                                          keel::Allocator *alloc = nullptr);

[[nodiscard]] bool reparseNkExprList(keel::StringRef source,
                                     keel::ArrayRef<NkToken> tokens,
                                     keel::u32 listStartToken,
                                     keel::u32 listEndToken,
                                     keel::ArrayRef<keel::u32> rejectedLtTokens,
                                     keel::Array<NkExprPtr> &outExprs,
                                     keel::Array<NkDiagnostic> &outDiags,
                                     keel::Allocator *alloc = nullptr);

[[nodiscard]] bool reparseNkCallArgRow(keel::StringRef source,
                                       keel::ArrayRef<NkToken> tokens,
                                       keel::u32 listStartToken,
                                       keel::u32 listEndToken,
                                       keel::ArrayRef<keel::u32> rejectedLtTokens,
                                       keel::Array<NkCallArg> &outArgs,
                                       keel::Array<NkDiagnostic> &outDiags,
                                       keel::Allocator *alloc = nullptr);

} // namespace numkit
