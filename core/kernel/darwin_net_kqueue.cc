// Darwin XNU kqueue()/kevent() emulator, BSD socket sockaddr ABI translator,
// Mach VM (mach_vm_* / vm_*) primitives, and legacy OSAtomic* barriers.
#include "bir/darwin.h"

#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <errno.h>
#include <math.h>
#include <memory>
#include <mutex>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bir {

// Authentic Darwin 64-bit struct kevent layout (32 bytes on ARM64 / x86_64).
struct DarwinKevent {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void* udata;
};

static_assert(sizeof(DarwinKevent) == 4 * sizeof(void*),
              "DarwinKevent layout must match Darwin struct kevent");

// Translate a Darwin sockaddr ({ uint8_t sa_len; uint8_t sa_family; ... })
// into host sockaddr_storage layout (Linux { uint16_t sa_family; ... } on
// Linux/Android, or native Darwin layout on macOS).
bool darwin_translate_sockaddr_to_linux(const void* darwin_sa,
                                        socklen_t len,
                                        sockaddr_storage& out,
                                        socklen_t& out_len) {
    std::memset(&out, 0, sizeof(out));
    out_len = 0;
    if (!darwin_sa || len < 2) {
        return false;
    }

    const auto* raw = static_cast<const uint8_t*>(darwin_sa);
    const uint8_t d_len = raw[0];
    const uint8_t d_family = raw[1];
    const size_t eff_len = (d_len >= 2 && static_cast<size_t>(d_len) < static_cast<size_t>(len))
                               ? static_cast<size_t>(d_len)
                               : static_cast<size_t>(len);

    constexpr uint8_t kDarwinAfUnspec = 0;
    constexpr uint8_t kDarwinAfUnix = 1;
    constexpr uint8_t kDarwinAfInet = 2;
    constexpr uint8_t kDarwinAfInet6 = 30;

    if (d_family == kDarwinAfInet) {
        if (eff_len < 8) {
            return false;
        }
        sockaddr_in sin{};
#if defined(__APPLE__)
        sin.sin_len = static_cast<uint8_t>(sizeof(sockaddr_in));
#endif
        sin.sin_family = AF_INET;
        std::memcpy(&sin.sin_port, raw + 2, 2);
        std::memcpy(&sin.sin_addr, raw + 4, 4);
        std::memcpy(&out, &sin, sizeof(sin));
        out_len = static_cast<socklen_t>(sizeof(sockaddr_in));
        return true;
    }

    if (d_family == kDarwinAfInet6) {
        if (eff_len < 24) {
            return false;
        }
        sockaddr_in6 sin6{};
#if defined(__APPLE__)
        sin6.sin6_len = static_cast<uint8_t>(sizeof(sockaddr_in6));
#endif
        sin6.sin6_family = AF_INET6;
        std::memcpy(&sin6.sin6_port, raw + 2, 2);
        std::memcpy(&sin6.sin6_flowinfo, raw + 4, 4);
        std::memcpy(&sin6.sin6_addr, raw + 8, 16);
        if (eff_len >= 28) {
            std::memcpy(&sin6.sin6_scope_id, raw + 24, 4);
        }
        std::memcpy(&out, &sin6, sizeof(sin6));
        out_len = static_cast<socklen_t>(sizeof(sockaddr_in6));
        return true;
    }

    if (d_family == kDarwinAfUnix) {
        sockaddr_un sun{};
        sun.sun_family = AF_UNIX;
        size_t path_len = (eff_len > 2) ? (eff_len - 2) : 0;
        if (path_len > 104) {
            path_len = 104;
        }
        char guest_path[108];
        std::memset(guest_path, 0, sizeof(guest_path));
        if (path_len > 0) {
            std::memcpy(guest_path, raw + 2, path_len);
        }
        std::string host_path;
        if (guest_path[0] != '\0' && translate_darwin_path(guest_path, host_path)) {
            size_t copy_n = host_path.size();
            if (copy_n >= sizeof(sun.sun_path)) {
                copy_n = sizeof(sun.sun_path) - 1;
            }
            std::memcpy(sun.sun_path, host_path.data(), copy_n);
            sun.sun_path[copy_n] = '\0';
            out_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + copy_n + 1);
        } else {
            size_t copy_n = path_len;
            if (copy_n >= sizeof(sun.sun_path)) {
                copy_n = sizeof(sun.sun_path) - 1;
            }
            if (copy_n > 0) {
                std::memcpy(sun.sun_path, raw + 2, copy_n);
            }
            sun.sun_path[copy_n] = '\0';
            out_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + copy_n + 1);
        }
#if defined(__APPLE__)
        sun.sun_len = static_cast<uint8_t>(out_len > 255 ? 255 : out_len);
#endif
        std::memcpy(&out, &sun, sizeof(sun));
        return true;
    }

    if (d_family == kDarwinAfUnspec) {
        out.ss_family = AF_UNSPEC;
#if defined(__APPLE__)
        out.ss_len = static_cast<uint8_t>(eff_len > 255 ? 255 : eff_len);
#endif
        out_len = static_cast<socklen_t>(eff_len);
        return true;
    }

    size_t copy_len = eff_len;
    if (copy_len > sizeof(out)) {
        copy_len = sizeof(out);
    }
    out.ss_family = static_cast<sa_family_t>(d_family);
#if defined(__APPLE__)
    out.ss_len = static_cast<uint8_t>(copy_len > 255 ? 255 : copy_len);
#endif
    if (copy_len > 2) {
        std::memcpy(reinterpret_cast<uint8_t*>(&out) + 2, raw + 2, copy_len - 2);
    }
    out_len = static_cast<socklen_t>(copy_len);
    return true;
}

} // namespace bir

