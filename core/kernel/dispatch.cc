// Grand Central Dispatch (libdispatch) 洁净室核心（dispatch_once / main_queue / async_f）
#include "bir/objc.h"

#include <atomic>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

namespace {

struct DispatchQueue { uint32_t id; };
DispatchQueue g_main_q{1};
DispatchQueue g_global_q{2};

void darwin_dispatch_once_f(int64_t* predicate, void* ctx, void (*fn)(void*)) {
    if (!predicate || !fn) return;
    auto* a = reinterpret_cast<std::atomic<int64_t>*>(predicate);
    int64_t expected = 0;
    if (a->compare_exchange_strong(expected, -1)) {
        fn(ctx);
    }
}

void* darwin_dispatch_get_global_queue(intptr_t, uintptr_t) { return &g_global_q; }

struct AsyncTask { void* ctx; void (*fn)(void*); };
void darwin_dispatch_async_f(void*, void* ctx, void (*fn)(void*)) {
    if (!fn) return;
    auto* t = new AsyncTask{ctx, fn};
    pthread_t th{};
    if (pthread_create(&th, nullptr, [](void* p) -> void* {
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

} // namespace

extern "C" void* bir_resolve_dispatch_symbol(const char* s) {
    if (strcmp(s, "_dispatch_main_q") == 0) return &g_main_q;
    if (strcmp(s, "dispatch_once_f") == 0) return reinterpret_cast<void*>(darwin_dispatch_once_f);
    if (strcmp(s, "dispatch_get_global_queue") == 0) return reinterpret_cast<void*>(darwin_dispatch_get_global_queue);
    if (strcmp(s, "dispatch_async_f") == 0) return reinterpret_cast<void*>(darwin_dispatch_async_f);
    return nullptr;
}
