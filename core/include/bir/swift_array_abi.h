// Swift 5/6 真实 Array 存储 ABI 适配层。
// Guest Swift 内联访问布局：+0x00 metadata、+0x08 refcount、+0x10 count、
// +0x18 capacity、+0x20 元素开始。运行时私有元数据放在对象前 32 字节前缀中。
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace bir {
constexpr uint64_t kSwiftArrayPrefixMagic = 0x4249524152524150ull; // "BIRRARP"

void* swift_array_storage_create(uint64_t count,
                                 uint64_t capacity,
                                 const void* element_type,
                                 size_t element_stride,
                                 size_t element_align,
                                 const void* storage_metadata);
bool swift_array_storage_lookup(const void* storage,
                                const void** element_type,
                                size_t* element_stride,
                                uint64_t* count,
                                uint64_t* capacity);
void swift_array_storage_set_count(void* storage, uint64_t count);
void swift_array_storage_set_capacity(void* storage, uint64_t capacity);
void* swift_array_elements_mut(void* storage);
const void* swift_array_elements(const void* storage);
} // namespace bir
