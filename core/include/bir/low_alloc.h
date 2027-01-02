// Swift 运行时低地址分配器：Android 堆指针可能带高位标签（如 0xb4...，bit63=1），
// 而 iOS 编译的 guest Swift 代码用 bit63 判定"相对指针/标签指针"。这里用 mmap 在
// bit63=0 的地址区提供 Swift 对象/元数据/存储分配，避免被误判；释放为安全 no-op。
#pragma once
#include <stddef.h>

namespace bir {
void* low_alloc(size_t size, size_t align = 16);
void  low_free(void* ptr);
size_t low_alloc_size(const void* ptr);
bool low_contains(const void* ptr);
} // namespace bir
