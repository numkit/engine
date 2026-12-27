// src/common/exception_struct.cpp
// Builds language-neutral exception structs using numkit::structs.
#include <numkit/engine/types.hpp>
#include <numkit/value/struct_ops.hpp>

namespace numkit {

Value makeExceptionStruct(keel::StringRef message,
                          keel::StringRef identifier,
                          keel::ArrayRef<CallStackFrame> stack,
                          keel::Allocator *mr)
{
    Value st = structs::create(mr);
    structs::setField(st, 0u, "identifier", Value::fromString(identifier, mr));
    structs::setField(st, 0u, "message", Value::fromString(message, mr));

    const keel::usize n = stack.size();
    Value stackArr = structs::createArray(n, 1u, mr);
    for (keel::usize i = 0u; i < n; ++i) {
        structs::setField(stackArr, i, "file", Value::fromString(stack[i].file, mr));
        structs::setField(stackArr, i, "name", Value::fromString(stack[i].name, mr));
        structs::setField(stackArr, i, "line", Value::scalar(keel::as<keel::f64>(stack[i].line), mr));
    }
    structs::setField(st, 0u, "stack", keel::move(stackArr));
    return st;
}

} // namespace numkit
