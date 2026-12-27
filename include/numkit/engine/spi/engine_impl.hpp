// include/numkit/engine/spi/engine_impl.hpp
//
// Private implementation root behind public opaque Engine facade.
// Member order enforces lifetime invariants: quotaOwner & mr construct FIRST
// and destroy LAST after all Environments, Registries, and language backends.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/memory.h>
#include <keel/smart_ptr.h>
#include <numkit/engine/engine.hpp>

namespace keel { class QuotaAllocator; }

namespace numkit {

class FunctionRegistry;
class ILanguageBackend;
class SessionContext;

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
    keel::u64 callCacheEpoch() const noexcept { return callCacheEpoch_; }
    void bumpCallCacheEpoch() noexcept { ++callCacheEpoch_; }
    void reinstallBuiltinSources();

    QuotaOwner quotaOwner;
    keel::Allocator *mr = nullptr;
    Engine &facade;

    keel::u64 callCacheEpoch_ = 1u;
    keel::UniquePtr<SessionContext> session;
    keel::UniquePtr<FunctionRegistry> funcs;
    keel::Array<keel::UniquePtr<ILanguageBackend>> languageBackends;
};

inline EngineImpl &engineImpl(Engine &e) noexcept { return e.impl(); }
inline const EngineImpl &engineImpl(const Engine &e) noexcept { return e.impl(); }

} // namespace numkit
