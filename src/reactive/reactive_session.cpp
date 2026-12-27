// src/reactive/reactive_session.cpp
// Pure language-agnostic ReactiveSession delegating parsing/execution to IReactiveBackend.
#include <keel/array.h>
#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/engine_attachment.hpp>
#include <numkit/engine/lang_backend.hpp>
#include <numkit/engine/reactive_session.hpp>

#include "reactive/dependency_graph.hpp"

namespace numkit {

namespace {

constexpr keel::StringRef kParamCarrier = "__numkit_reactive_param__";

VarRegions convertRegions(const ReactiveVarRegions &rv)
{
    VarRegions out;
    if (rv.isAll) out.setAll();
    for (const auto &r : rv.rects)
        out.add(ElemRegion{r.r0, r.r1, r.c0, r.c1});
    return out;
}

keel::Array<StatementFacts> convertFacts(keel::ArrayRef<ReactiveStatementFacts> in)
{
    keel::Array<StatementFacts> out;
    out.reserve(in.size());
    for (const auto &rf : in) {
        StatementFacts sf;
        sf.wildcardReads = rf.wildcardReads;
        sf.isDefinition = rf.isDefinition;
        sf.reads = rf.reads.clone();
        sf.writes = rf.writes.clone();
        sf.lhsMergeBases = rf.lhsMergeBases.clone();
        for (const auto &[k, v] : rf.elemReads)
            sf.elemReads.put(k.clone(), convertRegions(v));
        for (const auto &[k, v] : rf.elemWrites)
            sf.elemWrites.put(k.clone(), convertRegions(v));
        out.push_back(keel::move(sf));
    }
    return out;
}

} // namespace

struct ReactiveSession::Impl
{
    Engine &engine;
    keel::UniquePtr<IReactiveBackend> backend;
    keel::UniquePtr<DependencyGraph> graph;
    keel::Array<keel::UniquePtr<EngineAttachmentSnapshot>> checkpoints;
    keel::UniquePtr<EngineAttachmentSnapshot> preScriptCp;
    keel::HashSet<keel::usize> dirty;
    keel::HashSet<keel::String> params;
    keel::String lastError;
    keel::u64 generation = 0;

    explicit Impl(Engine &eng) noexcept : engine(eng) {}

    void markDirty(keel::ArrayRef<keel::usize> indices)
    {
        const keel::usize n = backend ? backend->statementCount() : 0u;
        for (keel::usize i : indices)
            if (i < n)
                dirty.insert(i);
    }

