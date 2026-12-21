// src/compiler/functions.cpp
#include <keel/core.h>
#include <keel/format.h>
#include <keel/ref.h>
#include <keel/utf8.h>
#include <keel/array.h>
#include "compiler/compiler.hpp"
#include "compiler/chunk_compiler.hpp"
#include "compiler/internal.hpp"
#include <numkit/value/error.hpp>
#include <numkit/value/vm_fast.hpp>
#include <numkit/value/text_format.hpp>
#include "common/stack_guard.hpp"
#include "common/user_function.hpp"

namespace numkit {

keel::u16 ChunkCompiler::compileFunctionDef(const ASTNode *node,
                                            keel::Arc<const keel::String> sourceCode)
{
    if (inFunctionBody_)
        return 0;

    ChunkCompiler fnCc(host_, origin_, nullptr, nullptr);
    const keel::Arc<const keel::String> effSrc = sourceCode ? keel::move(sourceCode) : chunk_.sourceCode;
    BytecodeChunk funcChunk = fnCc.compileFunction(node, effSrc);

    UserFunction uf;
    uf.name = node->strValue.clone();
    uf.params = node->paramNames.clone();
    uf.returns = node->returnNames.clone();
    uf.body = keel::Arc<const ASTNode>(cloneNode(node->children[0].get()));
    uf.closureEnv = nullptr;
    uf.defLine = node->line;
    uf.defCol = node->col;
    uf.defEndLine = node->endLine;
    uf.sourceCode = effSrc;
    uf.originKnown = origin_.known;
    uf.sourceFs = origin_.fsName.clone();
    uf.sourceDir = origin_.scriptDir.clone();
    uf.sourceFile = origin_.scriptFile.clone();
    uf.fileSubfuncs = origin_.fileSubfuncs;

    auto funcChunkArc = keel::make_arc<BytecodeChunk>(keel::move(funcChunk));
    const bool inScript = host_.inScriptScope();
    host_.publishCurrentScopeChunk(node->strValue.clone(), keel::move(funcChunkArc));
    host_.adoptUserFunction(node->strValue, keel::move(uf), /*scriptScope=*/inScript);
    return 0;
}

void Compiler::registerFunction(const ASTNode *funcDef,
                                keel::Arc<const keel::String> sourceCode) const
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
    ChunkCompiler fnCc(host_, origin, nullptr, nullptr);
    keel::Arc<const keel::String> effSrc = sourceCode;
    BytecodeChunk funcChunk = fnCc.compileFunction(funcDef, sourceCode);

    UserFunction uf;
    uf.name = funcDef->strValue.clone();
    uf.params = funcDef->paramNames.clone();
    uf.returns = funcDef->returnNames.clone();
    uf.body = keel::Arc<const ASTNode>(cloneNode(funcDef->children[0].get()));
    uf.closureEnv = nullptr;
    uf.defLine = funcDef->line;
    uf.defCol = funcDef->col;
    uf.defEndLine = funcDef->endLine;
    uf.sourceCode = keel::move(effSrc);
    uf.originKnown = origin.known;
    uf.sourceFs = origin.fsName.clone();
    uf.sourceDir = origin.scriptDir.clone();
    uf.sourceFile = origin.scriptFile.clone();
    uf.fileSubfuncs = origin.fileSubfuncs;

    auto funcChunkArc = keel::make_arc<BytecodeChunk>(keel::move(funcChunk));
    const bool inScript = host_.inScriptScope();
    host_.publishCurrentScopeChunk(funcDef->strValue.clone(), keel::move(funcChunkArc));
    host_.adoptUserFunction(funcDef->strValue, keel::move(uf), /*scriptScope=*/inScript);
}

void Compiler::registerFunctionAs(keel::StringRef qualifiedName,
                                  const ASTNode *funcDef,
                                  keel::Arc<const keel::String> sourceCode) const
{
    CompileOrigin origin;
    GlobalCompileScopeGuard globalGuard(host_);

    BytecodeChunk funcChunk;
    keel::Arc<const keel::String> effSrc = sourceCode;
    if (funcDef->strValue == qualifiedName) {
        funcChunk = compileFunction(funcDef, sourceCode, origin);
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
        funcChunk = compileFunction(&fn, sourceCode, origin);
    }

    UserFunction uf;
    uf.name = keel::String::from(qualifiedName);
    uf.params = funcDef->paramNames.clone();
    uf.returns = funcDef->returnNames.clone();
    uf.body = keel::Arc<const ASTNode>(cloneNode(funcDef->children[0].get()));
    uf.closureEnv = nullptr;
    uf.defLine = funcDef->line;
    uf.defCol = funcDef->col;
    uf.defEndLine = funcDef->endLine;
    uf.sourceCode = keel::move(effSrc);
    uf.originKnown = origin.known;
    uf.sourceFs = origin.fsName.clone();
    uf.sourceDir = origin.scriptDir.clone();
    uf.sourceFile = origin.scriptFile.clone();
    uf.fileSubfuncs = origin.fileSubfuncs;

    auto funcChunkArc = keel::make_arc<BytecodeChunk>(keel::move(funcChunk));
    host_.publishWorkspaceChunk(keel::String::from(qualifiedName), keel::move(funcChunkArc));
    host_.adoptUserFunction(qualifiedName, keel::move(uf), /*scriptScope=*/false);
}

