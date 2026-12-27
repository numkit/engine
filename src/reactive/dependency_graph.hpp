/// @file dependency_graph.hpp
/// @ingroup group_core
/// Pure language-agnostic statement-level dependency DAG (zero AST headers).
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/string.h>
#include "reactive/elem_regions.hpp"

namespace numkit {

inline constexpr char kFigureStateVar[] = "__numkit_figstate__";

struct StatementFacts
{
    bool wildcardReads = false;
    bool isDefinition = false;
    keel::HashSet<keel::String> reads;
    keel::HashSet<keel::String> writes;
    ElemAccessMap elemReads;
    ElemAccessMap elemWrites;
    keel::HashSet<keel::String> lhsMergeBases;
};

class DependencyGraph
{
public:
    explicit DependencyGraph(keel::Array<StatementFacts> facts);

    keel::Array<keel::usize> dirtySetFor(keel::StringRef var) const;
    keel::Array<keel::usize> dirtySetFor(
        keel::StringRef var,
        const keel::HashSet<keel::String> &externalDefs) const;

    keel::Array<keel::usize> dirtySetForElement(keel::StringRef var,
                                                keel::usize r, keel::usize c) const;
    keel::Array<keel::usize> dirtySetForElement(
        keel::StringRef var, keel::usize r, keel::usize c,
        const keel::HashSet<keel::String> &externalDefs) const;

    const keel::Array<StatementFacts> &facts() const { return facts_; }
    keel::usize size() const { return facts_.size(); }
    const keel::Array<keel::usize> &downstreamOf(keel::usize i) const
    {
        return downstream_[i];
    }

private:
    keel::Array<StatementFacts> facts_;
    keel::Array<keel::Array<keel::usize>> downstream_;
};

} // namespace numkit
