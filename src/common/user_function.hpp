// src/common/user_function.hpp
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/engine/m_ast.hpp>

namespace numkit {

class Environment;

// Internal user-defined / M-file / classdef function descriptor.
struct UserFunction
{
    keel::String name;
    keel::Array<keel::String> params;
    keel::Array<keel::String> returns;
    keel::Arc<const ASTNode> body;
    keel::Arc<Environment> closureEnv;
    // Non-owning pointer to enclosing lexical Environment for non-escaped nested
    // functions (breaks self-cycle `heapEnv -> nestedFuncs_ -> UserFunction -> heapEnv`).
    Environment *rawClosureEnv = nullptr;
    mutable keel::i8 usesNarginNargout = -1;
    // classdef methods/constructors only: the class that declares this body.
    keel::String ownerClass;
    // Source file provenance — fixed at creation for closures and classdef methods.
    bool originKnown = false;
    keel::String sourceFs;
    keel::String sourceDir;
    keel::String sourceFile;
    keel::i32 defLine = 0;
    keel::i32 defCol = 0;
    keel::i32 defEndLine = 0;
    keel::Arc<const keel::String> sourceCode;
    keel::usize numUpvalueCaptures = 0;
    // File-private local subfunction map (bareName -> "mainName>bareName").
    keel::Arc<keel::HashMap<keel::String, keel::String>> fileSubfuncs;

    UserFunction clone(keel::Allocator *alloc = nullptr) const
    {
        UserFunction cp;
        cp.name = name.clone(alloc);
        cp.params = params.clone(alloc);
        cp.returns = returns.clone(alloc);
        cp.body = body;
        cp.closureEnv = closureEnv;
        cp.rawClosureEnv = rawClosureEnv;
        cp.usesNarginNargout = usesNarginNargout;
        cp.ownerClass = ownerClass.clone(alloc);
        cp.originKnown = originKnown;
        cp.sourceFs = sourceFs.clone(alloc);
        cp.sourceDir = sourceDir.clone(alloc);
        cp.sourceFile = sourceFile.clone(alloc);
        cp.defLine = defLine;
        cp.defCol = defCol;
        cp.defEndLine = defEndLine;
        cp.sourceCode = sourceCode;
        cp.numUpvalueCaptures = numUpvalueCaptures;
        cp.fileSubfuncs = fileSubfuncs;
        return cp;
    }
};

} // namespace numkit
