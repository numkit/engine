// src/engine/runtime_utils.hpp
//
// Pure L0-backed helper utilities shared by Engine and VM without exposing
// Engine's private state.
#pragma once

#include <keel/core.h>
#include <keel/format.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/struct_ops.hpp>
#include <numkit/value/value.hpp>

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

inline Value buildSubsStruct(const char *type, keel::ArrayRef<Value> subscripts,
                             keel::Allocator *mr)
{
    Value s = structs::create(mr);
    structs::setField(s, 0, "type", Value::fromString(type, mr));
    if (keel::StringRef(type) == ".") {
        structs::setField(s, 0, "subs", subscripts.empty() ? Value::fromString("", mr) : subscripts[0]);
    } else {
        Value subs = cells::create(1, subscripts.size(), mr);
        for (keel::usize i = 0; i < subscripts.size(); ++i)
            cells::atMut(subs, i) = subscripts[i];
        structs::setField(s, 0, "subs", subs);
    }
    return s;
}

inline bool isDeletedHandleAllowedMethod(keel::StringRef name) noexcept
{
    return name == "isvalid" || name == "delete" || name == "eq" || name == "ne"
           || name == "disp" || name == "display" || name == "class" || name == "isa";
}

inline void ensureValidHandleObject(const Value &obj)
{
    if (!obj.isObject() || !objects::isHandle(obj))
        return;
    const keel::usize n = objects::count(obj);
    for (keel::usize i = 0; i < n; ++i) {
        const ObjectState *st = objects::stateAt(obj, i);
        if (st && st->deleted) {
            throw numkit::Error("Invalid or deleted object.", 0, 0, "", "",
                                "numkit:class:InvalidHandle");
        }
    }
}

} // namespace numkit
