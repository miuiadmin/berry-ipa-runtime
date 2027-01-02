// 洁净室 Swift Concurrency 运行时补充、Swift Dispatch / os Overlay 与
// Swift 标准库 Collection / Sequence 协议描述符/目击表解析（ARM64 ABI）。
//
// 本文件仅提供此前 swift_runtime*.cc / swift_stdlib_ext.cc / dispatch.cc 未导出的
// 符号；所有对象均为进程内稳定静态存储，不依赖 ObjC/GCD 具体实现，也不抛出异常。
#include "bir/diag.h"
#include "bir/asm_sym.h"
#include "bir/low_alloc.h"
#include "bir/swift_array_abi.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <pthread.h>
#include <unordered_map>
#include <vector>
#include <algorithm>
namespace bir { void* objc_rt_retain(void*); void objc_rt_release(void*); }
namespace bir { struct ObjcClass; void* objc_get_class(const char* name); void* objc_alloc_object(ObjcClass* cls); }
namespace bir { void invoke_block_void(void* blk); }
namespace bir { void bir_schedule_block_after(double delay_sec, void* block); }
namespace bir { void* bir_schedule_timer_block(double first_delay_sec, double interval_sec, void* block); }
namespace bir { void bir_cancel_timer_block(void* handle); }
extern "C" void* bir_resolve_symbol(const char* darwin_sym);
extern "C" void bir_diag_install_thread_altstack(void);
extern "C" int bir_is_block_ptr(void* blk);
extern "C" void bir_block_invoke_with_arg(void* blk, void* arg);
extern "C" void bir_dispatch_group_enter_pub(void* g);
extern "C" void bir_dispatch_group_leave_pub(void* g);
extern "C" void bir_dispatch_group_wait_pub(void* g);
extern "C" void bir_dispatch_sem_wait_pub(void* s);
extern "C" void bir_dispatch_sem_signal_pub(void* s);
extern "C" const char* bir_debug_class_name_for_isa(const void* isa);
extern "C" int bir_trace_active();
extern "C" uint32_t bir_access_ring_n();
extern "C" void bir_access_ring_get(uint32_t back, uintptr_t* addr, uintptr_t* lr, uintptr_t* x1);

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
static inline void dtrace(const char* what, const void* a) {
    if (bir_trace_active()) bir_diag_log(BIR_DIAG_INFO, "dtrace", "%s a=%p ra=%p", what, a, __builtin_return_address(0));
}

struct alignas(16) SwiftDispatchQueueObject {
    uint64_t words[16];
};

SwiftDispatchQueueObject g_dispatch_main_queue = {
    {0x4449535041544348ull, 1000000u, 0u, 0u, 0u, 0u, 0u, 0u,
     0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};
SwiftDispatchQueueObject g_dispatch_global_queue = {
    {0x4449535041544348ull, 1000000u, 0u, 0u, 0u, 0u, 0u, 0u,
     0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u}};

static thread_local uintptr_t g_current_dispatch_queue = 0;

struct SwiftDispatchSyncState {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
};
struct SwiftDispatchTask {
    void* block = nullptr;
    void* group = nullptr;
    std::shared_ptr<SwiftDispatchSyncState> sync;
};
struct SwiftQueuedTask {
    void* queue = nullptr;
    SwiftDispatchTask task;
};
static std::mutex g_task_queue_mu;
static std::deque<SwiftQueuedTask> g_task_queue;

struct SwiftQueueState {
    void* queue_ptr = nullptr;
};
static std::mutex g_queue_registry_mu;
static std::unordered_map<void*, SwiftQueueState*> g_queue_states;

SwiftStaticTable64 g_dispatch_nominal_descriptor =
    make_swift_table(0x4453505443ull, 0u);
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
    dtrace("main_getter", nullptr);
    return &g_dispatch_main_queue;
}
void* rt_dispatch_queue_global_getter() {
    dtrace("global_getter", nullptr);
    return &g_dispatch_global_queue;
}
static uintptr_t dispatch_main_queue_token() {
    return reinterpret_cast<uintptr_t>(&g_dispatch_main_queue);
}
static void decode_queue_label(uintptr_t w0, uintptr_t w1, char* out, size_t out_cap) {
    out[0] = '\0';
    if (!out_cap) return;
    if ((w1 & (3ull << 61)) == (3ull << 61)) {
        const size_t n = (w1 >> 56) & 0x0fu;
        char tmp[16]{};
        memcpy(tmp, &w0, 8u);
        memcpy(tmp + 8, &w1, 7u);
        const size_t c = n < out_cap - 1 ? n : out_cap - 1;
        memcpy(out, tmp, c);
        out[c] = '\0';
        return;
    }
    if ((w1 & (1ull << 63)) && !(w1 & (1ull << 61))) {
        const size_t n = (size_t)(w0 & 0xffffffffffffull);
        const uintptr_t ptr = w1 & ~(1ull << 63);
        if (ptr && n > 0 && n < 128) {
            const char* text = reinterpret_cast<const char*>(ptr + 32u);
            const size_t c = n < out_cap - 1 ? n : out_cap - 1;
            memcpy(out, text, c);
            out[c] = '\0';
        }
    }
}

static void* dispatch_block_copy_early(void* blk);
static void dispatch_block_release_early(void* blk);

static void* dispatch_lookup_queue(void* q) {
    if (!q) return &g_dispatch_main_queue;
    if (q == &g_dispatch_main_queue || q == &g_dispatch_global_queue) return q;
    std::lock_guard<std::mutex> lk(g_queue_registry_mu);
    if (g_queue_states.find(q) != g_queue_states.end()) return q;
    return nullptr;
}

static SwiftQueueState* dispatch_queue_state_for(void* q) {
    if (!q) q = &g_dispatch_main_queue;
    std::lock_guard<std::mutex> lk(g_queue_registry_mu);
    auto it = g_queue_states.find(q);
    if (it != g_queue_states.end()) return it->second;
    auto* st = new SwiftQueueState();
    st->queue_ptr = q;
    g_queue_states[q] = st;
    return st;
}

static void dispatch_finish_task(const SwiftDispatchTask& task) {
    if (task.block) dispatch_block_release_early(task.block);
    if (task.group) bir_dispatch_group_leave_pub(task.group);
    if (task.sync) {
        std::lock_guard<std::mutex> slk(task.sync->mu);
        task.sync->done = true;
        task.sync->cv.notify_all();
    }
}

static void dispatch_run_task_on_queue(void* queue, const SwiftDispatchTask& task) {
    bir_diag_log(BIR_DIAG_INFO, "qtask", "run q=%p blk=%p", queue, task.block);
    const uintptr_t prev = g_current_dispatch_queue;
    g_current_dispatch_queue = reinterpret_cast<uintptr_t>(queue ? queue : &g_dispatch_main_queue);
    if (task.block) bir::invoke_block_void(task.block);
    g_current_dispatch_queue = prev;
    dispatch_finish_task(task);
}

static void dispatch_enqueue_async(void* q, void* block, void* group) {
    if (!q) q = &g_dispatch_main_queue;
    if (!block) {
        if (group) { bir_dispatch_group_enter_pub(group); bir_dispatch_group_leave_pub(group); }
        return;
    }
    void* copied = dispatch_block_copy_early(block);
    if (group) bir_dispatch_group_enter_pub(group);
    SwiftDispatchTask task{copied, group, nullptr};
    bir_diag_log(BIR_DIAG_INFO, "qtask", "enq q=%p blk=%p", q, copied);
    {
        std::lock_guard<std::mutex> lk(g_task_queue_mu);
        g_task_queue.push_back(SwiftQueuedTask{q, task});
    }
}

