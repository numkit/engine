#pragma once

#include <keel/array.h>
#include <keel/ref.h>
#include <keel/string.h>
#include <numkit/engine/ast.hpp>
#include <numkit/engine/lexer.hpp>

namespace numkit {

class Parser
{
public:
    explicit Parser(keel::ArrayRef<Token> tokens);
    explicit Parser(keel::Array<Token> &&tokens);
    ASTNodePtr parse();

private:
    keel::Array<Token> tokens_;
};

bool primaryFunctionOfFile(keel::StringRef src, keel::String &name);

} // namespace numkit
