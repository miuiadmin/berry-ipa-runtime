// Grand Central Dispatch (libdispatch) 洁净室核心：
// 完整支持 Block 与函数指针接口（dispatch_once / dispatch_async / dispatch_sync /
// dispatch_queue_create / dispatch_semaphore / dispatch_group）
#include "bir/objc.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
extern "C" void bir_diag_install_thread_altstack(void);
extern "C" int bir_is_swift_dispatch_queue(void* q);
extern "C" void bir_swift_dispatch_sync_block(void* queue, void* block);
extern "C" void bir_swift_dispatch_async_block(void* queue, void* block);
extern "C" void bir_dispatch_queue_set_specific_c(void* queue, const void* key, void* context);
extern "C" void* bir_dispatch_queue_get_specific_c(void* queue, const void* key);
extern "C" void* bir_dispatch_get_specific_c(const void* key);

namespace bir {
void invoke_block_void(void* blk);
}

namespace {

struct DispatchQueue { uint32_t id; std::string label; };
DispatchQueue g_main_q{1, "com.apple.main-thread"};
DispatchQueue g_global_q{2, "com.apple.root.default-qos"};

struct DispatchSem {
    std::mutex mu;
    std::condition_variable cv;
    int64_t count = 0;
};

struct DispatchGroup {
    std::mutex mu;
    std::condition_variable cv;
    int64_t pending = 0;
};

void darwin_dispatch_once_f(int64_t* predicate, void* ctx, void (*fn)(void*)) {
    if (!predicate || !fn) return;
    auto* a = reinterpret_cast<std::atomic<int64_t>*>(predicate);
    int64_t expected = 0;
    if (a->compare_exchange_strong(expected, -1)) fn(ctx);
}

void darwin_dispatch_once(int64_t* predicate, void* block) {
    if (!predicate || !block) return;
    auto* a = reinterpret_cast<std::atomic<int64_t>*>(predicate);
    int64_t expected = 0;
    if (a->compare_exchange_strong(expected, -1)) bir::invoke_block_void(block);
}

void* darwin_dispatch_get_global_queue(intptr_t, uintptr_t) { return &g_global_q; }

void* darwin_dispatch_queue_create(const char* label, void*) {
    static std::atomic<uint32_t> next_id{10};
    return new DispatchQueue{next_id.fetch_add(1), label ? label : "bir.queue"};
}

struct AsyncTask { void* ctx; void (*fn)(void*); };
void darwin_dispatch_async_f(void*, void* ctx, void (*fn)(void*)) {
    if (!fn) return;
    auto* t = new AsyncTask{ctx, fn};
    pthread_t th{};
    if (pthread_create(&th, nullptr, [](void* p) -> void* {
            bir_diag_install_thread_altstack();
            auto* tk = static_cast<AsyncTask*>(p);
            tk->fn(tk->ctx);
            delete tk;
            return nullptr;
        }, t) == 0) {
        pthread_detach(th);
    } else {
        t->fn(t->ctx);
        delete t;
    }
}

void darwin_dispatch_async(void* q, void* block) {
    if (!block) return;
    if (bir_is_swift_dispatch_queue(q)) {
        bir_swift_dispatch_async_block(q, block);
        return;
    }
    auto blk_copy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    void* heap_blk = blk_copy ? blk_copy(block) : block;
    darwin_dispatch_async_f(q, heap_blk, [](void* p) {
        bir::invoke_block_void(p);
        auto blk_rel = reinterpret_cast<void (*)(const void*)>(bir_resolve_symbol("_Block_release"));
        if (blk_rel) blk_rel(p);
    });
}

void darwin_dispatch_sync(void* q, void* block) {
    if (!block) return;
    if (bir_is_swift_dispatch_queue(q)) {
        bir_swift_dispatch_sync_block(q, block);
        return;
    }
    bir::invoke_block_void(block);
}
void darwin_dispatch_sync_f(void*, void* ctx, void (*fn)(void*)) {
    if (fn) fn(ctx);
}

void* darwin_dispatch_semaphore_create(int64_t val) {
    auto* s = new DispatchSem();
    s->count = val;
    return s;
}

int64_t darwin_dispatch_semaphore_signal(void* sem) {
    if (!sem) return 0;
    auto* s = static_cast<DispatchSem*>(sem);
    std::lock_guard<std::mutex> lk(s->mu);
    s->count++;
    s->cv.notify_one();
    return 1;
}

int64_t darwin_dispatch_semaphore_wait(void* sem, uint64_t) {
    if (!sem) return 0;
    auto* s = static_cast<DispatchSem*>(sem);
    std::unique_lock<std::mutex> lk(s->mu);
    s->cv.wait(lk, [&] { return s->count > 0; });
    s->count--;
    return 0;
}

void* darwin_dispatch_group_create() { return new DispatchGroup(); }
void  darwin_dispatch_group_enter(void* g) {
    if (!g) return;
    auto* dg = static_cast<DispatchGroup*>(g);
    std::lock_guard<std::mutex> lk(dg->mu);
    dg->pending++;
}
void  darwin_dispatch_group_leave(void* g) {
    if (!g) return;
    auto* dg = static_cast<DispatchGroup*>(g);
    std::lock_guard<std::mutex> lk(dg->mu);
    if (--dg->pending <= 0) dg->cv.notify_all();
}
int64_t darwin_dispatch_group_wait(void* g, uint64_t) {
    if (!g) return 0;
    auto* dg = static_cast<DispatchGroup*>(g);
    std::unique_lock<std::mutex> lk(dg->mu);
    dg->cv.wait(lk, [&] { return dg->pending <= 0; });
    return 0;
}

} // namespace