void Compiler::registerFunctionAs(keel::StringRef qualifiedName,
                                  const ASTNode *funcDef, keel::StringRef fsName,
                                  keel::StringRef scriptDir,
                                  keel::StringRef scriptFile,
                                  keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs,
                                  keel::Arc<const keel::String> sourceCode) const
{
    CompileOrigin origin{true, keel::String::from(fsName), keel::String::from(scriptDir),
                         keel::String::from(scriptFile), keel::move(fileSubfuncs)};
    GlobalCompileScopeGuard globalGuard(host_);

    BytecodeChunk funcChunk;
    keel::Arc<const keel::String> effSrc = sourceCode;
    if (funcDef->strValue == qualifiedName) {
        funcChunk = compileFunction(funcDef, sourceCode, origin);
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
        funcChunk = compileFunction(&fn, sourceCode, origin);
    }

    UserFunction uf;
    uf.name = keel::String::from(qualifiedName);
    uf.params = funcDef->paramNames.clone();
    uf.returns = funcDef->returnNames.clone();
    uf.body = keel::Arc<const ASTNode>(cloneNode(funcDef->children[0].get()));
    uf.closureEnv = nullptr;
    uf.defLine = funcDef->line;
    uf.defCol = funcDef->col;
    uf.defEndLine = funcDef->endLine;
    uf.sourceCode = keel::move(effSrc);
    uf.originKnown = origin.known;
    uf.sourceFs = origin.fsName.clone();
    uf.sourceDir = origin.scriptDir.clone();
    uf.sourceFile = origin.scriptFile.clone();
    uf.fileSubfuncs = origin.fileSubfuncs;

    auto funcChunkArc = keel::make_arc<BytecodeChunk>(keel::move(funcChunk));
    host_.publishWorkspaceChunk(keel::String::from(qualifiedName), keel::move(funcChunkArc));
    host_.adoptUserFunction(qualifiedName, keel::move(uf), /*scriptScope=*/false);
}

const BytecodeChunk *Compiler::ensureClassMethodCompiled(const UserFunction &uf) const
{
    const BytecodeChunk *existing = host_.findCompiledChunk(uf.name);
    if (existing && !(existing->hasBlockFusion && host_.isDebugActive()))
        return existing;
    ASTNode fn(NodeType::FUNCTION_DEF);
    fn.strValue = uf.name.clone();
    fn.paramNames = uf.params.clone();
    fn.returnNames = uf.returns.clone();
    fn.line = uf.defLine;
    fn.col = uf.defCol;
    fn.endLine = uf.defEndLine;
    if (uf.body)
        fn.children.push_back(cloneNode(uf.body.get()));
    CompileOrigin origin{uf.originKnown, uf.sourceFs.clone(), uf.sourceDir.clone(),
                         uf.sourceFile.clone(), uf.fileSubfuncs};
    keel::Arc<const keel::String> effSrc = uf.sourceCode
        ? uf.sourceCode
        : (existing ? existing->sourceCode : keel::Arc<const keel::String>{});
    BytecodeChunk chunk = compileFunction(&fn, effSrc, origin);
    chunk.name = uf.name.clone();
    chunk.fileSubfuncs = uf.fileSubfuncs;
    chunk.originKnown = uf.originKnown;
    chunk.originFs = uf.sourceFs.clone();
    chunk.originDir = uf.sourceDir.clone();
    chunk.originFile = uf.sourceFile.clone();
    auto arc = keel::make_arc<BytecodeChunk>(keel::move(chunk));
    if (existing) {
        const BytecodeChunk *ptr = arc.get();
        host_.publishWorkspaceChunk(uf.name.clone(), keel::move(arc));
        return ptr;
    }
    return host_.tryPublishWorkspaceChunk(uf.name.clone(), keel::move(arc));
}

keel::String Compiler::disassemble(const BytecodeChunk &chunk)
{
    keel::String os = keel::format("=== {} (regs={} params={} returns={}) ===\n",
                                   chunk.name,
                                   (keel::i32) chunk.numRegisters,
                                   (keel::i32) chunk.numParams,
                                   (keel::i32) chunk.numReturns);

    auto opName = [](OpCode op) -> keel::StringRef {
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
