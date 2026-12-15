// src/core/compiler_func.cpp
#include <keel/core.h>
#include <keel/format.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/vm_fast.hpp>
#include <numkit/value/text_format.hpp>
#include <numkit/core/engine.hpp>
#include "engine/stack_guard.hpp"
#include "vm/vm.hpp"
#include "compiler/compiler_internal.hpp"


namespace numkit {

keel::u16 Compiler::compileFunctionDef(const ASTNode *node,
                                       keel::Arc<const keel::String> sourceCode)
{
    // Nested functions inside an enclosing function body are pre-compiled
    // into scoped "outer>inner" chunks by compileFunction's prologue and must
    // never leak into the global / script-level function table.
    if (inFunctionBody_)
        return 0;

    // Compile function body into a separate BytecodeChunk. Which
    // bucket it lands in depends on whether we're inside a script
    // scope — script-local functions live in their own store so
    // `clear all` can't touch them (reference parity).
    BytecodeChunk funcChunk = compileFunction(node, keel::move(sourceCode));

    UserFunction uf;
    uf.name = node->strValue.clone();
    uf.params = node->paramNames.clone();
    uf.returns = node->returnNames.clone();
    uf.body = keel::Arc<const ASTNode>(cloneNode(node->children[0].get()));
    uf.closureEnv = nullptr;

    auto funcChunkArc = keel::make_arc<BytecodeChunk>(keel::move(funcChunk));
    if (scriptDepth_ > 0) {
        scriptLocalCompiledFuncs_.put(node->strValue.clone(), keel::move(funcChunkArc));
        engine_.adoptUserFunction(node->strValue, keel::move(uf), /*scriptScope=*/true);
    } else {
        compiledFuncs_.put(node->strValue.clone(), keel::move(funcChunkArc));
        engine_.adoptUserFunction(node->strValue, keel::move(uf), /*scriptScope=*/false);
    }
    return 0;
}

void Compiler::registerFunction(const ASTNode *funcDef,
                                keel::Arc<const keel::String> sourceCode)
{
    // compileFunction (invoked by compileFunctionDef) already saves and
    // restores chunk_/varRegisters_/… so this is safe on an otherwise-idle
    // Compiler.
    compileFunctionDef(funcDef, keel::move(sourceCode));
}

void Compiler::registerFunctionAs(keel::StringRef qualifiedName,
                                   const ASTNode *funcDef,
                                   keel::Arc<const keel::String> sourceCode)
{
    AnonOriginSentry sentry(*this, /*known=*/false, keel::String{}, keel::String{}, keel::String{});
    registerFunctionAsImpl_(qualifiedName, funcDef, keel::move(sourceCode));
}

void Compiler::registerFunctionAs(keel::StringRef qualifiedName,
                                   const ASTNode *funcDef, keel::StringRef fsName,
                                   keel::StringRef scriptDir,
                                   keel::StringRef scriptFile,
                                   keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs,
                                   keel::Arc<const keel::String> sourceCode)
{
    AnonOriginSentry sentry(*this, /*known=*/true, keel::String::from(fsName),
                            keel::String::from(scriptDir), keel::String::from(scriptFile),
                            keel::move(fileSubfuncs));
    registerFunctionAsImpl_(qualifiedName, funcDef, keel::move(sourceCode));
}

Compiler::AnonOriginSentry::AnonOriginSentry(
    Compiler &c, bool known, keel::String fs, keel::String dir, keel::String file,
    keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs)
    : c_(c)
    , known_(c.anonOriginKnown_)
    , fs_(keel::move(c.anonOriginFs_))
    , dir_(keel::move(c.anonOriginDir_))
    , file_(keel::move(c.anonOriginFile_))
    , fileSubfuncs_(keel::move(c.fileSubfuncs_))
{
    c_.anonOriginKnown_ = known;
    c_.anonOriginFs_ = keel::move(fs);
    c_.anonOriginDir_ = keel::move(dir);
    c_.anonOriginFile_ = keel::move(file);
    c_.fileSubfuncs_ = keel::move(fileSubfuncs);
}

Compiler::AnonOriginSentry::~AnonOriginSentry()
{
    c_.anonOriginKnown_ = known_;
    c_.anonOriginFs_ = keel::move(fs_);
    c_.anonOriginDir_ = keel::move(dir_);
    c_.anonOriginFile_ = keel::move(file_);
    c_.fileSubfuncs_ = keel::move(fileSubfuncs_);
}

void Compiler::registerFunctionAsImpl_(keel::StringRef qualifiedName,
                                        const ASTNode *funcDef,
                                        keel::Arc<const keel::String> sourceCode)
{
    // registerFunctionAs is exclusively for global functions (m-files and
    // embedded builtin .m sources). Force scriptDepth_ == 0 during compilation
    // so neither the function nor any nested functions inside it ever land in
    // scriptLocalCompiledFuncs_ when lazily loaded while a script is running.
    struct GlobalScopeGuard
    {
        keel::i32 &depth;
        keel::i32 saved;
        explicit GlobalScopeGuard(keel::i32 &d) : depth(d), saved(d) { depth = 0; }
        ~GlobalScopeGuard() { depth = saved; }
    } globalGuard(scriptDepth_);

    BytecodeChunk funcChunk;
    if (funcDef->strValue == qualifiedName) {
        funcChunk = compileFunction(funcDef, keel::move(sourceCode));
    } else {
        ASTNode fn(NodeType::FUNCTION_DEF);
        fn.strValue = keel::String::from(qualifiedName);
        fn.paramNames = funcDef->paramNames.clone();
        fn.returnNames = funcDef->returnNames.clone();
        fn.line = funcDef->line;
        fn.col = funcDef->col;
        fn.endLine = funcDef->endLine;
        if (!funcDef->children.empty())
            fn.children.push_back(cloneNode(funcDef->children[0].get()));
        funcChunk = compileFunction(&fn, keel::move(sourceCode));
    }

    UserFunction uf;
    uf.name = keel::String::from(qualifiedName);
    uf.params = funcDef->paramNames.clone();
    uf.returns = funcDef->returnNames.clone();
    uf.body = keel::Arc<const ASTNode>(cloneNode(funcDef->children[0].get()));
    uf.closureEnv = nullptr;
    uf.fileSubfuncs = fileSubfuncs_;

    auto funcChunkArc = keel::make_arc<BytecodeChunk>(keel::move(funcChunk));
    compiledFuncs_.put(keel::String::from(qualifiedName), keel::move(funcChunkArc));
    engine_.adoptUserFunction(qualifiedName, keel::move(uf), /*scriptScope=*/false);
}

void Compiler::setChunkOrigin(keel::StringRef qualifiedName,
                              keel::StringRef fsName, keel::StringRef scriptDir,
                              keel::StringRef scriptFile)
{
    auto stampMap = [&](CompiledFuncMap &tbl) {
        const keel::String prefix = keel::format("{}>", qualifiedName);
        for (auto [k, ch] : tbl) {
            if (ch && (k == qualifiedName
                || (k.size() > prefix.size() && k.starts_with(prefix)))) {
                ch->originKnown = true;
                ch->originFs.assign(fsName);
                ch->originDir.assign(scriptDir);
                ch->originFile.assign(scriptFile);
            }
        }
    };
    stampMap(compiledFuncs_);
    stampMap(scriptLocalCompiledFuncs_);
}

void Compiler::eraseCompiledFunc(keel::StringRef name)
{
    compiledFuncs_.remove(name);
    const keel::String prefix = keel::format("{}>", name);
    keel::Array<keel::String> toRemove;
    for (auto [k, ch] : compiledFuncs_) {
        if (k.size() > prefix.size() && k.starts_with(prefix))
            toRemove.push_back(k.clone());
    }
    for (const auto &k : toRemove)
        compiledFuncs_.remove(k);
}

void Compiler::eraseCompiledFuncsForClass(keel::StringRef className)
{
    // Method chunks are keyed by their fully-qualified name "ClassName>method"
    // (set in ensureClassMethodCompiled). Erase every such key so a redefined
    // class recompiles fresh bodies rather than serving the stale cache — the
    // root of "I rewrote the method but behaviour didn't change". Inherited
    // methods keep their own "Base>method" keys and are untouched.
    const keel::String prefix = keel::format("{}>", className);
    keel::Array<keel::String> toRemove;
    for (auto [k, ch] : compiledFuncs_) {
        if (k.size() > prefix.size() && k.starts_with(prefix))
            toRemove.push_back(k.clone());
    }
    for (const auto &k : toRemove)
        compiledFuncs_.remove(k);
}

const BytecodeChunk *Compiler::ensureClassMethodCompiled(const UserFunction &uf)
{
    if (const BytecodeChunk *existing = findCompiled(uf.name))
        return existing;
    ASTNode fn(NodeType::FUNCTION_DEF);
    fn.strValue = uf.name.clone();
    fn.paramNames = uf.params.clone();
    fn.returnNames = uf.returns.clone();
    if (uf.body)
        fn.children.push_back(cloneNode(uf.body.get()));
    BytecodeChunk chunk;
    {
        AnonOriginSentry sentry(*this, uf.originKnown, uf.sourceFs.clone(),
                                 uf.sourceDir.clone(), uf.sourceFile.clone(),
                                 uf.fileSubfuncs);
        chunk = compileFunction(&fn);
    }
    chunk.name = uf.name.clone();
    chunk.fileSubfuncs = uf.fileSubfuncs;
    // The method body runs under the classdef file's provenance —
    // mfilename() inside reports the class file (registerClassDef
    // stamped it on the UserFunction; inherited methods carry their
    // declaring class's file).
    chunk.originKnown = uf.originKnown;
    chunk.originFs = uf.sourceFs.clone();
    chunk.originDir = uf.sourceDir.clone();
    chunk.originFile = uf.sourceFile.clone();
    auto ins = compiledFuncs_.try_insert(uf.name.clone(), keel::make_arc<BytecodeChunk>(keel::move(chunk)));
    return ins.value ? ins.value->get() : nullptr;
}

const BytecodeChunk *Compiler::findCompiled(keel::StringRef name) const
{
    if (const auto *c = scriptLocalCompiledFuncs_.get(name))
        return c->get();
    if (const auto *c = compiledFuncs_.get(name))
        return c->get();
    return nullptr;
}

void Compiler::beginScriptScope()
{
    savedScriptLocalCompiledFuncs_.push_back(keel::move(scriptLocalCompiledFuncs_));
    scriptLocalCompiledFuncs_.clear();
    ++scriptDepth_;
}

void Compiler::endScriptScope()
{
    if (scriptDepth_ == 0)
        return;
    --scriptDepth_;
    if (savedScriptLocalCompiledFuncs_.empty()) {
        scriptLocalCompiledFuncs_.clear();
        return;
    }
    scriptLocalCompiledFuncs_ = keel::move(savedScriptLocalCompiledFuncs_.back());
    savedScriptLocalCompiledFuncs_.pop_back();
}

void Compiler::promoteScriptLocalsToWorkspace()
{
    for (auto [k, ch] : scriptLocalCompiledFuncs_)
        compiledFuncs_.put(k.clone(), keel::move(ch));
    scriptLocalCompiledFuncs_.clear();
}

keel::String Compiler::disassemble(const BytecodeChunk &chunk)
{
    keel::String os = keel::format("=== {} (regs={} params={} returns={}) ===\n",
                                   chunk.name,
                                   (keel::i32) chunk.numRegisters,
                                   (keel::i32) chunk.numParams,
                                   (keel::i32) chunk.numReturns);

    auto opName = [](OpCode op) -> const char * {
        switch (op) {
        case OpCode::LOAD_CONST:
            return "LOAD_CONST";
        case OpCode::LOAD_EMPTY:
            return "LOAD_EMPTY";
        case OpCode::LOAD_STRING:
            return "LOAD_STRING";
        case OpCode::MOVE:
            return "MOVE";
        case OpCode::COLLAPSE:
            return "COLLAPSE";
        case OpCode::ADD:
            return "ADD";
        case OpCode::SUB:
            return "SUB";
        case OpCode::MUL:
            return "MUL";
        case OpCode::RDIV:
            return "RDIV";
        case OpCode::LDIV:
            return "LDIV";
        case OpCode::POW:
            return "POW";
        case OpCode::NEG:
            return "NEG";
        case OpCode::UPLUS:
            return "UPLUS";
        case OpCode::NOT:
            return "NOT";
        case OpCode::EMUL:
            return "EMUL";
        case OpCode::ERDIV:
            return "ERDIV";
        case OpCode::ELDIV:
            return "ELDIV";
        case OpCode::EPOW:
            return "EPOW";
        case OpCode::EQ:
            return "EQ";
        case OpCode::NE:
            return "NE";
        case OpCode::LT:
            return "LT";
        case OpCode::GT:
            return "GT";
        case OpCode::LE:
            return "LE";
        case OpCode::GE:
            return "GE";
        case OpCode::AND:
            return "AND";
        case OpCode::OR:
            return "OR";
        case OpCode::JMP:
            return "JMP";
        case OpCode::JMP_TRUE:
            return "JMP_TRUE";
        case OpCode::JMP_FALSE:
            return "JMP_FALSE";
        case OpCode::FOR_INIT:
            return "FOR_INIT";
        case OpCode::FOR_NEXT:
            return "FOR_NEXT";
        case OpCode::FOR_INIT_RANGE:
            return "FOR_INIT_RANGE";
        case OpCode::COLON:
            return "COLON";
        case OpCode::COLON3:
            return "COLON3";
        case OpCode::COLON_ALL:
            return "COLON_ALL";
        case OpCode::HORZCAT:
            return "HORZCAT";
        case OpCode::HORZCAT_APPEND:
            return "HORZCAT_APPEND";
        case OpCode::HORZCAT_APPEND_FLATTEN:
            return "HORZCAT_APPEND_FLATTEN";
        case OpCode::VERTCAT:
            return "VERTCAT";
        case OpCode::INDEX_GET:
            return "INDEX_GET";
        case OpCode::INDEX_GET_2D:
            return "INDEX_GET_2D";
        case OpCode::ROW_GET:
            return "ROW_GET";
        case OpCode::COL_GET:
            return "COL_GET";
        case OpCode::INDEX_SET:
            return "INDEX_SET";
        case OpCode::INDEX_SET_2D:
            return "INDEX_SET_2D";
        case OpCode::ROW_SET:
            return "ROW_SET";
        case OpCode::COL_SET:
            return "COL_SET";
        case OpCode::SLICE2D_BINOP_SET:
            return "SLICE2D_BINOP_SET";
        case OpCode::INDEX_GET_ND:
            return "INDEX_GET_ND";
        case OpCode::INDEX_SET_ND:
            return "INDEX_SET_ND";
        case OpCode::INDEX_DELETE:
            return "INDEX_DELETE";
        case OpCode::INDEX_DELETE_2D:
            return "INDEX_DELETE_2D";
        case OpCode::INDEX_DELETE_ND:
            return "INDEX_DELETE_ND";
        case OpCode::LOAD_END:
            return "LOAD_END";
        case OpCode::CALL:
            return "CALL";
        case OpCode::CALL_FLATTEN:
            return "CALL_FLATTEN";
        case OpCode::CALL_TRANSPOSED_TRY:
            return "CALL_TRANSPOSED_TRY";
        case OpCode::CALL_FLATTEN_MULTI:
            return "CALL_FLATTEN_MULTI";
        case OpCode::CALL_BUILTIN:
            return "CALL_BUILTIN";
        case OpCode::CTRANSPOSE:
            return "CTRANSPOSE";
        case OpCode::TRANSPOSE:
            return "TRANSPOSE";
        case OpCode::DISPLAY:
            return "DISPLAY";
        case OpCode::RET:
            return "RET";
        case OpCode::RET_EMPTY:
            return "RET_EMPTY";
        case OpCode::HALT:
            return "HALT";
        case OpCode::NOP:
            return "NOP";
        case OpCode::ASSERT_DEF:
            return "ASSERT_DEF";
        case OpCode::ADD_SS:
            return "ADD_SS";
        case OpCode::SUB_SS:
            return "SUB_SS";
        case OpCode::MUL_SS:
            return "MUL_SS";
        case OpCode::RDIV_SS:
            return "RDIV_SS";
        case OpCode::POW_SS:
            return "POW_SS";
        case OpCode::NEG_S:
            return "NEG_S";
        case OpCode::CLEAR_VAR:
            return "CLEAR_VAR";
        case OpCode::CLEAR_DYN:
            return "CLEAR_DYN";
        case OpCode::EXIST_VAR:
            return "EXIST_VAR";
        case OpCode::WHO:
            return "WHO";
        case OpCode::WHOS:
            return "WHOS";
        case OpCode::FIELD_GET:
            return "FIELD_GET";
        case OpCode::FIELD_GET_OR_CREATE:
            return "FIELD_GET_OR_CREATE";
        case OpCode::FIELD_SET:
            return "FIELD_SET";
        case OpCode::FIELD_GET_DYN:
            return "FIELD_GET_DYN";
        case OpCode::FIELD_GET_OR_CREATE_DYN:
            return "FIELD_GET_OR_CREATE_DYN";
        case OpCode::FIELD_SET_DYN:
            return "FIELD_SET_DYN";
        case OpCode::STRUCT_ELEM_FIELD_SET:
            return "STRUCT_ELEM_FIELD_SET";
        case OpCode::STRUCT_ELEM_GET_OR_CREATE:
            return "STRUCT_ELEM_GET_OR_CREATE";
        case OpCode::STRUCT_ELEM_SET:
            return "STRUCT_ELEM_SET";
        case OpCode::LVAL_UNSHARE_FIELD:
            return "LVAL_UNSHARE_FIELD";
        case OpCode::LVAL_UNSHARE_CELL:
            return "LVAL_UNSHARE_CELL";
        case OpCode::HORZCAT_APPEND_CSL:
            return "HORZCAT_APPEND_CSL";
        case OpCode::CELL_LITERAL:
            return "CELL_LITERAL";
        case OpCode::CELL_GET:
            return "CELL_GET";
        case OpCode::CELL_GET_OR_CREATE:
            return "CELL_GET_OR_CREATE";
        case OpCode::CELL_GET_2D:
            return "CELL_GET_2D";
        case OpCode::CELL_SET:
            return "CELL_SET";
        case OpCode::CELL_SET_2D:
            return "CELL_SET_2D";
        case OpCode::CELL_GET_MULTI:
            return "CELL_GET_MULTI";
        case OpCode::CELL_GET_MULTI_2D:
            return "CELL_GET_MULTI_2D";
        case OpCode::CELL_GET_ND:
            return "CELL_GET_ND";
        case OpCode::CELL_SET_ND:
            return "CELL_SET_ND";
        case OpCode::CELL_APPEND_FLATTEN:
            return "CELL_APPEND_FLATTEN";
        case OpCode::TRY_BEGIN:
            return "TRY_BEGIN";
        case OpCode::TRY_END:
            return "TRY_END";
        case OpCode::THROW:
            return "THROW";
        case OpCode::CALL_INDIRECT:
            return "CALL_INDIRECT";
        case OpCode::CALL_METHOD:
            return "CALL_METHOD";
        case OpCode::CALL_METHOD_MULTI:
            return "CALL_METHOD_MULTI";
        case OpCode::JMP_IF_NOT_CUSTOM_SUBS:
            return "JMP_IF_NOT_CUSTOM_SUBS";
        case OpCode::OBJ_CHAIN_SUBS:
            return "OBJ_CHAIN_SUBS";
        case OpCode::CLOSURE_MAKE:
            return "CLOSURE_MAKE";
        case OpCode::UPVAL_NEW:
            return "UPVAL_NEW";
        case OpCode::UPVAL_LOAD:
            return "UPVAL_LOAD";
        case OpCode::UPVAL_STORE:
            return "UPVAL_STORE";
        case OpCode::CALL_MULTI:
            return "CALL_MULTI";
        case OpCode::CALL_MULTI_CSL:
            return "CALL_MULTI_CSL";
        case OpCode::CSL_CELL_COUNT:
            return "CSL_CELL_COUNT";
        case OpCode::CSL_FIELD_COUNT:
            return "CSL_FIELD_COUNT";
        case OpCode::MATRIX_BUILD:
            return "MATRIX_BUILD";
        case OpCode::BREAK:
            return "BREAK";
        case OpCode::CONTINUE:
            return "CONTINUE";
        case OpCode::GLOBAL_DECL:
            return "GLOBAL_DECL";
        case OpCode::PERSISTENT_DECL:
            return "PERSISTENT_DECL";
        case OpCode::TO_LOGICAL_SCALAR:
            return "TO_LOGICAL_SCALAR";
        default:
            return "???";
        }
    };

    for (keel::usize i = 0; i < chunk.code.size(); ++i) {
        const auto &ins = chunk.code[i];

        // Show source location if available
        if (i < chunk.sourceMap.size() && chunk.sourceMap[i].line > 0) {
            os.append(keel::format("  L{}:{}\t", chunk.sourceMap[i].line, chunk.sourceMap[i].col));
        } else {
            os.append("  \t");
        }

        os.append(keel::format("[{}] {} a={} b={} c={} d={} e={}",
                               i,
                               opName(ins.op),
                               (keel::i32) ins.a,
                               (keel::i32) ins.b,
                               (keel::i32) ins.c,
                               ins.d,
                               (keel::i32) ins.e));

        if (ins.op == OpCode::LOAD_CONST
            && ins.d >= 0
            && keel::as<keel::usize>(ins.d) < chunk.constants.size()) {
            auto &cv = chunk.constants[ins.d];
            if (vm::isDoubleScalar(cv))
                os.append(keel::format("  ; val={}", vm::scalarVal(cv)));
            else
                os.append(keel::format("  ; {}", debugString(cv)));
        }
        os.push_back('\n');
    }

    return os;
}

} // namespace numkit
