// 极薄 Android NDK JNI 桥（libbir_android.so）：
// 将 Android SurfaceView / MotionEvent / AAudio 与 .ipa 导入操作桥接到纯 C++20 iOS Wine 核心（core/）
#include "bir/automation.h"
#include "bir/display.h"
#include "bir/diag.h"
#include "bir/ipa.h"
#include "bir/macho.h"
#include "bir/objc.h"
#include "bir/runtime.h"

#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <jni.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "bir_android", __VA_ARGS__)

namespace {

struct HostBuf { AHardwareBuffer* ahb = nullptr; int fd = -1; void* ptr = nullptr; size_t sz = 0; uint32_t w = 0, h = 0, st = 0; };
struct HostState {
    std::mutex mu;
    ANativeWindow* win = nullptr;
    ASurfaceControl* root = nullptr;
    ASurfaceControl* layers[BIR_DISP_MAX_LAYERS]{};
    int lfd = -1;
    pthread_t th{};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> frames{0};
    int32_t w = 1080, h = 2400;
    uint64_t next_id = 1;
    std::unordered_map<uint64_t, HostBuf> bufs;
} g;

void detach_locked() {
    ASurfaceTransaction* tx = nullptr;
    for (uint32_t i = 0; i < BIR_DISP_MAX_LAYERS; i++) {
        if (!g.layers[i]) continue;
        if (!tx) tx = ASurfaceTransaction_create();
        ASurfaceTransaction_reparent(tx, g.layers[i], nullptr);
        ASurfaceControl_release(g.layers[i]);
        g.layers[i] = nullptr;
    }
    if (tx) { ASurfaceTransaction_apply(tx); ASurfaceTransaction_delete(tx); }
    if (g.root) { ASurfaceControl_release(g.root); g.root = nullptr; }
    if (g.win) { ANativeWindow_release(g.win); g.win = nullptr; }
}

bool send_fd(int fd, const BirDispMsg& m, int pfd) {
    iovec iov{const_cast<BirDispMsg*>(&m), BIR_DISP_HEAD_SIZE};
    msghdr mh{}; mh.msg_iov = &iov; mh.msg_iovlen = 1;
    char cb[CMSG_SPACE(sizeof(int))]{};
    if (pfd >= 0) {
        mh.msg_control = cb; mh.msg_controllen = sizeof(cb);
        cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pfd, sizeof(int));
    }
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t)BIR_DISP_HEAD_SIZE;
}

