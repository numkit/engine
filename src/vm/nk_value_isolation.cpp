// src/vm/nk_value_isolation.cpp
// Isolated HeapObject/DataBuffer inspection helpers for .nk task/ffi thread & C-ABI boundaries.
#include "common/nk_payloads.hpp"

#include <numkit/value/vm_fast.hpp>

namespace numkit {

bool nkDenseNeedsSendDetach(const Value &v) noexcept
{
    if (!VmValueAccess::isHeap(v)) return false;
    const HeapObject *h = VmValueAccess::heapPtr(v);
    if (!h || !h->isDense() || !h->dense().buffer) return false;
    const DataBuffer *buf = h->dense().buffer;
    return !buf->owns() || buf->isSlice() || buf->isBorrowPinned()
        || (buf->allocator() != nullptr && buf->allocator() != keel::default_allocator());
}

bool nkIsHeapDense(const Value &v) noexcept
{
    if (!VmValueAccess::isHeap(v)) return false;
    const HeapObject *h = VmValueAccess::heapPtr(v);
    return h != nullptr && h->isDense() && h->dense().buffer != nullptr;
}

bool nkDenseNeedsFfiCopy(const Value &v) noexcept
{
    if (!VmValueAccess::isHeap(v)) return true;
    const HeapObject *h = VmValueAccess::heapPtr(v);
    if (!h || !h->isDense() || !h->dense().buffer) return true;
    const DataBuffer *buf = h->dense().buffer;
    return !buf->owns() || buf->isSlice();
}

void nkDetachDenseValue(Value &v)
{
    VmValueAccess::detach(v);
}

} // namespace numkit
