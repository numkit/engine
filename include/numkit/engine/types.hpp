// include/numkit/engine/types.hpp
#pragma once

#include <keel/core.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/value/value.hpp>

namespace numkit {

// Monotonic nanoseconds from keel::monotonic_ns().
using TimePoint = keel::u64;

// Unified call-stack frame (shared by language VMs, error stack, CLI, debugger).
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
// (N x 1 struct array with fields `file`, `name`, `line`; empty 0 x 1 when empty).
Value makeExceptionStruct(keel::StringRef message,
                          keel::StringRef identifier,
                          keel::ArrayRef<CallStackFrame> stack,
                          keel::Allocator *mr);

} // namespace numkit