void* host_loop(void*) {
    while (g.running.load()) {
        int cfd = accept(g.lfd, nullptr, nullptr);
        if (cfd < 0) break;
        BirDispMsg m{};
        while (g.running.load() && recv(cfd, &m, sizeof(m), 0) >= (ssize_t)BIR_DISP_HEAD_SIZE) {
            if (m.op == BIR_OP_DISPLAY) {
                BirDispMsg h{}; h.abi_version = BIR_DISP_ABI_VERSION; h.op = BIR_OP_HELLO; h.width = g.w; h.height = g.h;
                send_fd(cfd, h, -1);
            } else if (m.op == BIR_OP_ALLOC && m.width > 0 && m.height > 0) {
                uint32_t st = bir_row_stride((uint32_t)m.width * 4u);
                size_t sz = (size_t)st * (size_t)m.height;
                AHardwareBuffer_Desc d{(uint32_t)m.width, (uint32_t)m.height, 1, AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                                       AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 0, 0, 0};
                AHardwareBuffer* ahb = nullptr;
                int mfd = (int)syscall(SYS_memfd_create, "bir", 1);
                void* ptr = (mfd >= 0 && ftruncate(mfd, (off_t)sz) == 0)
                    ? mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0) : MAP_FAILED;
                BirDispMsg r{}; r.abi_version = BIR_DISP_ABI_VERSION; r.op = BIR_OP_ALLOC;
                if (AHardwareBuffer_allocate(&d, &ahb) == 0 && ahb && ptr != MAP_FAILED) {
                    std::lock_guard<std::mutex> lk(g.mu);
                    uint64_t bid = g.next_id++;
                    g.bufs[bid] = {ahb, mfd, ptr, sz, (uint32_t)m.width, (uint32_t)m.height, st};
                    r.buffer_id = bid; r.stride = st;
                    send_fd(cfd, r, mfd);
                } else {
                    if (ptr != MAP_FAILED) munmap(ptr, sz);
                    if (mfd >= 0) close(mfd);
                    if (ahb) AHardwareBuffer_release(ahb);
                    send_fd(cfd, r, -1);
                }
            } else if (m.op == BIR_OP_SHOW && m.layer_count > 0) {
                {
                    std::lock_guard<std::mutex> lk(g.mu);
                    auto it = g.bufs.find(m.layers[0].buffer_id);
                    if (g.layers[0] && it != g.bufs.end()) {
                        void* bits = nullptr;
                        if (AHardwareBuffer_lock(it->second.ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &bits) == 0 && bits) {
                            AHardwareBuffer_Desc d{}; AHardwareBuffer_describe(it->second.ahb, &d);
                            for (uint32_t y = 0; y < it->second.h; y++) {
                                memcpy(static_cast<uint8_t*>(bits) + (size_t)y * d.stride * 4u,
                                       static_cast<uint8_t*>(it->second.ptr) + (size_t)y * it->second.st,
                                       it->second.w * 4u);
                            }
                            AHardwareBuffer_unlock(it->second.ahb, nullptr);
                        }
                        ASurfaceTransaction* tx = ASurfaceTransaction_create();
                        ASurfaceTransaction_setBuffer(tx, g.layers[0], it->second.ahb, -1);
                        ASurfaceTransaction_setVisibility(tx, g.layers[0], ASURFACE_TRANSACTION_VISIBILITY_SHOW);
                        ASurfaceTransaction_apply(tx);
                        ASurfaceTransaction_delete(tx);
                    }
                }
                g.frames.fetch_add(1);
                BirDispMsg dn{}; dn.abi_version = BIR_DISP_ABI_VERSION; dn.op = BIR_OP_DONE; dn.seq = m.seq;
                send_fd(cfd, dn, -1);
            } else if (m.op == BIR_OP_FREE) {
                std::lock_guard<std::mutex> lk(g.mu);
                auto it = g.bufs.find(m.buffer_id);
                if (it != g.bufs.end()) {
                    munmap(it->second.ptr, it->second.sz); close(it->second.fd); AHardwareBuffer_release(it->second.ahb);
                    g.bufs.erase(it);
                }
            }
        }
        close(cfd);
    }
    return nullptr;
}

// 安装进度快照（"<percent>|<stage>|<stage_count>|<detail>"）
std::mutex g_install_prog_mu;
std::string g_install_prog = "0|0|6|";

std::string sanitize_progress_detail(const std::string& in) {
    std::string out = in;
    for (char& c : out) {
        if (c == '|') c = '/';
        else if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    }
    return out;
}

void install_progress_cb(const bir::IpaInstallProgress& p, void*) {
    std::string snap = std::to_string(p.percent) + "|" + std::to_string(p.stage) + "|" +
                       std::to_string(p.stage_count) + "|" + sanitize_progress_detail(p.detail);
    std::lock_guard<std::mutex> lk(g_install_prog_mu);
    g_install_prog = std::move(snap);
}

// ---------------------------------------------------------------------------
// 自动化测试控制通道（debug 构建启用：adb forward tcp:PORT localabstract:bir_ctl）
// 行协议：命令一行，回包一行 JSON；IMPORT 在 READY 后跟原始 IPA 字节。
// ---------------------------------------------------------------------------
std::mutex g_auto_mu;
std::string g_files_base;
std::atomic<bool> g_auto_started{false};
std::atomic<bool> g_session_running{false};
std::atomic<int> g_session_rc{-999};
pthread_t g_auto_thread{};

