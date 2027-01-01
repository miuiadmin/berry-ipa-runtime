// 洁净室 Swift Concurrency 运行时补充、Swift Dispatch / os Overlay 与
// Swift 标准库 Collection / Sequence 协议描述符/目击表解析（ARM64 ABI）。
//
// 本文件仅提供此前 swift_runtime*.cc / swift_stdlib_ext.cc / dispatch.cc 未导出的
// 符号；所有对象均为进程内稳定静态存储，不依赖 ObjC/GCD 具体实现，也不抛出异常。
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

namespace {

// ============================================================================
// 稳定静态 64 字节描述符 / 目击表 / 元数据表
// ============================================================================

constexpr size_t kStaticTableWords = 8u;

struct alignas(16) SwiftStaticTable64 {
    uint64_t words[kStaticTableWords];
};

static_assert(sizeof(SwiftStaticTable64) == 64u,
              "SwiftStaticTable64 must be exactly 64 bytes");

constexpr uint64_t kSwiftTableMagic = 0x4249525357494654ull; // "BIRSWIFT"

constexpr SwiftStaticTable64 make_swift_table(uint64_t category, uint64_t kind) {
    SwiftStaticTable64 table{};
    table.words[0] = kSwiftTableMagic;
    table.words[1] = category;
    table.words[2] = kind;
    return table;
}

// ============================================================================
// 第一部分：Swift Concurrency 运行时补充（MainActor / MainExecutor）
// ============================================================================

struct alignas(16) SwiftMainExecutorToken {
    uint64_t kind;
    uint64_t identity;
};

SwiftMainExecutorToken g_main_executor_token = {0x4D41494E45584543ull, 1u};

bool rt_swift_task_isCurrentExecutor(const void* executor) {
    return executor != nullptr && executor == static_cast<const void*>(&g_main_executor_token);
}

void rt_swift_task_enqueueMainExecutor(void*, void*) {
    // 洁净室单线程运行时不执行主队列任务；空指针与任意任务句柄均安全忽略。
}

void rt_swift_task_reportUnexpectedExecutor() {
    // 仅诊断用途，保持静默以避免在无 os_log 环境下产生副作用。
}

void rt_swift_task_enqueue(void*, void*) {
    // 通用任务入队入口：当前运行时无并行执行器，安全丢弃。
}

void rt_swift_task_asyncMainDrainQueue() {
    // 无待排空主队列；保持安全空操作。
}

void* rt_swift_task_getMainExecutor() {
    return &g_main_executor_token;
}

// ============================================================================
// 第二部分：Swift Dispatch Overlay
// ============================================================================

struct alignas(16) SwiftDispatchQueueObject {
    uint64_t words[16];
};

SwiftDispatchQueueObject g_dispatch_main_queue = {
    {0x4449535041544348ull, 1u, 0u, 0u, 0u, 0u, 0u, 0u,
     0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};
SwiftDispatchQueueObject g_dispatch_global_queue = {
    {0x4449535041544348ull, 2u, 0u, 0u, 0u, 0u, 0u, 0u,
     0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};

// 结构类别：N 为 nominal type descriptor，M* 为元数据，WV/WP 为目击表。
SwiftStaticTable64 g_dispatch_nominal_descriptor =
    make_swift_table(0x4453505443ull, 0u); // "DSPTC" + kind 0
SwiftStaticTable64 g_dispatch_metadata_table =
    make_swift_table(0x4453505443ull, 1u);
SwiftStaticTable64 g_dispatch_value_witness_table =
    make_swift_table(0x4453505443ull, 2u);
SwiftStaticTable64 g_dispatch_protocol_witness_table =
    make_swift_table(0x4453505443ull, 3u);
SwiftStaticTable64 g_dispatch_class_metadata_table =
    make_swift_table(0x4453505443ull, 4u);
SwiftStaticTable64 g_dispatch_protocol_descriptor_table =
    make_swift_table(0x4453505443ull, 5u);

void* rt_dispatch_queue_main_getter() {
    return &g_dispatch_main_queue;
}

void* rt_dispatch_queue_global_getter() {
    return &g_dispatch_global_queue;
}

void rt_dispatch_queue_async_op(void*, void*, void*, void*, void*, void*) {
    // Swift Dispatch overlay 异步派发：安全空操作。
}

void rt_dispatch_queue_async_after_op(void*, void*, void*, void*, void*, void*) {
    // asyncAfter 定时派发：安全空操作。
}

void rt_dispatch_queue_sync_op(void*, void*, void*, void*, void*, void*) {
    // sync 派发：安全空操作，不重入未知闭包上下文。
}

void* rt_dispatch_generic_noop(void*, void*, void*, void*, void*, void*) {
    // 未具体建模的 Dispatch overlay 方法统一返回稳定空结果（x0 = 0）。
    return nullptr;
}

uint64_t rt_dispatch_time_now() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    const uint64_t sec = static_cast<uint64_t>(ts.tv_sec);
    const uint64_t nsec = static_cast<uint64_t>(ts.tv_nsec);
    return sec * 1000000000ull + nsec;
}

double rt_dispatch_time_interval() {
    return 0.0;
}

void* rt_dispatch_metadata_accessor() {
    return &g_dispatch_metadata_table;
}

enum class SwiftStructuralSuffix {
    None,
    NominalDescriptor,   // N
    MetadataAccessor,    // Ma
    FullMetadata,        // Mf
    MetadataMm,          // Mm
    NominalMetadata,     // Mn
    ClassMetadata,       // Mc
    ValueWitnessTable,   // WV
    ProtocolWitnessTable,// WP
    ProtocolDescriptor,  // Mp
};

bool ends_with(const char* s, const char* suffix) {
    if (!s || !suffix) return false;
    const size_t slen = strlen(s);
    const size_t xlen = strlen(suffix);
    if (xlen > slen) return false;
    return memcmp(s + slen - xlen, suffix, xlen) == 0;
}

SwiftStructuralSuffix classify_structural_suffix(const char* s) {
    if (!s) return SwiftStructuralSuffix::None;
    if (ends_with(s, "Mp")) return SwiftStructuralSuffix::ProtocolDescriptor;
    if (ends_with(s, "Ma")) return SwiftStructuralSuffix::MetadataAccessor;
    if (ends_with(s, "Mf")) return SwiftStructuralSuffix::FullMetadata;
    if (ends_with(s, "Mm")) return SwiftStructuralSuffix::MetadataMm;
    if (ends_with(s, "Mn")) return SwiftStructuralSuffix::NominalMetadata;
    if (ends_with(s, "Mc")) return SwiftStructuralSuffix::ClassMetadata;
    if (ends_with(s, "WP")) return SwiftStructuralSuffix::ProtocolWitnessTable;
    if (ends_with(s, "WV")) return SwiftStructuralSuffix::ValueWitnessTable;
    if (ends_with(s, "N")) return SwiftStructuralSuffix::NominalDescriptor;
    return SwiftStructuralSuffix::None;
}

void* resolve_dispatch_structural_symbol(SwiftStructuralSuffix suffix) {
    switch (suffix) {
        case SwiftStructuralSuffix::NominalDescriptor:
            return &g_dispatch_nominal_descriptor;
        case SwiftStructuralSuffix::MetadataAccessor:
            return reinterpret_cast<void*>(&rt_dispatch_metadata_accessor);
        case SwiftStructuralSuffix::FullMetadata:
        case SwiftStructuralSuffix::MetadataMm:
        case SwiftStructuralSuffix::NominalMetadata:
            return &g_dispatch_metadata_table;
        case SwiftStructuralSuffix::ClassMetadata:
            return &g_dispatch_class_metadata_table;
        case SwiftStructuralSuffix::ValueWitnessTable:
            return &g_dispatch_value_witness_table;
        case SwiftStructuralSuffix::ProtocolWitnessTable:
            return &g_dispatch_protocol_witness_table;
        case SwiftStructuralSuffix::ProtocolDescriptor:
            return &g_dispatch_protocol_descriptor_table;
        case SwiftStructuralSuffix::None:
            break;
    }
    return nullptr;
}

void* resolve_dispatch_overlay(const char* s) {
    const SwiftStructuralSuffix structural = classify_structural_suffix(s);
    if (structural != SwiftStructuralSuffix::None) {
        return resolve_dispatch_structural_symbol(structural);
    }

    // 具体 DispatchQueue 入口（方法名在 Swift 后缀编码中保持可读 ASCII）。
    if (strstr(s, "Queue") != nullptr) {
        if (strstr(s, "main") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_queue_main_getter);
        }
        if (strstr(s, "global") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_queue_global_getter);
        }
        if (strstr(s, "asyncAfter") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_queue_async_after_op);
        }
        if (strstr(s, "async") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_queue_async_op);
        }
        if (strstr(s, "sync") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_queue_sync_op);
        }
    }

    // DispatchTime.now() / TimeInterval（含 DispatchTimeInterval 的词替换编码）。
    if (strstr(s, "Time") != nullptr && strstr(s, "now") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_time_now);
    }
    if (strstr(s, "TimeInterval") != nullptr || strstr(s, "Interval") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_time_interval);
    }

    // 其余 Dispatch overlay 方法/访问器统一回落到可安全调用的空实现。
    return reinterpret_cast<void*>(&rt_dispatch_generic_noop);
}

