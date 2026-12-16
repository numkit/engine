/// @file reactive_session.hpp
/// @ingroup group_core
///
/// ReactiveSession — incremental re-evaluation of a linear script.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/value/value.hpp>

namespace numkit {

class Engine;
struct DependencyGraph;

class ReactiveSession
{
public:
    explicit ReactiveSession(Engine &engine);
    ~ReactiveSession();

    bool load(keel::StringRef source);
    void setParam(keel::StringRef var, Value value);
    void setParamElement(keel::StringRef var, keel::usize r, keel::usize c, Value value);
    keel::usize evalDirty();

    bool hasDirty() const;
    keel::Array<keel::Array<keel::usize>> detectCycles() const;
    const DependencyGraph &graph() const;
    keel::usize statementCount() const;
    const keel::String &lastError() const;
    keel::u64 generation() const;

private:
    struct Impl;
    keel::UniquePtr<Impl> impl_;
};

} // namespace numkit