std::string json_escape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 16);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", (unsigned)c);
                    out += b;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool send_all_fd(int fd, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

bool send_reply(int fd, const std::string& json) {
    std::string line = json;
    line.push_back('\n');
    return send_all_fd(fd, line.data(), line.size());
}

bool recv_exact_fd(int fd, void* dst, size_t len, int timeout_ms) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t off = 0;
    if (timeout_ms > 0) {
        timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    while (off < len) {
        ssize_t n = recv(fd, p + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    if (timeout_ms > 0) {
        timeval tv{0, 0};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    return true;
}

bool read_line_fd(int fd, std::string& out, size_t max_len) {
    out.clear();
    while (out.size() < max_len) {
        char c = 0;
        ssize_t n = recv(fd, &c, 1, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return !out.empty();
        if (c == '\n') return true;
        if (c == '\r') continue;
        out.push_back(c);
    }
    return true;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string make_import_reply(bool ok, const bir::InstalledIpaMeta& meta, const std::string& err) {
    std::string out = "{\"ok\":";
    out += ok ? "true" : "false";
    if (ok) {
        out += ",\"bundle_id\":\"" + json_escape(meta.bundle_id) + "\"";
        out += ",\"label\":\"" + json_escape(meta.label) + "\"";
        out += ",\"version\":\"" + json_escape(meta.version) + "\"";
        out += ",\"min_ios\":\"" + json_escape(meta.min_ios) + "\"";
        out += ",\"macho_path\":\"" + json_escape(meta.macho_host_path) + "\"";
        out += ",\"icon_path\":\"" + json_escape(meta.icon_host_path) + "\"";
    } else {
        out += ",\"error\":\"" + json_escape(err) + "\"";
    }
    out += "}";
    return out;
}

void handle_automation_client(int fd) {
    std::string line;
    while (read_line_fd(fd, line, 1 << 20)) {
        if (line.empty()) continue;
        const size_t sp = line.find(' ');
        const std::string cmd = lower_ascii(sp == std::string::npos ? line : line.substr(0, sp));
        const std::string args = (sp == std::string::npos) ? std::string() : line.substr(sp + 1);

        if (cmd == "ping") {
            std::string r = "{\"ok\":true,\"service\":\"bir-automation\",\"version\":\"" +
                            json_escape(bir_runtime_version()) + "\"}";
            send_reply(fd, r);
        } else if (cmd == "status") {
            std::string r = "{\"ok\":true,\"frames\":" + std::to_string(g.frames.load()) +
                            ",\"session_running\":" + (g_session_running.load() ? "true" : "false") +
                            ",\"session_rc\":" + std::to_string(g_session_rc.load()) +
                            ",\"display_ready\":" + (g.running.load() ? "true" : "false") + "}";
            send_reply(fd, r);
        } else if (cmd == "ui_dump") {
            send_reply(fd, bir::uikit_cached_tree_json());
        } else if (cmd == "tap") {
            int x = 0, y = 0;
            if (sscanf(args.c_str(), "%d %d", &x, &y) == 2) {
                const bool began = bir::uikit_dispatch_touch_event(0, x, y);
                const bool handled = bir::uikit_dispatch_touch_event(2, x, y);
                std::string r = "{\"ok\":true,\"x\":" + std::to_string(x) +
                                ",\"y\":" + std::to_string(y) +
                                ",\"began\":" + (began ? "true" : "false") +
                                ",\"handled\":" + (handled ? "true" : "false") + "}";
                send_reply(fd, r);
            } else {
                send_reply(fd, "{\"ok\":false,\"error\":\"usage: TAP x y\"}");
            }
        } else if (cmd == "touch") {
            int phase = 0, x = 0, y = 0;
            if (sscanf(args.c_str(), "%d %d %d", &phase, &x, &y) == 3) {
                bool hit = bir::uikit_dispatch_touch_event(phase, x, y);
                send_reply(fd, std::string("{\"ok\":true,\"hit\":") + (hit ? "true" : "false") + "}");
            } else {
                send_reply(fd, "{\"ok\":false,\"error\":\"usage: TOUCH phase x y\"}");
            }
        } else if (cmd == "swipe") {
            int x1 = 0, y1 = 0, x2 = 0, y2 = 0, steps = 8, ms = 160;
            if (sscanf(args.c_str(), "%d %d %d %d %d %d", &x1, &y1, &x2, &y2, &steps, &ms) >= 4) {
                if (steps < 1) steps = 1;
                if (steps > 120) steps = 120;
                if (ms < 1) ms = 1;
                const int step_us = (ms * 1000) / steps;
                bir::uikit_dispatch_touch_event(0, x1, y1);
                for (int i = 1; i < steps; ++i) {
                    const int x = x1 + (x2 - x1) * i / steps;
                    const int y = y1 + (y2 - y1) * i / steps;
                    bir::uikit_dispatch_touch_event(1, x, y);
                    usleep(step_us > 0 ? step_us : 1000);
                }
                const bool handled = bir::uikit_dispatch_touch_event(2, x2, y2);
                send_reply(fd, std::string("{\"ok\":true,\"handled\":") + (handled ? "true" : "false") + "}");
            } else {
                send_reply(fd, "{\"ok\":false,\"error\":\"usage: SWIPE x1 y1 x2 y2 [steps ms]\"}");
            }
        } else if (cmd == "text") {
            bir::uikit_dispatch_text(args.c_str());
            send_reply(fd, "{\"ok\":true}");
        } else if (cmd == "tail") {
            int n = 8192;
            sscanf(args.c_str(), "%d", &n);
            if (n < 256) n = 256;
            if (n > (1 << 20)) n = 1 << 20;
            std::vector<char> buf((size_t)n + 1, 0);
            size_t got = bir_diag_tail(buf.data(), (size_t)n + 1);
            std::string r = "{\"ok\":true,\"log\":\"" +
                            json_escape(std::string(buf.data(), got)) + "\"}";
            send_reply(fd, r);
        } else if (cmd == "quit") {
            bir::uikit_request_quit();
            send_reply(fd, "{\"ok\":true}");
        } else if (cmd == "import") {
            // IMPORT <space> <size> -> READY，随后发送原始字节，最后回 JSON
            char spbuf[64] = {};
            long long size = 0;
            if (sscanf(args.c_str(), "%63s %lld", spbuf, &size) != 2) {
                send_reply(fd, "{\"ok\":false,\"error\":\"usage: IMPORT space size\"}");
                continue;
            }
            std::string space(spbuf);
            if (size <= 0 || size > (2LL << 30)) {
                send_reply(fd, "{\"ok\":false,\"error\":\"bad size\"}");
                continue;
            }
            std::string base;
            {
                std::lock_guard<std::mutex> lk(g_auto_mu);
                base = g_files_base;
            }
            const std::string dst = base + "/e2e_import.ipa";
            send_all_fd(fd, "READY\n", 6);
            int outfd = open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            bool io_ok = outfd >= 0;
            std::vector<char> chunk(1 << 16);
            long long remain = size;
            while (io_ok && remain > 0) {
                const size_t want = (size_t)((remain < (long long)chunk.size()) ? remain : (long long)chunk.size());
                if (!recv_exact_fd(fd, chunk.data(), want, 120000)) { io_ok = false; break; }
                size_t written = 0;
                while (written < want) {
                    ssize_t w = write(outfd, chunk.data() + written, want - written);
                    if (w < 0) { if (errno == EINTR) continue; io_ok = false; break; }
                    written += (size_t)w;
                }
                remain -= (long long)want;
            }
            if (outfd >= 0) close(outfd);
            if (!io_ok) {
                send_reply(fd, "{\"ok\":false,\"error\":\"ipa transfer failed\"}");
                continue;
            }
            bir::InstalledIpaMeta meta{};
            std::string err, err_code;
            bir_diag_log(BIR_DIAG_INFO, "automation", "import start space=%s size=%lld", space.c_str(), size);
            bool ok = bir::install_ipa_into_space_ex(base, space, dst, meta, err, err_code, nullptr, nullptr);
            if (!ok && !err.empty() && err_code.empty()) { /* keep err */ }
            if (ok) {
                bir_diag_log(BIR_DIAG_INFO, "automation", "import done bundle_id=%s", meta.bundle_id.c_str());
            } else {
                bir_diag_log(BIR_DIAG_ERROR, "automation", "import failed code=%s err=%s",
                             err_code.c_str(), err.c_str());
            }
            send_reply(fd, make_import_reply(ok, meta, err.empty() ? err_code : err));
        } else if (cmd == "import_local") {
            std::string space = args.empty() ? "default" : args;
            std::string base;
            {
                std::lock_guard<std::mutex> lk(g_auto_mu);
                base = g_files_base;
            }
            const std::string src = base + "/e2e_import.ipa";
            bir::InstalledIpaMeta meta{};
            std::string err, err_code;
            bool ok = bir::install_ipa_into_space_ex(base, space, src, meta, err, err_code, nullptr, nullptr);
            if (ok) {
                bir_diag_log(BIR_DIAG_INFO, "automation", "reimport done bundle_id=%s", meta.bundle_id.c_str());
            } else {
                bir_diag_log(BIR_DIAG_ERROR, "automation", "reimport failed code=%s err=%s",
                             err_code.c_str(), err.c_str());
            }
            send_reply(fd, make_import_reply(ok, meta, err.empty() ? err_code : err));
        } else if (cmd == "apps") {
            std::string base;
            {
                std::lock_guard<std::mutex> lk(g_auto_mu);
                base = g_files_base;
            }
            std::string space = args.empty() ? "default" : args;
            auto apps = bir::list_space_apps(base, space);
            std::string r = "{\"ok\":true,\"apps\":[";
            for (size_t i = 0; i < apps.size(); ++i) {
                if (i) r += ",";
                r += "{\"bundle_id\":\"" + json_escape(apps[i].bundle_id) +
                     "\",\"label\":\"" + json_escape(apps[i].label) +
                     "\",\"version\":\"" + json_escape(apps[i].version) +
                     "\",\"macho_path\":\"" + json_escape(apps[i].macho_host_path) + "\"}";
            }
            r += "]}";
            send_reply(fd, r);
        } else {
            send_reply(fd, "{\"ok\":false,\"error\":\"unknown command\"}");
        }
    }
}

void* automation_loop(void*) {
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) return nullptr;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const char* name = "bir_ctl";
    const size_t nlen = strlen(name);
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name, nlen);
    socklen_t alen = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + nlen);
    if (bind(lfd, reinterpret_cast<sockaddr*>(&addr), alen) != 0 || listen(lfd, 4) != 0) {
        close(lfd);
        return nullptr;
    }
    LOGI("Berry automation control socket ready (bir_ctl)");
    for (;;) {
        int cfd = accept(lfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        handle_automation_client(cfd);
        close(cfd);
    }
    close(lfd);
    return nullptr;
}

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_version(JNIEnv* env, jclass) {
    return env->NewStringUTF(bir_runtime_version());
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_startAutomation(
    JNIEnv* env, jclass, jstring jBaseDir) {
    if (jBaseDir) {
        const char* b = env->GetStringUTFChars(jBaseDir, nullptr);
        if (b) {
            std::lock_guard<std::mutex> lk(g_auto_mu);
            g_files_base = b;
            env->ReleaseStringUTFChars(jBaseDir, b);
        }
    }
    bool expected = false;
    if (!g_auto_started.compare_exchange_strong(expected, true)) return;
    if (pthread_create(&g_auto_thread, nullptr, automation_loop, nullptr) == 0) {
        pthread_detach(g_auto_thread);
    } else {
        g_auto_started.store(false);
    }
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_BirNative_startDisplay(
    JNIEnv* env, jclass, jstring jSpace, jint w, jint h) {
    if (g.running.load()) return JNI_TRUE;
    const char* s = env->GetStringUTFChars(jSpace, nullptr);
    std::string nm = std::string("bir_disp_") + (s ? s : "default");
    if (s) env->ReleaseStringUTFChars(jSpace, s);
    g.lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (g.lfd < 0) return JNI_FALSE;
    sockaddr_un a{}; a.sun_family = AF_UNIX; a.sun_path[0] = '\0'; memcpy(a.sun_path + 1, nm.c_str(), nm.size());
    if (bind(g.lfd, reinterpret_cast<sockaddr*>(&a), (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + nm.size())) != 0 ||
        listen(g.lfd, 8) != 0) { close(g.lfd); return JNI_FALSE; }
    g.w = w; g.h = h; g.running.store(true);
    pthread_create(&g.th, nullptr, host_loop, nullptr);
    LOGI("Berry iOS Wine Android display host ready (%dx%d)", w, h);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_attachSurface(JNIEnv* env, jclass, jobject surf) {
    ANativeWindow* nw = surf ? ANativeWindow_fromSurface(env, surf) : nullptr;
    std::lock_guard<std::mutex> lk(g.mu);
    detach_locked();
    g.win = nw;
    if (nw) {
        g.root = ASurfaceControl_createFromWindow(nw, "bir_root");
        if (g.root) g.layers[0] = ASurfaceControl_create(g.root, "bir_layer_0");
    }
}

extern "C" void bir_diag_install_thread_altstack(void);

JNIEXPORT jint JNICALL Java_com_berry_iparuntime_BirNative_runMachO(
    JNIEnv* env, jclass, jstring jPath, jstring jSpace, jstring jDataDir) {
    bir_diag_install_thread_altstack();
    const char* p = env->GetStringUTFChars(jPath, nullptr);
    const char* sp = env->GetStringUTFChars(jSpace, nullptr);
    const char* dd = env->GetStringUTFChars(jDataDir, nullptr);
    bir_diag_log(BIR_DIAG_INFO, "session", "runMachO start path=%s space=%s",
                 p ? p : "", sp ? sp : "");
    BirRuntimeConfig cfg{sp, p, dd, ""};
    bir_runtime_init(&cfg);
    char* av[2] = {const_cast<char*>(p), nullptr};
    g_session_rc.store(-998);
    g_session_running.store(true);
    int rc = bir_runtime_exec_macho(p, 1, av);
    g_session_running.store(false);
    g_session_rc.store(rc);
    bir_diag_log(BIR_DIAG_INFO, "session", "runMachO returned rc=%d", rc);
    bir_diag_session_end(rc);
    env->ReleaseStringUTFChars(jPath, p);
    env->ReleaseStringUTFChars(jSpace, sp);
    env->ReleaseStringUTFChars(jDataDir, dd);
    return rc;
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_installIpa(
    JNIEnv* env, jclass, jstring jBaseDir, jstring jSpace, jstring jIpaPath) {
    const char* b = env->GetStringUTFChars(jBaseDir, nullptr);
    const char* s = env->GetStringUTFChars(jSpace, nullptr);
    const char* p = env->GetStringUTFChars(jIpaPath, nullptr);
    bir::InstalledIpaMeta meta{};
    std::string err;
    bool ok = bir::install_ipa_into_space(b ? b : "", s ? s : "default", p ? p : "", meta, err);
    env->ReleaseStringUTFChars(jBaseDir, b);
    env->ReleaseStringUTFChars(jSpace, s);
    env->ReleaseStringUTFChars(jIpaPath, p);
    std::string res = ok
        ? ("OK|" + meta.bundle_id + "|" + meta.label + "|" + meta.version + "|" + meta.min_ios + "|" + meta.macho_host_path + "|" + meta.icon_host_path)
        : ("ERR|" + err);
    return env->NewStringUTF(res.c_str());
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_installIpaTracked(
    JNIEnv* env, jclass, jstring jBaseDir, jstring jSpace, jstring jIpaPath) {
    {
        std::lock_guard<std::mutex> lk(g_install_prog_mu);
        g_install_prog = "0|0|6|";
    }
    const char* b = env->GetStringUTFChars(jBaseDir, nullptr);
    const char* s = env->GetStringUTFChars(jSpace, nullptr);
    const char* p = env->GetStringUTFChars(jIpaPath, nullptr);
    bir_diag_log(BIR_DIAG_INFO, "import", "install start space=%s ipa=%s",
                 s ? s : "default", p ? p : "");
    bir::InstalledIpaMeta meta{};
    std::string err, err_code;
    bool ok = bir::install_ipa_into_space_ex(
        b ? b : "", s ? s : "default", p ? p : "", meta, err, err_code,
        install_progress_cb, nullptr);
    if (ok) {
        bir_diag_log(BIR_DIAG_INFO, "import", "install done result=OK bundle_id=%s version=%s label=%s",
                     meta.bundle_id.c_str(), meta.version.c_str(), meta.label.c_str());
    } else {
        bir_diag_log(BIR_DIAG_ERROR, "import", "install failed result=ERR err_code=%s detail=%s",
                     err_code.empty() ? "UNKNOWN" : err_code.c_str(),
                     err.empty() ? "(none)" : err.c_str());
    }
    if (b) env->ReleaseStringUTFChars(jBaseDir, b);
    if (s) env->ReleaseStringUTFChars(jSpace, s);
    if (p) env->ReleaseStringUTFChars(jIpaPath, p);
    std::string res;
    if (ok) {
        res = "OK|" + meta.bundle_id + "|" + meta.label + "|" + meta.version + "|" + meta.min_ios + "|" +
              (meta.is_arm64e ? "arm64e" : "arm64") + "|" + meta.macho_host_path + "|" + meta.icon_host_path;
    } else {
        res = "ERR|" + (err_code.empty() ? std::string("UNKNOWN") : err_code) + "|" + err;
    }
    return env->NewStringUTF(res.c_str());
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_installProgress(JNIEnv* env, jclass) {
    std::string snap;
    {
        std::lock_guard<std::mutex> lk(g_install_prog_mu);
        snap = g_install_prog;
    }
    return env->NewStringUTF(snap.c_str());
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_listApps(
    JNIEnv* env, jclass, jstring jBaseDir, jstring jSpace) {
    const char* b = env->GetStringUTFChars(jBaseDir, nullptr);
    const char* s = env->GetStringUTFChars(jSpace, nullptr);
    auto apps = bir::list_space_apps(b ? b : "", s ? s : "default");
    env->ReleaseStringUTFChars(jBaseDir, b);
    env->ReleaseStringUTFChars(jSpace, s);
    std::string out;
    for (const auto& a : apps) {
        out += a.bundle_id + "|" + a.label + "|" + a.version + "|" + a.min_ios + "|" + a.macho_host_path + "|" + a.icon_host_path + "\n";
    }
    return env->NewStringUTF(out.c_str());
}

JNIEXPORT jlong JNICALL Java_com_berry_iparuntime_BirNative_presentedFrames(JNIEnv*, jclass) {
    return (jlong)g.frames.load(std::memory_order_acquire);
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_BirNative_sendTouch(JNIEnv*, jclass, jint x, jint y) {
    return bir::uikit_dispatch_touch((int)x, (int)y) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_BirNative_sendTouchPhase(
    JNIEnv*, jclass, jint phase, jint x, jint y) {
    return bir::uikit_dispatch_touch_event((int)phase, (int)x, (int)y) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_setStubMissing(
    JNIEnv*, jclass, jboolean enabled) {
    setenv("BIR_STUB_MISSING", enabled ? "1" : "0", 1);
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_gpuName(JNIEnv* env, jclass) {
    auto createDev = reinterpret_cast<void* (*)()>(bir_resolve_metal_symbol("MTLCreateSystemDefaultDevice"));
    void* dev = createDev ? createDev() : nullptr;
    if (!dev) {
        bir_runtime_init(nullptr);
        dev = createDev ? createDev() : nullptr;
    }
    const char* gpu = "Vulkan / Software";
    if (dev) {
        if (void* nameImp = bir_objc_lookup_imp(dev, "name")) {
            void* nsName = reinterpret_cast<void* (*)(void*, const char*)>(nameImp)(dev, "name");
            const char* cstr = bir::nsstring_to_cstr(nsName);
            if (cstr && cstr[0] != '\0') gpu = cstr;
        }
    }
    return env->NewStringUTF(gpu);
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_sendText(JNIEnv* env, jclass, jstring jText) {
    if (!jText) return;
    const char* s = env->GetStringUTFChars(jText, nullptr);
    if (s) {
        bir::uikit_dispatch_text(s);
        env->ReleaseStringUTFChars(jText, s);
    }
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_requestQuit(JNIEnv*, jclass) {
    bir::uikit_request_quit();
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_updateMotion(
    JNIEnv*, jclass, jfloat ax, jfloat ay, jfloat az, jfloat gx, jfloat gy, jfloat gz) {
    bir::motion_update_accel(static_cast<double>(ax), static_cast<double>(ay), static_cast<double>(az));
    bir::motion_update_gyro(static_cast<double>(gx), static_cast<double>(gy), static_cast<double>(gz));
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_BirNative_clearAppData(
    JNIEnv* env, jclass, jstring jBaseDir, jstring jSpace, jstring jBundle) {
    const char* b = env->GetStringUTFChars(jBaseDir, nullptr);
    const char* s = env->GetStringUTFChars(jSpace, nullptr);
    const char* id = env->GetStringUTFChars(jBundle, nullptr);
    bool ok = bir::clear_space_app_data(b ? b : "", s ? s : "default", id ? id : "");
    env->ReleaseStringUTFChars(jBaseDir, b);
    env->ReleaseStringUTFChars(jSpace, s);
    env->ReleaseStringUTFChars(jBundle, id);
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_BirNative_uninstallApp(
    JNIEnv* env, jclass, jstring jBaseDir, jstring jSpace, jstring jBundle) {
    const char* b = env->GetStringUTFChars(jBaseDir, nullptr);
    const char* s = env->GetStringUTFChars(jSpace, nullptr);
    const char* id = env->GetStringUTFChars(jBundle, nullptr);
    bool ok = bir::uninstall_space_app(b ? b : "", s ? s : "default", id ? id : "");
    env->ReleaseStringUTFChars(jBaseDir, b);
    env->ReleaseStringUTFChars(jSpace, s);
    env->ReleaseStringUTFChars(jBundle, id);
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_auditMachO(
    JNIEnv* env, jclass, jstring jPath) {
    if (!jPath) return env->NewStringUTF("ERR|empty path");
    const char* p = env->GetStringUTFChars(jPath, nullptr);
    std::string path = p ? p : "";
    if (p) env->ReleaseStringUTFChars(jPath, p);

    bir_runtime_init(nullptr);
    bir::MachOAuditReport rep = bir::audit_file_path(path);
    if (!rep.ok) {
        std::string err = "ERR|" + (rep.error.empty() ? std::string("audit failed") : rep.error);
        return env->NewStringUTF(err.c_str());
    }

    const size_t resolved = rep.resolved_symbols.size();
    const size_t total = resolved + rep.missing_symbols.size();
    std::string missing_csv;
    for (size_t i = 0; i < rep.missing_symbols.size(); ++i) {
        if (i > 0) missing_csv.push_back(',');
        missing_csv += rep.missing_symbols[i];
    }
    std::string out = "OK|" + rep.arch + "|" + rep.min_ios + "|" +
                      (rep.is_encrypted ? "1" : "0") + "|" +
                      std::to_string(resolved) + "|" + std::to_string(total) + "|" +
                      missing_csv;
    return env->NewStringUTF(out.c_str());
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_diagInit(
    JNIEnv* env, jclass, jstring jPath) {
    const char* p = jPath ? env->GetStringUTFChars(jPath, nullptr) : nullptr;
    std::string path = p ? p : "";
    if (p) env->ReleaseStringUTFChars(jPath, p);
    bir_diag_init(path.c_str());
    bir_diag_install_crash_handlers();
    bir_diag_log(BIR_DIAG_INFO, "jni", "diagInit path=%s", path.c_str());
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_BirNative_diagLog(
    JNIEnv* env, jclass, jint level, jstring jTag, jstring jMsg) {
    const char* t = jTag ? env->GetStringUTFChars(jTag, nullptr) : nullptr;
    const char* m = jMsg ? env->GetStringUTFChars(jMsg, nullptr) : nullptr;
    bir_diag_log((int)level, t ? t : "jni", "%s", m ? m : "");
    if (t) env->ReleaseStringUTFChars(jTag, t);
    if (m) env->ReleaseStringUTFChars(jMsg, m);
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_diagTail(
    JNIEnv* env, jclass, jint jMax) {
    int n = (int)jMax;
    if (n < 1024) n = 1024;
    if (n > (1 << 20)) n = (1 << 20);
    std::vector<char> buf((size_t)n, '\0');
    (void)bir_diag_tail(buf.data(), buf.size());
    return env->NewStringUTF(buf.data());
}

} // extern "C"