// ============================================================================
// 第三部分：Swift `os` Overlay（Logger / OSLogStore）
// ============================================================================

SwiftStaticTable64 g_os_logger_storage =
    make_swift_table(0x4F534C4F47ull, 0u); // "OSLOG"
SwiftStaticTable64 g_os_log_store_object =
    make_swift_table(0x4F534C4F47ull, 1u);
SwiftStaticTable64 g_os_descriptor_table =
    make_swift_table(0x4F534C4F47ull, 2u);
SwiftStaticTable64 g_os_metadata_table =
    make_swift_table(0x4F534C4F47ull, 3u);
SwiftStaticTable64 g_os_value_witness_table =
    make_swift_table(0x4F534C4F47ull, 4u);
SwiftStaticTable64 g_os_protocol_witness_table =
    make_swift_table(0x4F534C4F47ull, 5u);

void* rt_os_logger_init(void*, void*, void*, void*) {
    // Logger(subsystem:category:) 初始化：返回稳定日志器存储。
    return &g_os_logger_storage;
}

void rt_os_logger_log(void*, void*, void*, void*, void*, void*, void*, void*) {
    // Logger.log / os_log 调用：洁净室下安全空操作（不解析未知 Swift 字符串布局）。
}

void* rt_os_log_store_init(void*, void*, void*, void*) {
    return &g_os_log_store_object;
}

