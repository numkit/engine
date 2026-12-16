// src/compiler/compiler_call.cpp
// Function call, anonymous closure, and superclass call compilation.
#include <keel/core.h>
#include <keel/number.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/environment.hpp"
#include "engine/stack_guard.hpp"
#include <numkit/engine/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

// `inputname(k)` inside the callee can return it), otherwise empty.
// Skips the side-table write entirely if every arg is non-identifier
// (the common case for arithmetic / literal args) to keep the table
// sparse.
void Compiler::recordCallArgNames(const ASTNode *callNode, keel::usize callInstrIdx)
{
    if (!callNode || callNode->children.size() < 2)
        return;
    keel::Array<keel::String> names;
    names.reserve(callNode->children.size() - 1);
    bool anyIdent = false;
    bool cslShifted = false;
    for (keel::usize i = 1; i < callNode->children.size(); ++i) {
        const auto &child = callNode->children[i];
        if (!cslShifted && child
            && (child->type == NodeType::FIELD_ACCESS
                || child->type == NodeType::DYNAMIC_FIELD_ACCESS
                || child->type == NodeType::CELL_INDEX)) {
            cslShifted = true;
        }
        if (!cslShifted && child && child->type == NodeType::IDENTIFIER
            && !engine_.isReservedName(child->strValue)) {
            names.push_back(child->strValue.clone());
            anyIdent = true;
        } else {
            names.emplace_back();
        }
    }
    if (anyIdent) {
        chunk_.callSiteArgNames.put(keel::as<keel::u32>(callInstrIdx),
                                    keel::move(names));
    }
}

