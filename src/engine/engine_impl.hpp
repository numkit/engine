// src/engine/engine_impl.hpp
//
// Private implementation root behind public opaque Engine facade.
// Member order enforces lifetime invariants: quotaOwner & mr construct FIRST
// and destroy LAST after all Environments, Registries, Compiler, and VM.
#pragma once

#include <keel/core.h>
#include <keel/memory.h>
#include <keel/smart_ptr.h>
#include <numkit/engine/engine.hpp>

namespace keel { class QuotaAllocator; }

namespace numkit {

class ClassSystem;
class CodeRegistry;
class Compiler;
class EngineCompileHost;
class EvalDriver;
class FunctionRegistry;
class MFileResolver;
class NkUiHost;
class NkVm;
class SessionContext;
class VM;

struct EngineImpl
{
    struct QuotaOwner
    {
        keel::QuotaAllocator *ptr = nullptr;
        ~QuotaOwner() noexcept;
    };

    EngineImpl(Engine &facade, keel::Allocator *alloc);
    ~EngineImpl();

    EngineImpl(const EngineImpl &) = delete;
    EngineImpl &operator=(const EngineImpl &) = delete;

    void shutdown() noexcept;
    keel::u64 callCacheEpoch() const noexcept;
    void bumpCallCacheEpoch() noexcept;
    void reinstallBuiltinSources();

    QuotaOwner quotaOwner;
    keel::Allocator *mr = nullptr;
    Engine &facade;

    keel::UniquePtr<SessionContext> session;
    keel::UniquePtr<CodeRegistry> codeReg;
    keel::UniquePtr<FunctionRegistry> funcs;
    keel::UniquePtr<MFileResolver> mfiles;
    keel::UniquePtr<ClassSystem> classes;
    keel::UniquePtr<EngineCompileHost> compileHost;
    keel::UniquePtr<Compiler> compiler;
    keel::UniquePtr<VM> vm;
    keel::UniquePtr<NkVm> nkVm;
    keel::UniquePtr<EvalDriver> eval;
    NkUiHost *nkUiHost = nullptr;
};

inline EngineImpl &engineImpl(Engine &e) noexcept { return e.impl(); }
inline const EngineImpl &engineImpl(const Engine &e) noexcept { return e.impl(); }

} // namespace numkit
