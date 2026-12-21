// src/compiler/compiler.cpp
// Top-level Compiler facade entry points and ChunkCompiler script entry +
// identifier/global pre-allocation.
#include <keel/core.h>
#include <keel/math.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/chunk_compiler.hpp"
#include "compiler/internal.hpp"
#include "common/stack_guard.hpp"
#include "common/user_function.hpp"
#include <numkit/value/error.hpp>

namespace numkit {

BytecodeChunk Compiler::compile(const ASTNode *ast,
                                keel::Arc<const keel::String> sourceCode,
                                const CompileContext &ctx) const
{
    UserFunction stamp;
    host_.captureCurrentOrigin(stamp);
    CompileOrigin origin;
    origin.fsName = keel::move(stamp.sourceFs);
    origin.scriptDir = keel::move(stamp.sourceDir);
    origin.scriptFile = keel::move(stamp.sourceFile);
    origin.fileSubfuncs = keel::move(stamp.fileSubfuncs);
    origin.known = !origin.scriptFile.empty() || !origin.scriptDir.empty()
                   || !origin.fsName.empty();
    ChunkCompiler cc(host_, origin, &ctx, nullptr);
    return cc.compileScript(ast, keel::move(sourceCode));
}

BytecodeChunk Compiler::compileFunction(const ASTNode *funcDef,
                                        keel::Arc<const keel::String> sourceCode,
                                        const CompileOrigin &origin) const
{
    ChunkCompiler cc(host_, origin, nullptr, nullptr);
    return cc.compileFunction(funcDef, keel::move(sourceCode));
}

BytecodeChunk ChunkCompiler::compileScript(const ASTNode *ast,
                                           keel::Arc<const keel::String> sourceCode)
{
    chunk_ = BytecodeChunk{};
    chunk_.name.assign("<script>");
    chunk_.sourceCode = keel::move(sourceCode);
    isTopLevel_ = true;
    inFunctionBody_ = false;
    chunk_.originKnown = origin_.known;
    chunk_.originFs = origin_.fsName.clone();
    chunk_.originDir = origin_.scriptDir.clone();
    chunk_.originFile = origin_.scriptFile.clone();
    chunk_.fileSubfuncs = origin_.fileSubfuncs;

    if (!(activeCtx_ && activeCtx_->inheritedScope
          && activeCtx_->inheritedScope->copyScopeGlobalNames(chunk_.globalNames))) {
        host_.copyWorkspaceGlobalNames(chunk_.globalNames);
    }
    preImportGlobals(ast);

    keel::u16 lastReg = compileNode(ast);
    currentLoc_ = {0, 0};
    emitA(OpCode::RET, lastReg);

    peepholeOptimize();
    chunk_.numRegisters = keel::as<keel::u32>(peakReg_);

    for (auto [name, reg] : varRegisters_)
        chunk_.varMap.push_back(VarRegEntry{name.clone(), reg});

    return keel::move(chunk_);
}

void ChunkCompiler::preImportGlobals(const ASTNode *ast)
{
    keel::HashSet<keel::String> identifiers;
    collectAllIdentifiers(ast, identifiers);
    identifiers.insert(keel::String::from("ans"));

    for (const auto &name : identifiers) {
        if (varRegisters_.contains(name))
            continue;

        const Value *existing = nullptr;
        if (activeCtx_ && activeCtx_->inheritedScope)
            existing = activeCtx_->inheritedScope->lookup(name);
        else
            existing = host_.lookupWorkspaceVar(name);

        if (existing && !existing->isUnset() && !existing->isDeleted()) {
            if (nextReg_ >= keel::as<keel::i32>(kInvalidReg))
                throw numkit::Error(
                    "Compiler: register limit exceeded (>65534 registers in chunk)");
            keel::u16 r = keel::as<keel::u16>(nextReg_++);
            if (nextReg_ > peakReg_) peakReg_ = nextReg_;
            if (nextReg_ > maxVarReg_) maxVarReg_ = nextReg_;
            varRegisters_.put(name.clone(), r);
            keel::i32 idx = appendConstant(*existing);
            emitAD(OpCode::LOAD_CONST, r, idx);
            definedRegs_.set(r);
        }
    }

    preallocateAssignedVars(ast);
    preallocatePinnedConstants(ast);
}

void ChunkCompiler::preallocateAssignedVars(const ASTNode *body)
{
    keel::Array<keel::String> assignedNames;
    collectAssignedNames(body, assignedNames);
    for (const auto &name : assignedNames) {
        if (varRegisters_.contains(name))
            continue;
        if (host_.isReservedName(name))
            continue;
        if (nextReg_ >= keel::as<keel::i32>(kInvalidReg))
            throw numkit::Error(
                "Compiler: register limit exceeded (>65534 registers in chunk)");
        keel::u16 r = keel::as<keel::u16>(nextReg_++);
        if (nextReg_ > peakReg_) peakReg_ = nextReg_;
        if (nextReg_ > maxVarReg_) maxVarReg_ = nextReg_;
        varRegisters_.put(name.clone(), r);
    }
}

namespace {
void scanAstForLoopsAndClear(const ASTNode *node, bool inLoop, bool &mayClear,
                             bool &mayInjectVars, keel::Array<keel::f64> &loopNums)
{
    if (!node)
        return;
    if (node->type == NodeType::FUNCTION_DEF || node->type == NodeType::ANON_FUNC)
        return;
    if (node->type == NodeType::IDENTIFIER || node->type == NodeType::COMMAND_CALL) {
        const keel::String &s = node->strValue;
        if (s == "clear" || s == "clearvars" || s == "eval" || s == "evalin" || s == "run")
            mayClear = true;
        if (s == "load" || s == "eval" || s == "evalin" || s == "run")
            mayInjectVars = true;
    } else if (node->type == NodeType::CALL && !node->children.empty()
               && node->children[0]->type == NodeType::IDENTIFIER) {
        const keel::String &s = node->children[0]->strValue;
        if (s == "clear" || s == "clearvars" || s == "eval" || s == "evalin" || s == "run")
            mayClear = true;
        if (s == "load" || s == "eval" || s == "evalin" || s == "run")
            mayInjectVars = true;
    } else if (inLoop && node->type == NodeType::NUMBER_LITERAL && loopNums.size() < 16) {
        bool exists = false;
        for (keel::f64 v : loopNums) {
            if (v == node->numValue && keel::signbit(v) == keel::signbit(node->numValue)) {
                exists = true;
                break;
            }
        }
        if (!exists)
            loopNums.push_back(node->numValue);
    }

    const bool childInLoop = inLoop || node->type == NodeType::FOR_STMT
                             || node->type == NodeType::WHILE_STMT;
    for (const auto &child : node->children)
        scanAstForLoopsAndClear(child.get(), childInLoop, mayClear, mayInjectVars, loopNums);
    for (const auto &t : node->lhsTargets)
        scanAstForLoopsAndClear(t.get(), childInLoop, mayClear, mayInjectVars, loopNums);
    for (const auto &branch : node->branches) {
        scanAstForLoopsAndClear(branch.cond.get(), childInLoop, mayClear, mayInjectVars, loopNums);
        scanAstForLoopsAndClear(branch.body.get(), childInLoop, mayClear, mayInjectVars, loopNums);
    }
    if (node->elseBranch)
        scanAstForLoopsAndClear(node->elseBranch.get(), childInLoop, mayClear, mayInjectVars, loopNums);
}
} // namespace

void ChunkCompiler::preallocatePinnedConstants(const ASTNode *body)
{
    keel::Array<keel::f64> loopNums;
    scanAstForLoopsAndClear(body, false, mayClear_, mayInjectVars_, loopNums);
    if (mayClear_)
        definedRegs_.reset();
    for (keel::f64 v : loopNums) {
        if (nextReg_ >= 65000 || pinnedConstRegs_.size() >= 16)
            break;
        keel::i32 idx = addConstant(v);
        if (pinnedConstRegs_.contains(idx))
            continue;
        keel::u16 r = keel::as<keel::u16>(nextReg_++);
        if (nextReg_ > peakReg_) peakReg_ = nextReg_;
        if (nextReg_ > maxVarReg_) maxVarReg_ = nextReg_;
        emitAD(OpCode::LOAD_CONST, r, idx);
        pinnedConstRegs_.put(idx, r);
    }
}

void ChunkCompiler::collectAssignedNames(const ASTNode *node, keel::Array<keel::String> &out)
{
    if (!node || node->type == NodeType::FUNCTION_DEF)
        return;

    auto pushIdent = [&out](const ASTNode *target) {
        if (target && target->type == NodeType::IDENTIFIER
            && !target->strValue.empty())
            out.push_back(target->strValue.clone());
    };

    if (node->type == NodeType::ASSIGN && !node->children.empty()) {
        const ASTNode *lhs = node->children[0].get();
        if (lhs->type == NodeType::IDENTIFIER) {
            pushIdent(lhs);
        } else if ((lhs->type == NodeType::INDEX || lhs->type == NodeType::CALL
                    || lhs->type == NodeType::FIELD_ACCESS
                    || lhs->type == NodeType::DYNAMIC_FIELD_ACCESS
                    || lhs->type == NodeType::CELL_INDEX)
                   && !lhs->children.empty()) {
            pushIdent(lhs->children[0].get());
        }
    }
    if (node->type == NodeType::MULTI_ASSIGN) {
        for (const auto &name : node->returnNames)
            if (name != "~" && !name.empty())
                out.push_back(name.clone());
        for (const auto &t : node->lhsTargets) {
            const ASTNode *root = t.get();
            while (root && root->type != NodeType::IDENTIFIER && !root->children.empty())
                root = root->children[0].get();
            if (root && root->type == NodeType::IDENTIFIER)
                out.push_back(root->strValue.clone());
        }
    }
    if (node->type == NodeType::FOR_STMT && !node->strValue.empty())
        out.push_back(node->strValue.clone());
    if (node->type == NodeType::TRY_STMT && !node->strValue.empty())
        out.push_back(node->strValue.clone());
    if (node->type == NodeType::GLOBAL_STMT || node->type == NodeType::PERSISTENT_STMT) {
        for (const auto &name : node->paramNames) {
            if (!name.empty())
                out.push_back(name.clone());
        }
    }
    if (node->type == NodeType::ARG_DECL && !node->strValue.empty()) {
        const keel::usize dot = node->strValue.find('.');
        keel::StringRef root = (dot == keel::kInvalidIndex)
                                   ? node->strValue.as_ref()
                                   : node->strValue.substr(0, dot);
        out.push_back(keel::String::from(root));
    }
    if (node->type == NodeType::COMMAND_CALL && host_.isVarDeclCommand(node->strValue)) {
        keel::Array<keel::StringRef> rawArgs;
        rawArgs.reserve(node->children.size());
        for (const auto &ch : node->children)
            rawArgs.push_back(ch->strValue.as_ref());
        host_.extractVarDeclCommandNames(node->strValue, rawArgs.as_ref(), out);
    }
    if (node->type == NodeType::CALL && !node->children.empty()
        && node->children[0]->type == NodeType::IDENTIFIER
        && host_.isVarDeclCommand(node->children[0]->strValue)) {
        keel::Array<keel::StringRef> rawArgs;
        for (keel::usize i = 1; i < node->children.size(); ++i) {
            const auto *ch = node->children[i].get();
            if (ch->type == NodeType::STRING_LITERAL && !ch->strValue.empty())
                rawArgs.push_back(ch->strValue.as_ref());
        }
        host_.extractVarDeclCommandNames(node->children[0]->strValue, rawArgs.as_ref(), out);
    }

    for (const auto &child : node->children)
        collectAssignedNames(child.get(), out);
    for (const auto &branch : node->branches) {
        collectAssignedNames(branch.cond.get(), out);
        collectAssignedNames(branch.body.get(), out);
    }
    if (node->elseBranch)
        collectAssignedNames(node->elseBranch.get(), out);
}

void ChunkCompiler::collectAllIdentifiers(const ASTNode *node, keel::HashSet<keel::String> &out)
{
    if (!node || node->type == NodeType::FUNCTION_DEF)
        return;
    auto insertIdent = [&out](const keel::String &s) {
        if (!out.contains(s))
            out.insert(s.clone());
    };
    if (node->type == NodeType::IDENTIFIER)
        insertIdent(node->strValue);
    if (node->type == NodeType::CALL && !node->children.empty()
        && node->children[0]->type == NodeType::IDENTIFIER)
        insertIdent(node->children[0]->strValue);
    for (const auto &child : node->children)
        collectAllIdentifiers(child.get(), out);
    for (const auto &t : node->lhsTargets)
        collectAllIdentifiers(t.get(), out);
    for (const auto &branch : node->branches) {
        collectAllIdentifiers(branch.cond.get(), out);
        collectAllIdentifiers(branch.body.get(), out);
    }
    if (node->elseBranch)
        collectAllIdentifiers(node->elseBranch.get(), out);
    if (node->type == NodeType::FOR_STMT && !node->strValue.empty())
        insertIdent(node->strValue);
}

} // namespace numkit