// 单线程协作式调度：所有 Swift DispatchQueue 异步任务进入全局 FIFO，由主 UI
// runloop_pump_once() 逐个执行。执行时 g_current_dispatch_queue 指向目标任务队列，
// 因此 Queue.isCurrent() 语义正确，且不会在初始化/订阅注册中途发生重入。
extern "C" void bir_dispatch_drain_main_queue() {
    for (int budget = 0; budget < 65536; ++budget) {
        SwiftQueuedTask qt;
        {
            std::lock_guard<std::mutex> lk(g_task_queue_mu);
            if (g_task_queue.empty()) break;
            qt = g_task_queue.front();
            g_task_queue.pop_front();
        }
        dispatch_run_task_on_queue(qt.queue, qt.task);
    }
}

extern "C" int bir_dispatch_current_is_main_or_unspecified() {
    const uintptr_t cur = g_current_dispatch_queue;
    return (cur == 0 || cur == reinterpret_cast<uintptr_t>(&g_dispatch_main_queue)) ? 1 : 0;
}

extern "C" int bir_is_swift_dispatch_queue(void* q) {
    if (!q) return 0;
    if (q == &g_dispatch_main_queue || q == &g_dispatch_global_queue) return 1;
    uint64_t magic = 0;
    memcpy(&magic, q, sizeof(magic));
    return magic == 0x4449535041544348ull ? 1 : 0;
}

static void dispatch_sync_block_on_queue(void* queue, void* block) {
    if (!block) return;
    bir_diag_log(BIR_DIAG_INFO, "qtask", "sync q=%p blk=%p cur=%p", queue, block,
                 reinterpret_cast<void*>(g_current_dispatch_queue));
    if (!queue) queue = &g_dispatch_main_queue;
    if (queue == &g_dispatch_main_queue ||
        g_current_dispatch_queue == reinterpret_cast<uintptr_t>(queue)) {
        bir::invoke_block_void(block);
        return;
    }
    for (;;) {
        SwiftQueuedTask found;
        bool has = false;
        {
            std::lock_guard<std::mutex> lk(g_task_queue_mu);
            for (auto it = g_task_queue.begin(); it != g_task_queue.end(); ++it) {
                if (it->queue == queue) {
                    found = *it;
                    g_task_queue.erase(it);
                    has = true;
                    break;
                }
            }
        }
        if (!has) break;
        dispatch_run_task_on_queue(found.queue, found.task);
    }
    const uintptr_t prev = g_current_dispatch_queue;
    g_current_dispatch_queue = reinterpret_cast<uintptr_t>(queue);
    bir::invoke_block_void(block);
    g_current_dispatch_queue = prev;
}

extern "C" void bir_swift_dispatch_sync_block(void* queue, void* block) {
    dispatch_sync_block_on_queue(queue, block);
}

extern "C" void bir_swift_dispatch_async_block(void* queue, void* block) {
    dispatch_enqueue_async(queue, block, nullptr);
}

extern "C" void* rt_dispatch_queue_create(void* a0, void* a1, void*, void*, void*, void*, void*) {
    // 形参仅为占位；调用方可能传不同寄存器，实际返回值放在 x0 即可。
    auto* q = new SwiftDispatchQueueObject();
    memset(q, 0, sizeof(*q));
    q->words[0] = 0x4449535041544348ull;
    q->words[1] = 1000000u;
    char label[128]{};
    decode_queue_label(reinterpret_cast<uintptr_t>(a0), reinterpret_cast<uintptr_t>(a1), label, sizeof(label));
    bir_diag_log(BIR_DIAG_INFO, "qd", "create q=%p label=[%s] raw0=%p raw1=%p", q, label, a0, a1);
    (void)dispatch_queue_state_for(q);
    dtrace("queue_create", q);
    return q;
}

// DispatchSpecificKey<T>() 构造：SwiftSignalKit 先用 swift_allocObject 在 x0 传入对象，
// 这里原样返回对象地址作为 key 的稳定身份。
extern "C" void* rt_dispatch_specific_key_init(void* obj, void*, void*, void*, void*, void*) {
    dtrace("specific_key_init", obj);
    return obj;
}

extern "C" void rt_dispatch_queue_async_helper(void* a0, void* a1, void* a2, void* a3,
                                               void* a4) {
    void* invoke = nullptr;
    const bool is_blk = a3 && bir_is_block_ptr(a3) != 0;
    if (is_blk) memcpy(&invoke, static_cast<uint8_t*>(a3) + 16u, sizeof(invoke));
    bir_diag_log(BIR_DIAG_INFO, "qasync", "q=%p blk=%p invoke=%p group=%p", a4, a3, invoke, a0);
    (void)a1; (void)a2;
    dispatch_enqueue_async(a4, a3, a0);
}

