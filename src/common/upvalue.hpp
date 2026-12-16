// src/common/upvalue.hpp
#pragma once

#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/value/object.hpp>
#include <numkit/value/value.hpp>

namespace numkit {

class Environment;

// Shared mutable box for nested-function lexical variables (Upvalues).
// Backed by a handle ObjectState (`isHandle = true`), so copying the Value
// across VM registers and closure captures shares the exact same cell.
struct UpvaluePayload final : NativePayload
{
    Value value;
    keel::Arc<Environment> globalEnv;
    keel::Arc<keel::HashMap<keel::String, Value>> persistentBucket;
    keel::String backingName;
    bool isParam = false;

    explicit UpvaluePayload(Value v = Value()) : value(keel::move(v)) {}

    Value read() const;
    void write(Value v);

    keel::Arc<NativePayload> clone(keel::Allocator *alloc = nullptr) const override
    {
        auto *a = alloc ? alloc : keel::default_allocator();
        auto cp = keel::make_arc_in<UpvaluePayload>(a, value);
        cp->globalEnv = globalEnv;
        cp->persistentBucket = persistentBucket;
        cp->backingName = backingName.clone(a);
        cp->isParam = isParam;
        return cp;
    }
};

inline Value makeUpvalueBox(Value init = Value(), keel::Allocator *mr = nullptr)
{
    auto *res = mr ? mr : keel::default_allocator();
    auto st = keel::make_arc_in<ObjectState>(res, res);
    st->native = keel::make_arc_in<UpvaluePayload>(res, keel::move(init));
    return objects::create("__upvalue__", keel::move(st), /*isHandle=*/true, res);
}

inline UpvaluePayload *asUpvalueBox(const Value &v) noexcept
{
    if (!v.isObject() || objects::classNameRef(v) != "__upvalue__")
        return nullptr;
    const ObjectState *st = objects::stateConst(v);
    return st ? static_cast<UpvaluePayload *>(st->native.get()) : nullptr;
}

} // namespace numkit