    Value runStatement(keel::usize index)
    {
        Value out = backend->runStatement(index);
        if (index < checkpoints.size()) {
            if (const auto *att = engine.findAttachment("graphics"))
                checkpoints[index] = att->checkpoint();
        }
        return out;
    }
};

ReactiveSession::ReactiveSession(Engine &engine) : impl_(keel::make_unique<Impl>(engine)) {}
ReactiveSession::~ReactiveSession() = default;

bool ReactiveSession::hasDirty() const { return !impl_->dirty.empty(); }
const DependencyGraph &ReactiveSession::graph() const { return *impl_->graph; }
keel::usize ReactiveSession::statementCount() const { return impl_->backend ? impl_->backend->statementCount() : 0u; }
const keel::String &ReactiveSession::lastError() const { return impl_->lastError; }
keel::u64 ReactiveSession::generation() const { return impl_->generation; }

bool ReactiveSession::load(keel::StringRef source)
{
    impl_->lastError.clear();
    impl_->dirty.clear();
    if (impl_->backend) impl_->backend->clear();

    ILanguageBackend *lang = impl_->engine.defaultLanguageBackend();
    if (!lang) {
        impl_->lastError = keel::String::from("No language backend registered for ReactiveSession");
        return false;
    }
    impl_->backend = lang->createReactiveBackend(impl_->engine);
    if (!impl_->backend) {
        impl_->lastError = keel::String::from("Language backend does not support ReactiveSession");
        return false;
    }

    keel::Array<ReactiveStatementFacts> rawFacts;
    keel::String parseErr;
    if (!impl_->backend->parseAndExtractFacts(source, rawFacts, parseErr)) {
        impl_->lastError = parseErr.empty() ? keel::String{} : keel::format("parse: {}", parseErr);
        return false;
    }
    impl_->graph = keel::make_unique<DependencyGraph>(convertFacts(rawFacts.as_ref()));

    const keel::usize n = impl_->backend->statementCount();
    impl_->checkpoints.clear();
    impl_->checkpoints.resize(n);
    impl_->preScriptCp.reset();
    if (const auto *att = impl_->engine.findAttachment("graphics"))
        impl_->preScriptCp = att->checkpoint();

    try {
        for (keel::usize i = 0u; i < n; ++i) {
            if (rawFacts[i].isDefinition)
                impl_->runStatement(i);
        }
        for (keel::usize i = 0u; i < n; ++i) {
            if (rawFacts[i].isDefinition)
                continue;
            impl_->runStatement(i);
        }
    } catch (const keel::Exception &e) {
        impl_->lastError = keel::format("initial run: {}", e.what());
        return false;
    }
    ++impl_->generation;
    return true;
}

void ReactiveSession::setParam(keel::StringRef var, Value value)
{
    impl_->lastError.clear();
    impl_->engine.setVariable(kParamCarrier, keel::move(value));
    try {
        auto assignStmt = keel::format("{} = {};", var, kParamCarrier);
        impl_->engine.eval(assignStmt);
    } catch (const keel::Exception &e) {
        impl_->lastError.assign(e.what());
        return;
    }
    if (!impl_->params.contains(var))
        impl_->params.insert(keel::String::from(var));
    if (impl_->graph) {
        auto ds = impl_->graph->dirtySetFor(var, impl_->params);
        impl_->markDirty(ds.as_ref());
    }
    ++impl_->generation;
}

void ReactiveSession::setParamElement(keel::StringRef var, keel::usize r,
                                      keel::usize c, Value value)
{
    impl_->lastError.clear();
    impl_->engine.setVariable(kParamCarrier, keel::move(value));
    try {
        auto assignStmt = keel::format("{}{{{},{}}} = {};", var, r, c, kParamCarrier);
        impl_->engine.eval(assignStmt);
    } catch (const keel::Exception &e) {
        impl_->lastError.assign(e.what());
        return;
    }
    if (!impl_->params.contains(var))
        impl_->params.insert(keel::String::from(var));
    if (impl_->graph) {
        auto ds = impl_->graph->dirtySetForElement(var, r, c, impl_->params);
        impl_->markDirty(ds.as_ref());
    }
    ++impl_->generation;
}

keel::usize ReactiveSession::evalDirty()
{
    if (impl_->dirty.empty() || !impl_->backend || !impl_->graph)
        return 0;

    keel::usize ran = 0;
    const keel::usize n = impl_->backend->statementCount();
    keel::usize firstDirty = keel::kInvalidIndex;
    for (keel::usize i = 0u; i < n; ++i) {
        if (impl_->dirty.contains(i)) {
            firstDirty = i;
            break;
        }
    }
    if (firstDirty != keel::kInvalidIndex) {
        if (firstDirty == 0u) {
            if (impl_->preScriptCp) {
                if (auto *att = impl_->engine.findAttachment("graphics"))
                    att->restore(*impl_->preScriptCp);
            }
        } else if (firstDirty - 1u < impl_->checkpoints.size() && impl_->checkpoints[firstDirty - 1u]) {
            if (auto *att = impl_->engine.findAttachment("graphics"))
                att->restore(*impl_->checkpoints[firstDirty - 1u]);
        }
        const auto &facts = impl_->graph->facts();
        for (keel::usize idx = firstDirty; idx < n; ++idx) {
            if (!impl_->dirty.contains(idx))
                continue;
            if (idx < facts.size() && facts[idx].isDefinition) {
                impl_->dirty.remove(idx);
                continue;
            }
            try {
                impl_->runStatement(idx);
                ++ran;
                impl_->dirty.remove(idx);
            } catch (const keel::Exception &e) {
                impl_->lastError.assign(e.what());
                break;
            }
        }
    }
    if (ran)
        ++impl_->generation;
    return ran;
}

keel::Array<keel::Array<keel::usize>> ReactiveSession::detectCycles() const
{
    const keel::usize n = impl_->graph ? impl_->graph->size() : 0;
    keel::Array<keel::Array<keel::usize>> sccs;
    if (!n)
        return sccs;
    keel::Array<keel::i32> idx(n, -1), low(n, 0);
    keel::Array<char> on(n, 0);
    keel::Array<keel::usize> st;
    keel::Array<keel::Pair<keel::usize, keel::usize>> frames;
    keel::i32 ctr = 0;
    for (keel::usize r = 0; r < n; ++r) {
        if (idx[r] != -1)
            continue;
        frames.push_back({r, 0});
        while (!frames.empty()) {
            auto &[v, child] = frames.back();
            if (child == 0) {
                idx[v] = low[v] = ctr++;
                st.push_back(v);
                on[v] = 1;
            }
            const auto &outs = impl_->graph->downstreamOf(v);
            if (child < outs.size()) {
                keel::usize w = outs[child++];
                if (idx[w] == -1)
                    frames.push_back({w, 0});
                else if (on[w])
                    low[v] = keel::min(low[v], idx[w]);
                continue;
            }
            if (low[v] == idx[v]) {
                keel::Array<keel::usize> comp;
                while (true) {
                    keel::usize w = st.back();
                    st.pop_back();
                    on[w] = 0;
                    comp.push_back(w);
                    if (w == v)
                        break;
                }
                if (comp.size() > 1)
                    sccs.push_back(keel::move(comp));
            }
            keel::usize lv = keel::as<keel::usize>(low[v]);
            frames.pop_back();
            if (!frames.empty())
                low[frames.back().first] =
                    keel::min(low[frames.back().first], keel::as<keel::i32>(lv));
        }
    }
    return sccs;
}

} // namespace numkit