extern "C" void rt_dispatch_queue_async_helper_stub(void* a0, void* a1, void* a2, void* a3,
                                                    void* a4) {
    rt_dispatch_queue_async_helper(a0, a1, a2, a3, a4);
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_dispatch_queue_async_op() {
    __asm__ volatile(
        "mov x4, x20\n\t"
        "b " BIR_ASM_SYM("rt_dispatch_queue_async_helper") "\n\t");
}
#else
extern "C" void rt_dispatch_queue_async_op(void* a0, void* a1, void* a2, void* a3,
                                            void* a4, void* a5) {
    (void)a5;
    rt_dispatch_queue_async_helper(a0, a1, a2, a3, a4);
}
#endif

extern "C" int bir_is_block_ptr(void* blk);
static void rt_dispatch_try_invoke_args(const char* what, void* a0, void* a1,
                                        void* a2, void* a3, void* a4, void* a5,
                                        uintptr_t self_x20) {
    bir_diag_log(BIR_DIAG_INFO, "dtrace",
                 "%s a0=%p a1=%p a2=%p a3=%p a4=%p a5=%p x20=%p",
                 what, a0, a1, a2, a3, a4, a5, reinterpret_cast<void*>(self_x20));
    void* args[6] = {a0, a1, a2, a3, a4, a5};
    for (int i = 0; i < 6; ++i) {
        if (args[i] && bir_is_block_ptr(args[i])) {
            bir_diag_log(BIR_DIAG_INFO, "dtrace", "%s invoke block arg=%d ptr=%p", what, i, args[i]);
            bir::invoke_block_void(args[i]);
            return;
        }
    }
}

extern "C" uint64_t rt_dispatch_monotonic_ns() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

static void* dispatch_find_block_in_args(void* const* args, int n) {
    for (int i = 0; i < n; ++i) {
        if (args[i] && bir_is_block_ptr(args[i])) return args[i];
    }
    return nullptr;
}

void rt_dispatch_queue_async_after_op(void* a0, void* a1, void* a2,
                                      void* a3, void* a4, void* a5) {
    uintptr_t x20 = 0;
    __asm__ volatile("mov %0, x20" : "=r"(x20));
    void* args[6] = {a0, a1, a2, a3, a4, a5};
    void* block = dispatch_find_block_in_args(args, 6);
    double delay = 0.001;
    if (a0) {
        const uint64_t deadline = *reinterpret_cast<const uint64_t*>(a0);
        const uint64_t now = rt_dispatch_monotonic_ns();
        if (deadline > now && deadline < now + 3600ull * 1000000000ull) {
            delay = static_cast<double>(deadline - now) / 1e9;
            if (delay < 0.001) delay = 0.001;
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "dtrace",
                 "asyncAfter a0=%p a1=%p a2=%p a3=%p a4=%p a5=%p x20=%p block=%p delay=%.4f",
                 a0, a1, a2, a3, a4, a5, reinterpret_cast<void*>(x20), block, delay);
    if (block) bir::bir_schedule_block_after(delay, block);
}

void rt_dispatch_queue_sync_op(void* a0, void* a1, void* a2,
                               void* a3, void* a4, void* a5) {
    uintptr_t x20 = 0;
    __asm__ volatile("mov %0, x20" : "=r"(x20));
    void* args[6] = {a0, a1, a2, a3, a4, a5};
    void* block = dispatch_find_block_in_args(args, 6);
    if (!block) {
        rt_dispatch_try_invoke_args("sync", a0, a1, a2, a3, a4, a5, x20);
        return;
    }
    void* queue = dispatch_lookup_queue(reinterpret_cast<void*>(x20));
    if (!queue) {
        for (int i = 0; i < 6; ++i) {
            if (void* q = dispatch_lookup_queue(args[i])) { queue = q; break; }
        }
    }
    if (!queue) queue = reinterpret_cast<void*>(x20);
    dispatch_sync_block_on_queue(queue, block);
}

// ---- Swift DispatchWorkItem ----
struct DispatchWorkItemState {
    void* block = nullptr;
    bool cancelled = false;
};
std::mutex g_workitem_mu;
std::unordered_map<void*, DispatchWorkItemState> g_workitems;

static void* dispatch_block_copy_early(void* blk) {
    if (!blk) return nullptr;
    auto copy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    return copy ? copy(blk) : blk;
}
static void dispatch_block_release_early(void* blk) {
    if (!blk) return;
    auto rel = reinterpret_cast<void (*)(const void*)>(bir_resolve_symbol("_Block_release"));
    if (rel) rel(blk);
}
static void* dispatch_block_copy(void* blk) { return dispatch_block_copy_early(blk); }

// DispatchWorkItem.init(qos:flags:block:)：self 在 x20，x0=qos*, x1=flags*, x2=block。
extern "C" void* rt_dispatch_workitem_init(void* a0, void* a1, void* a2, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    void* args[6] = {a0, a1, a2, nullptr, nullptr, nullptr};
    void* block = dispatch_find_block_in_args(args, 3);
    if (self) {
        std::lock_guard<std::mutex> lk(g_workitem_mu);
        auto& st = g_workitems[reinterpret_cast<void*>(self)];
        st.block = dispatch_block_copy(block);
        st.cancelled = false;
        bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                     "workitem_init self=%p block=%p raw=%p", reinterpret_cast<void*>(self), st.block, block);
    }
    return reinterpret_cast<void*>(self);
}

extern "C" void rt_dispatch_workitem_cancel(void*, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    std::lock_guard<std::mutex> lk(g_workitem_mu);
    auto it = g_workitems.find(reinterpret_cast<void*>(self));
    if (it != g_workitems.end()) it->second.cancelled = true;
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "workitem_cancel self=%p", reinterpret_cast<void*>(self));
}

extern "C" void rt_dispatch_queue_async_workitem_op(void* a0, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    void* block = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_workitem_mu);
        auto it = g_workitems.find(a0);
        if (it != g_workitems.end() && !it->second.cancelled) block = it->second.block;
    }
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "async_workitem queue=%p item=%p block=%p",
                 reinterpret_cast<void*>(self), a0, block);
    if (block) dispatch_enqueue_async(reinterpret_cast<void*>(self), block, nullptr);
}

// ---- Swift DispatchSourceTimer ----
struct DispatchSourceState {
    void* handler = nullptr;
    uint64_t deadline_ns = 0;
    uint64_t interval_ns = 0;
    bool repeating = false;
    bool scheduled = false;
    bool active = false;
    bool cancelled = false;
    bool suspended = false;
    void* timer_handle = nullptr;
};
std::mutex g_dispatch_source_mu;
std::unordered_map<void*, DispatchSourceState> g_dispatch_sources;


static uint64_t decode_dispatch_interval_ns(const void* ptr) {
    if (!ptr) return 0;
    const auto* b = reinterpret_cast<const uint8_t*>(ptr);
    uint64_t value = 0;
    memcpy(&value, b, 8);
    const uint8_t kind = b[8];
    switch (kind) {
        case 0: { // seconds
            const long double v = static_cast<long double>(static_cast<int64_t>(value)) * 1e9L;
            return v > 0 ? static_cast<uint64_t>(v) : 0;
        }
        case 1: return value * 1000000ull;
        case 2: return value * 1000ull;
        case 3: return value;
        case 4: return 0; // never
        default: return 0;
    }
}

static void dispatch_source_rearm(void* self) {
    if (!self) return;
    void* old_handle = nullptr;
    void* handler = nullptr;
    double first_sec = 0.001;
    double interval_sec = 0.0;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto it = g_dispatch_sources.find(self);
        if (it == g_dispatch_sources.end()) return;
        auto& st = it->second;
        if (!st.active || st.cancelled || st.suspended || !st.scheduled || !st.handler) return;
        old_handle = st.timer_handle;
        st.timer_handle = nullptr;
        handler = st.handler;
        const uint64_t now = rt_dispatch_monotonic_ns();
        if (st.deadline_ns > now) {
            first_sec = static_cast<double>(st.deadline_ns - now) / 1e9;
            if (first_sec < 0.001) first_sec = 0.001;
        } else {
            first_sec = st.repeating && st.interval_ns > 0
                            ? static_cast<double>(st.interval_ns) / 1e9
                            : 0.001;
        }
        if (st.repeating && st.interval_ns > 0) {
            interval_sec = static_cast<double>(st.interval_ns) / 1e9;
            if (interval_sec < 0.001) interval_sec = 0.001;
        }
        if (st.deadline_ns == 0) {
            first_sec = interval_sec > 0.0 ? interval_sec : 0.001;
        }
    }
    if (old_handle) bir::bir_cancel_timer_block(old_handle);
    if (handler) {
        void* h = bir::bir_schedule_timer_block(first_sec, interval_sec, handler);
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto it = g_dispatch_sources.find(self);
        if (it != g_dispatch_sources.end() && it->second.active && !it->second.cancelled) {
            it->second.timer_handle = h;
        } else if (h) {
            bir::bir_cancel_timer_block(h);
        }
        bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                     "timer_rearm self=%p first=%.4f interval=%.4f handle=%p",
                     self, first_sec, interval_sec, h);
    }
}

// static OS_dispatch_source.makeTimerSource(flags:queue:) -> source*
extern "C" void* rt_dispatch_timer_make(void* flags, void* queue, void*, void*, void*, void*) {
    bir::ObjcClass* ns_obj = static_cast<bir::ObjcClass*>(bir::objc_get_class("NSObject"));
    void* obj = ns_obj ? bir::objc_alloc_object(ns_obj) : nullptr;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        g_dispatch_sources[obj] = DispatchSourceState{};
    }
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "timer_make flags=%p queue=%p -> %p", flags, queue, obj);
    return obj;
}

