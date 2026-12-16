// src/vm.cpp
#include <keel/algo.h>
#include <keel/array.h>
#include <keel/atomic.h>
#include <keel/math.h>
#include <keel/memory.h>
#include <keel/complex.h>
#include <keel/core.h>
#include <keel/format.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/optional.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <keel/utf8.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>

#include "vm/vm_internal.hpp"

namespace numkit {

ExecStatus VM::dispatchLoop()
{
enter_frame:
    if (frames_.empty())
        return ExecStatus::Completed;

    {
        CallFrame &frame = frames_.back();
        const Instruction *ip = frame.ip;
        const BytecodeChunk &chunk = *frame.chunk;
        const Instruction *end = chunk.code.data() + chunk.code.size();
        auto *R = frame.R;
        keel::Array<CallCacheEntry> *resolvedFuncsPtr = nullptr;
        if (frame.chunk == lastCallCacheChunk_
            && chunkCallCache_.size() == lastCallCacheMapSize_
            && lastCallCacheVec_ != nullptr) {
            resolvedFuncsPtr = lastCallCacheVec_;
        } else {
            resolvedFuncsPtr = &chunkCallCache_.get_or_insert(frame.chunk);
            lastCallCacheChunk_ = frame.chunk;
            lastCallCacheMapSize_ = chunkCallCache_.size();
            lastCallCacheVec_ = resolvedFuncsPtr;
        }
        auto &resolvedFuncs = *resolvedFuncsPtr;

    try {
        auto *dbgCtl = debugCtl(); // hoist out of hot loop
        while (ip < end) {
            // ── Debug hook: check for line change, breakpoints ──
            if (dbgCtl) {
                keel::usize idx = keel::as<keel::usize>(ip - chunk.code.data());
                if (idx < chunk.sourceMap.size()) {
                    auto &loc = chunk.sourceMap[idx];
                    if (loc.line > 0) {
                        if (auto *f = dbgCtl->currentFrame())
                            f->registers = R;
                        if (!dbgCtl->checkLine(loc.line, loc.col, callDepth())) {
                            frame.ip = ip;
                            return ExecStatus::Paused;
                        }
                    }
                }
            }

            const Instruction &I = *ip;

            switch (I.op) {
            // ── Data movement ────────────────────────────────────
            case OpCode::LOAD_CONST: {
                const bool wasHandle = R[I.a].isObject() && objects::isHandle(R[I.a]);
                const Value &cv = chunk.constants[I.d];
                if (vm::isDoubleScalar(cv)) {
                    if (vm::isDoubleScalar(R[I.a]))
                        vm::setScalarFast(R[I.a], vm::scalarVal(cv));
                    else
                        vm::setScalarVal(R[I.a], vm::scalarVal(cv));
                } else {
                    R[I.a] = cv;
                }
                if (wasHandle && host_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    host_.drainUnreferencedFinalizers();
                    goto enter_frame;
                }
                break;
            }
            case OpCode::LOAD_EMPTY: {
                const bool wasHandle = R[I.a].isObject() && objects::isHandle(R[I.a]);
                R[I.a] = (I.b != 0) ? Value() : Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator());
                if (wasHandle && host_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    host_.drainUnreferencedFinalizers();
                    goto enter_frame;
                }
                break;
            }
            case OpCode::LOAD_STRING: {
                const bool wasHandle = R[I.a].isObject() && objects::isHandle(R[I.a]);
                R[I.a] = Value::fromString(chunk.strings[I.d], host_.allocator());
                if (wasHandle && host_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    host_.drainUnreferencedFinalizers();
                    goto enter_frame;
                }
                break;
            }
            case OpCode::MOVE: {
                const bool wasHandle = R[I.a].isObject() && objects::isHandle(R[I.a]);
                if (vm::isDoubleScalar(R[I.b])) {
                    if (vm::isDoubleScalar(R[I.a]))
                        vm::setScalarFast(R[I.a], vm::scalarVal(R[I.b]));
                    else
                        vm::setScalarVal(R[I.a], vm::scalarVal(R[I.b]));
                } else if (I.c == 1) {
                    R[I.a] = keel::move(R[I.b]);
                } else {
                    R[I.a] = R[I.b];
                }
                if (wasHandle && host_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    host_.drainUnreferencedFinalizers();
                    goto enter_frame;
                }
                break;
            }
            case OpCode::COLLAPSE:
                // Collapse a CSL reaching a single-value sink (no-op on a non-CSL).
                // When I.c == 1 (statement-level sink to ans), bind the last CSL element
                // or defined value, leaving R[I.a] (`ans`) untouched when the statement
                // produced no output value (isUnset()/isDeleted()/0-element CSL).
                if (I.c == 1) {
                    if (R[I.b].isCsl()) {
                        keel::usize n = cells::cslCount(R[I.b]);
                        if (n > 0)
                            R[I.a] = cells::cslAt(R[I.b], n - 1);
                    } else if (!R[I.b].isUnset() && !R[I.b].isDeleted()) {
                        if (I.a != I.b)
                            R[I.a] = R[I.b];
                    }
                    break;
                }
                R[I.a] = cells::collapseCsl(keel::move(R[I.b]));
                break;
            case OpCode::COLON_ALL:
                R[I.a] = Value::fromString(":", host_.allocator());
                break;
            case OpCode::LOAD_END:
                execLoadEnd(I, R);
                break;

            // ── Scalar arithmetic ────────────────────────────────
            case OpCode::ADD:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setScalarFast(R[I.a], asScalar(R[I.b]) + asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::ADD, R[I.b], R[I.c], host_.allocator())) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::SUB:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setScalarFast(R[I.a], asScalar(R[I.b]) - asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::SUB, R[I.b], R[I.c], host_.allocator())) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::MUL:
                if (I.e != 0u) {
                    execMulTransposed(I, R);
                    break;
                }
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setScalarFast(R[I.a], asScalar(R[I.b]) * asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::MUL, R[I.b], R[I.c], host_.allocator())) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::EMUL:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setScalarFast(R[I.a], asScalar(R[I.b]) * asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::EMUL, R[I.b], R[I.c], host_.allocator())) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::RDIV:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setScalarFast(R[I.a], asScalar(R[I.b]) / asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::RDIV, R[I.b], R[I.c], host_.allocator())) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::ERDIV:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setScalarFast(R[I.a], asScalar(R[I.b]) / asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::ERDIV, R[I.b], R[I.c], host_.allocator())) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::LDIV:
            case OpCode::ELDIV:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setScalarFast(R[I.a], asScalar(R[I.c]) / asScalar(R[I.b]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::POW:
            case OpCode::EPOW:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    execPowScalar(I.a, asScalar(R[I.b]), asScalar(R[I.c]),
                                  I.op, I.b, I.c, R);
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;

            // ── Scalar-specialized arithmetic (no type checks) ────
            case OpCode::ADD_SS:
                vm::setScalarFast(R[I.a], vm::scalarVal(R[I.b]) + vm::scalarVal(R[I.c]));
                break;
            case OpCode::SUB_SS:
                vm::setScalarFast(R[I.a], vm::scalarVal(R[I.b]) - vm::scalarVal(R[I.c]));
                break;
            case OpCode::MUL_SS:
                vm::setScalarFast(R[I.a], vm::scalarVal(R[I.b]) * vm::scalarVal(R[I.c]));
                break;
            case OpCode::RDIV_SS:
                vm::setScalarFast(R[I.a], vm::scalarVal(R[I.b]) / vm::scalarVal(R[I.c]));
                break;
            case OpCode::POW_SS:
                execPowScalar(I.a, vm::scalarVal(R[I.b]), vm::scalarVal(R[I.c]),
                              OpCode::EPOW, I.b, I.c, R);
                break;
            case OpCode::NEG_S:
                vm::setScalarFast(R[I.a], -vm::scalarVal(R[I.b]));
                break;

            // ── Fused multiply-add/sub (loop opt #2) ──────────────
            // Fast path: all-scalar, two-step double (prod = c*e; a = b ± prod)
            // — bit-identical to the unfused MUL+ADD/SUB. Else fall back to the
            // matching product (matmul / elementwise) then sum/diff via the slow
            // path (handles arrays / complex / object operator overloads). The
            // product double is read before the dst write, so dst==src aliasing
            // is safe.
            case OpCode::MULADD:
            case OpCode::MULSUB: {
                const bool isAdd = (I.op == OpCode::MULADD);
                if (I.d == 0 && isArithScalar(R[I.b]) && isArithScalar(R[I.c]) && isArithScalar(R[I.e])) {
                    keel::f64 prod = asScalar(R[I.c]) * asScalar(R[I.e]);
                    vm::setScalarFast(R[I.a], isAdd ? (asScalar(R[I.b]) + prod) : (asScalar(R[I.b]) - prod));
                } else if (I.d == 0 && tryVectorMulAddSub(R[I.a], isAdd, false, R[I.b], R[I.c], R[I.e], host_.allocator())) {
                    // Handled by vector MulAdd fast path
                } else {
                    execMulAddSubSlow(I, R);
                }
                break;
            }
            case OpCode::EMULADD:
            case OpCode::EMULSUB: {
                const bool isAdd = (I.op == OpCode::EMULADD);
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c]) && isArithScalar(R[I.e])) {
                    keel::f64 prod = asScalar(R[I.c]) * asScalar(R[I.e]);
                    vm::setScalarFast(R[I.a], isAdd ? (asScalar(R[I.b]) + prod) : (asScalar(R[I.b]) - prod));
                } else if (!tryVectorMulAddSub(R[I.a], isAdd, true, R[I.b], R[I.c], R[I.e], host_.allocator())) {
                    Value prod = binarySlowPath(OpCode::EMUL, R[I.c], R[I.e]);
                    R[I.a] = binarySlowPath(isAdd ? OpCode::ADD : OpCode::SUB, R[I.b], prod);
                }
                break;
            }

            // ── Comparison ───────────────────────────────────────
            case OpCode::EQ:
                if (I.e == 1u) {
                    if (!R[I.b].isObject() && !R[I.c].isObject()) {
                        execEqIdentical(I, R);
                        break;
                    }
                    if (!(R[I.b].isObject() && R[I.c].isObject())) {
                        vm::setLogicalFast(R[I.a], false);
                        break;
                    }
                }
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setLogicalFast(R[I.a], asScalar(R[I.b]) == asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::NE:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setLogicalFast(R[I.a], asScalar(R[I.b]) != asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::LT:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setLogicalFast(R[I.a], asScalar(R[I.b]) < asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::GT:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setLogicalFast(R[I.a], asScalar(R[I.b]) > asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::LE:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setLogicalFast(R[I.a], asScalar(R[I.b]) <= asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::GE:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    vm::setLogicalFast(R[I.a], asScalar(R[I.b]) >= asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::AND:
                if (vm::isDoubleScalar(R[I.b]) && vm::isDoubleScalar(R[I.c])) {
                    keel::f64 bv = vm::scalarVal(R[I.b]), cv = vm::scalarVal(R[I.c]);
                    if (keel::is_nan(bv) || keel::is_nan(cv))
                        throw numkit::Error("NaN values cannot be converted to logicals.");
                    vm::setLogicalFast(R[I.a], bv != 0.0 && cv != 0.0);
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::OR:
                if (vm::isDoubleScalar(R[I.b]) && vm::isDoubleScalar(R[I.c])) {
                    keel::f64 bv = vm::scalarVal(R[I.b]), cv = vm::scalarVal(R[I.c]);
                    if (keel::is_nan(bv) || keel::is_nan(cv))
                        throw numkit::Error("NaN values cannot be converted to logicals.");
                    vm::setLogicalFast(R[I.a], bv != 0.0 || cv != 0.0);
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;

            // ── Unary ────────────────────────────────────────────
            case OpCode::NEG:
                if (vm::isDoubleScalar(R[I.b])) {
                    vm::setScalarFast(R[I.a], -vm::scalarVal(R[I.b]));
                } else
                    { if (tryUnaryOpFrame(I.a, I.op, I.b, frame, ip)) goto enter_frame;
                          R[I.a] = unarySlowPath(I.op, R[I.b]); }
                break;
            case OpCode::UPLUS:
                R[I.a] = R[I.b];
                break;
            case OpCode::NOT:
                if (vm::isDoubleScalar(R[I.b])) {
                    keel::f64 bv = vm::scalarVal(R[I.b]);
                    if (keel::is_nan(bv))
                        throw numkit::Error("NaN values cannot be converted to logicals.");
                    vm::setLogicalFast(R[I.a], bv == 0.0);
                } else
                    { if (tryUnaryOpFrame(I.a, I.op, I.b, frame, ip)) goto enter_frame;
                          R[I.a] = unarySlowPath(I.op, R[I.b]); }
                break;
            case OpCode::TO_LOGICAL_SCALAR: {
                const Value &src = R[I.b];
                if (!src.isScalar() || src.isEmpty() || src.isUnset()) {
                    throw numkit::Error(
                        "Operands to the logical AND (&&) and OR (||) operators must be convertible to logical scalar values.");
                }
                vm::setLogicalFast(R[I.a], src.toBool());
                break;
            }
            case OpCode::CTRANSPOSE:
            case OpCode::TRANSPOSE:
                if (vm::isDoubleScalar(R[I.b])) {
                    R[I.a] = R[I.b];
                } else
                    { if (tryUnaryOpFrame(I.a, I.op, I.b, frame, ip)) goto enter_frame;
                          R[I.a] = unarySlowPath(I.op, R[I.b]); }
                break;

            // ── Fused element-wise idiom ─────────────────────────
            case OpCode::FUSE_EWISE:
                if (execFuseEwise(I, R)) {
                    ip += keel::as<keel::i32>(I.e) + 1;
                    continue;
                }
                break;  // disabled or declined → execute the fallback opcodes

            // ── Control flow ─────────────────────────────────────
            case OpCode::JMP:
                if (I.d < 0)
                    host_.checkCancelled();
                ip += I.d;
                continue;
            case OpCode::JMP_TRUE:
                if (vm::isLogicalScalar(R[I.a])) {
                    if (vm::isLogicalTrue(R[I.a])) {
                        if (I.d < 0)
                            host_.checkCancelled();
                        ip += I.d;
                        continue;
                    }
                    break;
                }
                if (R[I.a].isEmpty() && !R[I.a].isUnset()
                    && (R[I.a].isNumeric() || R[I.a].isLogical() || R[I.a].isChar())) {
                    break;
                }
                if (R[I.a].toBool()) {
                    if (I.d < 0)
                        host_.checkCancelled();
                    ip += I.d;
                    continue;
                }
                break;
            case OpCode::JMP_FALSE:
                if (vm::isLogicalScalar(R[I.a])) {
                    if (vm::isLogicalFalse(R[I.a])) {
                        if (I.d < 0)
                            host_.checkCancelled();
                        ip += I.d;
                        continue;
                    }
                    break;
                }
                if (R[I.a].isEmpty() && !R[I.a].isUnset()
                    && (R[I.a].isNumeric() || R[I.a].isLogical() || R[I.a].isChar())) {
                    if (I.d < 0)
                        host_.checkCancelled();
                    ip += I.d;
                    continue;
                }
                if (!R[I.a].toBool()) {
                    if (I.d < 0)
                        host_.checkCancelled();
                    ip += I.d;
                    continue;
                }
                break;

            // ── For-loop ─────────────────────────────────────────
            case OpCode::FOR_INIT:
                if (execForInit(I, R)) {
                    ip += I.d;
                    continue;
                }
                break;
            case OpCode::FOR_INIT_RANGE:
                if (execForInitRange(I, R, chunk, ip, dbgCtl)) {
                    ip += I.d;
                    continue;
                }
                break;
            case OpCode::FOR_NEXT: {
                auto &fs = forStack_.back();
                fs.index++;
                if (fs.index < fs.count) {
                    host_.checkCancelled();
                    forSetVar(R[I.a], fs);
                    ip += I.d;
                    continue;
                }
                forStack_.pop_back();
                break;
            }

            case OpCode::INDEX_GET: {
                const Value &mv = R[I.b];
                const Value &ix = R[I.c];
                // Hot path: heap double indexed by a scalar double -- the
                // dominant `x(n)` read in scalar loops. Skips the object/cell/
                // scalar branch chain and elemAt's internal type-switch; reads
                // straight into an inline scalar register. (Argument is read
                // before the write, so a dst==src register alias is safe.)
                if (vm::isHeapDouble(mv) && vm::isDoubleScalar(ix)) {
                    keel::usize i = checkedIndex(vm::scalarVal(ix), vm::heapDims(mv).numel());
                    vm::setScalarFast(R[I.a], vm::doubleDataFast(mv)[i]);
                    break;
                }
                if (vm::isDoubleScalar(mv) && vm::isDoubleScalar(ix)) {
                    checkedIndex(vm::scalarVal(ix), 1);
                    vm::setScalarFast(R[I.a], vm::scalarVal(mv));
                    break;
                }
                if (execIndexGetSlow(I, R, frame, ip))
                    goto enter_frame;
                break;
            }
            case OpCode::INDEX_GET_2D: {
                const Value &mv = R[I.b];
                // ── Scalar fast path: A(i,j) with scalar double indices ──
                if (vm::isDoubleScalar(R[I.c]) && vm::isDoubleScalar(R[I.e])
                    && vm::isHeapDouble(mv) && vm::heapDims(mv).ndim() <= 2) {
                    const auto &hd = vm::heapDims(mv);
                    keel::usize r = checkedScalarIndex(vm::scalarVal(R[I.c]));
                    keel::usize c = checkedScalarIndex(vm::scalarVal(R[I.e]));
                    if (r >= hd.rows() || c >= hd.cols())
                        throw numkit::Error("Index exceeds array dimensions");
                    vm::setScalarFast(R[I.a], vm::doubleDataFast(mv)[hd.sub2ind(r, c)]);
                    break;
                }
                if (execIndexGet2DSlow(I, R, frame, ip))
                    goto enter_frame;
                break;
            }
            case OpCode::ROW_GET:
                if (execRowGet(I, R, frame, ip))
                    goto enter_frame;
                break;
            case OpCode::COL_GET:
                if (execColGet(I, R, frame, ip))
                    goto enter_frame;
                break;
            case OpCode::INDEX_SET: {
                const Value &ix = R[I.b];
                if (vm::isHeapDouble(R[I.a]) && vm::heapRefCount(R[I.a]) == 1
                    && vm::isDoubleScalar(ix) && vm::isDoubleScalar(R[I.c])) {
                    keel::usize i = checkedIndex(vm::scalarVal(ix), keel::Limits<keel::usize>::kMax);
                    if (i < vm::heapDims(R[I.a]).numel()) {
                        vm::doubleDataMutFast(R[I.a])[i] = vm::scalarVal(R[I.c]);
                        break;
                    }
                }
                if (execIndexSet1DSlow(I, R, frame, ip))
                    goto enter_frame;
                break;
            }
            case OpCode::INDEX_SET_2D:
                if (execIndexSet2D(I, R, frame, ip))
                    goto enter_frame;
                break;
            case OpCode::ROW_SET:
                if (execRowSet(I, R, frame, ip))
                    goto enter_frame;
                break;
            case OpCode::COL_SET:
                if (execColSet(I, R, frame, ip))
                    goto enter_frame;
                break;
            case OpCode::CALL_BUILTIN:
                execCallBuiltin(I, R);
                break;
            case OpCode::CALL: {
                frame.ip = ip;
                if (execCallNamedSingleSpan(I.a, I.d, I.e,
                                            I.c ? &R[I.b] : nullptr, I.c,
                                            R, frame, ip, resolvedFuncs))
                    goto enter_frame;
                break;
            }

            // ── Return ───────────────────────────────────────────
            case OpCode::RET:
                returnBuf_.clear();
                popCallFrame(R[I.a]);
                goto enter_frame;
            case OpCode::RET_MULTI:
                execRetMulti(I, R);
                goto enter_frame;
            case OpCode::RET_VARARGOUT:
                execRetVarargout(I, R);
                goto enter_frame;
            case OpCode::RET_EMPTY:
            case OpCode::HALT:
                returnBuf_.clear();
                popCallFrame(Value());
                goto enter_frame;
            case OpCode::NOP:
                if (I.a == 1 && !forStack_.empty())
                    forStack_.pop_back(); // break from for-loop
                break;

            default: {
                const DispatchStep step =
                    execColdOpcode(I, ip, R, frame, chunk, resolvedFuncs);
                if (step == DispatchStep::EnterFrame)
                    goto enter_frame;
                if (step == DispatchStep::Continue)
                    continue;
                break;
            }

            } // switch
            ++ip;
        } // while
    } catch (const DebugStopException &) {
        rollbackLvalDetaches();
        throw; // pass through — not a user error
    } catch (Error &mle) {
        rollbackLvalDetaches();
        frame.ip = ip;
        keel::SmallString<64> id = mle.identifier().empty()
                                       ? keel::SmallString<64>("numkit:error")
                                       : mle.identifier().clone();
        if (id != "numkit:interrupted" && id != "numkit:ExecutionTimeout"
            && dispatchTryCatch(mle.what(), id.c_str()))
            goto enter_frame;
        enrichError(mle, ip, chunk);
        if (stopOnError_ && debugCtl()) {
            // dbstop if error: pause at the failing instruction with frames
            // intact; resumeExecution() rethrows the stored exception later.
            errorPauseMsg_.assign(mle.what());
            pausedError_ = keel::make_unique<Error>(keel::move(mle));
            atErrorPause_ = true;
            return ExecStatus::Paused;
        }
        throw;
    } catch (const keel::Exception &ex) {
        rollbackLvalDetaches();
        frame.ip = ip;
        if (dispatchTryCatch(ex.what(), "numkit:error"))
            goto enter_frame;
        if (stopOnError_ && debugCtl()) {
            errorPauseMsg_.assign(ex.what());
            pausedError_ = keel::make_unique<Error>(buildEnrichedError(ex, ip, chunk));
            atErrorPause_ = true;
            return ExecStatus::Paused;
        }
        enrichAndThrow(ex, ip, chunk);
    }

    // Fell off end of bytecode — implicit return empty
    popCallFrame(Value());
    goto enter_frame;
    } // scope for frame locals
}


} // namespace numkit
