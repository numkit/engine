#include <keel/algo.h>
#include <keel/array.h>
#include <keel/core.h>
#include "reactive/dependency_graph.hpp"

namespace numkit {

DependencyGraph::DependencyGraph(keel::Array<StatementFacts> facts)
    : facts_(keel::move(facts))
{
    downstream_.resize(facts_.size());
    // Two write semantics meet here:
    //   SCALAR REDEFINITION (`x = 1; x = 2`) KILLS — a reader of x
    //     depends on the NEAREST earlier writer only.
    //   MERGE-WRITE (`C{5,2} = v`, `C = ...` whole-var) ACCUMULATES —
    //     the current value is built from the init + every later
    //     merge-write, so a WHOLE-VARIABLE reader depends on EVERY
    //     earlier writer of that variable; a REGION reader depends on
    //     the nearest earlier writer whose write region intersects.
    for (keel::usize j = 0; j < facts_.size(); ++j) {
        if (facts_[j].wildcardReads) {
            for (keel::usize i = 0; i < j; ++i)
                downstream_[i].push_back(j);
            continue;
        }
        for (const auto &x : facts_[j].reads) {
            if (facts_[j].lhsMergeBases.contains(x)
                && !facts_[j].elemReads.contains(x)) {
                // Coarse read came from the LHS ONLY (the RHS does not
                // read the variable) — the assignment does not consume
                // the current value; no read edge. When the RHS reads
                // regions too, elemReads has an entry and the normal
                // region logic below applies.
                continue;
            }
            const VarRegions *rj = facts_[j].elemReads.get(x);
            bool wholeReader = !rj || rj->all;
            if (wholeReader) {
                // Accumulate: every earlier writer contributes.
                for (keel::usize i = j; i-- > 0;) {
                    if (facts_[i].writes.contains(x)
                        || facts_[i].wildcardReads)
                        downstream_[i].push_back(j);
                }
                continue;
            }
            // Region reader: nearest intersecting writer per region.
            for (const auto &reg : rj->rects) {
                for (keel::usize i = j; i-- > 0;) {
                    if (facts_[i].wildcardReads) {
                        downstream_[i].push_back(j);
                        break;
                    }
                    if (!facts_[i].writes.contains(x))
                        continue;
                    const VarRegions *wi = facts_[i].elemWrites.get(x);
                    bool touches = !wi || wi->all || wi->touches(reg);
                    if (touches) {
                        downstream_[i].push_back(j);
                        break;   // this region's value source found
                    }
                }
            }
        }
    }
    // Dedup edges.
    for (auto &d : downstream_) {
        keel::sort(d.begin(), d.end());
        auto *newEnd = keel::unique(d.begin(), d.end());
        d.resize(newEnd - d.begin());
    }
}

keel::Array<keel::usize> DependencyGraph::dirtySetForElement(
    keel::StringRef var, keel::usize r, keel::usize c) const
{
    keel::HashSet<keel::String> empty;
    return dirtySetForElement(var, r, c, empty);
}

keel::Array<keel::usize> DependencyGraph::dirtySetForElement(
    keel::StringRef var, keel::usize r, keel::usize c,
    const keel::HashSet<keel::String> &externalDefs) const
{
    keel::unused(externalDefs);
    const ElemRegion cell{r, r, c, c};
    keel::Array<char> dirty(facts_.size(), 0);
    keel::Array<keel::usize> work;
    for (keel::usize i = 0; i < facts_.size(); ++i) {
        bool affected = false;
        if (facts_[i].wildcardReads) {
            affected = true;
        } else if (facts_[i].reads.contains(var)) {
            if (facts_[i].lhsMergeBases.contains(var)
                && !facts_[i].elemReads.contains(var)) {
                // The variable appears ONLY as a merge-write LHS:
                // a definition of some OTHER cell — its inputs did not
                // change, the external element write is independent.
                // (If the RHS also reads var, elemReads has an entry
                // and the checks below decide.)
                const VarRegions *re = facts_[i].elemReads.get(var);
                if (!re || !(re->all || re->touches(cell)))
                    affected = false;
                else
                    affected = re->all || re->touches(cell);
            } else {
                const VarRegions *re = facts_[i].elemReads.get(var);
                affected = !re   // bare id
                           || re->all
                           || re->touches(cell);
            }
        }
        if (affected) {
            dirty[i] = 1;
            work.push_back(i);
        }
    }
    // WILDCARD-PREFIX RULE (same as dirtySetFor): a wildcard re-run
    // may ACCUMULATE on earlier state — pull its prefix in.
    auto applyWildcardPrefix = [this, &dirty, &work, &var]() {
        bool again = true;
        while (again) {
            again = false;
            for (keel::usize i = 0; i < facts_.size(); ++i)
                if (dirty[i] && facts_[i].wildcardReads)
                    for (keel::usize k = 0; k < i; ++k) {
                        // The param's own pure definition stays
                        // skipped — re-running it would clobber the
                        // setParam write with the script default.
                        if (facts_[k].writes.contains(var)
                            && !facts_[k].reads.contains(var)
                            && !facts_[k].wildcardReads)
                            continue;
                        if (!dirty[k]) {
                            dirty[k] = 1;
                            work.push_back(k);
                            if (facts_[k].wildcardReads)
                                again = true;
                        }
                    }
        }
    };
    applyWildcardPrefix();
    while (!work.empty()) {
        keel::usize i = work.back();
        work.pop_back();
        for (keel::usize j : downstream_[i])
            if (!dirty[j]) {
                dirty[j] = 1;
                work.push_back(j);
            }
    }
    applyWildcardPrefix();
    keel::Array<keel::usize> out;
    for (keel::usize i = 0; i < facts_.size(); ++i)
        if (dirty[i])
            out.push_back(i);
    return out;
}

keel::Array<keel::usize> DependencyGraph::dirtySetFor(keel::StringRef var) const
{
    keel::HashSet<keel::String> empty;
    return dirtySetFor(var, empty);
}

keel::Array<keel::usize> DependencyGraph::dirtySetFor(
    keel::StringRef var,
    const keel::HashSet<keel::String> &externalDefs) const
{
    keel::Array<char> dirty(facts_.size(), 0);
    keel::Array<keel::usize> work;
    for (keel::usize i = 0; i < facts_.size(); ++i) {
        // A PURE DEFINITION of the parameter (writes var, never reads
        // it) is REPLACED by the setParam write — re-running it would
        // clobber the slider value back to the script default. Only
        // statements that READ var (or merge-write it) are affected.
        bool pureDef = facts_[i].writes.contains(var)
                       && !facts_[i].reads.contains(var)
                       && !facts_[i].wildcardReads;
        if (pureDef)
            continue;
        bool affected = facts_[i].writes.contains(var)
                        || facts_[i].reads.contains(var);
        // A wildcard statement before ANY writer of var may itself
        // write var — conservatively treat wildcards as affected.
        if (!affected && facts_[i].wildcardReads) {
            for (keel::usize k = 0; k <= i; ++k)
                if (facts_[k].writes.contains(var)) {
                    affected = true;
                    break;
                }
        }
        if (affected) {
            dirty[i] = 1;
            work.push_back(i);
        }
    }
    // WILDCARD-PREFIX RULE: a wildcard re-run may ACCUMULATE on
    // earlier state (`AF = AF + …` inside a for over a previously
    // defined AF) — executing it without a fresh prefix double-counts.
    // Any wildcard in the dirty set pulls its whole earlier prefix in
    // (worst case = full re-run; the correct-over-fast contract).
    auto applyWildcardPrefix =
        [this, &dirty, &work, &var, &externalDefs]() {
        bool again = true;
        while (again) {
            again = false;
            for (keel::usize i = 0; i < facts_.size(); ++i)
                if (dirty[i] && facts_[i].wildcardReads)
                    for (keel::usize k = 0; k < i; ++k) {
                        // Pure defs of the changed var AND of every
                        // externally-set param stay skipped —
                        // re-running them would clobber param values
                        // (the current slider OR another one) back to
                        // script defaults.
                        bool pureOfParam =
                            facts_[k].writes.contains(var)
                            && !facts_[k].reads.contains(var)
                            && !facts_[k].wildcardReads;
                        if (!pureOfParam) {
                            for (const auto &pv : externalDefs) {
                                if (facts_[k].writes.contains(pv)
                                    && !facts_[k].reads.contains(pv)
                                    && !facts_[k].wildcardReads) {
                                    pureOfParam = true;
                                    break;
                                }
                            }
                        }
                        if (pureOfParam)
                            continue;
                        if (!dirty[k]) {
                            dirty[k] = 1;
                            work.push_back(k);
                            if (facts_[k].wildcardReads)
                                again = true;
                        }
                    }
        }
    };
    applyWildcardPrefix();
    while (!work.empty()) {
        keel::usize i = work.back();
        work.pop_back();
        for (keel::usize j : downstream_[i])
            if (!dirty[j]) {
                dirty[j] = 1;
                work.push_back(j);
            }
    }
    applyWildcardPrefix();   // closure may reach new wildcards
    keel::Array<keel::usize> out;
    for (keel::usize i = 0; i < facts_.size(); ++i)
        if (dirty[i])
            out.push_back(i);
    return out;
}

}  // namespace numkit
