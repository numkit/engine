/// @file reactive_session.hpp
/// @ingroup group_core
///
/// ReactiveSession — incremental re-evaluation of a linear script.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/ast.hpp>
#include <numkit/engine/engine_attachment.hpp>
#include <numkit/engine/types.hpp>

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
    void markDirty(keel::ArrayRef<keel::usize> indices);
    Value runStatement(keel::usize index);

    Engine &engine_;
    keel::Arc<const keel::String> src_;
    keel::Array<ASTNodePtr> statements_;
    keel::UniquePtr<DependencyGraph> graph_;
    keel::Array<keel::UniquePtr<EngineAttachmentSnapshot>> checkpoints_;
    keel::UniquePtr<EngineAttachmentSnapshot> preScriptCp_;
    keel::HashSet<keel::usize> dirty_;
    keel::HashSet<keel::String> params_;
    keel::String lastError_;
    keel::u64 generation_ = 0;
};

} // namespace numkit
