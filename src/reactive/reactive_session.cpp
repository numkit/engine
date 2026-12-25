#include <keel/core.h>
#include <keel/exception.h>
#include <keel/format.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/array.h>
#include <numkit/engine/reactive_session.hpp>

#include "reactive/dependency_graph.hpp"
#include "engine/engine_impl.hpp"
#include "engine/eval_driver.hpp"
#include <numkit/engine/m_ast.hpp>
#include <numkit/engine/engine.hpp>
#include <numkit/engine/engine_attachment.hpp>
#include <numkit/engine/m_lexer.hpp>
#include <numkit/engine/m_parser.hpp>


namespace numkit {

namespace {
// Scratch carrier for native param writes (see header): the value
// lands here, then ONE native assignment statement runs through
// eval — cell semantics, growth and type checks stay the engine's.
constexpr keel::StringRef kParamCarrier = "__numkit_reactive_param__";
}  // namespace

struct ReactiveSession::Impl
{
    Engine &engine;
    keel::Arc<const keel::String> src;
    keel::Array<ASTNodePtr> statements;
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
        for (keel::usize i : indices)
            if (i < statements.size())
                dirty.insert(i);
    }

    Value runStatement(keel::usize index)
    {
        ASTNode *stmt = statements[index].get();
        bool had = stmt->suppressOutput;
        stmt->suppressOutput = true;
        struct Restore {
            ASTNode *n;
            bool was;
            ~Restore() { n->suppressOutput = was; }
        } restore{stmt, had};
        Value out = engineImpl(engine).eval->evalStatement(stmt, src);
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
keel::usize ReactiveSession::statementCount() const { return impl_->statements.size(); }
const keel::String &ReactiveSession::lastError() const { return impl_->lastError; }
keel::u64 ReactiveSession::generation() const { return impl_->generation; }

bool ReactiveSession::load(keel::StringRef source)
{
    impl_->lastError.clear();
    impl_->dirty.clear();
    impl_->statements.clear();
    impl_->src = keel::make_arc<const keel::String>(keel::String::from(source));
    try {
        Lexer lexer(source);
        Parser parser(lexer.tokenize());
        auto program = parser.parse();
        if (!program)
            return false;
        // Facts FIRST — computeStatementFacts walks program->children;
        // moving them out beforehand would leave the walker with an
        // empty program and the graph silently dead (the exact bug the
        // first B2 run hit: every dirty set came back empty).
        impl_->graph = keel::make_unique<DependencyGraph>(
            computeStatementFacts(program.get()));
        impl_->statements = keel::move(program->children);
        // The program node itself is discarded here; the statement
        // nodes stay alive in statements (moved-out unique_ptrs).
    } catch (const keel::Exception &e) {
        impl_->lastError = keel::format("parse: {}", e.what());
        return false;
    }
    // Initial FULL pass — per-statement through the SAME seam the
    // dirty ticks use (one semantics), with function/class definitions
    // hoisted FIRST so local functions are callable from any line
    // (promotion parity with whole-source eval). A checkpoint of the
    // figure state is captured after every statement — evalDirty's
    // rollback depends on them.
    impl_->checkpoints.clear();
    impl_->checkpoints.resize(impl_->statements.size());
    impl_->preScriptCp.reset();
    if (const auto *att = impl_->engine.findAttachment("graphics"))
        impl_->preScriptCp = att->checkpoint();
    try {
        for (keel::usize i = 0; i < impl_->statements.size(); ++i) {
            const ASTNode *s = impl_->statements[i].get();
            if (s && (s->type == NodeType::FUNCTION_DEF
                      || s->type == NodeType::CLASSDEF_DEF))
                impl_->runStatement(i);
        }
        for (keel::usize i = 0; i < impl_->statements.size(); ++i) {
            const ASTNode *s = impl_->statements[i].get();
            if (!s || s->type == NodeType::FUNCTION_DEF
                   || s->type == NodeType::CLASSDEF_DEF)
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
    auto ds = impl_->graph->dirtySetFor(var, impl_->params);
    impl_->markDirty(ds.as_ref());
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
    auto ds = impl_->graph->dirtySetForElement(var, r, c, impl_->params);
    impl_->markDirty(ds.as_ref());
    ++impl_->generation;
}

keel::usize ReactiveSession::evalDirty()
{
    if (impl_->dirty.empty())
        return 0;

    keel::usize ran = 0;
    keel::usize firstDirty = keel::kInvalidIndex;
    for (keel::usize i = 0; i < impl_->statements.size(); ++i) {
        if (impl_->dirty.contains(i)) {
            firstDirty = i;
            break;
        }
    }
    // Roll the figure state back to the last CLEAN statement before
    // the dirty set: re-run plots under a persisted `hold on` would
    // otherwise APPEND lines on every tick (figure-state equivalence).
    if (firstDirty != keel::kInvalidIndex) {
        if (firstDirty == 0) {
            if (impl_->preScriptCp) {
                if (auto *att = impl_->engine.findAttachment("graphics"))
                    att->restore(*impl_->preScriptCp);
            }
        } else if (firstDirty - 1 < impl_->checkpoints.size() && impl_->checkpoints[firstDirty - 1]) {
            if (auto *att = impl_->engine.findAttachment("graphics"))
                att->restore(*impl_->checkpoints[firstDirty - 1]);
        }
        for (keel::usize idx = firstDirty; idx < impl_->statements.size(); ++idx) {
            if (!impl_->dirty.contains(idx))
                continue;
            if (!impl_->statements[idx])
                continue;
            if (impl_->statements[idx]->type == NodeType::FUNCTION_DEF) {
                impl_->dirty.remove(idx);   // definitions never re-run reactively
                continue;
            }
            try {
                impl_->runStatement(idx);
                ++ran;
                impl_->dirty.remove(idx);
            } catch (const keel::Exception &e) {
                // Stop on first error; keep the remaining dirty set so a
                // later evalDirty (after a corrected param) resumes.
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
    // Tarjan SCC over downstream edges. Edges are strictly forward
    // (writer i → dependent j with j > i), so multi-node SCCs are
    // structurally impossible — this runs as an invariant guard for
    // future cell-level graphs.
    const keel::usize n = impl_->graph ? impl_->graph->size() : 0;
    keel::Array<keel::Array<keel::usize>> sccs;
    if (!n)
        return sccs;
    keel::Array<keel::i32> idx(n, -1), low(n, 0);
    keel::Array<char> on(n, 0);
    keel::Array<keel::usize> st;
    keel::Array<keel::Pair<keel::usize, keel::usize>> frames;   // {v, next-child}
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
            keel::usize lv = (keel::usize)low[v];
            frames.pop_back();
            if (!frames.empty())
                low[frames.back().first] =
                    keel::min(low[frames.back().first], (keel::i32)lv);
        }
    }
    return sccs;
}

}  // namespace numkit
