// src/compiler/internal.hpp
// Private helpers shared across compiler TUs.
#pragma once

#include <keel/core.h>
#include <keel/small_array.h>
#include <keel/string.h>
#include <numkit/engine/m_ast.hpp>
#include "compiler/chunk_compiler.hpp"

namespace numkit {

// RAII guard for END_VAL compilation context
class IndexContextGuard
{
public:
    IndexContextGuard(ChunkCompiler &c, keel::u16 arr, keel::u16 ndims)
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
    ChunkCompiler &comp_;
    keel::u16 savedArr_, savedDim_, savedNdims_;
};

inline bool refsTopLevelEnd(const ASTNode *n)
{
    if (!n)
        return false;
    if (n->type == NodeType::END_VAL)
        return true;
    if (n->type == NodeType::CALL || n->type == NodeType::INDEX
        || n->type == NodeType::CELL_INDEX)
        return false;
    for (const auto &c : n->children)
        if (refsTopLevelEnd(c.get()))
            return true;
    return false;
}

inline bool extractPermVec(const ASTNode *pn, keel::SmallArray<keel::usize, 8> &out)
{
    out.clear();
    if (!pn || pn->type != NodeType::MATRIX_LITERAL || pn->children.size() != 1
        || !pn->children[0])
        return false;
    const auto &row = pn->children[0]->children;
    const keel::usize R = row.size();
    if (R < 2u || R > 8u) return false;
    keel::u32 seen = 0u;
    for (keel::usize i = 0u; i < R; ++i) {
        if (!row[i] || row[i]->type != NodeType::NUMBER_LITERAL) return false;
        const keel::f64 dv = row[i]->numValue;
        const keel::usize uv = keel::as<keel::usize>(dv);
        if (dv < 1.0 || keel::as<keel::f64>(uv) != dv || uv > R) return false;
        if ((seen & (1u << (uv - 1u))) != 0u) return false;
        seen |= (1u << (uv - 1u));
        out.push_back(uv);
    }
    return true;
}

} // namespace numkit
