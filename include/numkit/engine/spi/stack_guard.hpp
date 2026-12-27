// src/common/stack_guard.hpp
#pragma once

#include <keel/core.h>
#include <keel/ref.h>

namespace numkit {

class StackGuard
{
public:
    static constexpr keel::usize SAFETY_MARGIN_BYTES = 64 * 1024; // 64 KB

    static void check(keel::StringRef stage = {});

    explicit StackGuard(keel::StringRef stage = {})
    {
        check(stage);
    }
};

} // namespace numkit