namespace {

// ===========================================================================
// 1. REAL Darwin kqueue() / kevent() Emulator
// ===========================================================================

constexpr int kKqueueFdBase = 0x400000;

constexpr int16_t kDarwinEvfiltRead = -1;
constexpr int16_t kDarwinEvfiltWrite = -2;
constexpr int16_t kDarwinEvfiltTimer = -7;
constexpr int16_t kDarwinEvfiltUser = -10;

constexpr uint16_t kDarwinEvAdd = 0x0001u;
constexpr uint16_t kDarwinEvDelete = 0x0002u;
constexpr uint16_t kDarwinEvEnable = 0x0004u;
constexpr uint16_t kDarwinEvDisable = 0x0008u;
constexpr uint16_t kDarwinEvOneshot = 0x0010u;
constexpr uint16_t kDarwinEvClear = 0x0020u;
constexpr uint16_t kDarwinEvReceipt = 0x0040u;
constexpr uint16_t kDarwinEvDispatch = 0x0080u;
constexpr uint16_t kDarwinEvError = 0x4000u;
constexpr uint16_t kDarwinEvEof = 0x8000u;

constexpr uint32_t kDarwinNoteSeconds = 0x00000001u;
constexpr uint32_t kDarwinNoteUseconds = 0x00000002u;
constexpr uint32_t kDarwinNoteNseconds = 0x00000004u;
constexpr uint32_t kDarwinNoteAbsolute = 0x00000008u;
constexpr uint32_t kDarwinNoteTrigger = 0x01000000u;

constexpr int kDarwinEnoent = 2;
constexpr int kDarwinEbadf = 9;
constexpr int kDarwinEinval = 22;

int64_t monotonic_now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL +
           static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

int64_t timer_data_to_ms(intptr_t data, uint32_t fflags) {
    if (data <= 0) {
        return 0;
    }
    const int64_t val = static_cast<int64_t>(data);
    if (fflags & kDarwinNoteSeconds) {
        if (val > INT64_MAX / 1000LL) {
            return INT64_MAX / 2;
        }
        return val * 1000LL;
    }
    if (fflags & kDarwinNoteUseconds) {
        return (val < 1000LL) ? 1LL : (val / 1000LL);
    }
    if (fflags & kDarwinNoteNseconds) {
        return (val < 1000000LL) ? 1LL : (val / 1000000LL);
    }
    // Default Darwin EVFILT_TIMER unit is milliseconds.
    return val;
}

struct Knote {
    uintptr_t ident = 0;
    int16_t filter = 0;
    uint16_t flags = 0;
    uint32_t fflags = 0;
    intptr_t data = 0;
    void* udata = nullptr;
    bool enabled = true;
    int64_t interval_ms = 0;
    int64_t deadline_ms = 0;
    bool user_triggered = false;
};

struct KqueueInstance {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<Knote> knotes;
    std::atomic<bool> closed{false};
    uint64_t generation = 0;
};

std::mutex g_kq_table_mu;
std::unordered_map<int, std::shared_ptr<KqueueInstance>> g_kq_table;
std::atomic<int> g_next_kq_fd{kKqueueFdBase};

std::shared_ptr<KqueueInstance> lookup_kqueue(int kq) {
    std::lock_guard<std::mutex> lock(g_kq_table_mu);
    auto it = g_kq_table.find(kq);
    if (it == g_kq_table.end()) {
        return nullptr;
    }
    return it->second;
}

Knote* find_knote(std::vector<Knote>& knotes, uintptr_t ident, int16_t filter) {
    for (auto& kn : knotes) {
        if (kn.ident == ident && kn.filter == filter) {
            return &kn;
        }
    }
    return nullptr;
}

bool erase_knote(std::vector<Knote>& knotes, uintptr_t ident, int16_t filter) {
    for (size_t i = 0; i < knotes.size(); ++i) {
        if (knotes[i].ident == ident && knotes[i].filter == filter) {
            knotes.erase(knotes.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

int darwin_kqueue() {
    auto inst = std::make_shared<KqueueInstance>();
    std::lock_guard<std::mutex> lock(g_kq_table_mu);
    int handle = g_next_kq_fd.fetch_add(1, std::memory_order_relaxed);
    if (handle < kKqueueFdBase) {
        g_next_kq_fd.store(kKqueueFdBase + 1, std::memory_order_relaxed);
        handle = kKqueueFdBase;
    }
    while (g_kq_table.find(handle) != g_kq_table.end()) {
        handle = g_next_kq_fd.fetch_add(1, std::memory_order_relaxed);
        if (handle < kKqueueFdBase) {
            g_next_kq_fd.store(kKqueueFdBase + 1, std::memory_order_relaxed);
            handle = kKqueueFdBase;
        }
    }
    g_kq_table.emplace(handle, std::move(inst));
    return handle;
}

int darwin_kevent(int kq,
                  const bir::DarwinKevent* changelist,
                  int nchanges,
                  bir::DarwinKevent* eventlist,
                  int nevents,
                  const timespec* timeout) {
    auto inst = lookup_kqueue(kq);
    if (!inst || inst->closed.load(std::memory_order_acquire)) {
        errno = EBADF;
        return -1;
    }
    if (nchanges < 0 || nevents < 0) {
        errno = EINVAL;
        return -1;
    }
    if (nchanges > 0 && !changelist) {
        errno = EFAULT;
        return -1;
    }
    if (nevents > 0 && !eventlist) {
        errno = EFAULT;
        return -1;
    }
    if (timeout && (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000L)) {
        errno = EINVAL;
        return -1;
    }

    int out_count = 0;

    auto emit_change_status = [&](const bir::DarwinKevent& ch, intptr_t err_code) {
        if (out_count < nevents) {
            bir::DarwinKevent& ev = eventlist[out_count++];
            ev.ident = ch.ident;
            ev.filter = ch.filter;
            ev.flags = kDarwinEvError;
            ev.fflags = 0;
            ev.data = err_code;
            ev.udata = ch.udata;
        }
    };

    // Phase 1: Apply changelist.
    if (nchanges > 0) {
        std::lock_guard<std::mutex> lock(inst->mu);
        if (inst->closed.load(std::memory_order_acquire)) {
            errno = EBADF;
            return -1;
        }
        const int64_t now_ms = monotonic_now_ms();
        bool modified = false;

        for (int i = 0; i < nchanges; ++i) {
            const bir::DarwinKevent& ch = changelist[i];

            if (ch.flags & kDarwinEvDelete) {
                const bool removed = erase_knote(inst->knotes, ch.ident, ch.filter);
                if (removed) {
                    modified = true;
                    if (ch.flags & kDarwinEvReceipt) {
                        emit_change_status(ch, 0);
                    }
                } else {
                    if (nevents > 0) {
                        emit_change_status(ch, kDarwinEnoent);
                    } else {
                        errno = ENOENT;
                        return -1;
                    }
                }
                continue;
            }

            if (ch.flags & kDarwinEvAdd) {
                const bool supported = (ch.filter == kDarwinEvfiltRead ||
                                        ch.filter == kDarwinEvfiltWrite ||
                                        ch.filter == kDarwinEvfiltTimer ||
                                        ch.filter == kDarwinEvfiltUser);
                if (!supported) {
                    if (nevents > 0) {
                        emit_change_status(ch, kDarwinEinval);
                    } else {
                        errno = EINVAL;
                        return -1;
                    }
                    continue;
                }
                if ((ch.filter == kDarwinEvfiltRead || ch.filter == kDarwinEvfiltWrite) &&
                    static_cast<int>(ch.ident) < 0) {
                    if (nevents > 0) {
                        emit_change_status(ch, kDarwinEbadf);
                    } else {
                        errno = EBADF;
                        return -1;
                    }
                    continue;
                }

                Knote* kn = find_knote(inst->knotes, ch.ident, ch.filter);
                if (!kn) {
                    inst->knotes.emplace_back();
                    kn = &inst->knotes.back();
                }
                kn->ident = ch.ident;
                kn->filter = ch.filter;
                kn->flags = static_cast<uint16_t>(
                    ch.flags & (kDarwinEvOneshot | kDarwinEvClear | kDarwinEvDispatch));
                kn->fflags = ch.fflags;
                kn->data = ch.data;
                kn->udata = ch.udata;
                kn->enabled = (ch.flags & kDarwinEvDisable) == 0;
                if (ch.flags & kDarwinEvEnable) {
                    kn->enabled = true;
                }

                if (ch.filter == kDarwinEvfiltTimer) {
                    const int64_t ms = timer_data_to_ms(ch.data, ch.fflags);
                    if (ch.fflags & kDarwinNoteAbsolute) {
                        kn->interval_ms = 0;
                        kn->deadline_ms = ms;
                    } else {
                        kn->interval_ms = ms;
                        kn->deadline_ms = now_ms + ms;
                    }
                } else if (ch.filter == kDarwinEvfiltUser) {
                    kn->user_triggered = (ch.fflags & kDarwinNoteTrigger) != 0;
                }

                modified = true;
                if (ch.flags & kDarwinEvReceipt) {
                    emit_change_status(ch, 0);
                }
                continue;
            }

            // Modify existing knote (EV_ENABLE / EV_DISABLE / EV_ONESHOT / EVFILT_USER trigger).
            Knote* kn = find_knote(inst->knotes, ch.ident, ch.filter);
            if (!kn) {
                if (ch.flags & (kDarwinEvEnable | kDarwinEvDisable | kDarwinEvReceipt)) {
                    if (nevents > 0) {
                        emit_change_status(ch, kDarwinEnoent);
                    } else {
                        errno = ENOENT;
                        return -1;
                    }
                }
                continue;
            }
            if (ch.flags & kDarwinEvDisable) {
                kn->enabled = false;
                modified = true;
            }
            if (ch.flags & kDarwinEvEnable) {
                kn->enabled = true;
                modified = true;
            }
            if (ch.flags & kDarwinEvOneshot) {
                kn->flags |= kDarwinEvOneshot;
                modified = true;
            }
            if (ch.filter == kDarwinEvfiltUser && (ch.fflags & kDarwinNoteTrigger)) {
                kn->user_triggered = true;
                kn->udata = ch.udata ? ch.udata : kn->udata;
                modified = true;
            }
            if (ch.flags & kDarwinEvReceipt) {
                emit_change_status(ch, 0);
            }
        }

        if (modified) {
            inst->generation++;
            inst->cv.notify_all();
        }
    }

    if (nevents == 0 || out_count > 0) {
        return out_count;
    }

    // Phase 2: Wait and harvest ready events.
    const bool has_deadline = (timeout != nullptr);
    int64_t call_deadline_ms = 0;
    if (has_deadline) {
        int64_t req_ms = static_cast<int64_t>(timeout->tv_sec) * 1000LL;
        if (timeout->tv_nsec > 0) {
            req_ms += (static_cast<int64_t>(timeout->tv_nsec) + 999999LL) / 1000000LL;
        }
        call_deadline_ms = monotonic_now_ms() + req_ms;
    }

    for (;;) {
        std::vector<pollfd> pfds;
        bool immediate_ready = false;
        int64_t wait_ms = -1;
        uint64_t snap_gen = 0;

        {
            std::unique_lock<std::mutex> lock(inst->mu);
            if (inst->closed.load(std::memory_order_acquire)) {
                errno = EBADF;
                return -1;
            }
            snap_gen = inst->generation;
            const int64_t now_ms = monotonic_now_ms();
            int64_t earliest_timer_ms = INT64_MAX;

            for (const auto& kn : inst->knotes) {
                if (!kn.enabled) {
                    continue;
                }
                if (kn.filter == kDarwinEvfiltRead || kn.filter == kDarwinEvfiltWrite) {
                    const int fd = static_cast<int>(kn.ident);
                    const short ev_mask =
                        (kn.filter == kDarwinEvfiltRead) ? POLLIN : POLLOUT;
                    bool merged = false;
                    for (auto& pfd : pfds) {
                        if (pfd.fd == fd) {
                            pfd.events = static_cast<short>(pfd.events | ev_mask);
                            merged = true;
                            break;
                        }
                    }
                    if (!merged) {
                        pollfd pfd{};
                        pfd.fd = fd;
                        pfd.events = ev_mask;
                        pfd.revents = 0;
                        pfds.push_back(pfd);
                    }
                } else if (kn.filter == kDarwinEvfiltTimer) {
                    if (now_ms >= kn.deadline_ms) {
                        immediate_ready = true;
                    } else if (kn.deadline_ms < earliest_timer_ms) {
                        earliest_timer_ms = kn.deadline_ms;
                    }
                } else if (kn.filter == kDarwinEvfiltUser && kn.user_triggered) {
                    immediate_ready = true;
                }
            }

            if (immediate_ready) {
                wait_ms = 0;
            } else {
                if (has_deadline) {
                    wait_ms = call_deadline_ms - now_ms;
                    if (wait_ms < 0) {
                        wait_ms = 0;
                    }
                } else {
                    wait_ms = -1;
                }
                if (earliest_timer_ms != INT64_MAX) {
                    int64_t timer_wait = earliest_timer_ms - now_ms;
                    if (timer_wait < 0) {
                        timer_wait = 0;
                    }
                    if (wait_ms < 0 || timer_wait < wait_ms) {
                        wait_ms = timer_wait;
                    }
                }
            }

            // If no file descriptors are registered, wait on cv instead of polling nothing.
            if (pfds.empty() && !immediate_ready && wait_ms != 0) {
                if (wait_ms < 0) {
                    inst->cv.wait(lock, [&]() {
                        return inst->closed.load(std::memory_order_acquire) ||
                               inst->generation != snap_gen;
                    });
                } else {
                    inst->cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&]() {
                        return inst->closed.load(std::memory_order_acquire) ||
                               inst->generation != snap_gen;
                    });
                }
                if (inst->closed.load(std::memory_order_acquire)) {
                    errno = EBADF;
                    return -1;
                }
            }
        }

        // Poll registered file descriptors outside the kqueue lock.
        if (!pfds.empty()) {
            int poll_timeout = -1;
            if (wait_ms >= 0) {
                poll_timeout = (wait_ms > static_cast<int64_t>(INT_MAX))
                                   ? INT_MAX
                                   : static_cast<int>(wait_ms);
            }
            const int prc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), poll_timeout);
            if (prc < 0) {
                return -1;
            }
        }

        // Harvest ready events under lock.
        {
            std::lock_guard<std::mutex> lock(inst->mu);
            if (inst->closed.load(std::memory_order_acquire)) {
                errno = EBADF;
                return -1;
            }

            const int64_t now_ms = monotonic_now_ms();
            std::vector<size_t> to_remove;

            auto find_revents = [&](int fd) -> short {
                for (const auto& pfd : pfds) {
                    if (pfd.fd == fd) {
                        return pfd.revents;
                    }
                }
                return 0;
            };

            for (size_t i = 0; i < inst->knotes.size() && out_count < nevents; ++i) {
                Knote& kn = inst->knotes[i];
                if (!kn.enabled) {
                    continue;
                }

                if (kn.filter == kDarwinEvfiltUser) {
                    if (!kn.user_triggered) {
                        continue;
                    }
                    bir::DarwinKevent& ev = eventlist[out_count++];
                    ev.ident = kn.ident;
                    ev.filter = kDarwinEvfiltUser;
                    ev.flags = kn.flags;
                    ev.fflags = 0;
                    ev.data = 0;
                    ev.udata = kn.udata;
                    kn.user_triggered = false;
                    if (kn.flags & kDarwinEvOneshot) {
                        to_remove.push_back(i);
                    } else if (kn.flags & kDarwinEvDispatch) {
                        kn.enabled = false;
                    }
                    continue;
                }

                if (kn.filter == kDarwinEvfiltTimer) {
                    if (now_ms < kn.deadline_ms) {
                        continue;
                    }
                    int64_t expirations = 1;
                    if (kn.interval_ms > 0) {
                        const int64_t overdue = now_ms - kn.deadline_ms;
                        expirations = 1 + (overdue / kn.interval_ms);
                        kn.deadline_ms += expirations * kn.interval_ms;
                    } else {
                        kn.deadline_ms = now_ms;
                    }

                    bir::DarwinKevent& ev = eventlist[out_count++];
                    ev.ident = kn.ident;
                    ev.filter = kDarwinEvfiltTimer;
                    ev.flags = kn.flags;
                    ev.fflags = 0;
                    ev.data = static_cast<intptr_t>(expirations);
                    ev.udata = kn.udata;

                    if ((kn.flags & kDarwinEvOneshot) || (kn.fflags & kDarwinNoteAbsolute)) {
                        to_remove.push_back(i);
                    } else if (kn.flags & kDarwinEvDispatch) {
                        kn.enabled = false;
                    }
                    continue;
                }

                if (kn.filter == kDarwinEvfiltRead || kn.filter == kDarwinEvfiltWrite) {
                    const int fd = static_cast<int>(kn.ident);
                    const short rev = find_revents(fd);
                    if (rev == 0) {
                        continue;
                    }

                    const short want = (kn.filter == kDarwinEvfiltRead)
                                           ? static_cast<short>(POLLIN | POLLHUP | POLLERR | POLLNVAL)
                                           : static_cast<short>(POLLOUT | POLLHUP | POLLERR | POLLNVAL);
                    if ((rev & want) == 0) {
                        continue;
                    }

                    bir::DarwinKevent& ev = eventlist[out_count++];
                    ev.ident = kn.ident;
                    ev.filter = kn.filter;
                    ev.fflags = 0;
                    ev.udata = kn.udata;

                    if (rev & POLLNVAL) {
                        ev.flags = kDarwinEvError;
                        ev.data = kDarwinEbadf;
                        to_remove.push_back(i);
                        continue;
                    }

                    ev.flags = kn.flags;
                    if (rev & (POLLHUP | POLLERR)) {
                        ev.flags = static_cast<uint16_t>(ev.flags | kDarwinEvEof);
                    }

                    if (kn.filter == kDarwinEvfiltRead) {
                        int avail = 0;
                        if (::ioctl(fd, FIONREAD, &avail) == 0 && avail > 0) {
                            ev.data = static_cast<intptr_t>(avail);
                        } else if (rev & POLLIN) {
                            ev.data = 1;
                        } else {
                            ev.data = 0;
                        }
                    } else {
                        ev.data = (rev & POLLOUT) ? 4096 : 0;
                    }

                    if (kn.flags & kDarwinEvOneshot) {
                        to_remove.push_back(i);
                    } else if (kn.flags & kDarwinEvDispatch) {
                        kn.enabled = false;
                    }
                }
            }

            // Erase in reverse order so earlier indices stay valid.
            for (auto it = to_remove.rbegin(); it != to_remove.rend(); ++it) {
                inst->knotes.erase(inst->knotes.begin() + static_cast<std::ptrdiff_t>(*it));
            }
        }

        if (out_count > 0) {
            return out_count;
        }
        if (has_deadline && monotonic_now_ms() >= call_deadline_ms) {
            return 0;
        }
    }
}

// ===========================================================================
// 2. Darwin BSD Socket ABI Translator
// ===========================================================================

constexpr int kDarwinPfUnspec = 0;
constexpr int kDarwinPfUnix = 1;
constexpr int kDarwinPfInet = 2;
constexpr int kDarwinPfInet6 = 30;

constexpr int kDarwinSolSocket = 0xFFFF;

constexpr int kDarwinSoDebug = 0x0001;
constexpr int kDarwinSoAcceptConn = 0x0002;
constexpr int kDarwinSoReuseAddr = 0x0004;
constexpr int kDarwinSoKeepAlive = 0x0008;
constexpr int kDarwinSoDontRoute = 0x0010;
constexpr int kDarwinSoBroadcast = 0x0020;
constexpr int kDarwinSoLinger = 0x0080;
constexpr int kDarwinSoOobInline = 0x0100;
constexpr int kDarwinSoReusePort = 0x0200;
constexpr int kDarwinSoSndBuf = 0x1001;
constexpr int kDarwinSoRcvBuf = 0x1002;
constexpr int kDarwinSoSndLowat = 0x1003;
constexpr int kDarwinSoRcvLowat = 0x1004;
constexpr int kDarwinSoSndTimeo = 0x1005;
constexpr int kDarwinSoRcvTimeo = 0x1006;
constexpr int kDarwinSoError = 0x1007;
constexpr int kDarwinSoType = 0x1008;
constexpr int kDarwinSoNoSigpipe = 0x1022;

constexpr int kDarwinMsgOob = 0x0001;
constexpr int kDarwinMsgPeek = 0x0002;
constexpr int kDarwinMsgDontRoute = 0x0004;
constexpr int kDarwinMsgEor = 0x0008;
constexpr int kDarwinMsgTrunc = 0x0010;
constexpr int kDarwinMsgCtrunc = 0x0020;
constexpr int kDarwinMsgWaitAll = 0x0040;
constexpr int kDarwinMsgDontWait = 0x0080;

std::mutex g_nosigpipe_mu;
std::unordered_set<int> g_nosigpipe_fds;

void set_fd_nosigpipe(int fd, bool enabled) {
    std::lock_guard<std::mutex> lock(g_nosigpipe_mu);
    if (enabled) {
        g_nosigpipe_fds.insert(fd);
    } else {
        g_nosigpipe_fds.erase(fd);
    }
}

bool fd_has_nosigpipe(int fd) {
    std::lock_guard<std::mutex> lock(g_nosigpipe_mu);
    return g_nosigpipe_fds.find(fd) != g_nosigpipe_fds.end();
}

int darwin_domain_to_host(int darwin_domain) {
    switch (darwin_domain) {
        case kDarwinPfUnspec: return PF_UNSPEC;
        case kDarwinPfUnix:   return PF_UNIX;
        case kDarwinPfInet:   return PF_INET;
        case kDarwinPfInet6:  return PF_INET6;
        default:              return darwin_domain;
    }
}

int darwin_msg_flags_to_host(int df, int fd, bool is_send) {
    int hf = 0;
    if (df & kDarwinMsgOob)       hf |= MSG_OOB;
    if (df & kDarwinMsgPeek)      hf |= MSG_PEEK;
    if (df & kDarwinMsgDontRoute) hf |= MSG_DONTROUTE;
    if (df & kDarwinMsgEor)       hf |= MSG_EOR;
    if (df & kDarwinMsgTrunc)     hf |= MSG_TRUNC;
    if (df & kDarwinMsgCtrunc)    hf |= MSG_CTRUNC;
    if (df & kDarwinMsgWaitAll)   hf |= MSG_WAITALL;
    if (df & kDarwinMsgDontWait)  hf |= MSG_DONTWAIT;
#if defined(MSG_NOSIGNAL)
    if (is_send && fd_has_nosigpipe(fd)) {
        hf |= MSG_NOSIGNAL;
    }
#else
    (void)fd;
    (void)is_send;
#endif
    return hf;
}

void host_sockaddr_to_darwin(const sockaddr_storage& host_sa,
                             socklen_t host_len,
                             void* darwin_out,
                             socklen_t* darwin_len) {
    if (!darwin_out || !darwin_len) {
        return;
    }

    uint8_t buf[128];
    std::memset(buf, 0, sizeof(buf));
    socklen_t actual_len = 0;

    if (host_sa.ss_family == AF_INET) {
        sockaddr_in sin{};
        std::memcpy(&sin, &host_sa, sizeof(sin));
        buf[0] = 16;
        buf[1] = static_cast<uint8_t>(kDarwinPfInet);
        std::memcpy(buf + 2, &sin.sin_port, 2);
        std::memcpy(buf + 4, &sin.sin_addr, 4);
        actual_len = 16;
    } else if (host_sa.ss_family == AF_INET6) {
        sockaddr_in6 sin6{};
        std::memcpy(&sin6, &host_sa, sizeof(sin6));
        buf[0] = 28;
        buf[1] = static_cast<uint8_t>(kDarwinPfInet6);
        std::memcpy(buf + 2, &sin6.sin6_port, 2);
        std::memcpy(buf + 4, &sin6.sin6_flowinfo, 4);
        std::memcpy(buf + 8, &sin6.sin6_addr, 16);
        std::memcpy(buf + 24, &sin6.sin6_scope_id, 4);
        actual_len = 28;
    } else if (host_sa.ss_family == AF_UNIX) {
        sockaddr_un sun{};
        std::memcpy(&sun, &host_sa, sizeof(sun));
        size_t max_src = 0;
        if (host_len > static_cast<socklen_t>(offsetof(sockaddr_un, sun_path))) {
            max_src = static_cast<size_t>(host_len) - offsetof(sockaddr_un, sun_path);
        }
        if (max_src > sizeof(sun.sun_path)) {
            max_src = sizeof(sun.sun_path);
        }
        size_t path_n = 0;
        while (path_n < max_src && path_n < 103 && sun.sun_path[path_n] != '\0') {
            ++path_n;
        }
        buf[1] = static_cast<uint8_t>(kDarwinPfUnix);
        if (path_n > 0) {
            std::memcpy(buf + 2, sun.sun_path, path_n);
        }
        buf[2 + path_n] = '\0';
        actual_len = static_cast<socklen_t>(2 + path_n + 1);
        buf[0] = static_cast<uint8_t>(actual_len);
    } else {
        actual_len = (host_len > static_cast<socklen_t>(sizeof(buf)))
                         ? static_cast<socklen_t>(sizeof(buf))
                         : host_len;
        buf[0] = static_cast<uint8_t>(actual_len);
        buf[1] = static_cast<uint8_t>(host_sa.ss_family);
        if (actual_len > 2) {
            std::memcpy(buf + 2, reinterpret_cast<const uint8_t*>(&host_sa) + 2, actual_len - 2);
        }
    }

    const socklen_t copy_n = (*darwin_len < actual_len) ? *darwin_len : actual_len;
    if (copy_n > 0) {
        std::memcpy(darwin_out, buf, copy_n);
    }
    *darwin_len = actual_len;
}

bool translate_sockopt_level_and_name(int darwin_level,
                                      int darwin_optname,
                                      int& host_level,
                                      int& host_optname,
                                      bool& is_noop) {
    is_noop = false;
    if (darwin_level == kDarwinSolSocket) {
        host_level = SOL_SOCKET;
        switch (darwin_optname) {
            case kDarwinSoDebug:      host_optname = SO_DEBUG; return true;
            case kDarwinSoAcceptConn: host_optname = SO_ACCEPTCONN; return true;
            case kDarwinSoReuseAddr:  host_optname = SO_REUSEADDR; return true;
            case kDarwinSoKeepAlive:  host_optname = SO_KEEPALIVE; return true;
            case kDarwinSoDontRoute:  host_optname = SO_DONTROUTE; return true;
            case kDarwinSoBroadcast:  host_optname = SO_BROADCAST; return true;
            case kDarwinSoLinger:     host_optname = SO_LINGER; return true;
            case kDarwinSoOobInline:  host_optname = SO_OOBINLINE; return true;
#if defined(SO_REUSEPORT)
            case kDarwinSoReusePort:  host_optname = SO_REUSEPORT; return true;
#endif
            case kDarwinSoSndBuf:     host_optname = SO_SNDBUF; return true;
            case kDarwinSoRcvBuf:     host_optname = SO_RCVBUF; return true;
            case kDarwinSoSndLowat:   host_optname = SO_SNDLOWAT; return true;
            case kDarwinSoRcvLowat:   host_optname = SO_RCVLOWAT; return true;
            case kDarwinSoSndTimeo:   host_optname = SO_SNDTIMEO; return true;
            case kDarwinSoRcvTimeo:   host_optname = SO_RCVTIMEO; return true;
            case kDarwinSoError:      host_optname = SO_ERROR; return true;
            case kDarwinSoType:       host_optname = SO_TYPE; return true;
            case kDarwinSoNoSigpipe:  is_noop = true; return true;
            default:
                // Darwin-specific SOL_SOCKET extensions (e.g. SO_NOADDRERR, SO_NET_SERVICE_TYPE).
                if (darwin_optname >= 0x1020 && darwin_optname <= 0x11FF) {
                    is_noop = true;
                    return true;
                }
                host_optname = darwin_optname;
                return true;
        }
    }

    if (darwin_level == IPPROTO_TCP) {
        host_level = IPPROTO_TCP;
        if (darwin_optname == 0x01) {
            host_optname = TCP_NODELAY;
            return true;
        }
#if defined(TCP_KEEPIDLE)
        if (darwin_optname == 0x10) {
            host_optname = TCP_KEEPIDLE;
            return true;
        }
#endif
        host_optname = darwin_optname;
        return true;
    }

    if (darwin_level == IPPROTO_IPV6) {
        host_level = IPPROTO_IPV6;
        if (darwin_optname == 27 /* Darwin IPV6_V6ONLY */) {
            host_optname = IPV6_V6ONLY;
            return true;
        }
        host_optname = darwin_optname;
        return true;
    }

    host_level = darwin_level;
    host_optname = darwin_optname;
    return true;
}

int darwin_socket(int domain, int type, int protocol) {
    const int fd = ::socket(darwin_domain_to_host(domain), type, protocol);
    if (fd >= 0) {
        set_fd_nosigpipe(fd, false);
    }
    return fd;
}

int darwin_connect(int fd, const void* darwin_addr, socklen_t addrlen) {
    sockaddr_storage host_sa{};
    socklen_t host_len = 0;
    if (!bir::darwin_translate_sockaddr_to_linux(darwin_addr, addrlen, host_sa, host_len)) {
        errno = EINVAL;
        return -1;
    }
    return ::connect(fd, reinterpret_cast<const sockaddr*>(&host_sa), host_len);
}

int darwin_bind(int fd, const void* darwin_addr, socklen_t addrlen) {
    sockaddr_storage host_sa{};
    socklen_t host_len = 0;
    if (!bir::darwin_translate_sockaddr_to_linux(darwin_addr, addrlen, host_sa, host_len)) {
        errno = EINVAL;
        return -1;
    }
    return ::bind(fd, reinterpret_cast<const sockaddr*>(&host_sa), host_len);
}

ssize_t darwin_sendto(int fd,
                      const void* buf,
                      size_t len,
                      int flags,
                      const void* dest_addr,
                      socklen_t addrlen) {
    const int hf = darwin_msg_flags_to_host(flags, fd, true);
    if (!dest_addr) {
        return ::sendto(fd, buf, len, hf, nullptr, 0);
    }
    sockaddr_storage host_sa{};
    socklen_t host_len = 0;
    if (!bir::darwin_translate_sockaddr_to_linux(dest_addr, addrlen, host_sa, host_len)) {
        errno = EINVAL;
        return -1;
    }
    return ::sendto(fd, buf, len, hf, reinterpret_cast<const sockaddr*>(&host_sa), host_len);
}

ssize_t darwin_recvfrom(int fd,
                        void* buf,
                        size_t len,
                        int flags,
                        void* src_addr,
                        socklen_t* addrlen) {
    const int hf = darwin_msg_flags_to_host(flags, fd, false);
    if (!src_addr || !addrlen) {
        return ::recvfrom(fd, buf, len, hf, nullptr, nullptr);
    }
    sockaddr_storage host_sa{};
    socklen_t host_len = static_cast<socklen_t>(sizeof(host_sa));
    const ssize_t rc =
        ::recvfrom(fd, buf, len, hf, reinterpret_cast<sockaddr*>(&host_sa), &host_len);
    if (rc >= 0) {
        host_sockaddr_to_darwin(host_sa, host_len, src_addr, addrlen);
    }
    return rc;
}

int darwin_setsockopt(int fd,
                      int level,
                      int optname,
                      const void* optval,
                      socklen_t optlen) {
    if (level == kDarwinSolSocket && optname == kDarwinSoNoSigpipe) {
        int val = 1;
        if (optval && optlen >= static_cast<socklen_t>(sizeof(int))) {
            std::memcpy(&val, optval, sizeof(int));
        }
        set_fd_nosigpipe(fd, val != 0);
        return 0;
    }

    int host_level = 0;
    int host_optname = 0;
    bool is_noop = false;
    translate_sockopt_level_and_name(level, optname, host_level, host_optname, is_noop);
    if (is_noop) {
        return 0;
    }
    if (level == kDarwinSolSocket &&
        (optname == kDarwinSoSndTimeo || optname == kDarwinSoRcvTimeo) &&
        optval && optlen >= 12) {
        int64_t d_sec = 0;
        int32_t d_usec = 0;
        std::memcpy(&d_sec, optval, sizeof(d_sec));
        std::memcpy(&d_usec, static_cast<const uint8_t*>(optval) + 8, sizeof(d_usec));
        timeval tv{};
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(d_sec);
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>(d_usec);
        return ::setsockopt(fd, host_level, host_optname, &tv, static_cast<socklen_t>(sizeof(tv)));
    }
    return ::setsockopt(fd, host_level, host_optname, optval, optlen);
}

int darwin_getsockopt(int fd,
                      int level,
                      int optname,
                      void* optval,
                      socklen_t* optlen) {
    if (level == kDarwinSolSocket && optname == kDarwinSoNoSigpipe) {
        if (optval && optlen && *optlen >= static_cast<socklen_t>(sizeof(int))) {
            const int val = fd_has_nosigpipe(fd) ? 1 : 0;
            std::memcpy(optval, &val, sizeof(int));
            *optlen = static_cast<socklen_t>(sizeof(int));
        }
        return 0;
    }

    int host_level = 0;
    int host_optname = 0;
    bool is_noop = false;
    translate_sockopt_level_and_name(level, optname, host_level, host_optname, is_noop);
    if (is_noop) {
        if (optval && optlen && *optlen >= static_cast<socklen_t>(sizeof(int))) {
            const int zero = 0;
            std::memcpy(optval, &zero, sizeof(int));
            *optlen = static_cast<socklen_t>(sizeof(int));
        }
        return 0;
    }

    const int rc = ::getsockopt(fd, host_level, host_optname, optval, optlen);
    if (rc == 0 && level == kDarwinSolSocket && optname == kDarwinSoError &&
        optval && optlen && *optlen >= static_cast<socklen_t>(sizeof(int))) {
        int host_err = 0;
        std::memcpy(&host_err, optval, sizeof(int));
        const int darwin_err = bir::linux_errno_to_darwin(host_err);
        std::memcpy(optval, &darwin_err, sizeof(int));
    }
    return rc;
}

int darwin_getsockname(int fd, void* darwin_addr, socklen_t* addrlen) {
    if (!darwin_addr || !addrlen) {
        errno = EFAULT;
        return -1;
    }
    sockaddr_storage host_sa{};
    socklen_t host_len = static_cast<socklen_t>(sizeof(host_sa));
    const int rc = ::getsockname(fd, reinterpret_cast<sockaddr*>(&host_sa), &host_len);
    if (rc == 0) {
        host_sockaddr_to_darwin(host_sa, host_len, darwin_addr, addrlen);
    }
    return rc;
}

int darwin_getpeername(int fd, void* darwin_addr, socklen_t* addrlen) {
    if (!darwin_addr || !addrlen) {
        errno = EFAULT;
        return -1;
    }
    sockaddr_storage host_sa{};
    socklen_t host_len = static_cast<socklen_t>(sizeof(host_sa));
    const int rc = ::getpeername(fd, reinterpret_cast<sockaddr*>(&host_sa), &host_len);
    if (rc == 0) {
        host_sockaddr_to_darwin(host_sa, host_len, darwin_addr, addrlen);
    }
    return rc;
}

int darwin_listen(int fd, int backlog) {
    return ::listen(fd, backlog);
}

int darwin_accept(int fd, void* darwin_addr, socklen_t* addrlen) {
    if (!darwin_addr || !addrlen) {
        return ::accept(fd, nullptr, nullptr);
    }
    sockaddr_storage host_sa{};
    socklen_t host_len = static_cast<socklen_t>(sizeof(host_sa));
    const int client_fd = ::accept(fd, reinterpret_cast<sockaddr*>(&host_sa), &host_len);
    if (client_fd >= 0) {
        host_sockaddr_to_darwin(host_sa, host_len, darwin_addr, addrlen);
        set_fd_nosigpipe(client_fd, false);
    }
    return client_fd;
}

int darwin_shutdown(int fd, int how) {
    return ::shutdown(fd, how);
}

ssize_t darwin_send(int fd, const void* buf, size_t len, int flags) {
    return ::send(fd, buf, len, darwin_msg_flags_to_host(flags, fd, true));
}

ssize_t darwin_recv(int fd, void* buf, size_t len, int flags) {
    return ::recv(fd, buf, len, darwin_msg_flags_to_host(flags, fd, false));
}

// ===========================================================================
// 3. Darwin Mach VM (mach_vm_* / vm_*) & Legacy OSAtomic* Primitives
// ===========================================================================

constexpr int kKernSuccess = 0;
constexpr int kKernInvalidAddress = 1;
constexpr int kKernProtectionFailure = 2;
constexpr int kKernNoSpace = 3;
constexpr int kKernInvalidArgument = 4;

constexpr int kVmFlagsAnywhere = 0x0001;
constexpr int kVmFlagsOverwrite = 0x4000;

uintptr_t g_darwin_vm_page_size = 16384u;
int g_darwin_vm_page_shift = 14;
uintptr_t g_darwin_vm_page_mask = 16383u;

uintptr_t host_page_size() {
    static const uintptr_t kPage = []() -> uintptr_t {
        const long p = ::sysconf(_SC_PAGESIZE);
        return (p > 0) ? static_cast<uintptr_t>(p) : 4096u;
    }();
    return kPage;
}

int darwin_vm_prot_to_host(int vm_prot) {
    int hp = PROT_NONE;
    if (vm_prot & 0x01) hp |= PROT_READ;
    if (vm_prot & 0x02) hp |= PROT_WRITE;
    if (vm_prot & 0x04) hp |= PROT_EXEC;
    return hp;
}

int darwin_mach_vm_allocate(uint32_t target_task,
                            uint64_t* address,
                            uint64_t size,
                            int flags) {
    (void)target_task;
    if (!address) {
        return kKernInvalidArgument;
    }
    if (size == 0) {
        *address = 0;
        return kKernSuccess;
    }

    const uintptr_t page = host_page_size();
    const uint64_t alloc_size = (size + page - 1u) & ~(static_cast<uint64_t>(page) - 1u);
    if (alloc_size == 0 || alloc_size > static_cast<uint64_t>(SIZE_MAX)) {
        return kKernInvalidArgument;
    }

    int mflags = MAP_PRIVATE | MAP_ANONYMOUS;
    void* hint = nullptr;
    const bool fixed_req = (flags & kVmFlagsAnywhere) == 0 && (*address != 0);
    if (fixed_req) {
        const uintptr_t aligned_addr = static_cast<uintptr_t>(*address) & ~(page - 1u);
        hint = reinterpret_cast<void*>(aligned_addr);
        if (flags & kVmFlagsOverwrite) {
            mflags |= MAP_FIXED;
        }
    }

    void* mapped = ::mmap(hint, static_cast<size_t>(alloc_size), PROT_READ | PROT_WRITE, mflags, -1, 0);
    if (mapped == MAP_FAILED) {
        return kKernNoSpace;
    }
    if (fixed_req && (flags & kVmFlagsOverwrite) == 0 && mapped != hint) {
        ::munmap(mapped, static_cast<size_t>(alloc_size));
        return kKernNoSpace;
    }

    *address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mapped));
    return kKernSuccess;
}

