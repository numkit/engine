// src/core/engine/script_batcher.hpp
//
// Top-level script batch scheduler for `Engine::eval` (VM backend).
//
// Groups consecutive workspace-pure statements into bounded bytecode chunks
// (`<= 256` statements, `<= 2048` distinct variables) so large flat scripts
// avoid per-statement compilation overhead without hitting the 65k register
// ceiling, while splitting immediately at workspace-introspecting/mutating
// barriers (`clear`, `whos`, `eval`, `.m` script calls, `global`, commands,
// or mid-script function-to-variable shadowing).
#pragma once

#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/value/value.hpp>

namespace numkit {

struct ASTNode;
class Engine;

Value executeBatchedTopLevelBlock(Engine &eng,
                                  ASTNode &block,
                                  const keel::Arc<const keel::String> &src,
                                  bool allowBatching,
                                  bool *outReturnedEarly = nullptr);

} // namespace numkit
