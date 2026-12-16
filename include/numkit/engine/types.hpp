// include/numkit/engine/types.hpp
#pragma once

#include <keel/core.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/value/value.hpp>

namespace numkit {

// ============================================================
// Timer types (monotonic nanoseconds from keel::monotonic_ns())
// ============================================================
using TimePoint = keel::u64;

// ============================================================
// Reserved names — classified for precise use at call sites.
// ============================================================
//
// Numeric/logical constants served by `constantsEnv_` (parent of the
// base workspace). Always defined at runtime. Assigning to one creates
// a shadow local; `clear name` removes the shadow.
[[nodiscard]] constexpr bool isBuiltinConstant(keel::StringRef name) noexcept
{
    return name == "pi" || name == "i" || name == "j";
}

// Runtime pseudo-variables set by the VM / display pipeline, not by
// user code. `nargin` / `nargout` are loaded on function entry; `ans`
// is set by DISPLAY for bare expressions; `end` is the magic keyword
// used in indexing. None of them live in any environment.
[[nodiscard]] constexpr bool isPseudoVar(keel::StringRef name) noexcept
{
    return name == "ans" || name == "nargin" || name == "nargout" || name == "end";
}

// Union of the above — any name the compiler / debugger treats
// specially and must not mistake for a plain user variable.
[[nodiscard]] constexpr bool isBuiltinName(keel::StringRef name) noexcept
{
    return isBuiltinConstant(name) || isPseudoVar(name);
}

// ============================================================
// Unified call-stack frame (shared by VM, error stack, CLI)
// ============================================================
struct CallStackFrame
{
    keel::String file;
    keel::String name;
    keel::i32 line = 0;
    keel::i32 col = 0;

    CallStackFrame clone(keel::Allocator *alloc = nullptr) const
    {
        return {file.clone(alloc), name.clone(alloc), line, col};
    }
};

// Build an error struct with `identifier`, `message`, and `stack`
// (N×1 struct array with fields `file`, `name`, `line`; empty 0×1 when empty).
Value makeExceptionStruct(keel::StringRef message,
                          keel::StringRef identifier,
                          keel::ArrayRef<CallStackFrame> stack,
                          keel::Allocator *mr);
Value makeMExceptionObject(keel::StringRef message,
                           keel::StringRef identifier,
                           keel::ArrayRef<CallStackFrame> stack,
                           keel::Allocator *mr);

} // namespace numkit