int darwin_vm_allocate(uint32_t target_task,
                       uintptr_t* address,
                       size_t size,
                       int flags) {
    if (!address) {
        return kKernInvalidArgument;
    }
    uint64_t addr64 = static_cast<uint64_t>(*address);
    const int kr = darwin_mach_vm_allocate(target_task, &addr64, static_cast<uint64_t>(size), flags);
    if (kr == kKernSuccess) {
        *address = static_cast<uintptr_t>(addr64);
    }
    return kr;
}

int darwin_mach_vm_deallocate(uint32_t target_task,
                              uint64_t address,
                              uint64_t size) {
    (void)target_task;
    if (size == 0) {
        return kKernSuccess;
    }
    const uintptr_t page = host_page_size();
    const uintptr_t start = static_cast<uintptr_t>(address) & ~(page - 1u);
    const uint64_t raw_end = address + size;
    if (raw_end < address) {
        return kKernInvalidArgument;
    }
    const uintptr_t end =
        static_cast<uintptr_t>((raw_end + page - 1u) & ~(static_cast<uint64_t>(page) - 1u));
    if (end <= start) {
        return kKernInvalidArgument;
    }
    const int rc = ::munmap(reinterpret_cast<void*>(start), static_cast<size_t>(end - start));
    return (rc == 0) ? kKernSuccess : kKernInvalidAddress;
}

