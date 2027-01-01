// 极薄 Android NDK JNI 桥（libbir_android.so）：
// 将 Android SurfaceView / MotionEvent / AAudio 与 .ipa 导入操作桥接到纯 C++20 iOS Wine 核心（core/）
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

} // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_BirNative_version(JNIEnv* env, jclass) {
    return env->NewStringUTF(bir_runtime_version());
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

JNIEXPORT jint JNICALL Java_com_berry_iparuntime_BirNative_runMachO(
    JNIEnv* env, jclass, jstring jPath, jstring jSpace, jstring jDataDir) {
    const char* p = env->GetStringUTFChars(jPath, nullptr);
    const char* sp = env->GetStringUTFChars(jSpace, nullptr);
    const char* dd = env->GetStringUTFChars(jDataDir, nullptr);
    bir_diag_log(BIR_DIAG_INFO, "session", "runMachO start path=%s space=%s",
                 p ? p : "", sp ? sp : "");
    BirRuntimeConfig cfg{sp, p, dd, ""};
    bir_runtime_init(&cfg);
    char* av[2] = {const_cast<char*>(p), nullptr};
    int rc = bir_runtime_exec_macho(p, 1, av);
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