void* rt_os_log_store_provider() {
    return &g_os_log_store_object;
}

void* rt_os_metadata_accessor() {
    return &g_os_metadata_table;
}

void* rt_os_generic_noop(void*, void*, void*, void*, void*, void*) {
    return nullptr;
}

void* resolve_os_structural_symbol(SwiftStructuralSuffix suffix) {
    switch (suffix) {
        case SwiftStructuralSuffix::NominalDescriptor:
            return &g_os_descriptor_table;
        case SwiftStructuralSuffix::MetadataAccessor:
            return reinterpret_cast<void*>(&rt_os_metadata_accessor);
        case SwiftStructuralSuffix::FullMetadata:
        case SwiftStructuralSuffix::MetadataMm:
        case SwiftStructuralSuffix::NominalMetadata:
        case SwiftStructuralSuffix::ClassMetadata:
            return &g_os_metadata_table;
        case SwiftStructuralSuffix::ValueWitnessTable:
            return &g_os_value_witness_table;
        case SwiftStructuralSuffix::ProtocolWitnessTable:
        case SwiftStructuralSuffix::ProtocolDescriptor:
            return &g_os_protocol_witness_table;
        case SwiftStructuralSuffix::None:
            break;
    }
    return nullptr;
}

void* resolve_os_overlay(const char* s) {
    const SwiftStructuralSuffix structural = classify_structural_suffix(s);
    if (structural != SwiftStructuralSuffix::None) {
        return resolve_os_structural_symbol(structural);
    }

    const bool has_store = strstr(s, "Store") != nullptr || strstr(s, "store") != nullptr;
    const bool has_logger = strstr(s, "Logger") != nullptr || strstr(s, "logger") != nullptr;
    const bool is_init = strstr(s, "cfC") != nullptr || strstr(s, "cf") != nullptr ||
                         strstr(s, "init") != nullptr;

    if (has_store) {
        if (is_init) {
            return reinterpret_cast<void*>(&rt_os_log_store_init);
        }
        if (ends_with(s, "F") || ends_with(s, "FZ") || ends_with(s, "Z") ||
            ends_with(s, "gZ") || ends_with(s, "vgZ")) {
            return reinterpret_cast<void*>(&rt_os_log_store_provider);
        }
        return &g_os_log_store_object;
    }

    if (has_logger) {
        if (is_init) {
            return reinterpret_cast<void*>(&rt_os_logger_init);
        }
        return reinterpret_cast<void*>(&rt_os_logger_log);
    }

    if (strstr(s, "log") != nullptr || strstr(s, "Log") != nullptr) {
        return reinterpret_cast<void*>(&rt_os_logger_log);
    }
    return reinterpret_cast<void*>(&rt_os_generic_noop);
}