extern "C" {
void bir_dispatch_group_enter_pub(void* g) { darwin_dispatch_group_enter(g); }
void bir_dispatch_group_leave_pub(void* g) { darwin_dispatch_group_leave(g); }
void bir_dispatch_group_wait_pub(void* g) { (void)darwin_dispatch_group_wait(g, 0); }
void bir_dispatch_sem_wait_pub(void* s) { (void)darwin_dispatch_semaphore_wait(s, 0); }
void bir_dispatch_sem_signal_pub(void* s) { (void)darwin_dispatch_semaphore_signal(s); }
void bir_c_dispatch_queue_set_specific(void* q, const void* k, void* ctx, void*) {
    bir_dispatch_queue_set_specific_c(q, k, ctx);
}
void* bir_c_dispatch_queue_get_specific(void* q, const void* k) {
    return bir_dispatch_queue_get_specific_c(q, k);
}
void* bir_c_dispatch_get_specific(const void* k) {
    return bir_dispatch_get_specific_c(k);
}
}

extern "C" void* bir_resolve_dispatch_symbol(const char* s) {
    if (strcmp(s, "_dispatch_main_q") == 0) return &g_main_q;
    if (strcmp(s, "dispatch_once_f") == 0) return reinterpret_cast<void*>(darwin_dispatch_once_f);
    if (strcmp(s, "dispatch_once") == 0) return reinterpret_cast<void*>(darwin_dispatch_once);
    if (strcmp(s, "dispatch_get_global_queue") == 0) return reinterpret_cast<void*>(darwin_dispatch_get_global_queue);
    if (strcmp(s, "dispatch_queue_create") == 0) return reinterpret_cast<void*>(darwin_dispatch_queue_create);
    if (strcmp(s, "dispatch_async_f") == 0) return reinterpret_cast<void*>(darwin_dispatch_async_f);
    if (strcmp(s, "dispatch_async") == 0) return reinterpret_cast<void*>(darwin_dispatch_async);
    if (strcmp(s, "dispatch_sync") == 0) return reinterpret_cast<void*>(darwin_dispatch_sync);
    if (strcmp(s, "dispatch_sync_f") == 0) return reinterpret_cast<void*>(darwin_dispatch_sync_f);
    if (strcmp(s, "dispatch_semaphore_create") == 0) return reinterpret_cast<void*>(darwin_dispatch_semaphore_create);
    if (strcmp(s, "dispatch_semaphore_signal") == 0) return reinterpret_cast<void*>(darwin_dispatch_semaphore_signal);
    if (strcmp(s, "dispatch_semaphore_wait") == 0) return reinterpret_cast<void*>(darwin_dispatch_semaphore_wait);
    if (strcmp(s, "dispatch_group_create") == 0) return reinterpret_cast<void*>(darwin_dispatch_group_create);
    if (strcmp(s, "dispatch_group_enter") == 0) return reinterpret_cast<void*>(darwin_dispatch_group_enter);
    if (strcmp(s, "dispatch_group_leave") == 0) return reinterpret_cast<void*>(darwin_dispatch_group_leave);
    if (strcmp(s, "dispatch_group_wait") == 0) return reinterpret_cast<void*>(darwin_dispatch_group_wait);
    if (strcmp(s, "dispatch_queue_set_specific") == 0) return reinterpret_cast<void*>(bir_c_dispatch_queue_set_specific);
    if (strcmp(s, "dispatch_queue_get_specific") == 0) return reinterpret_cast<void*>(bir_c_dispatch_queue_get_specific);
    if (strcmp(s, "dispatch_get_specific") == 0) return reinterpret_cast<void*>(bir_c_dispatch_get_specific);
    return nullptr;
}
