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
                const bool wasHandle = R[I.a].isObject() && R[I.a].objectIsHandle();
                const Value &cv = chunk.constants[I.d];
                if (cv.isDoubleScalar()) {
                    if (R[I.a].isDoubleScalar())
                        R[I.a].setScalarFast(cv.scalarVal());
                    else
                        R[I.a].setScalarVal(cv.scalarVal());
                } else {
                    R[I.a] = cv;
                }
                if (wasHandle && engine_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    engine_.drainUnreferencedFinalizers();
                    goto enter_frame;
                }
                break;
            }
            case OpCode::LOAD_EMPTY: {
                const bool wasHandle = R[I.a].isObject() && R[I.a].objectIsHandle();
                R[I.a] = (I.b != 0) ? Value() : Value::matrix(0, 0, ValueType::DOUBLE, engine_.mr_);
                if (wasHandle && engine_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    engine_.drainUnreferencedFinalizers();
                    goto enter_frame;
                }
                break;
            }
            case OpCode::LOAD_STRING: {
                const bool wasHandle = R[I.a].isObject() && R[I.a].objectIsHandle();
                R[I.a] = Value::fromString(chunk.strings[I.d], engine_.mr_);
                if (wasHandle && engine_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    engine_.drainUnreferencedFinalizers();
                    goto enter_frame;
                }
                break;
            }
            case OpCode::MOVE: {
                const bool wasHandle = R[I.a].isObject() && R[I.a].objectIsHandle();
                if (R[I.b].isDoubleScalar()) {
                    if (R[I.a].isDoubleScalar())
                        R[I.a].setScalarFast(R[I.b].scalarVal());
                    else
                        R[I.a].setScalarVal(R[I.b].scalarVal());
                } else if (I.c == 1) {
                    R[I.a] = keel::move(R[I.b]);
                } else {
                    R[I.a] = R[I.b];
                }
                if (wasHandle && engine_.hasPendingFinalizers()) {
                    frames_.back().ip = ip + 1;
                    engine_.drainUnreferencedFinalizers();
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
                        keel::usize n = R[I.b].cslCount();
                        if (n > 0)
                            R[I.a] = R[I.b].cslAt(n - 1);
                    } else if (!R[I.b].isUnset() && !R[I.b].isDeleted()) {
                        if (I.a != I.b)
                            R[I.a] = R[I.b];
                    }
                    break;
                }
                R[I.a] = collapseCsl(keel::move(R[I.b]));
                break;
            case OpCode::COLON_ALL:
                R[I.a] = Value::fromString(":", engine_.mr_);
                break;
            case OpCode::LOAD_END:
                execLoadEnd(I, R);
                break;

            // ── Scalar arithmetic ────────────────────────────────
            case OpCode::ADD:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setScalarFast(asScalar(R[I.b]) + asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::ADD, R[I.b], R[I.c], engine_.mr_)) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::SUB:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setScalarFast(asScalar(R[I.b]) - asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::SUB, R[I.b], R[I.c], engine_.mr_)) {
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
                    R[I.a].setScalarFast(asScalar(R[I.b]) * asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::MUL, R[I.b], R[I.c], engine_.mr_)) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::EMUL:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setScalarFast(asScalar(R[I.b]) * asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::EMUL, R[I.b], R[I.c], engine_.mr_)) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::RDIV:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setScalarFast(asScalar(R[I.b]) / asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::RDIV, R[I.b], R[I.c], engine_.mr_)) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::ERDIV:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setScalarFast(asScalar(R[I.b]) / asScalar(R[I.c]));
                } else if (!tryInPlaceBinaryOp(R[I.a], OpCode::ERDIV, R[I.b], R[I.c], engine_.mr_)) {
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                }
                break;
            case OpCode::LDIV:
            case OpCode::ELDIV:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setScalarFast(asScalar(R[I.c]) / asScalar(R[I.b]));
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
                R[I.a].setScalarFast(R[I.b].scalarVal() + R[I.c].scalarVal());
                break;
            case OpCode::SUB_SS:
                R[I.a].setScalarFast(R[I.b].scalarVal() - R[I.c].scalarVal());
                break;
            case OpCode::MUL_SS:
                R[I.a].setScalarFast(R[I.b].scalarVal() * R[I.c].scalarVal());
                break;
            case OpCode::RDIV_SS:
                R[I.a].setScalarFast(R[I.b].scalarVal() / R[I.c].scalarVal());
                break;
            case OpCode::POW_SS:
                execPowScalar(I.a, R[I.b].scalarVal(), R[I.c].scalarVal(),
                              OpCode::EPOW, I.b, I.c, R);
                break;
            case OpCode::NEG_S:
                R[I.a].setScalarFast(-R[I.b].scalarVal());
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
                    R[I.a].setScalarFast(isAdd ? (asScalar(R[I.b]) + prod) : (asScalar(R[I.b]) - prod));
                } else if (I.d == 0 && tryVectorMulAddSub(R[I.a], isAdd, false, R[I.b], R[I.c], R[I.e], engine_.mr_)) {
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
                    R[I.a].setScalarFast(isAdd ? (asScalar(R[I.b]) + prod) : (asScalar(R[I.b]) - prod));
                } else if (!tryVectorMulAddSub(R[I.a], isAdd, true, R[I.b], R[I.c], R[I.e], engine_.mr_)) {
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
                        R[I.a].setLogicalFast(false);
                        break;
                    }
                }
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setLogicalFast(asScalar(R[I.b]) == asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::NE:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setLogicalFast(asScalar(R[I.b]) != asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::LT:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setLogicalFast(asScalar(R[I.b]) < asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::GT:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setLogicalFast(asScalar(R[I.b]) > asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::LE:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setLogicalFast(asScalar(R[I.b]) <= asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::GE:
                if (isArithScalar(R[I.b]) && isArithScalar(R[I.c])) {
                    R[I.a].setLogicalFast(asScalar(R[I.b]) >= asScalar(R[I.c]));
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::AND:
                if (R[I.b].isDoubleScalar() && R[I.c].isDoubleScalar()) {
                    keel::f64 bv = R[I.b].scalarVal(), cv = R[I.c].scalarVal();
                    if (keel::is_nan(bv) || keel::is_nan(cv))
                        throw numkit::Error("NaN values cannot be converted to logicals.");
                    R[I.a].setLogicalFast(bv != 0.0 && cv != 0.0);
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;
            case OpCode::OR:
                if (R[I.b].isDoubleScalar() && R[I.c].isDoubleScalar()) {
                    keel::f64 bv = R[I.b].scalarVal(), cv = R[I.c].scalarVal();
                    if (keel::is_nan(bv) || keel::is_nan(cv))
                        throw numkit::Error("NaN values cannot be converted to logicals.");
                    R[I.a].setLogicalFast(bv != 0.0 || cv != 0.0);
                } else
                    { if (tryBinaryOpFrame(I.a, I.op, I.b, I.c, frame, ip)) goto enter_frame;
                          R[I.a] = binarySlowPath(I.op, R[I.b], R[I.c]); }
                break;

            // ── Unary ────────────────────────────────────────────
            case OpCode::NEG:
                if (R[I.b].isDoubleScalar()) {
                    R[I.a].setScalarFast(-R[I.b].scalarVal());
                } else
                    { if (tryUnaryOpFrame(I.a, I.op, I.b, frame, ip)) goto enter_frame;
                          R[I.a] = unarySlowPath(I.op, R[I.b]); }
                break;
            case OpCode::UPLUS:
                R[I.a] = R[I.b];
                break;
            case OpCode::NOT:
                if (R[I.b].isDoubleScalar()) {
                    keel::f64 bv = R[I.b].scalarVal();
                    if (keel::is_nan(bv))
                        throw numkit::Error("NaN values cannot be converted to logicals.");
                    R[I.a].setLogicalFast(bv == 0.0);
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
                R[I.a].setLogicalFast(src.toBool());
                break;
            }
            case OpCode::CTRANSPOSE:
            case OpCode::TRANSPOSE:
                if (R[I.b].isDoubleScalar()) {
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
                    engine_.checkCancelled();
                ip += I.d;
                continue;
            case OpCode::JMP_TRUE:
                if (R[I.a].isLogicalScalar()) {
                    if (R[I.a].isLogicalTrue()) {
                        if (I.d < 0)
                            engine_.checkCancelled();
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
                        engine_.checkCancelled();
                    ip += I.d;
                    continue;
                }
                break;
            case OpCode::JMP_FALSE:
                if (R[I.a].isLogicalScalar()) {
                    if (R[I.a].isLogicalFalse()) {
                        if (I.d < 0)
                            engine_.checkCancelled();
                        ip += I.d;
                        continue;
                    }
                    break;
                }
                if (R[I.a].isEmpty() && !R[I.a].isUnset()
                    && (R[I.a].isNumeric() || R[I.a].isLogical() || R[I.a].isChar())) {
                    if (I.d < 0)
                        engine_.checkCancelled();
                    ip += I.d;
                    continue;
                }
                if (!R[I.a].toBool()) {
                    if (I.d < 0)
                        engine_.checkCancelled();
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
                    engine_.checkCancelled();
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
                if (mv.isHeapDouble() && ix.isDoubleScalar()) {
                    keel::usize i = checkedIndex(ix.scalarVal(), mv.heapDims().numel());
                    R[I.a].setScalarFast(mv.doubleDataFast()[i]);
                    break;
                }
                if (mv.isDoubleScalar() && ix.isDoubleScalar()) {
                    checkedIndex(ix.scalarVal(), 1);
                    R[I.a].setScalarFast(mv.scalarVal());
                    break;
                }
                if (execIndexGetSlow(I, R, frame, ip))
                    goto enter_frame;
                break;
            }
            case OpCode::INDEX_GET_2D: {
                const Value &mv = R[I.b];
                // ── Scalar fast path: A(i,j) with scalar double indices ──
                if (R[I.c].isDoubleScalar() && R[I.e].isDoubleScalar()
                    && mv.isHeapDouble() && mv.heapDims().ndim() <= 2) {
                    const auto &hd = mv.heapDims();
                    keel::usize r = Value::checkedScalarIndex(R[I.c].scalarVal());
                    keel::usize c = Value::checkedScalarIndex(R[I.e].scalarVal());
                    if (r >= hd.rows() || c >= hd.cols())
                        throw numkit::Error("Index exceeds array dimensions");
                    R[I.a].setScalarFast(mv.doubleDataFast()[hd.sub2ind(r, c)]);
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
                if (R[I.a].isHeapDouble() && R[I.a].heapRefCount() == 1
                    && ix.isDoubleScalar() && R[I.c].isDoubleScalar()) {
                    keel::usize i = checkedIndex(ix.scalarVal(), keel::Limits<keel::usize>::kMax);
                    if (i < R[I.a].heapDims().numel()) {
                        R[I.a].doubleDataMutFast()[i] = R[I.c].scalarVal();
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
