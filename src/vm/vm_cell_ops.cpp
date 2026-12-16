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
#include <keel/thread_pool.h>
#include <keel/utf8.h>
#include "vm/vm.hpp"
#include <numkit/value/error.hpp>
#include <numkit/core/engine.hpp>
#include <numkit/value/index.hpp>
#include <numkit/value/subscripts.hpp>
#include <numkit/value/object.hpp>
#include <numkit/value/cell_ops.hpp>
#include <numkit/value/coercions.hpp>

#include "engine/runtime_utils.hpp"
#include "vm/vm_internal.hpp"

namespace numkit {


bool VM::execCellOp(const Instruction &I, Value *R, CallFrame &frame, const Instruction *ip)
{
    switch (I.op) {
            case OpCode::CELL_LITERAL: {
                keel::u16 base = I.b, count = I.c;
                auto cell = cells::create(count == 0 ? 0 : 1, count, host_.allocator());
                for (keel::u16 i = 0; i < count; ++i) {
                    cells::atMut(cell, i) = R[base + i];
                }
                R[I.a] = keel::move(cell);
                break;
            }
            case OpCode::CELL_APPEND_FLATTEN: {
                Value &acc = R[I.a];
                if (!acc.isCell())
                    acc = cells::create(1, 0, host_.allocator());
                keel::usize       n    = acc.numel();
                const Value &elem = R[I.b];
                if (elem.isCsl()) {
                    keel::usize m = cells::cslCount(elem);
                    if (m > 0) {
                        keel::usize lastCoord = n + m - 1;
                        cells::growTo(acc, &lastCoord, 1, host_.allocator());
                        for (keel::usize j = 0; j < m; ++j)
                            cells::atMut(acc, n + j) = cells::cslAt(elem, j);
                    }
                } else {
                    keel::usize lastCoord = n;
                    cells::growTo(acc, &lastCoord, 1, host_.allocator());
                    cells::atMut(acc, n) = elem;
                }
                break;
            }
            case OpCode::CELL_GET: {
                if (R[I.b].isObject()) {
                    const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[I.b]));
                    if (cls) {
                        if (const auto *bgFn = cls->methods.get("__brace_get")) {
                            Value self = R[I.b];
                            Value args[1] = {R[I.c]};
                            Value out[1];
                            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                            (*bgFn)(self, keel::ArrayRef<Value>(args, 1), 1,
                                    keel::MutArrayRef<Value>(out, 1), ctx);
                            R[I.a] = keel::move(out[0]);
                            break;
                        }
                        if (cls->subsref && !host_.shouldBypassCustomSubs(objects::classNameRef(R[I.b]))) {
                            Value s = buildSubsStruct("{}", {R[I.c]}, host_.allocator());
                            if (tryObjectSubsStructFrame(R[I.b], I.a, s, false, Value(), 1, frame, ip))
                                return true;
                            auto res = host_.evalSubsrefChain(R[I.b], s, 1u, false, currentCallEnv());
                            R[I.a] = res.empty() ? Value() : keel::move(res[0]);
                            break;
                        }
                    }
                }
                if (!R[I.b].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                const Value &cell = R[I.b];
                const Value &sub  = R[I.c];
                auto readSlot = [&](keel::usize idx) -> Value {
                    const Value &v = cells::at(cell, idx);
                    return v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator()) : v;
                };
                if (vm::isDoubleScalar(sub)) {
                    R[I.a] = readSlot(checkedScalarIndex(vm::scalarVal(sub)));
                    break;
                }
                auto ids = resolveIndices(sub, cell.numel());
                if (ids.size() == 1) {
                    R[I.a] = readSlot(ids[0]);
                } else {
                    Value csl = cells::createCsl(ids.size());
                    for (keel::usize k = 0; k < ids.size(); ++k)
                        cells::cslAtMut(csl, k) = readSlot(ids[k]);
                    R[I.a] = keel::move(csl);
                }
                break;
            }
            case OpCode::CELL_GET_OR_CREATE: {
                Value &cell = R[I.b];
                const keel::i32 nargs = I.e;
                keel::usize coords[Dims::kMaxRank];
                for (keel::i32 k = 0; k < nargs; ++k)
                    coords[k] = checkedScalarIndex(R[I.c + k].toScalar());
                keel::usize linear = cells::growTo(cell, coords, nargs, host_.allocator());
                R[I.a] = cells::at(cell, linear);
                break;
            }
            case OpCode::CELL_GET_2D: {
                if (R[I.b].isObject()) {
                    const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[I.b]));
                    if (cls) {
                        if (const auto *bgFn = cls->methods.get("__brace_get")) {
                            Value self = R[I.b];
                            Value args[2] = {R[I.c], R[I.e]};
                            Value out[1];
                            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                            (*bgFn)(self, keel::ArrayRef<Value>(args, 2), 1,
                                    keel::MutArrayRef<Value>(out, 1), ctx);
                            R[I.a] = keel::move(out[0]);
                            break;
                        }
                        if (cls->subsref && !host_.shouldBypassCustomSubs(objects::classNameRef(R[I.b]))) {
                            Value s = buildSubsStruct("{}", {R[I.c], R[I.e]}, host_.allocator());
                            if (tryObjectSubsStructFrame(R[I.b], I.a, s, false, Value(), 1, frame, ip))
                                return true;
                            auto res = host_.evalSubsrefChain(R[I.b], s, 1u, false, currentCallEnv());
                            R[I.a] = res.empty() ? Value() : keel::move(res[0]);
                            break;
                        }
                    }
                }
                if (!R[I.b].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                const Value &cell = R[I.b];
                const Value &rsub = R[I.c];
                const Value &csub = R[I.e];
                auto readSlot2D = [&](keel::usize idx) -> Value {
                    const Value &v = cells::at(cell, idx);
                    return v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator()) : v;
                };
                if (vm::isDoubleScalar(rsub) && vm::isDoubleScalar(csub)) {
                    keel::usize r = checkedScalarIndex(vm::scalarVal(rsub));
                    keel::usize c = checkedScalarIndex(vm::scalarVal(csub));
                    R[I.a] = readSlot2D(cell.dims().sub2ind(r, c));
                    break;
                }
                auto rows = resolveIndices(rsub, cell.dims().rows());
                auto cols = resolveIndices(csub, cell.dims().cols());
                if (rows.size() * cols.size() == 1) {
                    R[I.a] = readSlot2D(cell.dims().sub2ind(rows[0], cols[0]));
                } else {
                    Value  csl = cells::createCsl(rows.size() * cols.size());
                    keel::usize k   = 0;
                    for (keel::usize c : cols)
                        for (keel::usize r : rows)
                            cells::cslAtMut(csl, k++) = readSlot2D(cell.dims().sub2ind(r, c));
                    R[I.a] = keel::move(csl);
                }
                break;
            }
            case OpCode::CELL_GET_MULTI: {
                if (!R[I.b].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                auto indices = resolveIndices(R[I.c], R[I.b].numel());
                keel::u16 outBase = I.a, nout = I.e;
                for (keel::u16 i = 0; i < nout && i < indices.size(); ++i) {
                    const Value &v = cells::at(R[I.b], indices[i]);
                    R[outBase + i] = v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator()) : v;
                }
                break;
            }
            case OpCode::CELL_GET_MULTI_2D: {
                if (!R[I.b].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                const Value &cell   = R[I.b];
                auto         rowIdx = resolveIndices(R[I.c], cell.dims().rows());
                auto         colIdx = resolveIndices(R[I.d], cell.dims().cols());
                keel::u16      outBase = I.a, nout = I.e;
                keel::usize       k = 0;
                for (keel::usize c : colIdx) {
                    for (keel::usize r : rowIdx) {
                        if (k >= nout) break;
                        const Value &v = cells::at(cell, cell.dims().sub2ind(r, c));
                        R[outBase + k++] = v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator()) : v;
                    }
                    if (k >= nout) break;
                }
                break;
            }
            case OpCode::CELL_SET: {
                if (R[I.a].isObject()) {
                    const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[I.a]));
                    if (cls) {
                        if (const auto *bsFn = cls->methods.get("__brace_set")) {
                            Value args[2] = {R[I.b], R[I.c]};
                            Value out[1];
                            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                            (*bsFn)(R[I.a], keel::ArrayRef<Value>(args, 2), 0,
                                    keel::MutArrayRef<Value>(out, 1), ctx);
                            break;
                        }
                        if (cls->subsasgn && !host_.shouldBypassCustomSubs(objects::classNameRef(R[I.a]))) {
                            Value s = buildSubsStruct("{}", {R[I.b]}, host_.allocator());
                            if (tryObjectSubsStructFrame(R[I.a], I.a, s, true, R[I.c], 1, frame, ip))
                                return true;
                            R[I.a] = host_.evalSubsasgnChain(R[I.a], s, R[I.c], false, currentCallEnv());
                            break;
                        }
                    }
                }
                if (R[I.a].isEmpty())
                    R[I.a] = cells::create(0, 0);
                if (!R[I.a].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                const bool isColonSub = R[I.b].isChar() && R[I.b].asStringRef() == ":";
                if (R[I.b].isLogical() || isColonSub || !R[I.b].isScalar()) {
                    keel::usize maxLen = R[I.a].numel();
                    if (!R[I.b].isLogical() && !isColonSub) {
                        keel::ArenaTemp scratch = keel::get_scratch(host_.allocator());
                        const auto idxVals = coerce::viewDouble(R[I.b], scratch);
                        for (keel::f64 raw : idxVals) {
                            keel::usize idx = checkedScalarIndex(raw);
                            if (idx + 1 > maxLen)
                                maxLen = idx + 1;
                        }
                        if (maxLen > R[I.a].numel()) {
                            keel::usize lastCoord = maxLen - 1;
                            cells::growTo(R[I.a], &lastCoord, 1, host_.allocator());
                        }
                    }
                    auto indices = resolveIndices(R[I.b], R[I.a].numel());
                    if (R[I.c].isCsl()) {
                        if (cells::cslCount(R[I.c]) != indices.size())
                            throw numkit::Error("Unable to perform assignment because the number of items on the left and right sides differ");
                        for (keel::usize k = 0; k < indices.size(); ++k)
                            cells::atMut(R[I.a], indices[k]) = cells::cslAt(R[I.c], k);
                    } else {
                        for (keel::usize idx : indices)
                            cells::atMut(R[I.a], idx) = R[I.c];
                    }
                    break;
                }
                keel::usize i = checkedScalarIndex(R[I.b].toScalar());
                if (i >= R[I.a].numel())
                    cells::growTo(R[I.a], &i, 1, host_.allocator());
                const Value &rhs = R[I.c];
                Value assignVal;
                if (rhs.isCsl()) {
                    if (cells::cslCount(rhs) != 1u)
                        throw numkit::Error("Unable to perform assignment because the number of items on the left and right sides differ");
                    assignVal = cells::cslAt(rhs, 0u);
                } else {
                    assignVal = rhs;
                }
                if (!lvalDetaches_.empty()
                    && lvalDetaches_.back().kind == LvalDetach::Kind::Cell
                    && lvalDetaches_.back().containerRegAbs == frame.regBase + I.a
                    && lvalDetaches_.back().valRegAbs == frame.regBase + I.c
                    && lvalDetaches_.back().cellLinearIdx == i) {
                    lvalDetaches_.pop_back();
                    cells::atMut(R[I.a], i) = keel::move(assignVal);
                } else {
                    cells::atMut(R[I.a], i) = keel::move(assignVal);
                }
                break;
            }
            case OpCode::CELL_SET_2D: {
                if (R[I.a].isObject()) {
                    const BuiltinClass *cls = host_.findClass(objects::classNameRef(R[I.a]));
                    if (cls) {
                        if (const auto *bsFn = cls->methods.get("__brace_set")) {
                            Value args[3] = {R[I.b], R[I.c], R[I.e]};
                            Value out[1];
                            CallContext ctx{&host_.engineForCallback(), currentCallEnv()};
                            (*bsFn)(R[I.a], keel::ArrayRef<Value>(args, 3), 0,
                                    keel::MutArrayRef<Value>(out, 1), ctx);
                            break;
                        }
                        if (cls->subsasgn && !host_.shouldBypassCustomSubs(objects::classNameRef(R[I.a]))) {
                            Value s = buildSubsStruct("{}", {R[I.b], R[I.c]}, host_.allocator());
                            if (tryObjectSubsStructFrame(R[I.a], I.a, s, true, R[I.e], 1, frame, ip))
                                return true;
                            R[I.a] = host_.evalSubsasgnChain(R[I.a], s, R[I.e], false, currentCallEnv());
                            break;
                        }
                    }
                }
                if (R[I.a].isEmpty())
                    R[I.a] = cells::create(0, 0);
                if (!R[I.a].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                keel::usize r = checkedScalarIndex(R[I.b].toScalar()), c = checkedScalarIndex(R[I.c].toScalar());
                // Auto-grow if needed
                keel::usize nr = R[I.a].dims().rows(), nc = R[I.a].dims().cols();
                if (r + 1 > nr || c + 1 > nc) {
                    keel::usize newR = keel::max(nr, r + 1), newC = keel::max(nc, c + 1);
                    auto grown = cells::create(newR, newC, host_.allocator());
                    for (keel::usize cc = 0; cc < nc; ++cc)
                        for (keel::usize rr = 0; rr < nr; ++rr)
                            cells::atMut(grown, cc * newR + rr) = cells::at(R[I.a], cc * nr + rr);
                    R[I.a] = keel::move(grown);
                }
                keel::usize lin = R[I.a].dims().sub2ind(r, c);
                if (!lvalDetaches_.empty()
                    && lvalDetaches_.back().kind == LvalDetach::Kind::Cell
                    && lvalDetaches_.back().containerRegAbs == frame.regBase + I.a
                    && lvalDetaches_.back().valRegAbs == frame.regBase + I.e
                    && lvalDetaches_.back().cellLinearIdx == lin) {
                    lvalDetaches_.pop_back();
                    cells::atMut(R[I.a], lin) = keel::move(R[I.e]);
                } else {
                    cells::atMut(R[I.a], lin) = R[I.e];
                }
                break;
            }
            case OpCode::CELL_GET_ND: {
                // a=dst, b=cell, c=base, e=ndims
                if (!R[I.b].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                keel::u16 base = I.c, ndims = I.e;
                if (ndims == 3) {
                    keel::usize r = checkedScalarIndex(R[base].toScalar());
                    keel::usize c = checkedScalarIndex(R[base + 1].toScalar());
                    keel::usize p = checkedScalarIndex(R[base + 2].toScalar());
                    keel::usize idx = R[I.b].dims().sub2ind(r, c, p);
                    const Value &v = cells::at(R[I.b], idx);
                    R[I.a] = v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator()) : v;
                } else {
                    // General ND (≥4): column-major linear index from
                    // per-axis subscripts using actual dim(i).
                    const auto &d = R[I.b].dims();
                    keel::usize idx = 0, stride = 1;
                    for (keel::u16 i = 0; i < ndims; ++i) {
                        keel::usize si = checkedScalarIndex(R[base + i].toScalar());
                        idx += si * stride;
                        stride *= d.dim(i);
                    }
                    const Value &v = cells::at(R[I.b], idx);
                    R[I.a] = v.isUnset() ? Value::matrix(0, 0, ValueType::DOUBLE, host_.allocator()) : v;
                }
                break;
            }
            case OpCode::CELL_SET_ND: {
                // a=cell, b=base, c=ndims, e=val
                if (R[I.a].isEmpty())
                    R[I.a] = cells::create(0, 0);
                if (!R[I.a].isCell())
                    throw numkit::Error("Cell indexing requires a cell array");
                keel::u16 base = I.b, ndims = I.c;
                if (ndims == 3) {
                    keel::usize r = checkedScalarIndex(R[base].toScalar());
                    keel::usize c = checkedScalarIndex(R[base + 1].toScalar());
                    keel::usize p = checkedScalarIndex(R[base + 2].toScalar());
                    // Auto-grow if needed
                    keel::usize nr = R[I.a].dims().rows(), nc = R[I.a].dims().cols(), np = R[I.a].dims().pages();
                    if (r + 1 > nr || c + 1 > nc || p + 1 > np) {
                        keel::usize newR = keel::max(nr, r + 1);
                        keel::usize newC = keel::max(nc, c + 1);
                        keel::usize newP = keel::max(np, p + 1);
                        auto grown = cells::create3D(newR, newC, newP);
                        // Copy existing elements
                        for (keel::usize pp = 0; pp < np; ++pp)
                            for (keel::usize cc = 0; cc < nc; ++cc)
                                for (keel::usize rr = 0; rr < nr; ++rr) {
                                    keel::usize oldIdx = rr + cc * nr + pp * nr * nc;
                                    keel::usize newIdx = rr + cc * newR + pp * newR * newC;
                                    cells::atMut(grown, newIdx) = cells::at(R[I.a], oldIdx);
                                }
                        R[I.a] = keel::move(grown);
                    }
                    keel::usize idx = R[I.a].dims().sub2ind(r, c, p);
                    if (!lvalDetaches_.empty()
                        && lvalDetaches_.back().kind == LvalDetach::Kind::Cell
                        && lvalDetaches_.back().containerRegAbs == frame.regBase + I.a
                        && lvalDetaches_.back().valRegAbs == frame.regBase + I.e
                        && lvalDetaches_.back().cellLinearIdx == idx) {
                        lvalDetaches_.pop_back();
                        cells::atMut(R[I.a], idx) = keel::move(R[I.e]);
                    } else {
                        cells::atMut(R[I.a], idx) = R[I.e];
                    }
                } else {
                    // General ND (≥4): auto-grow on out-of-range subscripts
                    // (rank ↑ for new trailing axes, axis-size ↑ otherwise),
                    // then column-major linear-index assign.
                    keel::Array<keel::usize> coords(ndims);
                    for (keel::u16 i = 0; i < ndims; ++i)
                        coords[i] = checkedScalarIndex(R[base + i].toScalar());
                    const keel::i32 curNd = R[I.a].dims().ndim();
                    const keel::i32 newNd = keel::max(keel::as<keel::i32>(ndims), curNd);
                    keel::Array<keel::usize> need(newNd, keel::as<keel::usize>(1));
                    for (keel::i32 i = 0; i < newNd; ++i)
                        need[i] = (i < curNd) ? R[I.a].dims().dim(i) : 1;
                    bool grow = (keel::as<keel::i32>(ndims) > curNd);
                    for (keel::u16 i = 0; i < ndims; ++i) {
                        if (coords[i] + 1 > need[i]) {
                            need[i] = coords[i] + 1;
                            grow = true;
                        }
                    }
                    if (grow)
                        resizeND(R[I.a], need.data(), newNd, host_.allocator());
                    const auto &d = R[I.a].dims();
                    keel::usize idx = 0, stride = 1;
                    for (keel::u16 i = 0; i < ndims; ++i) {
                        idx += coords[i] * stride;
                        stride *= d.dim(i);
                    }
                    if (!lvalDetaches_.empty()
                        && lvalDetaches_.back().kind == LvalDetach::Kind::Cell
                        && lvalDetaches_.back().containerRegAbs == frame.regBase + I.a
                        && lvalDetaches_.back().valRegAbs == frame.regBase + I.e
                        && lvalDetaches_.back().cellLinearIdx == idx) {
                        lvalDetaches_.pop_back();
                        cells::atMut(R[I.a], idx) = keel::move(R[I.e]);
                    } else {
                        cells::atMut(R[I.a], idx) = R[I.e];
                    }
                }
                break;
            }

            // ── Inline scalar builtins ───────────────────────────
    default:
        break;
    }
    return false;
}

} // namespace numkit
