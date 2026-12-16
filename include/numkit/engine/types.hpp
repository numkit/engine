// include/numkit/engine/types.hpp
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/memory.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/ast.hpp>
#include <numkit/sys/plugin.hpp>
#include <numkit/value/error.hpp>
#include <numkit/value/value.hpp>
#include <numkit/value/object.hpp>

namespace numkit {

class Environment;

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

// ============================================================
// User-defined function descriptor
// ============================================================
struct UserFunction
{
    keel::String name;
    keel::Array<keel::String> params;
    keel::Array<keel::String> returns;
    keel::Arc<const ASTNode> body;
    keel::Arc<Environment> closureEnv;
    // Non-owning pointer to enclosing lexical Environment for non-escaped nested
    // functions (breaks self-cycle `heapEnv -> nestedFuncs_ -> UserFunction -> heapEnv`).
    Environment *rawClosureEnv = nullptr;
    mutable keel::i8 usesNarginNargout = -1;
    // classdef methods/constructors only: the class that declares this body.
    keel::String ownerClass;
    // Source file provenance — fixed at creation for closures and classdef methods.
    bool originKnown = false;
    keel::String sourceFs;
    keel::String sourceDir;
    keel::String sourceFile;
    keel::usize numUpvalueCaptures = 0;
    // File-private local subfunction map (bareName -> "mainName>bareName").
    keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs;

    UserFunction clone(keel::Allocator *alloc = nullptr) const
    {
        UserFunction cp;
        cp.name = name.clone(alloc);
        cp.params = params.clone(alloc);
        cp.returns = returns.clone(alloc);
        cp.body = body;
        cp.closureEnv = closureEnv;
        cp.rawClosureEnv = rawClosureEnv;
        cp.usesNarginNargout = usesNarginNargout;
        cp.ownerClass = ownerClass.clone(alloc);
        cp.originKnown = originKnown;
        cp.sourceFs = sourceFs.clone(alloc);
        cp.sourceDir = sourceDir.clone(alloc);
        cp.sourceFile = sourceFile.clone(alloc);
        cp.numUpvalueCaptures = numUpvalueCaptures;
        cp.fileSubfuncs = fileSubfuncs;
        return cp;
    }
};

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
