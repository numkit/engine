// src/common/stack_guard.cpp
#include <keel/core.h>
#include <keel/format.h>
#include <keel/process.h>
#include <numkit/engine/spi/stack_guard.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

void StackGuard::check(keel::StringRef stage)
{
    if (auto remaining = keel::thread_stack_remaining_bytes();
        remaining && *remaining < SAFETY_MARGIN_BYTES) {
        auto msg = keel::format("Stack exhaustion limit reached during {}",
                                !stage.empty() ? stage : keel::StringRef("operation"));
        throw numkit::Error(msg.c_str());
    }
}

} // namespace numkit