// ============================================================================
// 第四部分：Swift stdlib Collection / Sequence 协议描述符与目击表
// ============================================================================

constexpr size_t kCollectionPrefixCount = 5u;
constexpr size_t kCollectionTableKinds = 5u; // Mp, Mc, WP, WV, base

enum CollectionTableKind : size_t {
    kCollectionMp = 0u,
    kCollectionMc = 1u,
    kCollectionWP = 2u,
    kCollectionWV = 3u,
    kCollectionBaseDescriptor = 4u,
};

struct CollectionTableBank {
    SwiftStaticTable64 tables[kCollectionPrefixCount][kCollectionTableKinds];
};

constexpr CollectionTableBank make_collection_table_bank() {
    CollectionTableBank bank{};
    for (size_t prefix = 0u; prefix < kCollectionPrefixCount; ++prefix) {
        for (size_t kind = 0u; kind < kCollectionTableKinds; ++kind) {
            SwiftStaticTable64 table{};
            table.words[0] = kSwiftTableMagic;
            table.words[1] = 0x434F4C4C454354ull; // "COLLECT"
            table.words[2] = static_cast<uint64_t>(prefix);
            table.words[3] = static_cast<uint64_t>(kind);
            bank.tables[prefix][kind] = table;
        }
    }
    return bank;
}

constinit CollectionTableBank g_collection_table_bank = make_collection_table_bank();

int collection_prefix_index(const char* s) {
    if (strncmp(s, "$sST", 4u) == 0) return 0;
    if (strncmp(s, "$sSl", 4u) == 0) return 1;
    if (strncmp(s, "$sSk", 4u) == 0) return 2;
    if (strncmp(s, "$sSm", 4u) == 0) return 3;
    if (strncmp(s, "$sSR", 4u) == 0) return 4;
    return -1;
}

void* resolve_collection_protocol_symbol(const char* s) {
    const int prefix = collection_prefix_index(s);
    if (prefix < 0) return nullptr;

    size_t kind = kCollectionBaseDescriptor;
    if (ends_with(s, "Mp")) {
        kind = kCollectionMp;
    } else if (ends_with(s, "Mc")) {
        kind = kCollectionMc;
    } else if (ends_with(s, "WP")) {
        kind = kCollectionWP;
    } else if (ends_with(s, "WV")) {
        kind = kCollectionWV;
    }
    return &g_collection_table_bank.tables[static_cast<size_t>(prefix)][kind];
}

} // namespace

// ============================================================================
// 统一符号解析入口：可选剥离单个前导 '_'（Mach-O 符号前缀）
// ============================================================================

extern "C" void* bir_resolve_swift_concurrency_dispatch_symbol(const char* sym) {
    if (!sym || sym[0] == '\0') return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    if (s[0] == '\0') return nullptr;

    // 1. Swift Concurrency 运行时补充
    if (strcmp(s, "swift_task_enqueueMainExecutor") == 0) {
        return reinterpret_cast<void*>(&rt_swift_task_enqueueMainExecutor);
    }
    if (strcmp(s, "swift_task_isCurrentExecutor") == 0) {
        return reinterpret_cast<void*>(&rt_swift_task_isCurrentExecutor);
    }
    if (strcmp(s, "swift_task_reportUnexpectedExecutor") == 0) {
        return reinterpret_cast<void*>(&rt_swift_task_reportUnexpectedExecutor);
    }
    if (strcmp(s, "swift_task_enqueue") == 0) {
        return reinterpret_cast<void*>(&rt_swift_task_enqueue);
    }
    if (strcmp(s, "swift_task_asyncMainDrainQueue") == 0) {
        return reinterpret_cast<void*>(&rt_swift_task_asyncMainDrainQueue);
    }
    if (strcmp(s, "swift_task_getMainExecutor") == 0) {
        return reinterpret_cast<void*>(&rt_swift_task_getMainExecutor);
    }

    // 2. Swift Dispatch overlay（$s8Dispatch...）
    if (strncmp(s, "$s8Dispatch", 11u) == 0) {
        return resolve_dispatch_overlay(s);
    }

    // 3. Swift `os` overlay（$s2os...）
    if (strncmp(s, "$s2os", 5u) == 0) {
        return resolve_os_overlay(s);
    }

    // 4. Swift stdlib Collection / Sequence 协议描述符与关联目击表
    if (collection_prefix_index(s) >= 0) {
        return resolve_collection_protocol_symbol(s);
    }

    return nullptr;
}
