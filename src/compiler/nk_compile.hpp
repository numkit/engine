// src/compiler/nk_compile.hpp
// Entry points for compiling a resolved .nk program into register bytecode.
#pragma once

#include <keel/core.h>
#include <keel/memory.h>
#include "common/nk_bytecode.hpp"
#include <numkit/engine/nk_resolver.hpp>

namespace numkit {

[[nodiscard]] NkCompiledProgram compileNkProgram(NkResolvedProgram &&resolved,
                                                 keel::Allocator *alloc = nullptr);

} // namespace numkit