// OS_dispatch_source.setEventHandler(qos:flags:handler:)：self 在 x20，handler 在参数 block 中。
extern "C" void rt_dispatch_source_set_handler(void* a0, void* a1, void* a2,
                                               void* a3, void* a4, void* a5) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    void* args[6] = {a0, a1, a2, a3, a4, a5};
    void* handler = dispatch_find_block_in_args(args, 6);
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto it = g_dispatch_sources.find(reinterpret_cast<void*>(self));
        if (it == g_dispatch_sources.end()) return;
        it->second.handler = dispatch_block_copy(handler);
        bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                     "set_handler self=%p a0=%p a1=%p a2=%p handler=%p",
                     reinterpret_cast<void*>(self), a0, a1, a2, it->second.handler);
    }
    dispatch_source_rearm(reinterpret_cast<void*>(self));
}

// OS_dispatch_source_timer.schedule(deadline:repeating:leeway:)
extern "C" void rt_dispatch_source_schedule_interval(void* deadline_ptr, void* repeating_ptr,
                                                     void* leeway_ptr, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    const uint64_t deadline = deadline_ptr ? *reinterpret_cast<const uint64_t*>(deadline_ptr) : 0;
    const uint64_t interval = decode_dispatch_interval_ns(repeating_ptr);
    bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                 "schedule_interval self=%p dptr=%p deadline=%llu repeating_ptr=%p interval_ns=%llu leeway=%p ra=%p",
                 reinterpret_cast<void*>(self), deadline_ptr, (unsigned long long)deadline, repeating_ptr,
                 (unsigned long long)interval, leeway_ptr, __builtin_return_address(0));
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto& st = g_dispatch_sources[reinterpret_cast<void*>(self)];
        st.deadline_ns = deadline;
        st.interval_ns = interval;
        st.repeating = interval > 0;
        st.scheduled = true;
    }
    dispatch_source_rearm(reinterpret_cast<void*>(self));
}

// OS_dispatch_source_timer.schedule(deadline:repeating:leeway:)，repeating 为 Double 秒。
extern "C" void rt_dispatch_source_schedule_double(void* deadline_ptr, double repeating_sec,
                                                   void* leeway_ptr, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    const uint64_t deadline = deadline_ptr ? *reinterpret_cast<const uint64_t*>(deadline_ptr) : 0;
    const uint64_t interval = repeating_sec > 0.0
                                  ? static_cast<uint64_t>(repeating_sec * 1e9)
                                  : 0;
    bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                 "schedule_double self=%p dptr=%p deadline=%llu repeating=%.6f interval_ns=%llu leeway=%p ra=%p",
                 reinterpret_cast<void*>(self), deadline_ptr, (unsigned long long)deadline, repeating_sec,
                 (unsigned long long)interval, leeway_ptr, __builtin_return_address(0));
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto& st = g_dispatch_sources[reinterpret_cast<void*>(self)];
        st.deadline_ns = deadline;
        st.interval_ns = interval;
        st.repeating = interval > 0;
        st.scheduled = true;
    }
    dispatch_source_rearm(reinterpret_cast<void*>(self));
}

extern "C" void rt_dispatch_source_resume(void*, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto& st = g_dispatch_sources[reinterpret_cast<void*>(self)];
        st.active = true;
        st.suspended = false;
    }
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "source_resume self=%p", reinterpret_cast<void*>(self));
    dispatch_source_rearm(reinterpret_cast<void*>(self));
}
extern "C" void rt_dispatch_source_activate(void*, void*, void*, void*, void*, void*) {
    rt_dispatch_source_resume(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
}
extern "C" void rt_dispatch_source_suspend(void*, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
    auto it = g_dispatch_sources.find(reinterpret_cast<void*>(self));
    if (it != g_dispatch_sources.end()) it->second.suspended = true;
}
extern "C" void rt_dispatch_source_cancel(void*, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    if (!self) return;
    void* h = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto& st = g_dispatch_sources[reinterpret_cast<void*>(self)];
        st.cancelled = true;
        st.active = false;
        h = st.timer_handle;
        st.timer_handle = nullptr;
    }
    if (h) bir::bir_cancel_timer_block(h);
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "source_cancel self=%p", reinterpret_cast<void*>(self));
}

// ---- Swift DispatchGroup / Semaphore ----
extern "C" int64_t rt_dispatch_group_wait_timeout(void* deadline, void*, void*, void*, void*, void*) {
    (void)deadline;
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "group_wait_timeout self=%p deadline=%p",
                 reinterpret_cast<void*>(self), deadline);
    if (self) bir_dispatch_group_wait_pub(reinterpret_cast<void*>(self));
    return 0; // success (TimedResult.success)
}
extern "C" void rt_dispatch_group_wait(void*, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "group_wait self=%p", reinterpret_cast<void*>(self));
    if (self) bir_dispatch_group_wait_pub(reinterpret_cast<void*>(self));
}
extern "C" void rt_dispatch_group_notify(void* a0, void* a1, void* a2,
                                         void* a3, void* a4, void* a5) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    void* args[6] = {a0, a1, a2, a3, a4, a5};
    void* block = dispatch_find_block_in_args(args, 6);
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "group_notify self=%p a0=%p a1=%p a2=%p block=%p",
                 reinterpret_cast<void*>(self), a0, a1, a2, block);
    if (self) bir_dispatch_group_wait_pub(reinterpret_cast<void*>(self));
    if (block) bir::bir_schedule_block_after(0.001, block);
}
extern "C" int64_t rt_dispatch_sem_wait_timeout(void* deadline, void*, void*, void*, void*, void*) {
    (void)deadline;
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "sem_wait_timeout self=%p", reinterpret_cast<void*>(self));
    if (self) bir_dispatch_sem_wait_pub(reinterpret_cast<void*>(self));
    return 0;
}
extern "C" void rt_dispatch_sem_wait(void*, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    if (self) bir_dispatch_sem_wait_pub(reinterpret_cast<void*>(self));
}
extern "C" int64_t rt_dispatch_sem_signal(void*, void*, void*, void*, void*, void*) {
    uintptr_t self = 0;
    __asm__ volatile("mov %0, x20" : "=r"(self));
    if (self) bir_dispatch_sem_signal_pub(reinterpret_cast<void*>(self));
    return 0;
}

