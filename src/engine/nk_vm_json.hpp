// src/engine/nk_vm_json.hpp
// Internal RFC 8259 DOM pool shared by nk_vm_json.cpp and nk_vm_json_decode.cpp.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/string.h>

namespace numkit::nk_json_detail {

enum class JsonKind : keel::u8 { Null, Bool, Int, UInt, Float, Str, Array, Object };

struct JsonNode
{
    JsonKind kind = JsonKind::Null;
    bool b = false;
    keel::i64 i = 0;
    keel::u64 u = 0ULL;
    keel::f64 f = 0.0;
    keel::String s;
    keel::Array<keel::u32> arr;
    keel::Array<keel::Pair<keel::String, keel::u32>> obj;
};

struct JsonDoc
{
    keel::Array<JsonNode> nodes;
    keel::u32 root = 0u;

    [[nodiscard]] const JsonNode &get(keel::u32 idx) const noexcept
    {
        return nodes[idx];
    }

    [[nodiscard]] const JsonNode *find(const JsonNode &objNode, keel::StringRef key) const noexcept
    {
        if (objNode.kind != JsonKind::Object) return nullptr;
        for (const auto &kv : objNode.obj) {
            if (kv.first.as_ref() == key) return &nodes[kv.second];
        }
        return nullptr;
    }

    [[nodiscard]] keel::u32 alloc(JsonNode &&n)
    {
        const keel::u32 id = keel::as<keel::u32>(nodes.size());
        nodes.push_back(keel::move(n));
        return id;
    }
};

[[nodiscard]] JsonDoc parseJsonDom(keel::StringRef text);

} // namespace numkit::nk_json_detail