int darwin_vm_deallocate(uint32_t target_task,
                         uintptr_t address,
                         size_t size) {
    return darwin_mach_vm_deallocate(
        target_task, static_cast<uint64_t>(address), static_cast<uint64_t>(size));
}

int darwin_mach_vm_protect(uint32_t target_task,
                           uint64_t address,
                           uint64_t size,
                           int set_maximum,
                           int new_protection) {
    (void)target_task;
    (void)set_maximum;
    if (size == 0) {
        return kKernSuccess;
    }
    const uintptr_t page = host_page_size();
    const uintptr_t start = static_cast<uintptr_t>(address) & ~(page - 1u);
    const uint64_t raw_end = address + size;
    if (raw_end < address) {
        return kKernInvalidArgument;
    }
    const uintptr_t end =
        static_cast<uintptr_t>((raw_end + page - 1u) & ~(static_cast<uint64_t>(page) - 1u));
    if (end <= start) {
        return kKernInvalidArgument;
    }
    const int rc = ::mprotect(
        reinterpret_cast<void*>(start),
        static_cast<size_t>(end - start),
        darwin_vm_prot_to_host(new_protection));
    if (rc == 0) {
        return kKernSuccess;
    }
    return (errno == EACCES) ? kKernProtectionFailure : kKernInvalidAddress;
}