// ---- DispatchTime / DispatchTimeInterval ABI (sret in x8, self in x20) ----
extern "C" void rt_dispatch_time_now_sret_impl(uint64_t* out) {
    if (out) *out = rt_dispatch_monotonic_ns();
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_dispatch_time_now_sret() {
    __asm__ volatile("mov x0, x8\n\tb " BIR_ASM_SYM("rt_dispatch_time_now_sret_impl") "\n\t");
}
#else
extern "C" void rt_dispatch_time_now_sret(void* out) {
    uint64_t v = rt_dispatch_monotonic_ns();
    memcpy(out, &v, 8);
}
#endif

extern "C" void rt_dispatch_time_distant_future_impl(uint64_t* out) {
    if (out) *out = UINT64_MAX;
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_dispatch_time_distant_future() {
    __asm__ volatile("mov x0, x8\n\tb " BIR_ASM_SYM("rt_dispatch_time_distant_future_impl") "\n\t");
}
#else
extern "C" void rt_dispatch_time_distant_future(void* out) {
    uint64_t v = UINT64_MAX;
    memcpy(out, &v, 8);
}
#endif

extern "C" void rt_dispatch_time_plus_impl(const uint64_t* lhs, double sec, uint64_t* out) {
    if (!out) return;
    const uint64_t base = lhs ? *lhs : 0;
    const double ns = sec * 1e9;
    *out = base + (ns > 0.0 ? static_cast<uint64_t>(ns) : 0);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_dispatch_time_plus_sret() {
    __asm__ volatile("mov x1, x8\n\tb " BIR_ASM_SYM("rt_dispatch_time_plus_impl") "\n\t");
}
#else
extern "C" void rt_dispatch_time_plus_sret(void* lhs, double sec, void* out) {
    rt_dispatch_time_plus_impl(static_cast<const uint64_t*>(lhs), sec, static_cast<uint64_t*>(out));
}
#endif

extern "C" void rt_dispatch_time_init_impl(uint64_t* out, uint64_t value) {
    if (out) *out = value;
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_dispatch_time_init_sret() {
    __asm__ volatile("mov x1, x0\n\tmov x0, x8\n\tb " BIR_ASM_SYM("rt_dispatch_time_init_impl") "\n\t");
}
extern "C" __attribute__((naked)) uint64_t rt_dispatch_time_uptime_ns_impl_asm() {
    __asm__ volatile("ldr x0, [x20]\n\tret\n\t");
}
#define rt_dispatch_time_uptime_ns rt_dispatch_time_uptime_ns_impl_asm
#else
extern "C" void rt_dispatch_time_init_sret(uint64_t* out, uint64_t value) { rt_dispatch_time_init_impl(out, value); }
extern "C" uint64_t rt_dispatch_time_uptime_ns(uint64_t t) { return t; }
#endif

void* rt_dispatch_generic_noop(void*, void*, void*, void*, void*, void*) {
    dtrace("generic_noop", nullptr);
    // 未具体建模的 Dispatch overlay 方法统一返回稳定空结果（x0 = 0）。
    return nullptr;
}

[[maybe_unused]] uint64_t rt_dispatch_time_now() {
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

// 合法 Dispatch 元数据：VWT 必须位于 metadata address point 的 -8 字节处，
// guest 会读 metadata[-8] 取 VWT，再取 VWT+0x40(size) / +0x48(stride)。
struct DispatchVWT {
    void* initializeBufferWithCopyOfBuffer;
    void* destroy;
    void* initializeWithCopy;
    void* assignWithCopy;
    void* initializeWithTake;
    void* assignWithTake;
    void* getEnumTagSinglePayload;
    void* storeEnumTagSinglePayload;
    uint64_t size;
    uint64_t stride;
    uint32_t flags;
    uint32_t extraInhabitants;
    void* getEnumTag;
    void* destructiveProjectEnumData;
    void* destructiveInjectEnumTag;
    uint64_t rest[4];
};

static void* dispatch_vwt_init_copy(void* dest, void* src, const void*) {
    if (dest && src) memcpy(dest, src, 16u);
    return dest;
}
static void dispatch_vwt_destroy(void*, const void*) {}
static uint32_t dispatch_vwt_get_tag(const void*, const void*) { return 0u; }
static void dispatch_vwt_project(void*, const void*) {}
static void dispatch_vwt_inject(void*, uint32_t, const void*) {}

struct alignas(16) DispatchMetadataRecord {
    DispatchVWT vwt;        // metadata - 8 指向 vwt 起始，但 Swift 读取的是 -8 处的“指针”槽
    DispatchVWT* vwt_ptr;   // offset 0x... 注意：下面重新排列，确保 -8 位置是 vwt 指针
};

// 真正的布局：record 前 8 字节为 VWT 指针，紧随其后为 metadata 地址点。
struct alignas(16) DispatchMetadataHolder {
    DispatchVWT vwt;
    DispatchVWT* vwt_slot;   // metadata[-8]
    uintptr_t kind;          // metadata[0] (address point)
    const void* descriptor;  // metadata[8]
    const char* type_name;
};

static DispatchMetadataHolder g_dispatch_meta_workitemflags = []() {
    DispatchMetadataHolder h{};
    h.vwt.size = 8u; h.vwt.stride = 8u; h.vwt.flags = 7u; h.vwt.extraInhabitants = 0u;
    h.vwt.initializeBufferWithCopyOfBuffer = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.destroy = reinterpret_cast<void*>(&dispatch_vwt_destroy);
    h.vwt.initializeWithCopy = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.assignWithCopy = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.initializeWithTake = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.assignWithTake = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.getEnumTag = reinterpret_cast<void*>(&dispatch_vwt_get_tag);
    h.vwt.destructiveProjectEnumData = reinterpret_cast<void*>(&dispatch_vwt_project);
    h.vwt.destructiveInjectEnumTag = reinterpret_cast<void*>(&dispatch_vwt_inject);
    h.vwt_slot = &h.vwt;
    h.kind = 0x200u;
    h.type_name = "Dispatch.DispatchWorkItemFlags";
    h.descriptor = h.type_name;
    return h;
}();

static DispatchMetadataHolder g_dispatch_meta_qos = []() {
    DispatchMetadataHolder h{};
    h.vwt.size = 16u; h.vwt.stride = 16u; h.vwt.flags = 7u; h.vwt.extraInhabitants = 0u;
    h.vwt.initializeBufferWithCopyOfBuffer = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.destroy = reinterpret_cast<void*>(&dispatch_vwt_destroy);
    h.vwt.initializeWithCopy = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.assignWithCopy = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.initializeWithTake = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.assignWithTake = reinterpret_cast<void*>(&dispatch_vwt_init_copy);
    h.vwt.getEnumTag = reinterpret_cast<void*>(&dispatch_vwt_get_tag);
    h.vwt.destructiveProjectEnumData = reinterpret_cast<void*>(&dispatch_vwt_project);
    h.vwt.destructiveInjectEnumTag = reinterpret_cast<void*>(&dispatch_vwt_inject);
    h.vwt_slot = &h.vwt;
    h.kind = 0x200u;
    h.type_name = "Dispatch.DispatchQoS";
    h.descriptor = h.type_name;
    return h;
}();

extern "C" void* rt_dispatch_metadata_workitemflags() {
    dtrace("meta_workitemflags", nullptr);
    return &g_dispatch_meta_workitemflags.kind;
}
extern "C" void* rt_dispatch_metadata_qos() {
    dtrace("meta_qos", nullptr);
    return &g_dispatch_meta_qos.kind;
}

void* rt_dispatch_metadata_accessor() {
    // 兜底：严格按 pointer-sized 结构返回合法 metadata（size=8）
    return &g_dispatch_meta_workitemflags.kind;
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

// DispatchSpecific 简易全局存储：key 为 DispatchSpecificKey 对象地址。
// 由于当前运行时所有队列任务同步执行、无真实并发线程，按 key 记录最近一次
// setSpecific 的值；Queue.isCurrent 等检查可据此读取非空 token。
static std::mutex g_dispatch_specific_mu;
static std::unordered_map<uintptr_t, uintptr_t> g_dispatch_specific;
static std::unordered_map<uintptr_t, uintptr_t> g_dispatch_global_specific;
static std::unordered_map<uintptr_t, std::unordered_map<uintptr_t, uintptr_t>> g_queue_specific;

extern "C" uint64_t rt_dispatch_set_specific_helper(uintptr_t key, const void* value_buf, uintptr_t queue) {
    uintptr_t value = 0;
    if (value_buf) memcpy(&value, value_buf, sizeof(value));
    if (!queue) queue = g_current_dispatch_queue ? g_current_dispatch_queue : dispatch_main_queue_token();
    bir_diag_log(BIR_DIAG_INFO, "dspec", "set key=%p vbuf=%p val=%p queue=%p ra=%p",
                 (const void*)key, value_buf, (const void*)value, (const void*)queue,
                 __builtin_return_address(0));
    std::lock_guard<std::mutex> lk(g_dispatch_specific_mu);
    auto& slot = g_queue_specific[queue];
    if (value) {
        bir::objc_rt_retain(reinterpret_cast<void*>(value));
        slot[key] = value;
        g_dispatch_specific[key] = value;
        g_dispatch_global_specific[key] = value;
    } else {
        slot.erase(key);
    }
    return 0;
}

extern "C" uint64_t rt_dispatch_get_specific_helper(uintptr_t key, void* out_buf) {
    uintptr_t value = 0;
    const uintptr_t cur_queue = g_current_dispatch_queue ? g_current_dispatch_queue
                                                         : dispatch_main_queue_token();
    {
        std::lock_guard<std::mutex> lk(g_dispatch_specific_mu);
        auto qit = g_queue_specific.find(cur_queue);
        if (qit != g_queue_specific.end()) {
            auto kit = qit->second.find(key);
            if (kit != qit->second.end()) value = kit->second;
        }
        // 仅返回当前队列自己的 specific，避免跨队列串值误判 isCurrent。
    }
    if (bir_trace_active()) {
        bir_diag_log(BIR_DIAG_INFO, "dspec", "get key=%p out=%p curq=%p val=%p ra=%p",
                     (const void*)key, out_buf, (const void*)cur_queue,
                     (const void*)value, __builtin_return_address(0));
    }
    if (value) bir::objc_rt_retain(reinterpret_cast<void*>(value));
    if (out_buf) {
        memset(out_buf, 0, 8u);
        memcpy(out_buf, &value, sizeof(value));
    }
    return 0;
}

#if defined(__aarch64__)
extern "C" __attribute__((naked)) uint64_t rt_dispatch_get_specific_op() {
    __asm__ volatile(
        "mov x1, x8\n\t"
        "b " BIR_ASM_SYM("rt_dispatch_get_specific_helper") "\n\t");
}
extern "C" __attribute__((naked)) uint64_t rt_dispatch_set_specific_op() {
    __asm__ volatile(
        "mov x2, x20\n\t"
        "b " BIR_ASM_SYM("rt_dispatch_set_specific_helper") "\n\t");
}
#else
extern "C" uint64_t rt_dispatch_get_specific_op(uintptr_t key, void* out) {
    return rt_dispatch_get_specific_helper(key, out);
}
extern "C" uint64_t rt_dispatch_set_specific_op(uintptr_t key, const void* value, uintptr_t queue) {
    return rt_dispatch_set_specific_helper(key, value, queue);
}
#endif

// ---- C libdispatch source / timer APIs (MtProtoKit / Foundation 使用) ----
extern "C" void* bir_c_dispatch_source_create(void* type, uintptr_t handle,
                                              uintptr_t mask, void* queue) {
    auto* mem = static_cast<void*>(calloc(1u, 16u));
    if (!mem) return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        g_dispatch_sources[mem] = DispatchSourceState{};
    }
    bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                 "c_source_create type=%p handle=%llu mask=%llu queue=%p -> %p",
                 type, (unsigned long long)handle, (unsigned long long)mask, queue, mem);
    return mem;
}

extern "C" void bir_c_dispatch_source_set_timer(void* src, uint64_t start,
                                                uint64_t interval, uint64_t leeway) {
    (void)leeway;
    if (!src) return;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto& st = g_dispatch_sources[src];
        const uint64_t now = rt_dispatch_monotonic_ns();
        st.deadline_ns = (start == 0u || start == ~0ull)
                             ? (start == ~0ull ? now + 86400000000000ull : now)
                             : start;
        if (interval == ~0ull || interval == 0u) {
            st.interval_ns = 0u;
            st.repeating = false;
        } else {
            st.interval_ns = interval;
            st.repeating = true;
        }
        st.scheduled = true;
    }
    bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                 "c_source_set_timer src=%p start=%llu interval=%llu",
                 src, (unsigned long long)start, (unsigned long long)interval);
    dispatch_source_rearm(src);
}

extern "C" void bir_c_dispatch_source_set_event_handler(void* src, void* block) {
    if (!src) return;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto& st = g_dispatch_sources[src];
        st.handler = dispatch_block_copy(block);
        bir_diag_log(BIR_DIAG_INFO, "swdispatch",
                     "c_source_set_handler src=%p raw=%p copy=%p",
                     src, block, st.handler);
    }
    dispatch_source_rearm(src);
}

extern "C" void bir_c_dispatch_source_set_cancel_handler(void* src, void* block) {
    (void)src;
    (void)block;
}

extern "C" void bir_c_dispatch_source_cancel(void* src) {
    if (!src) return;
    void* h = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto it = g_dispatch_sources.find(src);
        if (it != g_dispatch_sources.end()) {
            it->second.cancelled = true;
            it->second.active = false;
            h = it->second.timer_handle;
            it->second.timer_handle = nullptr;
        }
    }
    if (h) bir::bir_cancel_timer_block(h);
    bir_diag_log(BIR_DIAG_INFO, "swdispatch", "c_source_cancel src=%p", src);
}

