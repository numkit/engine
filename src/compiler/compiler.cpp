// src/core/compiler.cpp
#include <keel/core.h>
#include <keel/math.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "engine/environment.hpp"
#include <numkit/value/error.hpp>
#include <numkit/engine/engine.hpp>
#include "engine/stack_guard.hpp"
#include "compiler/compiler_internal.hpp"


namespace numkit {

Compiler::Compiler(Engine &engine, CodeRegistry &codeReg)
    : engine_(engine)
    , codeReg_(codeReg)
{}

BytecodeChunk Compiler::compile(const ASTNode *ast, keel::Arc<const keel::String> sourceCode,
                                const CompileContext &ctx)
{
    struct CtxGuard
    {
        const CompileContext *&slot;
        const CompileContext *prev;
        CtxGuard(const CompileContext *&s, const CompileContext *cur) noexcept
            : slot(s), prev(s) { slot = cur; }
        ~CtxGuard() noexcept { slot = prev; }
    } ctxGuard(activeCtx_, &ctx);

    chunk_ = BytecodeChunk{};
    chunk_.name.assign("<script>");
    chunk_.sourceCode = keel::move(sourceCode);
    varRegisters_.clear();
    loopStack_.clear();
    constRegCache_.clear();
    pinnedConstRegs_.clear();
    scalarRegs_.reset();
    definedRegs_.reset();
    mayClear_ = false;
    mayInjectVars_ = false;
    upvalueRegs_.clear();
    allScopeUpvalueBoxRegs_.clear();
    nestedFuncInfo_.clear();
    nextReg_ = 0;
    peakReg_ = 0;
    maxVarReg_ = 0;
    currentLoc_ = {};
    isTopLevel_ = true;
    inFunctionBody_ = false;
    inFusionFallback_ = false;
    fusedOperandRegs_.clear();
    nargoutContext_ = 1;
    activeTryDepth_ = 0;
    indexContextArr_ = kInvalidReg;
    indexContextDim_ = 0;
    indexContextNdims_ = 1;

    // Inherit prior-chunk `global X` declarations so split-mode execution
    // keeps routing writes through globalsEnv_. The base workspace's global
    // membership (workspaceEnv_->globals_) is the single source of truth,
    // populated as each top-level `global X` runs on either engine.
    for (const auto &g : engine_.workspaceEnv().globalNames())
        chunk_.globalNames.push_back(g.clone());

    // Pre-import: scan AST for identifiers that exist in workspaceEnv,
    // allocate registers and emit LOAD_CONST before main code.
    // This prevents imports inside loops from resetting each iteration.
    preImportGlobals(ast);

    keel::u16 lastReg = compileNode(ast);
    emitA(OpCode::RET, lastReg);

    peepholeOptimize();

    // Use the peak nextReg_ over the chunk — nextReg_ shrinks at
    // statement boundaries (compileBlock releases temps), but the
    // runtime needs to size R[] for the highest slot ever written.
    chunk_.numRegisters = keel::as<keel::u32>(peakReg_);

    // Save variable→register mapping for environment export
    for (auto [name, reg] : varRegisters_)
        chunk_.varMap.push_back(VarRegEntry{name.clone(), reg});

    isTopLevel_ = false;
    return keel::move(chunk_);
}

// ============================================================
// Register allocation
// ============================================================

void Compiler::preImportGlobals(const ASTNode *ast)
{
    // Collect all identifiers referenced in the AST
    keel::HashSet<keel::String> identifiers;
    collectAllIdentifiers(ast, identifiers);
    // Pre-import `ans` when already defined in the enclosing workspace/scope so
    // a void statement (e.g. `disp(...)`, `set(...)`) that writes no value
    // preserves the existing `ans` instead of exporting an unset slot.
    identifiers.insert(keel::String::from("ans"));

    // Pre-allocate a register and emit LOAD_CONST for every identifier that
    // resolves to a value — including built-in constants (pi, eps, …) and
    // pseudo-vars (ans) that have been persisted or injected. Keeping the
    // LOAD_CONST at chunk entry is load-bearing: if varRegLookup lazily
    // emitted the LOAD_CONST inside a loop body on the first read of, say,
    // a shadowed `i`, the backward JMP would land on that LOAD_CONST every
    // iteration and re-initialise the variable to its import value (infinite
    // loop).
    for (const auto &name : identifiers) {
        if (varRegisters_.contains(name))
            continue; // already allocated

        Value *existing = nullptr;
        if (activeCtx_ && activeCtx_->inheritedScope) {
            if (activeCtx_->callerDynVars) {
                if (const Value *v = activeCtx_->callerDynVars->get(name))
                    existing = const_cast<Value *>(v);
            }
            if (!existing)
                existing = activeCtx_->inheritedScope->get(name);
        } else {
            existing = engine_.getVariable(name);
        }
        // Import any defined value (including `[]` empty matrices, which
        // are legal values). Only unset / deleted slots get skipped.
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

    // Pre-allocate slots for every variable that gets WRITTEN anywhere
    // in the AST. Without this, a variable's slot is whatever happened
    // to be free when its first assignment was compiled — high if the
    // RHS used many temps. With statement-boundary temp release in
    // compileBlock that puts variables fragmented across the slot
    // range, wasting space below maxVarReg_ and exhausting the 256-slot
    // chunk on workloads that don't otherwise need that many slots.
    // Pre-allocating clusters all variables at LOW slots and leaves
    // the high range free for transient temps. No code is emitted —
    // values land via assignment as usual.
    preallocateAssignedVars(ast);
    preallocatePinnedConstants(ast);
}

void Compiler::preallocateAssignedVars(const ASTNode *body)
{
    keel::Array<keel::String> assignedNames;
    collectAssignedNames(body, assignedNames);
    for (const auto &name : assignedNames) {
        if (varRegisters_.contains(name))
            continue;
        if (engine_.isReservedName(name))
            continue; // reserved/pseudo-vars are looked up on demand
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

void Compiler::preallocatePinnedConstants(const ASTNode *body)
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

void Compiler::collectAssignedNames(const ASTNode *node, keel::Array<keel::String> &out)
{
    if (!node)
        return;
    // Don't descend into nested function definitions — they have their
    // own scope and compile separately.
    if (node->type == NodeType::FUNCTION_DEF)
        return;

    auto pushIdent = [&out](const ASTNode *target) {
        if (target && target->type == NodeType::IDENTIFIER
            && !target->strValue.empty())
            out.push_back(target->strValue.clone());
    };

    if (node->type == NodeType::ASSIGN && !node->children.empty()) {
        // Simple `name = expr` (also covers a(idx)=... where LHS is
        // INDEX/CALL → identifier is children[0]->children[0]).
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
        // Complex targets ([s.f, a(i)] = ...) carry their lvalue here;
        // the mutated variable is the chain root.
        for (const auto &t : node->lhsTargets) {
            const ASTNode *root = t.get();
            while (root && root->type != NodeType::IDENTIFIER
                   && !root->children.empty())
                root = root->children[0].get();
            if (root && root->type == NodeType::IDENTIFIER)
                out.push_back(root->strValue.clone());
        }
    }
    if (node->type == NodeType::FOR_STMT && !node->strValue.empty())
        out.push_back(node->strValue.clone());
    if (node->type == NodeType::ARG_DECL && !node->strValue.empty()) {
        const keel::usize dot = node->strValue.find('.');
        keel::StringRef root = (dot == keel::kInvalidIndex)
                                   ? node->strValue.as_ref()
                                   : node->strValue.substr(0, dot);
        out.push_back(keel::String::from(root));
    }
    if (node->type == NodeType::COMMAND_CALL && engine_.isVarDeclCommand(node->strValue)) {
        keel::Array<keel::StringRef> rawArgs;
        rawArgs.reserve(node->children.size());
        for (const auto &ch : node->children)
            rawArgs.push_back(ch->strValue.as_ref());
        engine_.extractVarDeclCommandNames(node->strValue, rawArgs.as_ref(), out);
    }
    if (node->type == NodeType::CALL && !node->children.empty()
        && node->children[0]->type == NodeType::IDENTIFIER
        && engine_.isVarDeclCommand(node->children[0]->strValue)) {
        keel::Array<keel::StringRef> rawArgs;
        for (keel::usize i = 1; i < node->children.size(); ++i) {
            const auto *ch = node->children[i].get();
            if (ch->type == NodeType::STRING_LITERAL && !ch->strValue.empty())
                rawArgs.push_back(ch->strValue.as_ref());
        }
        engine_.extractVarDeclCommandNames(node->children[0]->strValue, rawArgs.as_ref(), out);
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

void Compiler::collectAllIdentifiers(const ASTNode *node, keel::HashSet<keel::String> &out)
{
    if (!node)
        return;
    // Don't recurse into function definitions — they compile with separate scope
    if (node->type == NodeType::FUNCTION_DEF)
        return;
    auto insertIdent = [&out](const keel::String &s) {
        if (!out.contains(s))
            out.insert(s.clone());
    };
    if (node->type == NodeType::IDENTIFIER)
        insertIdent(node->strValue);
    // Also collect from CALL target names
    if (node->type == NodeType::CALL && !node->children.empty()
        && node->children[0]->type == NodeType::IDENTIFIER)
        insertIdent(node->children[0]->strValue);
    // Recurse
    for (const auto &child : node->children)
        collectAllIdentifiers(child.get(), out);
    // MULTI_ASSIGN complex targets ([a(i), s.(e)] = ...) read variables
    // (indices, dynamic field names) that live only under lhsTargets.
    for (const auto &t : node->lhsTargets)
        collectAllIdentifiers(t.get(), out);
    for (const auto &branch : node->branches) {
        collectAllIdentifiers(branch.cond.get(), out);
        collectAllIdentifiers(branch.body.get(), out);
    }
    if (node->elseBranch)
        collectAllIdentifiers(node->elseBranch.get(), out);
    // Also strValue for for-loop variable, function names, etc.
    if (node->type == NodeType::FOR_STMT && !node->strValue.empty())
        insertIdent(node->strValue);
}

} // namespace numkit
