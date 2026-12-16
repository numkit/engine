// src/common/glob.hpp
#pragma once

#include <keel/core.h>
#include <keel/string.h>

namespace numkit {

/// @brief Match wildcard patterns (`*` and `?`) against workspace/variable names.
inline bool matchClearGlob(keel::StringRef pat, keel::StringRef str) noexcept
{
    keel::usize pi = 0u, si = 0u;
    keel::usize starIdx = keel::kInvalidIndex, matchIdx = 0u;
    while (si < str.size()) {
        if (pi < pat.size() && (pat[pi] == '?' || pat[pi] == str[si])) {
            ++pi;
            ++si;
        } else if (pi < pat.size() && pat[pi] == '*') {
            starIdx = pi++;
            matchIdx = si;
        } else if (starIdx != keel::kInvalidIndex) {
            pi = starIdx + 1u;
            si = ++matchIdx;
        } else {
            return false;
        }
    }
    while (pi < pat.size() && pat[pi] == '*')
        ++pi;
    return pi == pat.size();
}

} // namespace numkit