extern "C" uintptr_t bir_c_dispatch_source_get_data(void* src) {
    if (!src) return 0;
    std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
    auto it = g_dispatch_sources.find(src);
    if (it == g_dispatch_sources.end()) return 0;
    return it->second.cancelled ? 0u : 1u;
}

extern "C" void bir_c_dispatch_resume(void* obj) {
    if (!obj) return;
    bool is_source = false;
    {
        std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
        auto it = g_dispatch_sources.find(obj);
        if (it != g_dispatch_sources.end()) {
            it->second.active = true;
            it->second.suspended = false;
            is_source = true;
        }
    }
    if (is_source) dispatch_source_rearm(obj);
}

extern "C" void bir_c_dispatch_suspend(void* obj) {
    if (!obj) return;
    std::lock_guard<std::mutex> lk(g_dispatch_source_mu);
    auto it = g_dispatch_sources.find(obj);
    if (it != g_dispatch_sources.end()) it->second.suspended = true;
}

extern "C" uint64_t bir_c_dispatch_time(uint64_t when, int64_t delta) {
    const uint64_t now = rt_dispatch_monotonic_ns();
    if (when == ~0ull) return ~0ull;
    const uint64_t base = (when == 0u) ? now : when;
    if (delta >= 0) return base + static_cast<uint64_t>(delta);
    const uint64_t sub = static_cast<uint64_t>(-(delta + 1)) + 1u;
    return base > sub ? base - sub : 0u;
}

extern "C" void* bir_c_dispatch_get_current_queue(void) {
    if (g_current_dispatch_queue) return reinterpret_cast<void*>(g_current_dispatch_queue);
    return reinterpret_cast<void*>(dispatch_main_queue_token());
}

extern "C" void bir_dispatch_queue_set_specific_c(void* queue, const void* key, void* context) {
    if (!key) return;
    const uintptr_t q = queue ? reinterpret_cast<uintptr_t>(queue) : dispatch_main_queue_token();
    const uintptr_t k = reinterpret_cast<uintptr_t>(key);
    const uintptr_t v = reinterpret_cast<uintptr_t>(context);
    std::lock_guard<std::mutex> lk(g_dispatch_specific_mu);
    if (v) {
        g_queue_specific[q][k] = v;
        g_dispatch_specific[k] = v;
        g_dispatch_global_specific[k] = v;
    } else {
        auto& slot = g_queue_specific[q];
        slot.erase(k);
        if (slot.empty()) g_queue_specific.erase(q);
    }
}