int darwin_vm_protect(uint32_t target_task,
                      uintptr_t address,
                      size_t size,
                      int set_maximum,
                      int new_protection) {
    return darwin_mach_vm_protect(target_task,
                                  static_cast<uint64_t>(address),
                                  static_cast<uint64_t>(size),
                                  set_maximum,
                                  new_protection);
}

// Legacy Darwin OSAtomic* functions (return NEW value for Add/Inc/Dec; bool for CAS).
int32_t darwin_os_atomic_add32(int32_t amount, volatile int32_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, amount, __ATOMIC_RELAXED);
}

int32_t darwin_os_atomic_add32_barrier(int32_t amount, volatile int32_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, amount, __ATOMIC_SEQ_CST);
}

int32_t darwin_os_atomic_increment32(volatile int32_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, 1, __ATOMIC_RELAXED);
}

int32_t darwin_os_atomic_increment32_barrier(volatile int32_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, 1, __ATOMIC_SEQ_CST);
}

int32_t darwin_os_atomic_decrement32(volatile int32_t* val) {
    if (!val) return 0;
    return __atomic_sub_fetch(val, 1, __ATOMIC_RELAXED);
}

int32_t darwin_os_atomic_decrement32_barrier(volatile int32_t* val) {
    if (!val) return 0;
    return __atomic_sub_fetch(val, 1, __ATOMIC_SEQ_CST);
}

