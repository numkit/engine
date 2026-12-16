// include/numkit/engine/fusion_rule.hpp
//
// Element-wise fusion rule registry — the GENERIC, domain-free half of VM
// element-wise fusion. The engine owns a list of FusionRule; the standard
// library (bundle) registers concrete rules (idiom -> keel::vmath kernel).
// The engine and both backends iterate the rules without knowing any specific
// idiom, so adding a fused idiom later touches only the kernel (keel::vmath)
// and its rule (bundle/) — never engine.
//
// Each rule is two closures:
//   * match    — pure AST inspection: is this node the idiom? If so, return the
//                operand sub-expressions (in the order `execute` expects). The
//                compiler evaluates those operands itself.
//   * execute  — runtime fast path: given the evaluated operand Values, fill
//                `out` and return true iff the inputs fit the kernel (real
//                double, conformable, large enough). Return false to fall back
//                to the ordinary per-op path. The fast path is computed
//                bit-identically to that path, so fused == unfused.
//
// The `execute` closure is where the type/shape guard and the SIMD-kernel call
// live, so core needs no knowledge of kernel signatures (the bundle captures
// them). This is what makes new idioms purely additive — see FUSE_EWISE.

#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/function.h>
#include <keel/memory.h>
#include <keel/optional.h>
#include <keel/ref.h>

namespace numkit {

struct ASTNode;
class Value;

struct FusionRule {
    keel::StringRef name;

    // AST match → operand sub-expressions (executor order), or kNullOpt.
    keel::Function<keel::Optional<keel::Array<const ASTNode *>>(const ASTNode *)>
        match;

    // Evaluated operands → fused result. true = fused (out filled);
    // false = guard failed, caller must fall back to the per-op path.
    keel::Function<bool(const Value *operands, keel::usize nOperands, Value &out,
                        keel::Allocator *mr)>
        execute;
};

struct TreeFusionMatch
{
    keel::i32 planId = -1;
    keel::Array<const ASTNode *> operands;
};

using TreeFusionMatchFn = keel::Function<keel::Optional<TreeFusionMatch>(const ASTNode *)>;
using TreeFusionExecFn  = keel::Function<bool(keel::usize planId, const Value *operands,
                                              keel::usize nOperands, Value &out,
                                              keel::Allocator *mr)>;

} // namespace numkit