extern "C" void* bir_dispatch_queue_get_specific_c(void* queue, const void* key) {
    if (!key) return nullptr;
    const uintptr_t q = queue ? reinterpret_cast<uintptr_t>(queue) : dispatch_main_queue_token();
    const uintptr_t k = reinterpret_cast<uintptr_t>(key);
    std::lock_guard<std::mutex> lk(g_dispatch_specific_mu);
    auto qit = g_queue_specific.find(q);
    if (qit == g_queue_specific.end()) return nullptr;
    auto kit = qit->second.find(k);
    return kit == qit->second.end() ? nullptr : reinterpret_cast<void*>(kit->second);
}

extern "C" void* bir_dispatch_get_specific_c(const void* key) {
    if (!key) return nullptr;
    const uintptr_t q = g_current_dispatch_queue ? g_current_dispatch_queue
                                                 : dispatch_main_queue_token();
    const uintptr_t k = reinterpret_cast<uintptr_t>(key);
    std::lock_guard<std::mutex> lk(g_dispatch_specific_mu);
    auto qit = g_queue_specific.find(q);
    if (qit != g_queue_specific.end()) {
        auto kit = qit->second.find(k);
        if (kit != qit->second.end()) return reinterpret_cast<void*>(kit->second);
    }
    auto git = g_dispatch_global_specific.find(k);
    return git == g_dispatch_global_specific.end() ? nullptr : reinterpret_cast<void*>(git->second);
}

