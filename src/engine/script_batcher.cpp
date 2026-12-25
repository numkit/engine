// src/core/engine/script_batcher.cpp
#include "engine/script_batcher.hpp"

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/m_ast.hpp>
#include <numkit/engine/engine.hpp>
#include "engine/engine_impl.hpp"
#include "engine/mfile_resolver.hpp"
#include "engine/session_context.hpp"
#include "common/environment.hpp"
#include "engine/eval_driver.hpp"

namespace numkit {

namespace {

constexpr keel::usize kMaxBatchStmts = 256;
constexpr keel::usize kMaxBatchVars  = 2048;
constexpr keel::usize kMaxStmtNodes  = 4096;

bool isWorkspaceMutatingBuiltin(keel::StringRef name) noexcept
{
    return name == "clear" || name == "clearvars" || name == "who" || name == "whos"
           || name == "eval" || name == "evalin" || name == "assignin" || name == "feval"
           || name == "load" || name == "save" || name == "exist" || name == "run"
           || name == "builtin" || name == "input" || name == "keyboard" || name == "cd"
           || name == "addpath" || name == "rmpath" || name == "rehash" || name == "which";
}

void collectLhsAssignedNames(const ASTNode *lhs, keel::Array<keel::StringRef> &out)
{
    if (!lhs)
        return;
    switch (lhs->type) {
    case NodeType::IDENTIFIER:
        if (!lhs->strValue.empty())
            out.push_back(lhs->strValue.as_ref());
        break;
    case NodeType::CALL:
    case NodeType::INDEX:
    case NodeType::CELL_INDEX:
    case NodeType::FIELD_ACCESS:
    case NodeType::DYNAMIC_FIELD_ACCESS:
        if (!lhs->children.empty())
            collectLhsAssignedNames(lhs->children[0].get(), out);
        break;
    case NodeType::MATRIX_LITERAL:
        for (const auto &el : lhs->children)
            collectLhsAssignedNames(el.get(), out);
        break;
    default:
        break;
    }
}

bool scanBatchPurity(const ASTNode *node,
                     const Engine &eng,
                     const keel::HashSet<keel::StringRef> &knownVars,
                     keel::Array<keel::StringRef> &writesOut,
                     keel::Array<keel::StringRef> &callableReadsOut,
                     keel::usize &nodeCount)
{
    if (!node)
        return true;
    if (++nodeCount > kMaxStmtNodes)
        return false;

    switch (node->type) {
    case NodeType::COMMAND_CALL:
    case NodeType::GLOBAL_STMT:
    case NodeType::PERSISTENT_STMT:
    case NodeType::CLASSDEF_DEF:
    case NodeType::FUNCTION_DEF:
    case NodeType::TRY_STMT:
    case NodeType::ANON_FUNC:
        return false;

    case NodeType::UNARY_OP:
        if (node->strValue == "@")
            return false;
        break;

    case NodeType::ASSIGN:
    case NodeType::DELETE_ASSIGN: {
        if (node->children.size() >= 2 && node->type == NodeType::ASSIGN) {
            if (!scanBatchPurity(node->children[1].get(), eng, knownVars,
                                 writesOut, callableReadsOut, nodeCount))
                return false;
        }
        if (!node->children.empty()) {
            const ASTNode *lhs = node->children[0].get();
            collectLhsAssignedNames(lhs, writesOut);
            if (lhs && lhs->type != NodeType::IDENTIFIER) {
                for (keel::usize i = 1; i < lhs->children.size(); ++i) {
                    if (!scanBatchPurity(lhs->children[i].get(), eng, knownVars,
                                         writesOut, callableReadsOut, nodeCount))
                        return false;
                }
            }
            return true;
        }
        return false;
    }

    case NodeType::MULTI_ASSIGN: {
        if (!node->children.empty()) {
            if (!scanBatchPurity(node->children[0].get(), eng, knownVars,
                                 writesOut, callableReadsOut, nodeCount))
                return false;
        }
        for (const auto &rn : node->returnNames) {
            if (!rn.empty() && rn != "~")
                writesOut.push_back(rn.as_ref());
        }
        for (const auto &lt : node->lhsTargets) {
            if (!lt) continue;
            collectLhsAssignedNames(lt.get(), writesOut);
            if (lt->type != NodeType::IDENTIFIER) {
                for (keel::usize i = 1; i < lt->children.size(); ++i) {
                    if (!scanBatchPurity(lt->children[i].get(), eng, knownVars,
                                         writesOut, callableReadsOut, nodeCount))
                        return false;
                }
            }
        }
        return true;
    }

    case NodeType::FOR_STMT:
        if (!node->strValue.empty())
            writesOut.push_back(node->strValue.as_ref());
        break;

    case NodeType::IDENTIFIER: {
        const keel::StringRef nm = node->strValue.as_ref();
        if (nm.empty())
            return true;
        if (isWorkspaceMutatingBuiltin(nm))
            return false;
        const auto &sess = *engineImpl(eng).session;
        const auto &mfiles = *engineImpl(eng).mfiles;
        if (!knownVars.contains(nm) && !sess.isReservedName(nm)) {
            if (!mfiles.isKnownLeafName(nm))
                return false;
            callableReadsOut.push_back(nm);
        }
        return true;
    }

    case NodeType::CALL: {
        if (!node->children.empty() && node->children[0]
            && node->children[0]->type == NodeType::IDENTIFIER) {
            const keel::StringRef nm = node->children[0]->strValue.as_ref();
            if (isWorkspaceMutatingBuiltin(nm))
                return false;
            const auto &sess = *engineImpl(eng).session;
            const auto &mfiles = *engineImpl(eng).mfiles;
            if (!knownVars.contains(nm) && !sess.isReservedName(nm)) {
                if (!mfiles.isKnownLeafName(nm))
                    return false;
                callableReadsOut.push_back(nm);
            }
            for (keel::usize i = 1; i < node->children.size(); ++i) {
                if (!scanBatchPurity(node->children[i].get(), eng, knownVars,
                                     writesOut, callableReadsOut, nodeCount))
                    return false;
            }
            return true;
        }
        break;
    }

    default:
        break;
    }

    for (const auto &ch : node->children) {
        if (!scanBatchPurity(ch.get(), eng, knownVars, writesOut, callableReadsOut, nodeCount))
            return false;
    }
    for (const auto &br : node->branches) {
        if (!scanBatchPurity(br.cond.get(), eng, knownVars, writesOut, callableReadsOut, nodeCount))
            return false;
        if (!scanBatchPurity(br.body.get(), eng, knownVars, writesOut, callableReadsOut, nodeCount))
            return false;
    }
    if (node->elseBranch) {
        if (!scanBatchPurity(node->elseBranch.get(), eng, knownVars, writesOut, callableReadsOut, nodeCount))
            return false;
    }
    return true;
}

} // namespace

Value executeBatchedTopLevelBlock(Engine &eng,
                                  ASTNode &block,
                                  const keel::Arc<const keel::String> &src,
                                  bool allowBatching,
                                  bool *outReturnedEarly)
{
    if (outReturnedEarly)
        *outReturnedEarly = false;
    Value result = Value();
    if (!allowBatching) {
        for (auto &c : block.children) {
            if (!c || c->type == NodeType::FUNCTION_DEF)
                continue;
            bool returnedEarly = false;
            result = engineImpl(eng).eval->evalStatement(c.get(), src, &returnedEarly);
            if (returnedEarly) {
                if (outReturnedEarly)
                    *outReturnedEarly = true;
                break;
            }
        }
        return result;
    }

    keel::Array<keel::usize> batchIndices;
    batchIndices.reserve(kMaxBatchStmts);
    keel::HashSet<keel::StringRef> batchVars;
    keel::HashSet<keel::StringRef> batchCallableReads;
    keel::Array<keel::StringRef> stmtWrites;
    keel::Array<keel::StringRef> stmtCallableReads;

    auto seedWorkspaceVars = [&]() {
        batchVars.clear();
        batchCallableReads.clear();
        eng.workspaceEnv().forEachLocal([&](const keel::String &n, const Value &v) {
            if (!v.isUnset() && !v.isDeleted())
                batchVars.insert(n.as_ref());
        });
    };

    auto flushBatch = [&]() -> bool {
        if (batchIndices.empty())
            return false;
        bool returnedEarly = false;
        if (batchIndices.size() == 1) {
            ASTNode *single = block.children[batchIndices[0]].get();
            batchIndices.clear();
            result = engineImpl(eng).eval->evalStatement(single, src, &returnedEarly);
            seedWorkspaceVars();
            return returnedEarly;
        }

        ASTNode batchBlock(NodeType::BLOCK);
        ASTNode *first = block.children[batchIndices[0]].get();
        batchBlock.line = first->line;
        batchBlock.col = first->col;
        batchBlock.children.reserve(batchIndices.size());
        for (keel::usize idx : batchIndices)
            batchBlock.children.push_back(keel::move(block.children[idx]));

        struct RestoreBatchChildren {
            ASTNode &root;
            ASTNode &blk;
            const keel::Array<keel::usize> &idxs;
            ~RestoreBatchChildren() {
                for (keel::usize k = 0; k < idxs.size() && k < blk.children.size(); ++k)
                    root.children[idxs[k]] = keel::move(blk.children[k]);
            }
        } _restore{block, batchBlock, batchIndices};

        result = engineImpl(eng).eval->evalStatement(&batchBlock, src, &returnedEarly);
        batchIndices.clear();
        seedWorkspaceVars();
        return returnedEarly;
    };

    seedWorkspaceVars();
    for (keel::usize idx = 0; idx < block.children.size(); ++idx) {
        ASTNode *stmt = block.children[idx].get();
        if (!stmt || stmt->type == NodeType::FUNCTION_DEF)
            continue;

        stmtWrites.clear();
        stmtCallableReads.clear();
        keel::usize stmtNodes = 0;
        const bool pure = scanBatchPurity(stmt, eng, batchVars,
                                          stmtWrites, stmtCallableReads, stmtNodes);
        if (!pure) {
            if (flushBatch()) {
                if (outReturnedEarly)
                    *outReturnedEarly = true;
                return result;
            }
            bool returnedEarly = false;
            result = engineImpl(eng).eval->evalStatement(stmt, src, &returnedEarly);
            seedWorkspaceVars();
            if (returnedEarly) {
                if (outReturnedEarly)
                    *outReturnedEarly = true;
                return result;
            }
            continue;
        }

        bool shadowsPriorCall = false;
        for (keel::StringRef w : stmtWrites) {
            if (batchCallableReads.contains(w)) {
                shadowsPriorCall = true;
                break;
            }
        }
        if (shadowsPriorCall
            || batchIndices.size() >= kMaxBatchStmts
            || (batchVars.size() + stmtWrites.size()) > kMaxBatchVars) {
            if (flushBatch()) {
                if (outReturnedEarly)
                    *outReturnedEarly = true;
                return result;
            }
        }

        batchIndices.push_back(idx);
        for (keel::StringRef r : stmtCallableReads)
            batchCallableReads.insert(r);
        for (keel::StringRef w : stmtWrites)
            batchVars.insert(w);
    }
    const bool tailRet = flushBatch();
    if (tailRet && outReturnedEarly)
        *outReturnedEarly = true;
    return result;
}

} // namespace numkit