keel::u16 Compiler::compileCall(const ASTNode *node)
{
    const keel::u16 callNargout = nargoutContext_;
    struct NargoutRestore
    {
        keel::u16 &ref;
        keel::u16 saved;
        ~NargoutRestore() { ref = saved; }
    } nargoutGuard{nargoutContext_, callNargout};
    nargoutContext_ = 1;

    // Element-wise fusion fast path: if `node` matches a registered idiom, emit
    // FUSE_EWISE + the normally compiled idiom as fallback.
    if (keel::i32 r = tryCompileFused(node); r >= 0) return keel::as<keel::u16>(r);

    auto *funcNode = node->children[0].get();

    if (keel::i32 r = tryCompilePairedPermuteCall(node, callNargout); r >= 0)
        return keel::as<keel::u16>(r);

    // Superclass-qualified call `lhs@Base(args)`. Only meaningful inside a
    // classdef super-call `obj@Base(args)` / `method@Base(obj,…)` (single
    // output). Compiled into the method/ctor chunk so the body runs on the VM.
    if (funcNode->type == NodeType::SUPERCLASS_REF)
        return compileSuperCall(node, funcNode, /*explicitOutBase=*/-1, /*nout=*/1);

    // Qualified-name call: a chain of FIELD_ACCESS over a root IDENTIFIER
    // (`pkg.foo(x)`, `pkg.sub.bar(x)`). Treat as a flat CALL on the
    // dotted name when the root identifier is NOT a known variable
    // (workspace or local register). A local/workspace variable named
    // the same as the namespace shadows it — fall through to the
    // FIELD_ACCESS path so existing struct semantics are preserved.
    //
    // INVARIANT: this check uses workspaceEnv state at compile time. It
    // works because Engine::eval splits multi-statement scripts into
    // per-statement chunks and syncs workspace between them — so by the
    // time we compile statement N, workspaceEnv reflects 1..N-1's
    // assignments. If split-mode is ever removed, this check needs to
    // be runtime-driven via a new opcode.
    bool argHasEnd = false;
    for (keel::usize i = 1; i < node->children.size(); ++i)
        if (refsTopLevelEnd(node->children[i].get())) {
            argHasEnd = true;
            break;
        }
    if (funcNode->type == NodeType::FIELD_ACCESS && !argHasEnd) {
        const ASTNode *rootIdent = nullptr;
        keel::String qualified = tryBuildQualifiedName(funcNode, &rootIdent);
        if (!qualified.empty()) {
            const keel::String &root = rootIdent->strValue;
            const bool isLocalVar = varRegisters_.contains(root)
                                    || upvalueRegs_.contains(root);
            const bool isWorkspaceVar =
                isTopLevel_ && engine_.workspaceEnv().getLocal(root) != nullptr;
            if (!isLocalVar && !isWorkspaceVar
                // Reference `gca.Parent.Children(2)`: nothing registered
                // under the dotted name, but the HEAD is a plain
                // callable → the callee is a VALUE (call-then-fields
                // chain, portion 30) and the args index it — fall
                // through to the CALL_METHOD (property-then-index) path
                // below.
                && !(engine_.hasCallableName(root)
                     && !engine_.findClass(root)
                     && !engine_.classCtor(root)
                     && !engine_.hasExternalFunction(qualified))) {
                // Compile arguments and emit a regular CALL with the
                // dotted name as the function reference. Resolution is
                // delegated to the runtime CALL handler, which already
                // walks externalFuncs_ (incl. registered namespaces) and
                // the m-file resolver (incl. +pkg/.../<leaf>.m). A
                // brace-index arg (pkg.fn(c{:})) routes through
                // CALL_FLATTEN instead — same full dispatch, plus the
                // runtime CSL splat — exactly like plain-name calls
                // (bugs/closed/core/qualified-call-no-csl-splat).
                keel::usize nargs = node->children.size() - 1;
                bool anyBraceArg = false;
                for (keel::usize i = 1; i < node->children.size(); ++i)
                    if (node->children[i]->type == NodeType::CELL_INDEX) {
                        anyBraceArg = true;
                        break;
                    }
                keel::Array<keel::u16> argRegs;
                argRegs.reserve(nargs);
                for (keel::usize i = 1; i < node->children.size(); ++i)
                    argRegs.push_back(anyBraceArg
                                          ? compileNodeExpand(node->children[i].get())
                                          : compileNode(node->children[i].get()));
                keel::u16 argBase = nextReg_;
                for (keel::usize i = 0; i < argRegs.size(); ++i) {
                    keel::u16 slot = tempReg();
                    if (argRegs[i] != slot)
                        emitAB(OpCode::MOVE, slot, argRegs[i]);
                }
                keel::u16 dst = tempReg();
                keel::i32 funcIdx = addStringConstant(qualified);
                emit(Instruction::make_abcde(anyBraceArg ? OpCode::CALL_FLATTEN
                                                         : OpCode::CALL,
                                             dst,
                                             argBase,
                                             keel::as<keel::u16>(nargs),
                                             funcIdx,
                                             anyBraceArg ? callNargout : 0));
                return dst;
            }
        }
    }

    // OBJECT dotted call `obj.name(args)`: emit CALL_METHOD so the
    // runtime can dispatch a class method (vs property-then-index or a
    // struct-field func handle / array index in the fallback). Object
    // model §3. The qualified-namespace form (`pkg.fn(x)`) was handled
    // above; this is the variable/expression-rooted dotted call.
    //
    // Exception: when an argument references `end` at this level
    // (`s.arr(end)`), CALL_METHOD can't supply the field's size for the
    // `end` context (the field is fetched only at runtime). Those fall
    // through to the FIELD_GET + CALL_INDIRECT path below, which binds
    // `end` to the materialised field value. `end` in a method arg is
    // not meaningful, so objects lose nothing.
    if (funcNode->type == NodeType::FIELD_ACCESS && !argHasEnd) {
        keel::u16 objReg = compileNode(funcNode->children[0].get());
        const keel::usize nargs = node->children.size() - 1;
        // Brace-index args with a dotted callee (obj.fh(c{:}),
        // obj.method(c{:})): expansion compile — the CALL_METHOD handler
        // flattens the CSL at runtime
        // (bugs/closed/lang/handle-call-csl-splat).
        bool mAnyBrace = false;
        for (keel::usize i = 1; i < node->children.size(); ++i)
            if (node->children[i]->type == NodeType::CELL_INDEX)
                { mAnyBrace = true; break; }
        keel::Array<keel::u16> argRegs;
        argRegs.reserve(nargs);
        if (mAnyBrace) {
            for (keel::usize i = 1; i < node->children.size(); ++i)
                argRegs.push_back(compileNodeExpand(node->children[i].get()));
        } else {
            IndexContextGuard guard(*this, objReg, keel::as<keel::u16>(nargs));
            for (keel::usize i = 1; i < node->children.size(); ++i) {
                guard.setDim(keel::as<keel::u16>(i - 1));
                argRegs.push_back(compileNode(node->children[i].get()));
            }
        }
        keel::u16 argBase = nextReg_;
        for (keel::usize i = 0; i < argRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (argRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, argRegs[i]);
        }
        keel::u16 dst = tempReg();
        keel::i32 nameIdx = addStringConstant(funcNode->strValue);
        keel::usize callIdx = chunk_.code.size();
        emit(Instruction::make_abcde(OpCode::CALL_METHOD, dst, objReg, argBase,
                                     nameIdx, keel::as<keel::u16>(argRegs.size())));
        recordCallArgNames(node, callIdx);
        return dst;
    }

    // Non-identifier call target (e.g. anonymous func expression called
    // directly, or a chained indexing form like `f(x)(i)`).
    // For the indexing case, `end` inside the arg list must bind to numel /
    // dimSize of the call target — without this guard it leaks the outer
    // (possibly zero-init) indexContextArr_ and resolves to the wrong size.
    // For function-handle invocation `end` isn't legal in the reference engine anyway, so
    // binding the guard to fhReg is harmless there.
    if (funcNode->type != NodeType::IDENTIFIER) {
        keel::u16 fhReg = compileNode(funcNode);
        const keel::usize nargs = node->children.size() - 1;
        // Brace-index args with a computed callee (obj.fh(c{:}),
        // s.f(x, c{:})): expansion compile + CALL_INDIRECT_FLATTEN —
        // the same CSL splat the identifier-callee gate provides
        // (bugs/closed/lang/handle-call-csl-splat).
        bool faAnyBrace = false;
        for (keel::usize i = 1; i < node->children.size(); ++i)
            if (node->children[i]->type == NodeType::CELL_INDEX)
                { faAnyBrace = true; break; }
        if (faAnyBrace) {
            keel::Array<keel::u16> argRegs;
            for (keel::usize i = 1; i < node->children.size(); ++i)
                argRegs.push_back(compileNodeExpand(node->children[i].get()));
            keel::u16 argBase = nextReg_;
            for (keel::usize i = 0; i < argRegs.size(); ++i) {
                keel::u16 slot = tempReg();
                if (argRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, argRegs[i]);
            }
            keel::u16 dst = tempReg();
            emit(Instruction::make_abcde(OpCode::CALL_INDIRECT_FLATTEN,
                                         dst, fhReg, argBase,
                                         keel::as<keel::u16>(argRegs.size()),
                                         keel::max<keel::usize>(nargoutContext_, 1)));
            return dst;
        }
        keel::Array<keel::u16> argRegs;
        argRegs.reserve(nargs);
        {
            IndexContextGuard guard(*this, fhReg, keel::as<keel::u16>(nargs));
            for (keel::usize i = 1; i < node->children.size(); ++i) {
                guard.setDim(keel::as<keel::u16>(i - 1));
                argRegs.push_back(compileNode(node->children[i].get()));
            }
        }
        keel::u16 argBase = nextReg_;
        for (keel::usize i = 0; i < argRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (argRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, argRegs[i]);
        }
        keel::u16 dst = tempReg();
        keel::usize callIdx = chunk_.code.size();
        emit(Instruction::make_abcde(OpCode::CALL_INDIRECT,
                                     dst,
                                     fhReg,
                                     argBase,
                                     (callNargout == 0) ? 1 : 0,
                                     keel::as<keel::u16>(argRegs.size())));
        recordCallArgNames(node, callIdx);
        return dst;
    }

    const keel::String &name = funcNode->strValue;
    keel::usize nargs = node->children.size() - 1;

    if (engine_.isVarDeclCommand(name)) {
        keel::Array<keel::StringRef> rawArgs;
        for (keel::usize i = 1; i <= nargs; ++i) {
            auto *argNode = node->children[i].get();
            if (argNode->type == NodeType::STRING_LITERAL)
                rawArgs.push_back(argNode->strValue.as_ref());
        }
        keel::Array<keel::String> declared;
        engine_.extractVarDeclCommandNames(name, rawArgs.as_ref(), declared);
        for (const auto &tok : declared) {
            if (!engine_.isReservedName(tok)) {
                keel::u16 reg = varRegWrite(tok);
                if (!mayClear_)
                    definedRegs_.set(reg);
            }
        }
    }

    if (keel::i32 r = tryCompileWorkspaceBuiltinCall(node, name, nargs); r >= 0)
        return keel::as<keel::u16>(r);

    // Check if it's a known variable (local or from workspaceEnv)
    // → could be array indexing OR func handle call — emit CALL_INDIRECT
    bool isKnownVar = varRegisters_.contains(name) || upvalueRegs_.contains(name);
    if (isKnownVar && (name == "nargin" || name == "nargout")
        && !chunk_.assignedVars.contains(name)) {
        isKnownVar = false;
    }

    // Also check workspaceEnv (or scoped eval caller vars) for variables from previous eval() calls
    if (!isKnownVar && isTopLevel_ && !engine_.isReservedName(name)) {
        Value *existing = nullptr;
        if (activeCtx_ && activeCtx_->inheritedScope) {
            if (activeCtx_->callerDynVars)
                existing = const_cast<Value *>(activeCtx_->callerDynVars->get(name));
            if (!existing)
                existing = activeCtx_->inheritedScope->get(name);
        } else {
            existing = engine_.getVariable(name);
        }
        if (existing && !existing->isUnset() && !existing->isDeleted()) {
            // Variable exists — check if it's a callable function handle.
            // Callable variables take priority over same-name external functions.
            bool isCallable = existing->isFuncHandle();
            if (isCallable || (!engine_.isKnownLeafName(name) && !engine_.hasFunction(name))) {
                isKnownVar = true;
            }
        }
    }

    if (isKnownVar) {
        keel::u16 fhReg = varRegLookup(name);
        if (const keel::u16 *uvReg = upvalueRegs_.get(name)) {
            keel::i32 nameIdx = addStringConstant(name);
            emit(Instruction::make_abcde(OpCode::UPVAL_LOAD, fhReg, *uvReg, 0, nameIdx, 0));
        }

        bool varAnyBrace = false;
        for (keel::usize i = 1; i < node->children.size(); ++i)
            if (node->children[i]->type == NodeType::CELL_INDEX)
                { varAnyBrace = true; break; }
        if (varAnyBrace) {
            keel::Array<keel::u16> argRegs;
            for (keel::usize i = 1; i < node->children.size(); ++i)
                argRegs.push_back(compileNodeExpand(node->children[i].get()));
            keel::u16 argBase = nextReg_;
            for (keel::usize i = 0; i < argRegs.size(); ++i) {
                keel::u16 slot = tempReg();
                if (argRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, argRegs[i]);
            }
            keel::u16 dst = tempReg();
            emit(Instruction::make_abcde(OpCode::CALL_INDIRECT_FLATTEN,
                                         dst, fhReg, argBase,
                                         keel::as<keel::u16>(argRegs.size()),
                                         keel::max<keel::usize>(nargoutContext_, 1)));
            return dst;
        }

        auto isColonAllArg = [](const ASTNode *n) noexcept -> bool {
            return n && n->type == NodeType::COLON_EXPR && n->children.empty();
        };

        if (nargoutContext_ <= 1 && nargs == 1) {
            IndexContextGuard guard(*this, fhReg, 1);
            keel::u16 idxReg = compileNode(node->children[1].get());
            keel::u16 dst = tempReg();
            keel::usize callIdx = chunk_.code.size();
            emitABC(OpCode::INDEX_GET, dst, fhReg, idxReg);
            recordCallArgNames(node, callIdx);
            return dst;
        }

        if (nargoutContext_ <= 1 && nargs == 2) {
            const ASTNode *arg0 = node->children[1].get();
            const ASTNode *arg1 = node->children[2].get();
            const bool c0 = isColonAllArg(arg0);
            const bool c1 = isColonAllArg(arg1);
            IndexContextGuard guard(*this, fhReg, 2);
            if (!c0 && c1) {
                keel::u16 rowReg = compileNode(arg0);
                keel::u16 dst = tempReg();
                keel::usize callIdx = chunk_.code.size();
                emitABC(OpCode::ROW_GET, dst, fhReg, rowReg);
                recordCallArgNames(node, callIdx);
                return dst;
            }
            if (c0 && !c1) {
                guard.setDim(1);
                keel::u16 colReg = compileNode(arg1);
                keel::u16 dst = tempReg();
                keel::usize callIdx = chunk_.code.size();
                emitABC(OpCode::COL_GET, dst, fhReg, colReg);
                recordCallArgNames(node, callIdx);
                return dst;
            }
            keel::u16 rowReg = compileNode(arg0);
            guard.setDim(1);
            keel::u16 colReg = compileNode(arg1);
            keel::u16 dst = tempReg();
            keel::usize callIdx = chunk_.code.size();
            emit(Instruction::make_abcde(OpCode::INDEX_GET_2D, dst, fhReg, rowReg, 0, colReg));
            recordCallArgNames(node, callIdx);
            return dst;
        }

        IndexContextGuard guard(*this, fhReg, keel::as<keel::u16>(nargs));

        keel::Array<keel::u16> argRegs;
        for (keel::usize i = 1; i < node->children.size(); ++i) {
            guard.setDim(keel::as<keel::u16>(i - 1));
            argRegs.push_back(compileNode(node->children[i].get()));
        }

        keel::u16 argBase = keel::as<keel::u16>(nextReg_);
        for (keel::usize i = 0; i < argRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (argRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, argRegs[i]);
        }
        keel::u16 dst = tempReg();
        keel::usize callIdx = chunk_.code.size();
        emit(Instruction::make_abcde(OpCode::CALL_INDIRECT,
                                     dst,
                                     fhReg,
                                     argBase,
                                     (callNargout == 0) ? 1 : 0,
                                     keel::as<keel::u16>(argRegs.size())));
        recordCallArgNames(node, callIdx);
        return dst;
    }

    // Nested function call in lexical scope: pass user args + hidden upvalue boxes
    {
        if (const NestedFuncInfo *ninfo = nestedFuncInfo_.get(name)) {
            bool anyBraceArg = false;
            for (keel::usize i = 1; i < node->children.size(); ++i)
                if (node->children[i]->type == NodeType::CELL_INDEX) { anyBraceArg = true; break; }
            keel::Array<keel::u16> argRegs;
            argRegs.reserve(nargs + ninfo->upvalueNames.size());
            for (keel::usize i = 1; i < node->children.size(); ++i) {
                argRegs.push_back(anyBraceArg
                                      ? compileNodeExpand(node->children[i].get())
                                      : compileNode(node->children[i].get()));
            }
            for (const auto &uvName : ninfo->upvalueNames) {
                if (const keel::u16 *box = allScopeUpvalueBoxRegs_.get(uvName))
                    argRegs.push_back(*box);
            }
            keel::u16 argBase = keel::as<keel::u16>(nextReg_);
            for (keel::usize i = 0; i < argRegs.size(); ++i) {
                keel::u16 slot = tempReg();
                if (argRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, argRegs[i]);
            }
            keel::u16 dst = tempReg();
            keel::i32 funcIdx = addStringConstant(ninfo->compiledName);
            keel::usize callIdx = chunk_.code.size();
            emit(Instruction::make_abcde(anyBraceArg ? OpCode::CALL_FLATTEN : OpCode::CALL,
                                         dst,
                                         argBase,
                                         keel::as<keel::u16>(argRegs.size()),
                                         funcIdx,
                                         callNargout));
            if (!anyBraceArg)
                recordCallArgNames(node, callIdx);
            return dst;
        }
    }

    // File-private local subfunction in the current m-file shadows builtins/globals.
    const keel::StringRef fileSub = resolveFileSubfunc(name);
    const keel::StringRef callTarget = fileSub.empty() ? name.as_ref() : fileSub;

    // Fast path: 1-arg inline builtins — skip MOVE, pass arg register directly
    if (!mayInjectVars_ && fileSub.empty()) {
        FastBuiltinId builtinId = resolveBuiltinId(name, nargs);
        if (builtinId != FastBuiltinId::None && nargs == 1) {
            keel::u16 arg = compileNode(node->children[1].get());
            keel::u16 dst = tempReg();
            emit(Instruction::make_abcde(OpCode::CALL_BUILTIN,
                                         dst, arg, 1,
                                         keel::as<keel::i32>(keel::to_underlying(builtinId)), 0));
            if (scalarRegs_.test(arg) && isUnaryFastBuiltin(builtinId))
                scalarRegs_.set(dst);
            return dst;
        }
    }

    // Comma-separated-list call args f(a, c{:}, c{vec}, b): a cell brace-index arg
    // with a multi-valued subscript splices its selected contents into the call's
    // argument list at runtime (CSL). Lower to CALL_VARARGS, which builds the runtime
    // arg vector from a single cell and dispatches. v1: bare colon c{:} (mode 1, all)
    // and a SYNTACTICALLY-multi subscript c{1:2} / c{[1 3]} (mode 2, selected); a
    // scalar/variable subscript c{i} stays the normal path (single value -- the
    // scalar/vector distinction is only known at runtime, and f(c{i}) must stay cheap).
    // First-class call args: if any argument is a brace cell-index c{sub} (which may
    // produce a comma-separated list at runtime -- including a variable subscript, the
    // case the campaign opcodes could not splice), compile every arg with
    // compileNodeExpand (preserving a CSL) into consecutive registers and emit
    // CALL_FLATTEN, which flattens any CSL arg into the runtime arg list and runs the
    // full target dispatch (all call targets). A call with no brace-index arg uses the
    // hot normal CALL below, untouched. Single output here; multi-output is in
    // compileCallMulti. See dev-docs/memory/csl_first_class.md.
    bool anyBraceArg = false;
    for (keel::usize i = 1; i < node->children.size(); ++i)
        if (node->children[i]->type == NodeType::CELL_INDEX) { anyBraceArg = true; break; }
    if (anyBraceArg) {
        keel::Array<keel::u16> argRegs;
        for (keel::usize i = 1; i < node->children.size(); ++i)
            argRegs.push_back(compileNodeExpand(node->children[i].get()));
        keel::u16 argBase = nextReg_;
        for (keel::usize i = 0; i < argRegs.size(); ++i) {
            keel::u16 slot = tempReg();
            if (argRegs[i] != slot)
                emitAB(OpCode::MOVE, slot, argRegs[i]);
        }
        keel::u16 dst     = tempReg();
        keel::i32 funcIdx = addStringConstant(callTarget);
        emit(Instruction::make_abcde(OpCode::CALL_FLATTEN, dst, argBase,
                                     keel::as<keel::u16>(argRegs.size()), funcIdx,
                                     callNargout));
        return dst;
    }

    // Compile arguments into consecutive registers
    keel::Array<keel::u16> argRegs;
    for (keel::usize i = 1; i < node->children.size(); ++i) {
        argRegs.push_back(compileNode(node->children[i].get()));
    }

    keel::u16 argBase = nextReg_;
    for (keel::usize i = 0; i < argRegs.size(); ++i) {
        keel::u16 slot = tempReg();
        if (argRegs[i] != slot) {
            emitAB(OpCode::MOVE, slot, argRegs[i]);
        }
    }

    keel::u16 dst = tempReg();

    // Try to resolve as inline scalar builtin
    FastBuiltinId builtinId = (mayInjectVars_ || !fileSub.empty())
                                  ? FastBuiltinId::None
                                  : resolveBuiltinId(name, nargs);
    if (builtinId != FastBuiltinId::None) {
        emit(Instruction::make_abcde(OpCode::CALL_BUILTIN,
                                     dst,
                                     argBase,
                                     keel::as<keel::u16>(nargs),
                                     keel::as<keel::i32>(keel::to_underlying(builtinId)),
                                     0));
        return dst;
    }

    // General CALL
    keel::i32 funcIdx = addStringConstant(callTarget);
    keel::usize callIdx = chunk_.code.size();
    emit(Instruction::make_abcde(OpCode::CALL,
                                 dst,
                                 argBase,
                                 keel::as<keel::u16>(nargs),
                                 funcIdx,
                                 callNargout));
    recordCallArgNames(node, callIdx);
    return dst;
}

} // namespace numkit