void* resolve_dispatch_overlay(const char* s) {
    const SwiftStructuralSuffix structural = classify_structural_suffix(s);
    if (structural != SwiftStructuralSuffix::None) {
        if (structural == SwiftStructuralSuffix::MetadataAccessor) {
            if (strstr(s, "WorkItemFlags") != nullptr)
                return reinterpret_cast<void*>(&rt_dispatch_metadata_workitemflags);
            if (strstr(s, "QoS") != nullptr)
                return reinterpret_cast<void*>(&rt_dispatch_metadata_qos);
        }
        return resolve_dispatch_structural_symbol(structural);
    }

    // DispatchSpecificKey：无记录时按 Optional.none 返回（零初始化输出槽）。
    if (strstr(s, "getSpecific") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_get_specific_op);
    }
    if (strstr(s, "setSpecific") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_set_specific_op);
    }

    // DispatchSpecificKey<T>() 构造
    if (strstr(s, "SpecificKey") != nullptr) {
        if (strstr(s, "cfc") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_specific_key_init);
        }
    }
    // DispatchQueue(label:...) 初始化器
    if (strstr(s, "label3qos") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_queue_create);
    }

    // DispatchWorkItem 构造 / 取消 / async(execute:)
    if (strstr(s, "WorkItem") != nullptr) {
        if (strstr(s, "3qos5flags5block") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_workitem_init);
        }
        if (strstr(s, "6cancel") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_workitem_cancel);
        }
    }
    if (strstr(s, "Queue") != nullptr && strstr(s, "async7execute") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_queue_async_workitem_op);
    }

    // DispatchSourceTimer / DispatchSource
    if (strstr(s, "OS_dispatch_source") != nullptr || strstr(s, "dispatch_source") != nullptr) {
        if (strstr(s, "makeTimerSource") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_timer_make);
        }
        if (strstr(s, "makeReadSource") != nullptr || strstr(s, "makeWriteSource") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_timer_make);
        }
        if (strstr(s, "setEventHandler") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_source_set_handler);
        }
        if (strstr(s, "schedule") != nullptr) {
            if (strstr(s, "_Sd") != nullptr) {
                return reinterpret_cast<void*>(&rt_dispatch_source_schedule_double);
            }
            return reinterpret_cast<void*>(&rt_dispatch_source_schedule_interval);
        }
        if (strstr(s, "6resume") != nullptr || strstr(s, "8activate") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_source_resume);
        }
        if (strstr(s, "7suspend") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_source_suspend);
        }
        if (strstr(s, "6cancel") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_source_cancel);
        }
    }

    // DispatchGroup / DispatchSemaphore
    if (strstr(s, "OS_dispatch_group") != nullptr) {
        if (strstr(s, "wait7timeout") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_group_wait_timeout);
        }
        if (strstr(s, "4wait") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_group_wait);
        }
        if (strstr(s, "notify") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_group_notify);
        }
    }
    if (strstr(s, "OS_dispatch_semaphore") != nullptr) {
        if (strstr(s, "wait7timeout") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_sem_wait_timeout);
        }
        if (strstr(s, "4wait") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_sem_wait);
        }
        if (strstr(s, "signal") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_sem_signal);
        }
    }

    // DispatchTime / DispatchTimeInterval
    if (strstr(s, "0A4TimeV3now") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_time_now_sret);
    }
    if (strstr(s, "0A4TimeV13distantFuture") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_time_distant_future);
    }
    if (strstr(s, "0A4TimeV17uptimeNanoseconds") != nullptr) {
        if (strstr(s, "tcfC") != nullptr) {
            return reinterpret_cast<void*>(&rt_dispatch_time_init_sret);
        }
        return reinterpret_cast<void*>(&rt_dispatch_time_uptime_ns);
    }
    if (strstr(s, "1poiyAA0A4TimeVAD_SdtF") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_time_plus_sret);
    }

    // 具体 DispatchQueue 入口（方法名在 Swift 后缀编码中保持可读 ASCII）。
    if (strstr(s, "Queue") != nullptr || strstr(s, "queue") != nullptr) {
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

    if (strstr(s, "TimeInterval") != nullptr || strstr(s, "Interval") != nullptr) {
        return reinterpret_cast<void*>(&rt_dispatch_time_interval);
    }

    // 其余 Dispatch overlay 方法/访问器统一回落到可安全调用的空实现。
    {
        static std::mutex miss_mu;
        static std::unordered_map<std::string, bool> seen;
        std::lock_guard<std::mutex> lk(miss_mu);
        if (seen.emplace(s, true).second) {
            bir_diag_log(BIR_DIAG_WARN, "swdispatch", "noop sym=%s", s);
        }
    }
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

bool decode_collection_count(const void* self20, int64_t& out_count) {
    if (!self20) { out_count = 0; return false; }
    const uintptr_t addr = reinterpret_cast<uintptr_t>(self20);
    if (addr < 0x10000u || (addr & 7u) != 0u) { out_count = 0; return false; }
    uint64_t q0 = 0;
    memcpy(&q0, self20, 8u);
    if (q0 == 0u) { out_count = 0; return true; }
    // Array native storage
    {
        const void* elem_ty = nullptr;
        size_t stride = 0;
        uint64_t count = 0, capacity = 0;
        if (bir::swift_array_storage_lookup(reinterpret_cast<const void*>(static_cast<uintptr_t>(q0)),
                                             &elem_ty, &stride, &count, &capacity)) {
            out_count = static_cast<int64_t>(count);
            return true;
        }
    }
    // Dictionary / Set / 原生 Array 存储：count at +0x10, capacity at +0x18。
    const void* storage = reinterpret_cast<const void*>(static_cast<uintptr_t>(q0));
    if (bir::low_contains(storage)) {
        uint64_t count = 0, capacity_limit = 0;
        memcpy(&count, static_cast<const uint8_t*>(storage) + 0x10u, 8u);
        memcpy(&capacity_limit, static_cast<const uint8_t*>(storage) + 0x18u, 8u);
        if (count <= (1ull << 24) && capacity_limit <= (1ull << 24) && count <= capacity_limit + 1u) {
            out_count = static_cast<int64_t>(count);
            return true;
        }
    }
    out_count = 0;
    return false;
}

extern "C" uint64_t rt_swift_collection_count_helper(const void* meta,
                                                     const void* witness,
                                                     const void* self20,
                                                     uintptr_t) {
    (void)meta; (void)witness;
    int64_t count = 0;
    const bool decoded = decode_collection_count(self20, count);
    bir_diag_log(BIR_DIAG_INFO, "count", "meta=%p wit=%p self20=%p decoded=%d count=%lld",
                 meta, witness, self20, decoded ? 1 : 0, (long long)count);
    return static_cast<uint64_t>(count);
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_collection_count_thunk() {
    __asm__ volatile(
        "mov x2, x20\n\t"
        "mov x3, x29\n\t"
        "b " BIR_ASM_SYM("rt_swift_collection_count_helper") "\n\t");
}
#else
extern "C" int64_t rt_swift_collection_count_thunk(const void* meta, const void* witness, const void* self20) {
    return rt_swift_collection_count_helper(meta, witness, self20, 0u);
}
#endif

extern "C" uint64_t rt_swift_sequence_is_empty_helper(const void* meta,
                                                      const void* witness,
                                                      const void* self20,
                                                      uintptr_t) {
    (void)meta; (void)witness;
    int64_t count = 0;
    const bool decoded = decode_collection_count(self20, count);
    bir_diag_log(BIR_DIAG_INFO, "isempty", "meta=%p wit=%p self20=%p decoded=%d count=%lld",
                 meta, witness, self20, decoded ? 1 : 0, (long long)count);
    return (decoded ? (count == 0) : true) ? 1u : 0u;
}
#if defined(__aarch64__)
extern "C" __attribute__((naked)) void rt_swift_sequence_is_empty_thunk() {
    __asm__ volatile(
        "mov x2, x20\n\t"
        "mov x3, x29\n\t"
        "b " BIR_ASM_SYM("rt_swift_sequence_is_empty_helper") "\n\t");
}
#else
extern "C" bool rt_swift_sequence_is_empty_thunk(const void* meta, const void* witness, const void* self20) {
    return rt_swift_sequence_is_empty_helper(meta, witness, self20, 0u) != 0;
}
#endif

extern "C" __attribute__((naked)) void rt_collection_protocol_generic_thunk() {
    __asm__ volatile(
        "mov x0, #0\n\t"
        "mov x1, #0\n\t"
        "ret\n\t");
}

void* resolve_collection_protocol_symbol(const char* s) {
    if (strcmp(s, "$sSl5countSivgTj") == 0) {
        return reinterpret_cast<void*>(&rt_swift_collection_count_thunk);
    }
    if (strcmp(s, "$sSlsE7isEmptySbvg") == 0) {
        return reinterpret_cast<void*>(&rt_swift_sequence_is_empty_thunk);
    }
    const int prefix = collection_prefix_index(s);
    if (prefix < 0) return nullptr;

    size_t kind = kCollectionBaseDescriptor;
    if (strcmp(s, "$sST") == 0 || strcmp(s, "$sSl") == 0 || strcmp(s, "$sSk") == 0 ||
        strcmp(s, "$sSm") == 0 || strcmp(s, "$sSR") == 0) {
        kind = kCollectionBaseDescriptor;
    } else if (ends_with(s, "Mp")) {
        kind = kCollectionMp;
    } else if (ends_with(s, "Mc")) {
        kind = kCollectionMc;
    } else if (ends_with(s, "WP")) {
        kind = kCollectionWP;
    } else if (ends_with(s, "WV")) {
        kind = kCollectionWV;
    } else if (ends_with(s, "N")) {
        kind = kCollectionBaseDescriptor;
    } else {
        // 其余为协议方法 dispatch thunk / 扩展方法：先返回安全的空实现函数，
        // 避免把数据表地址当可执行代码跳转。
        return reinterpret_cast<void*>(&rt_collection_protocol_generic_thunk);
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

    // 0. C libdispatch source / timer APIs
    if (strcmp(s, "dispatch_source_create") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_source_create);
    if (strcmp(s, "dispatch_source_set_timer") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_source_set_timer);
    if (strcmp(s, "dispatch_source_set_event_handler") == 0 ||
        strcmp(s, "dispatch_source_set_event_handler_f") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_source_set_event_handler);
    if (strcmp(s, "dispatch_source_set_cancel_handler") == 0 ||
        strcmp(s, "dispatch_source_set_cancel_handler_f") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_source_set_cancel_handler);
    if (strcmp(s, "dispatch_source_cancel") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_source_cancel);
    if (strcmp(s, "dispatch_source_get_data") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_source_get_data);
    if (strcmp(s, "dispatch_resume") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_resume);
    if (strcmp(s, "dispatch_suspend") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_suspend);
    if (strcmp(s, "dispatch_time") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_time);
    if (strcmp(s, "dispatch_get_current_queue") == 0)
        return reinterpret_cast<void*>(&bir_c_dispatch_get_current_queue);

    // 1. Swift Concurrency 运行时补充
    if (strcmp(s, "swift_task_enqueueMainExecutor") == 0) {
        bir_diag_log(BIR_DIAG_WARN, "swdispatch", "used sym=swift_task_enqueueMainExecutor");
        return reinterpret_cast<void*>(&rt_swift_task_enqueueMainExecutor);
    }
    if (strcmp(s, "swift_task_isCurrentExecutor") == 0) {
        bir_diag_log(BIR_DIAG_WARN, "swdispatch", "used sym=swift_task_isCurrentExecutor");
        return reinterpret_cast<void*>(&rt_swift_task_isCurrentExecutor);
    }
    if (strcmp(s, "swift_task_reportUnexpectedExecutor") == 0) {
        bir_diag_log(BIR_DIAG_WARN, "swdispatch", "used sym=swift_task_reportUnexpectedExecutor");
        return reinterpret_cast<void*>(&rt_swift_task_reportUnexpectedExecutor);
    }
    if (strcmp(s, "swift_task_enqueue") == 0) {
        bir_diag_log(BIR_DIAG_WARN, "swdispatch", "used sym=swift_task_enqueue");
        return reinterpret_cast<void*>(&rt_swift_task_enqueue);
    }
    if (strcmp(s, "swift_task_asyncMainDrainQueue") == 0) {
        bir_diag_log(BIR_DIAG_WARN, "swdispatch", "used sym=swift_task_asyncMainDrainQueue");
        return reinterpret_cast<void*>(&rt_swift_task_asyncMainDrainQueue);
    }
    if (strcmp(s, "swift_task_getMainExecutor") == 0) {
        bir_diag_log(BIR_DIAG_WARN, "swdispatch", "used sym=swift_task_getMainExecutor");
        return reinterpret_cast<void*>(&rt_swift_task_getMainExecutor);
    }

    // 2. Swift Dispatch overlay（$s8Dispatch... 以及 Foundation 扩展的 OS_dispatch_queue）
    if (strncmp(s, "$s8Dispatch", 11u) == 0 ||
        strstr(s, "OS_dispatch") != nullptr ||
        strstr(s, "8DispatchE") != nullptr) {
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
