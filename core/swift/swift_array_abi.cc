#include "bir/swift_array_abi.h"
#include "bir/low_alloc.h"

#include <atomic>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace bir {
namespace {

struct alignas(8) ArrayPrefix {
    uint64_t magic;
    const void* element_type;
    uint64_t element_stride;
    uint64_t reserved;
};
static_assert(sizeof(ArrayPrefix) == 32u, "ArrayPrefix must be 32 bytes");

struct ArrayHeader {
    const void* metadata;
    std::atomic<int64_t> refcount;
    uint64_t count;
    uint64_t capacity;
};
static_assert(sizeof(ArrayHeader) == 32u, "ArrayHeader must be 32 bytes");
static_assert(offsetof(ArrayHeader, metadata) == 0x00u, "metadata offset");
static_assert(offsetof(ArrayHeader, refcount) == 0x08u, "refcount offset");
static_assert(offsetof(ArrayHeader, count) == 0x10u, "count offset");
static_assert(offsetof(ArrayHeader, capacity) == 0x18u, "capacity offset");

constexpr size_t kElementsOffset = 0x20u;

} // namespace

void* swift_array_storage_create(uint64_t count,
                                 uint64_t capacity,
                                 const void* element_type,
                                 size_t element_stride,
                                 size_t element_align,
                                 const void* storage_metadata) {
    if (element_stride == 0u) element_stride = 8u;
    if (capacity < count) capacity = count;
    if (element_align < 16u) element_align = 16u;
    if ((element_align & (element_align - 1u)) != 0u || element_align > 64u) element_align = 16u;
    const size_t slots = (capacity == 0u) ? 1u : static_cast<size_t>(capacity);
    if (slots > (1u << 26) || element_stride > (1u << 20)) return nullptr;
    const size_t payload = slots * element_stride;
    const size_t total = sizeof(ArrayPrefix) + sizeof(ArrayHeader) + payload;
    if (total < payload) return nullptr;
    void* base = low_alloc(total, element_align);
    if (!base) return nullptr;
    memset(base, 0, total);
    auto* prefix = static_cast<ArrayPrefix*>(base);
    prefix->magic = kSwiftArrayPrefixMagic;
    prefix->element_type = element_type;
    prefix->element_stride = element_stride;
    prefix->reserved = 0u;
    auto* hdr = reinterpret_cast<ArrayHeader*>(static_cast<uint8_t*>(base) + sizeof(ArrayPrefix));
    hdr->metadata = storage_metadata;
    hdr->refcount.store(1, std::memory_order_relaxed);
    hdr->count = count;
    hdr->capacity = capacity;
    return hdr;
}

bool swift_array_storage_lookup(const void* storage,
                                const void** element_type,
                                size_t* element_stride,
                                uint64_t* count,
                                uint64_t* capacity) {
    if (!storage) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(storage);
    if ((a & 0x7u) != 0u) return false;
    const auto* prefix = reinterpret_cast<const ArrayPrefix*>(
        static_cast<const uint8_t*>(storage) - sizeof(ArrayPrefix));
    const void* prefix_addr = prefix;
    if (!low_contains(prefix_addr)) return false;
    if (prefix->magic != kSwiftArrayPrefixMagic) return false;
    const auto* hdr = reinterpret_cast<const ArrayHeader*>(storage);
    if (element_type) *element_type = prefix->element_type;
    if (element_stride) *element_stride = static_cast<size_t>(prefix->element_stride);
    if (count) *count = hdr->count;
    if (capacity) *capacity = hdr->capacity;
    return true;
}

void swift_array_storage_set_count(void* storage, uint64_t count) {
    if (!storage) return;
    reinterpret_cast<ArrayHeader*>(storage)->count = count;
}

void swift_array_storage_set_capacity(void* storage, uint64_t capacity) {
    if (!storage) return;
    reinterpret_cast<ArrayHeader*>(storage)->capacity = capacity;
}

void* swift_array_elements_mut(void* storage) {
    if (!storage) return nullptr;
    return static_cast<uint8_t*>(storage) + kElementsOffset;
}

const void* swift_array_elements(const void* storage) {
    if (!storage) return nullptr;
    return static_cast<const uint8_t*>(storage) + kElementsOffset;
}

} // namespace bir