int64_t darwin_os_atomic_add64(int64_t amount, volatile int64_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, amount, __ATOMIC_RELAXED);
}

int64_t darwin_os_atomic_add64_barrier(int64_t amount, volatile int64_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, amount, __ATOMIC_SEQ_CST);
}

int64_t darwin_os_atomic_increment64(volatile int64_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, 1LL, __ATOMIC_RELAXED);
}

int64_t darwin_os_atomic_increment64_barrier(volatile int64_t* val) {
    if (!val) return 0;
    return __atomic_add_fetch(val, 1LL, __ATOMIC_SEQ_CST);
}

int64_t darwin_os_atomic_decrement64(volatile int64_t* val) {
    if (!val) return 0;
    return __atomic_sub_fetch(val, 1LL, __ATOMIC_RELAXED);
}

int64_t darwin_os_atomic_decrement64_barrier(volatile int64_t* val) {
    if (!val) return 0;
    return __atomic_sub_fetch(val, 1LL, __ATOMIC_SEQ_CST);
}

bool darwin_os_atomic_cas32(int32_t old_val, int32_t new_val, volatile int32_t* val) {
    if (!val) return false;
    int32_t expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

bool darwin_os_atomic_cas32_barrier(int32_t old_val, int32_t new_val, volatile int32_t* val) {
    if (!val) return false;
    int32_t expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

bool darwin_os_atomic_cas64(int64_t old_val, int64_t new_val, volatile int64_t* val) {
    if (!val) return false;
    int64_t expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

bool darwin_os_atomic_cas64_barrier(int64_t old_val, int64_t new_val, volatile int64_t* val) {
    if (!val) return false;
    int64_t expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

bool darwin_os_atomic_cas_ptr(void* old_val, void* new_val, void* volatile* val) {
    if (!val) return false;
    void* expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

bool darwin_os_atomic_cas_ptr_barrier(void* old_val, void* new_val, void* volatile* val) {
    if (!val) return false;
    void* expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

bool darwin_os_atomic_cas_long(long old_val, long new_val, volatile long* val) {
    if (!val) return false;
    long expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

bool darwin_os_atomic_cas_long_barrier(long old_val, long new_val, volatile long* val) {
    if (!val) return false;
    long expected = old_val;
    return __atomic_compare_exchange_n(
        val, &expected, new_val, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

void darwin_os_memory_barrier() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

} // namespace

// Close hook for virtual kqueue file descriptors (handles >= 0x400000).
extern "C" int bir_kqueue_close(int kq) {
    std::shared_ptr<KqueueInstance> inst;
    {
        std::lock_guard<std::mutex> lock(g_kq_table_mu);
        auto it = g_kq_table.find(kq);
        if (it == g_kq_table.end()) {
            errno = EBADF;
            return -1;
        }
        inst = std::move(it->second);
        g_kq_table.erase(it);
    }
    if (inst) {
        std::lock_guard<std::mutex> lock(inst->mu);
        inst->closed.store(true, std::memory_order_release);
        inst->knotes.clear();
        inst->generation++;
        inst->cv.notify_all();
    }
    return 0;
}


// ---- Darwin BSD network ABI wrappers (AF_INET6=30, addrinfo/ifaddrs layouts) ----
struct DarwinSincosfRet { float sin_val; float cos_val; };
struct DarwinSincosRet { double sin_val; double cos_val; };
DarwinSincosfRet darwin_sincosf_stret(float x) {
    DarwinSincosfRet r{};
    r.sin_val = ::sinf(x);
    r.cos_val = ::cosf(x);
    return r;
}
DarwinSincosRet darwin_sincos_stret(double x) {
    DarwinSincosRet r{};
    r.sin_val = ::sin(x);
    r.cos_val = ::cos(x);
    return r;
}
void darwin_sincosf(float x, float* s, float* c) {
    if (s) *s = ::sinf(x);
    if (c) *c = ::cosf(x);
}
void darwin_sincos(double x, double* s, double* c) {
    if (s) *s = ::sin(x);
    if (c) *c = ::cos(x);
}

static int darwin_af_to_host(int af) {
    switch (af) {
        case 0: return AF_UNSPEC;
        case 1: return AF_UNIX;
        case 2: return AF_INET;
        case 30: return AF_INET6;
        default: return af;
    }
}
static int host_af_to_darwin(int af) {
    switch (af) {
        case AF_UNSPEC: return 0;
        case AF_UNIX: return 1;
        case AF_INET: return 2;
        case AF_INET6: return 30;
        default: return af;
    }
}

int darwin_inet_pton(int af, const char* src, void* dst) {
    int haf = darwin_af_to_host(af);
    if (haf != AF_INET && haf != AF_INET6) { errno = EAFNOSUPPORT; return -1; }
    return ::inet_pton(haf, src, dst);
}

const char* darwin_inet_ntop(int af, const void* src, char* dst, socklen_t size) {
    int haf = darwin_af_to_host(af);
    if (haf != AF_INET && haf != AF_INET6) { errno = EAFNOSUPPORT; return nullptr; }
    return ::inet_ntop(haf, src, dst, size);
}

int darwin_inet_aton(const char* cp, void* inp) {
    if (!cp || !inp) return 0;
    return ::inet_pton(AF_INET, cp, inp) == 1 ? 1 : 0;
}

struct DarwinAddrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    char* ai_canonname;
    void* ai_addr;
    DarwinAddrinfo* ai_next;
};
static_assert(sizeof(DarwinAddrinfo) == 48u, "Darwin addrinfo layout");

int darwin_getaddrinfo(const char* node, const char* service,
                       const void* darwin_hints, void** darwin_res) {
    if (!darwin_res) return 8;
    *darwin_res = nullptr;
    addrinfo hh{};
    const addrinfo* hp = nullptr;
    if (darwin_hints) {
        const auto* dh = static_cast<const DarwinAddrinfo*>(darwin_hints);
        hh.ai_flags = dh->ai_flags;
        hh.ai_family = darwin_af_to_host(dh->ai_family);
        hh.ai_socktype = dh->ai_socktype;
        hh.ai_protocol = dh->ai_protocol;
        hp = &hh;
    }
    addrinfo* res = nullptr;
    int rc = ::getaddrinfo(node, service, hp, &res);
    if (rc != 0 || !res) {
        // Map common Linux EAI codes to Darwin values.
        switch (rc) {
            case EAI_BADFLAGS: return 1;
            case EAI_AGAIN: return 2;
            case EAI_FAIL: return 3;
            case EAI_FAMILY: return 4;
            case EAI_SOCKTYPE: return 7;
            case EAI_NONAME: return 8;
            case EAI_SERVICE: return 9;
            case EAI_MEMORY: return 10;
            case EAI_SYSTEM: return 11;
            case EAI_OVERFLOW: return 12;
            default: return 8;
        }
    }
    DarwinAddrinfo* head = nullptr;
    DarwinAddrinfo** tail = &head;
    for (const addrinfo* ai = res; ai; ai = ai->ai_next) {
        auto* out = static_cast<DarwinAddrinfo*>(std::calloc(1, sizeof(DarwinAddrinfo)));
        if (!out) continue;
        out->ai_flags = ai->ai_flags;
        out->ai_family = host_af_to_darwin(ai->ai_family);
        out->ai_socktype = ai->ai_socktype;
        out->ai_protocol = ai->ai_protocol;
        if (ai->ai_canonname) out->ai_canonname = ::strdup(ai->ai_canonname);
        if (ai->ai_addr && ai->ai_addrlen > 0) {
            sockaddr_storage ss{};
            size_t n = ai->ai_addrlen < sizeof(ss) ? ai->ai_addrlen : sizeof(ss);
            std::memcpy(&ss, ai->ai_addr, n);
            uint8_t dbuf[128]{};
            socklen_t dlen = static_cast<socklen_t>(sizeof(dbuf));
            host_sockaddr_to_darwin(ss, static_cast<socklen_t>(n), dbuf, &dlen);
            void* daddr = std::malloc(dlen);
            if (daddr) {
                std::memcpy(daddr, dbuf, dlen);
                out->ai_addr = daddr;
                out->ai_addrlen = dlen;
            }
        }
        *tail = out;
        tail = &out->ai_next;
    }
    ::freeaddrinfo(res);
    *darwin_res = head;
    return 0;
}

void darwin_freeaddrinfo(void* list) {
    auto* ai = static_cast<DarwinAddrinfo*>(list);
    while (ai) {
        DarwinAddrinfo* next = ai->ai_next;
        if (ai->ai_canonname) std::free(ai->ai_canonname);
        if (ai->ai_addr) std::free(ai->ai_addr);
        std::free(ai);
        ai = next;
    }
}

int darwin_getifaddrs(void** out) {
    if (!out) return -1;
    *out = nullptr;
    ifaddrs* host = nullptr;
    if (::getifaddrs(&host) != 0 || !host) return -1;
    auto* head = static_cast<ifaddrs*>(std::calloc(1, sizeof(ifaddrs)));
    ifaddrs* tail = head;
    for (const ifaddrs* it = host; it; it = it->ifa_next) {
        ifaddrs* out_if = tail;
        if (tail != head) {
            tail->ifa_next = static_cast<ifaddrs*>(std::calloc(1, sizeof(ifaddrs)));
            out_if = tail->ifa_next;
        }
        if (!out_if) break;
        out_if->ifa_name = it->ifa_name ? ::strdup(it->ifa_name) : nullptr;
        unsigned int flags = it->ifa_flags;
        if (flags & 0x1000u) flags = (flags & ~0x1000u) | 0x8000u; // IFF_MULTICAST
        out_if->ifa_flags = flags;
        auto convert_sa = [&](const sockaddr* src, int slen) -> sockaddr* {
            if (!src) return nullptr;
            sockaddr_storage ss{};
            size_t n = (slen > 0 && static_cast<size_t>(slen) <= sizeof(ss)) ? static_cast<size_t>(slen) : sizeof(sockaddr_in6);
            std::memcpy(&ss, src, n);
            uint8_t dbuf[128]{};
            socklen_t dlen = static_cast<socklen_t>(sizeof(dbuf));
            host_sockaddr_to_darwin(ss, static_cast<socklen_t>(n), dbuf, &dlen);
            auto* dst = static_cast<sockaddr*>(std::malloc(dlen));
            if (dst) std::memcpy(dst, dbuf, dlen);
            return dst;
        };
        out_if->ifa_addr = convert_sa(it->ifa_addr, it->ifa_addr ? 128 : 0);
        out_if->ifa_netmask = convert_sa(it->ifa_netmask, it->ifa_netmask ? 128 : 0);
#if defined(__linux__)
        if (it->ifa_flags & 0x10u) {
            out_if->ifa_ifu.ifu_dstaddr = convert_sa(it->ifa_ifu.ifu_dstaddr, it->ifa_ifu.ifu_dstaddr ? 128 : 0);
        } else {
            out_if->ifa_ifu.ifu_broadaddr = convert_sa(it->ifa_ifu.ifu_broadaddr, it->ifa_ifu.ifu_broadaddr ? 128 : 0);
        }
#else
        if (it->ifa_flags & 0x10u) {
            out_if->ifa_dstaddr = convert_sa(it->ifa_dstaddr, it->ifa_dstaddr ? 128 : 0);
        } else {
            out_if->ifa_broadaddr = convert_sa(it->ifa_broadaddr, it->ifa_broadaddr ? 128 : 0);
        }
#endif
        out_if->ifa_data = nullptr;
        tail = out_if;
    }
    ::freeifaddrs(host);
    *out = head;
    return 0;
}

void darwin_freeifaddrs(void* list) {
    auto* it = static_cast<ifaddrs*>(list);
    while (it) {
        ifaddrs* next = it->ifa_next;
        if (it->ifa_name) std::free(it->ifa_name);
        if (it->ifa_addr) std::free(it->ifa_addr);
        if (it->ifa_netmask) std::free(it->ifa_netmask);
#if defined(__linux__)
        if (it->ifa_ifu.ifu_broadaddr) std::free(it->ifa_ifu.ifu_broadaddr);
#else
        if (it->ifa_broadaddr) std::free(it->ifa_broadaddr);
#endif
        std::free(it);
        it = next;
    }
}

int darwin_poll(pollfd* fds, nfds_t nfds, int timeout) {
    return ::poll(fds, nfds, timeout);
}

int darwin_select(int nfds, fd_set* r, fd_set* w, fd_set* e, timeval* tv) {
    return ::select(nfds, r, w, e, tv);
}

int darwin_ioctl(int fd, unsigned long request, void* arg) {
    // Translate the common Darwin ioctl request numbers used by sockets/streams.
    if (request == 0x8004667eu) request = FIONBIO;       // _IOW('f', 126, int)
    else if (request == 0x4004667fu) request = FIONREAD; // _IOR('f', 127, int)
    else if (request == 0x8004667du) request = FIONBIO;
    return ::ioctl(fd, request, arg);
}

extern "C" void* bir_resolve_kqueue_net_symbol(const char* sym) {
    if (!sym) {
        return nullptr;
    }
    const char* s = sym;
    // dyld_resolver 已剥离一层 Mach-O 前导 '_'；保留 '__' 开头的 C 符号（如 __sincosf_stret）。
    if (s[0] == '_' && s[1] != '_') s = sym + 1;

    // kqueue / kevent
    if (std::strcmp(s, "kqueue") == 0)           return reinterpret_cast<void*>(darwin_kqueue);
    if (std::strcmp(s, "kevent") == 0)           return reinterpret_cast<void*>(darwin_kevent);
    if (std::strcmp(s, "bir_kqueue_close") == 0) return reinterpret_cast<void*>(bir_kqueue_close);
    if (std::strcmp(s, "kevent_close") == 0)     return reinterpret_cast<void*>(bir_kqueue_close);

    // Darwin BSD sockets with sockaddr ABI translation
    if (std::strcmp(s, "socket") == 0)      return reinterpret_cast<void*>(darwin_socket);
    if (std::strcmp(s, "connect") == 0)     return reinterpret_cast<void*>(darwin_connect);
    if (std::strcmp(s, "bind") == 0)        return reinterpret_cast<void*>(darwin_bind);
    if (std::strcmp(s, "sendto") == 0)      return reinterpret_cast<void*>(darwin_sendto);
    if (std::strcmp(s, "recvfrom") == 0)    return reinterpret_cast<void*>(darwin_recvfrom);
    if (std::strcmp(s, "setsockopt") == 0)  return reinterpret_cast<void*>(darwin_setsockopt);
    if (std::strcmp(s, "getsockopt") == 0)  return reinterpret_cast<void*>(darwin_getsockopt);
    if (std::strcmp(s, "getsockname") == 0) return reinterpret_cast<void*>(darwin_getsockname);
    if (std::strcmp(s, "getpeername") == 0) return reinterpret_cast<void*>(darwin_getpeername);
    if (std::strcmp(s, "listen") == 0)      return reinterpret_cast<void*>(darwin_listen);
    if (std::strcmp(s, "accept") == 0)      return reinterpret_cast<void*>(darwin_accept);
    if (std::strcmp(s, "shutdown") == 0)    return reinterpret_cast<void*>(darwin_shutdown);
    if (std::strcmp(s, "send") == 0)        return reinterpret_cast<void*>(darwin_send);
    if (std::strcmp(s, "recv") == 0)        return reinterpret_cast<void*>(darwin_recv);

    // Darwin networking helpers (AF_INET6=30, addrinfo/ifaddrs layout translation)
    if (std::strcmp(s, "inet_pton") == 0)   return reinterpret_cast<void*>(darwin_inet_pton);
    if (std::strcmp(s, "inet_ntop") == 0)   return reinterpret_cast<void*>(darwin_inet_ntop);
    if (std::strcmp(s, "inet_aton") == 0)   return reinterpret_cast<void*>(darwin_inet_aton);
    if (std::strcmp(s, "getaddrinfo") == 0) return reinterpret_cast<void*>(darwin_getaddrinfo);
    if (std::strcmp(s, "freeaddrinfo") == 0) return reinterpret_cast<void*>(darwin_freeaddrinfo);
    if (std::strcmp(s, "getifaddrs") == 0)  return reinterpret_cast<void*>(darwin_getifaddrs);
    if (std::strcmp(s, "freeifaddrs") == 0) return reinterpret_cast<void*>(darwin_freeifaddrs);
    if (std::strcmp(s, "poll") == 0)        return reinterpret_cast<void*>(darwin_poll);
    if (std::strcmp(s, "select") == 0)      return reinterpret_cast<void*>(darwin_select);
    if (std::strcmp(s, "ioctl") == 0)       return reinterpret_cast<void*>(darwin_ioctl);
    if (std::strcmp(s, "__sincosf_stret") == 0) return reinterpret_cast<void*>(darwin_sincosf_stret);
    if (std::strcmp(s, "__sincos_stret") == 0) return reinterpret_cast<void*>(darwin_sincos_stret);
    if (std::strcmp(s, "sincosf") == 0) return reinterpret_cast<void*>(darwin_sincosf);
    if (std::strcmp(s, "sincos") == 0) return reinterpret_cast<void*>(darwin_sincos);
    if (std::strcmp(s, "in6addr_any") == 0) {
        static const uint8_t kAny[16] = {0};
        return const_cast<uint8_t*>(kAny);
    }
    if (std::strcmp(s, "in6addr_loopback") == 0) {
        static const uint8_t kLoop[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        return const_cast<uint8_t*>(kLoop);
    }

    // Darwin Mach VM
    if (std::strcmp(s, "mach_vm_allocate") == 0)   return reinterpret_cast<void*>(darwin_mach_vm_allocate);
    if (std::strcmp(s, "vm_allocate") == 0)        return reinterpret_cast<void*>(darwin_vm_allocate);
    if (std::strcmp(s, "mach_vm_deallocate") == 0) return reinterpret_cast<void*>(darwin_mach_vm_deallocate);
    if (std::strcmp(s, "vm_deallocate") == 0)      return reinterpret_cast<void*>(darwin_vm_deallocate);
    if (std::strcmp(s, "mach_vm_protect") == 0)    return reinterpret_cast<void*>(darwin_mach_vm_protect);
    if (std::strcmp(s, "vm_protect") == 0)         return reinterpret_cast<void*>(darwin_vm_protect);
    if (std::strcmp(s, "vm_page_size") == 0)       return &g_darwin_vm_page_size;
    if (std::strcmp(s, "vm_page_shift") == 0)      return &g_darwin_vm_page_shift;
    if (std::strcmp(s, "vm_page_mask") == 0)       return &g_darwin_vm_page_mask;

    // Darwin legacy OSAtomic* & OSMemoryBarrier
    if (std::strcmp(s, "OSAtomicIncrement32") == 0)              return reinterpret_cast<void*>(darwin_os_atomic_increment32);
    if (std::strcmp(s, "OSAtomicIncrement32Barrier") == 0)       return reinterpret_cast<void*>(darwin_os_atomic_increment32_barrier);
    if (std::strcmp(s, "OSAtomicDecrement32") == 0)              return reinterpret_cast<void*>(darwin_os_atomic_decrement32);
    if (std::strcmp(s, "OSAtomicDecrement32Barrier") == 0)       return reinterpret_cast<void*>(darwin_os_atomic_decrement32_barrier);
    if (std::strcmp(s, "OSAtomicAdd32") == 0)                    return reinterpret_cast<void*>(darwin_os_atomic_add32);
    if (std::strcmp(s, "OSAtomicAdd32Barrier") == 0)             return reinterpret_cast<void*>(darwin_os_atomic_add32_barrier);
    if (std::strcmp(s, "OSAtomicIncrement64") == 0)              return reinterpret_cast<void*>(darwin_os_atomic_increment64);
    if (std::strcmp(s, "OSAtomicIncrement64Barrier") == 0)       return reinterpret_cast<void*>(darwin_os_atomic_increment64_barrier);
    if (std::strcmp(s, "OSAtomicDecrement64") == 0)              return reinterpret_cast<void*>(darwin_os_atomic_decrement64);
    if (std::strcmp(s, "OSAtomicDecrement64Barrier") == 0)       return reinterpret_cast<void*>(darwin_os_atomic_decrement64_barrier);
    if (std::strcmp(s, "OSAtomicAdd64") == 0)                    return reinterpret_cast<void*>(darwin_os_atomic_add64);
    if (std::strcmp(s, "OSAtomicAdd64Barrier") == 0)             return reinterpret_cast<void*>(darwin_os_atomic_add64_barrier);
    if (std::strcmp(s, "OSAtomicCompareAndSwap32") == 0)         return reinterpret_cast<void*>(darwin_os_atomic_cas32);
    if (std::strcmp(s, "OSAtomicCompareAndSwap32Barrier") == 0)  return reinterpret_cast<void*>(darwin_os_atomic_cas32_barrier);
    if (std::strcmp(s, "OSAtomicCompareAndSwap64") == 0)         return reinterpret_cast<void*>(darwin_os_atomic_cas64);
    if (std::strcmp(s, "OSAtomicCompareAndSwap64Barrier") == 0)  return reinterpret_cast<void*>(darwin_os_atomic_cas64_barrier);
    if (std::strcmp(s, "OSAtomicCompareAndSwapPtr") == 0)        return reinterpret_cast<void*>(darwin_os_atomic_cas_ptr);
    if (std::strcmp(s, "OSAtomicCompareAndSwapPtrBarrier") == 0) return reinterpret_cast<void*>(darwin_os_atomic_cas_ptr_barrier);
    if (std::strcmp(s, "OSAtomicCompareAndSwapInt") == 0)        return reinterpret_cast<void*>(darwin_os_atomic_cas32);
    if (std::strcmp(s, "OSAtomicCompareAndSwapIntBarrier") == 0) return reinterpret_cast<void*>(darwin_os_atomic_cas32_barrier);
    if (std::strcmp(s, "OSAtomicCompareAndSwapLong") == 0)       return reinterpret_cast<void*>(darwin_os_atomic_cas_long);
    if (std::strcmp(s, "OSAtomicCompareAndSwapLongBarrier") == 0)return reinterpret_cast<void*>(darwin_os_atomic_cas_long_barrier);
    if (std::strcmp(s, "OSMemoryBarrier") == 0)                  return reinterpret_cast<void*>(darwin_os_memory_barrier);

    return nullptr;
}
