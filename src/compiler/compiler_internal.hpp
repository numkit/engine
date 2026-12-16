// src/core/compiler_internal.hpp
// Private helpers shared across compiler*.cpp TUs.
#pragma once

#include <keel/core.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include <numkit/engine/ast.hpp>
#include "compiler/compiler.hpp"

namespace numkit {

// RAII guard for END_VAL compilation context
class IndexContextGuard
{
public:
    IndexContextGuard(Compiler &c, keel::u16 arr, keel::u16 ndims)
        : comp_(c)
        , savedArr_(c.indexContextArr_)
        , savedDim_(c.indexContextDim_)
        , savedNdims_(c.indexContextNdims_)
    {
        comp_.indexContextArr_ = arr;
        comp_.indexContextDim_ = 0;
        comp_.indexContextNdims_ = ndims;
    }
    ~IndexContextGuard()
    {
        comp_.indexContextArr_ = savedArr_;
        comp_.indexContextDim_ = savedDim_;
        comp_.indexContextNdims_ = savedNdims_;
    }
    void setDim(keel::u16 d) { comp_.indexContextDim_ = d; }

    IndexContextGuard(const IndexContextGuard &) = delete;
    IndexContextGuard &operator=(const IndexContextGuard &) = delete;

private:
    Compiler &comp_;
    keel::u16 savedArr_, savedDim_, savedNdims_;
};


// True if `n` references `end` at THIS index level (not inside a nested
// indexing scope, which owns its own `end`). Used to keep `s.arr(end)`
// on the FIELD_GET path (where the index context is set correctly)
// rather than the runtime-deferred CALL_METHOD path.
inline bool refsTopLevelEnd(const ASTNode *n)
{
    if (!n)
        return false;
    if (n->type == NodeType::END_VAL)
        return true;
    if (n->type == NodeType::CALL || n->type == NodeType::INDEX
        || n->type == NodeType::CELL_INDEX)
        return false; // nested index scope binds its own `end`
    for (const auto &c : n->children)
        if (refsTopLevelEnd(c.get()))
            return true;
    return false;
}

// Extract a 2..8-element permutation vector literal `[p1 p2 ...]` for
// paired permute/ipermute optimization. Returns false on any non-literal
// or invalid permutation.
inline bool extractPermVec(const ASTNode *pn, keel::SmallArray<keel::usize, 8> &out)
{
    out.clear();
    if (!pn || pn->type != NodeType::MATRIX_LITERAL || pn->children.size() != 1
        || !pn->children[0])
        return false;
    const auto       &row = pn->children[0]->children;
    const keel::usize R   = row.size();
    if (R < 2u || R > 8u) return false;
    keel::u32 seen = 0u;
    for (keel::usize i = 0u; i < R; ++i) {
        if (!row[i] || row[i]->type != NodeType::NUMBER_LITERAL) return false;
        const keel::f64   dv = row[i]->numValue;
        const keel::usize uv = keel::as<keel::usize>(dv);
        if (dv < 1.0 || keel::as<keel::f64>(uv) != dv || uv > R) return false;
        if ((seen & (1u << (uv - 1u))) != 0u) return false;
        seen |= (1u << (uv - 1u));
        out.push_back(uv);
    }
    return true;
}

} // namespace numkit
