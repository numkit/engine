// src/compiler/compiler_command.cpp
// Workspace introspection builtins and command-style call compilation.
#include <keel/core.h>
#include <keel/number.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/compiler_internal.hpp"
#include "engine/engine_internal.hpp"
#include "engine/stack_guard.hpp"
#include "vm/vm.hpp"
#include <numkit/core/engine.hpp>
#include <numkit/value/error.hpp>

namespace numkit {

namespace {

[[nodiscard]] constexpr bool isClearFlag(keel::StringRef s) noexcept
{
    return s == "all" || s == "classes" || s == "functions"
        || s == "global" || s == "-regexp" || s == "import";
}

} // namespace

keel::i32 Compiler::tryCompileWorkspaceBuiltinCall(const ASTNode *node,
                                                   keel::StringRef name,
                                                   keel::usize nargs)
{
    // ── Workspace introspection builtins → opcodes inside functions ──
    if (!isTopLevel_) {
        // exist(expr) or exist(expr, filter) → EXIST_VAR dst, nameReg, filterReg
        if (name == "exist" && (nargs == 1 || nargs == 2)) {
            keel::u16 nameReg = compileNode(node->children[1].get());
            keel::u16 filterReg = 0;
            if (nargs == 2) {
                filterReg = compileNode(node->children[2].get());
            }
            keel::u16 dst = tempReg();
            emitABC(OpCode::EXIST_VAR, dst, nameReg, filterReg);
            return keel::as<keel::i32>(dst);
        }
    }

    // clear(expr) works both inside functions and at top-level
    if (name == "clear") {
        if (nargoutContext_ > 0)
            return -1;
        bool anyBrace = false;
        bool anyWildcard = false;
        keel::Array<keel::u16> argRegs;
        argRegs.reserve(nargs);
        for (keel::usize i = 1; i <= nargs; ++i) {
            auto *argNode = node->children[i].get();
            if (argNode->type == NodeType::STRING_LITERAL) {
                const keel::String &pat = argNode->strValue;
                const bool hasGlob = (pat.find('*') != keel::kInvalidIndex || pat.find('?') != keel::kInvalidIndex);
                if (hasGlob) anyWildcard = true;
                if (hasGlob) {
                    for (const auto &[vname, reg] : varRegisters_) {
                        if (engine_.isReservedName(vname) == 0 && matchClearGlob(pat, vname)) {
                            emitA(OpCode::CLEAR_VAR, reg);
                            emitUpvalStoreIfShared(vname, reg);
                        }
                    }
                } else if (const keel::u16 *regp = varRegisters_.get(pat);
                           regp && engine_.isReservedName(pat) == 0) {
                    emitA(OpCode::CLEAR_VAR, *regp);
                    emitUpvalStoreIfShared(pat, *regp);
                }
                if (isTopLevel_ || mayInjectVars_ || hasGlob)
                    argRegs.push_back(compileNode(argNode));
            } else {
                const bool isBrace = (argNode->type == NodeType::CELL_INDEX);
                if (isBrace)
                    anyBrace = true;
                keel::u16 nameReg = isBrace ? compileNodeExpand(argNode) : compileNode(argNode);
                emitAB(OpCode::CLEAR_DYN, nameReg, keel::as<keel::u16>(nargs));
                if (isTopLevel_ || mayInjectVars_)
                    argRegs.push_back(nameReg);
            }
        }
        if (nargs == 0) {
            for (auto [vname, reg] : varRegisters_) {
                if (engine_.isReservedName(vname) == 0) {
                    emitA(OpCode::CLEAR_VAR, reg);
                    emitUpvalStoreIfShared(vname, reg);
                }
            }
        }
        // On top-level (or when dynamic injection / wildcards exist), also call externalFunc.
        if (isTopLevel_ || mayInjectVars_ || anyWildcard) {
            keel::u16 argBase = nextReg_;
            for (keel::usize i = 0; i < argRegs.size(); ++i) {
                keel::u16 slot = tempReg();
                if (argRegs[i] != slot)
                    emitAB(OpCode::MOVE, slot, argRegs[i]);
            }
            keel::u16 dst = tempReg();
            keel::i32 funcIdx = addStringConstant(name);
            emit(Instruction::make_abcde(anyBrace ? OpCode::CALL_FLATTEN : OpCode::CALL,
                                         dst,
                                         argBase,
                                         keel::as<keel::u16>(nargs),
                                         funcIdx,
                                         0));
            return keel::as<keel::i32>(dst);
        }
        return keel::as<keel::i32>(tempReg());
    }

    if (!isTopLevel_ && nargoutContext_ == 0) {
        // who(expr...) / whos(expr...) → WHO/WHOS with args (statement context only;
        // nargout > 0 falls through to CALL so the builtin returns the cell/struct array)
        if (name == "who" || name == "whos") {
            OpCode op = (name == "who") ? OpCode::WHO : OpCode::WHOS;
            if (nargs == 0) {
                emitAB(op, 0, 0);
            } else {
                keel::Array<keel::u16> argRegs;
                for (keel::usize i = 1; i <= nargs; ++i)
                    argRegs.push_back(compileNode(node->children[i].get()));
                keel::u16 base = nextReg_;
                for (keel::usize i = 0; i < argRegs.size(); ++i) {
                    keel::u16 slot = tempReg();
                    if (argRegs[i] != slot)
                        emitAB(OpCode::MOVE, slot, argRegs[i]);
                }
                emitAB(op, base, keel::as<keel::u16>(argRegs.size()));
            }
            return keel::as<keel::i32>(tempReg());
        }
    }
    return -1;
}

// ============================================================
// Command-style calls: clear all, hold on, grid on, etc.
//
// The parser generates COMMAND_CALL nodes with:
//   strValue   = function name
//   children[] = arguments (all STRING_LITERAL)
//
// We compile these as standard CALL opcodes with string args,
// which the VM dispatches through externalFuncs_ like any other call.
// ============================================================

keel::u16 Compiler::compileCommandCall(const ASTNode *node)
{
    const keel::String &name = node->strValue;
    keel::usize nargs = node->children.size();

    // Variable-headed command-syntax misparse inside functions: `x -1`, `x /2`, `x -y`
    if (!isTopLevel_ && nargs == 1
        && name != "clear" && name != "who" && name != "whos"
        && name != "exist" && !engine_.isVarDeclCommand(name)
        && (varRegisters_.contains(name) || upvalueRegs_.contains(name)
            || engine_.isReservedName(name) != 0)) {
        const keel::String &arg = node->children[0]->strValue;
        if (arg.size() >= 2 && (arg[0] == '-' || arg[0] == '/')) {
            const keel::StringRef rest = arg.substr(1);
            auto parsed = keel::parse_f64(rest);
            const bool isNum = parsed.is_ok();
            const keel::f64 numVal = isNum ? parsed.value() : 0.0;
            auto isIdent = [](keel::StringRef s) {
                if (s.empty())
                    return false;
                keel::u8 c0 = keel::as<keel::u8>(s[0]);
                if (!keel::is_ascii_alpha(c0) && c0 != '_')
                    return false;
                for (keel::usize k = 1; k < s.size(); ++k) {
                    keel::u8 ck = keel::as<keel::u8>(s[k]);
                    if (!keel::is_ascii_alnum(ck) && ck != '_')
                        return false;
                }
                return true;
            };
            if (isNum || isIdent(rest)) {
                keel::u16 lhsReg = varRegRead(name);
                keel::u16 rhsReg = 0;
                if (isNum) {
                    keel::i32 cIdx = addConstant(numVal);
                    rhsReg = tempReg();
                    emitAD(OpCode::LOAD_CONST, rhsReg, cIdx);
                    scalarRegs_.set(rhsReg);
                } else {
                    rhsReg = varRegRead(rest);
                }
                keel::u16 resReg = emitPlainBinary(arg.substr(0, 1), lhsReg, rhsReg);
                keel::u16 ansReg = varRegWrite("ans");
                if (ansReg != resReg)
                    emitAB(OpCode::MOVE, ansReg, resReg);
                emitUpvalStoreIfShared("ans", ansReg);
                if (!node->suppressOutput) {
                    keel::i32 nameIdx = addStringConstant("ans");
                    emitAD(OpCode::DISPLAY, ansReg, nameIdx);
                }
                return ansReg;
            }
        }
    }

    if (name == "clear") {
        // Determine what kind of clear this is
        bool isFlag = nargs > 0 && isClearFlag(node->children[0]->strValue);
        bool isClearAll = nargs == 0
                          || (nargs > 0
                              && (node->children[0]->strValue == "all"
                                  || node->children[0]->strValue == "classes"));
        bool hasWildcard = false;

        // Step 1: emit CLEAR_VAR opcodes for local registers
        if (isClearAll) {
            for (auto [vname, reg] : varRegisters_) {
                if (engine_.isReservedName(vname) == 0) {
                    emitA(OpCode::CLEAR_VAR, reg);
                    emitUpvalStoreIfShared(vname, reg);
                }
            }
        } else if (!isFlag) {
            for (keel::usize i = 0; i < nargs; ++i) {
                const keel::String &varName = node->children[i]->strValue;
                const bool isGlob = (varName.find('*') != keel::kInvalidIndex
                                     || varName.find('?') != keel::kInvalidIndex);
                if (isGlob) {
                    hasWildcard = true;
                    for (const auto &[vname, reg] : varRegisters_) {
                        if (engine_.isReservedName(vname) == 0 && matchClearGlob(varName, vname)) {
                            emitA(OpCode::CLEAR_VAR, reg);
                            emitUpvalStoreIfShared(vname, reg);
                        }
                    }
                } else if (engine_.isReservedName(varName) == 0) {
                    if (const keel::u16 *regp = varRegisters_.get(varName)) {
                        emitA(OpCode::CLEAR_VAR, *regp);
                        emitUpvalStoreIfShared(varName, *regp);
                    }
                }
            }
        }
        // Flags (functions, global, -regexp, import) don't clear local registers

        // Step 2: call externalFunc for side effects on top level,
        // or for flags / wildcards / dynamic frames that need runtime handling.
        if (isTopLevel_ || isFlag || hasWildcard || mayInjectVars_) {
            keel::u16 argBase = nextReg_;
            for (keel::usize i = 0; i < nargs; ++i) {
                keel::u16 slot = tempReg();
                keel::i32 strIdx = addStringConstant(node->children[i]->strValue);
                emitAD(OpCode::LOAD_STRING, slot, strIdx);
            }
            keel::u16 dst = tempReg();
            keel::i32 funcIdx = addStringConstant(name);
            emit(Instruction::make_abcde(OpCode::CALL,
                                         dst,
                                         argBase,
                                         keel::as<keel::u16>(nargs),
                                         funcIdx,
                                         0));
            return dst;
        }

        return tempReg();
    }

    // ── who/whos inside function → opcode ──
    if (!isTopLevel_ && (name == "who" || name == "whos")) {
        // Check for unsupported flags — fall through to generic CALL
        if (nargs > 0 && node->children[0]->strValue == "-file") {
            // Fall through to generic command call (externalFunc warns)
        } else {
            OpCode op = (name == "who") ? OpCode::WHO : OpCode::WHOS;
            if (nargs == 0) {
                emitAB(op, 0, 0);
            } else {
                keel::u16 base = nextReg_;
                for (keel::usize i = 0; i < nargs; ++i) {
                    keel::u16 slot = tempReg();
                    keel::i32 strIdx = addStringConstant(node->children[i]->strValue);
                    emitAD(OpCode::LOAD_STRING, slot, strIdx);
                }
                emitAB(op, base, keel::as<keel::u16>(nargs));
            }
            return tempReg();
        }
    }

    // ── exist x [type] inside function → EXIST_VAR ──
    if (!isTopLevel_ && name == "exist" && (nargs == 1 || nargs == 2)) {
        keel::u16 nameReg = tempReg();
        keel::i32 strIdx = addStringConstant(node->children[0]->strValue);
        emitAD(OpCode::LOAD_STRING, nameReg, strIdx);
        keel::u16 filterReg = 0;
        if (nargs == 2) {
            filterReg = tempReg();
            keel::i32 fIdx = addStringConstant(node->children[1]->strValue);
            emitAD(OpCode::LOAD_STRING, filterReg, fIdx);
        }
        keel::u16 dst = tempReg();
        emitABC(OpCode::EXIST_VAR, dst, nameReg, filterReg);
        return dst;
    }

    // ── Generic command call ──
    if (engine_.isVarDeclCommand(name)) {
        keel::Array<keel::StringRef> rawArgs;
        rawArgs.reserve(nargs);
        for (keel::usize i = 0; i < nargs; ++i)
            rawArgs.push_back(node->children[i]->strValue.as_ref());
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

    // Compile arguments: each child is a STRING_LITERAL
    const NestedFuncInfo *ninfo = (!varRegisters_.contains(name)
                                   && !upvalueRegs_.contains(name))
                                      ? nestedFuncInfo_.get(name)
                                      : nullptr;
    keel::u16 argBase = nextReg_;
    for (keel::usize i = 0; i < nargs; ++i) {
        keel::u16 slot = tempReg();
        keel::i32 strIdx = addStringConstant(node->children[i]->strValue);
        emitAD(OpCode::LOAD_STRING, slot, strIdx);
    }
    keel::usize totalCallArgs = nargs;
    if (ninfo) {
        for (const auto &uvName : ninfo->upvalueNames) {
            keel::u16 slot = tempReg();
            if (const keel::u16 *box = allScopeUpvalueBoxRegs_.get(uvName)) {
                keel::u16 boxReg = *box;
                if (boxReg != slot)
                    emitAB(OpCode::MOVE, slot, boxReg);
            }
            ++totalCallArgs;
        }
    }

    keel::u16 dst = tempReg();
    keel::StringRef cmdSub = (!ninfo && !varRegisters_.contains(name) && !upvalueRegs_.contains(name))
                                 ? resolveFileSubfunc(name)
                                 : keel::StringRef{};
    keel::i32 funcIdx = addStringConstant(
        ninfo ? ninfo->compiledName.as_ref()
              : (!cmdSub.empty() ? cmdSub : name.as_ref()));
    emit(
        Instruction::make_abcde(OpCode::CALL, dst, argBase,
                                keel::as<keel::u16>(totalCallArgs), funcIdx,
                                node->captureResult ? 1 : 0));

    if (node->captureResult)
        return dst;

    // Display result if no semicolon
    if (!node->suppressOutput) {
        keel::i32 nameIdx = addStringConstant("ans");
        emitAD(OpCode::DISPLAY, dst, nameIdx);
    }
    keel::u16 ansReg = varRegWrite("ans");
    emitABC(OpCode::COLLAPSE, ansReg, dst, 1);
    emitUpvalStoreIfShared("ans", ansReg);
    return ansReg;
}

} // namespace numkit
