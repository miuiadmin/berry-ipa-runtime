// Android NDK JNI 桥接（libbir_native.so）：
// 12 层原子 ASurfaceControl 硬件合成 + AHardwareBuffer 呈像 + AAudio 共享音频环 + 非阻塞触摸/返回键管道。
#include <aaudio/AAudio.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/surface_control.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>

#include "disp.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "bir_native", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  "bir_native", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "bir_native", __VA_ARGS__)

namespace {

struct HostBuffer {
    AHardwareBuffer* ahb = nullptr;
    int mem_fd = -1;
    void* mem_ptr = nullptr;
    size_t mem_size = 0;
    uint32_t width = 0, height = 0, stride = 0, bpp = 4;
};

struct DisplayHost {
    std::mutex mu;
    ANativeWindow* window = nullptr;
    ASurfaceControl* root_sc = nullptr;
    ASurfaceControl* layer_scs[BIR_DISP_MAX_LAYERS]{};
    int listen_fd = -1;
    int touch_fifo_fd = -1;
    int key_fifo_fd = -1;
    pthread_t thread{};
    std::atomic<bool> running{false};
    std::atomic<uint64_t> frames_presented{0};
    std::atomic<int32_t> app_in_foreground{1};
    int32_t width = 1080, height = 2400, refresh_hz = 60, dpi = 420;
    uint64_t next_buf_id = 1;
    std::unordered_map<uint64_t, HostBuffer> buffers;
};

DisplayHost g_host;

struct InputEvent { int64_t tv_sec, tv_usec; uint16_t type, code; int32_t value; };

bool send_msg_fd(int fd, const BirDispMsg& msg, size_t len, int pass_fd) {
    iovec iov{const_cast<BirDispMsg*>(&msg), len};
    msghdr mh{}; mh.msg_iov = &iov; mh.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int))]{};
    if (pass_fd >= 0) {
        mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
        cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
    }
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == (ssize_t)len;
}

bool recv_msg(int fd, BirDispMsg& msg, int* fds, int& nfds) {
    nfds = 0;
    iovec iov{&msg, sizeof(msg)};
    char cbuf[CMSG_SPACE(sizeof(int) * 16)]{};
    msghdr mh{}; mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(fd, &mh, 0);
    if (n < (ssize_t)BIR_DISP_HEAD_SIZE) return false;
    for (cmsghdr* cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int cnt = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            for (int i = 0; i < cnt && nfds < 16; i++) memcpy(&fds[nfds++], CMSG_DATA(cm) + i * sizeof(int), sizeof(int));
        }
    }
    return true;
}

void free_buf(HostBuffer& hb) {
    if (hb.mem_ptr) { munmap(hb.mem_ptr, hb.mem_size); hb.mem_ptr = nullptr; }
    if (hb.mem_fd >= 0) { close(hb.mem_fd); hb.mem_fd = -1; }
    if (hb.ahb) { AHardwareBuffer_release(hb.ahb); hb.ahb = nullptr; }
}

void detach_surfaces_locked() {
    ASurfaceTransaction* tx = nullptr;
    for (uint32_t i = 0; i < BIR_DISP_MAX_LAYERS; i++) {
        if (!g_host.layer_scs[i]) continue;
        if (!tx) tx = ASurfaceTransaction_create();
        ASurfaceTransaction_reparent(tx, g_host.layer_scs[i], nullptr);
        ASurfaceControl_release(g_host.layer_scs[i]);
        g_host.layer_scs[i] = nullptr;
    }
    if (tx) { ASurfaceTransaction_apply(tx); ASurfaceTransaction_delete(tx); }
    if (g_host.root_sc) { ASurfaceControl_release(g_host.root_sc); g_host.root_sc = nullptr; }
    if (g_host.window) { ANativeWindow_release(g_host.window); g_host.window = nullptr; }
}

void present_frame_locked(const BirDispMsg& msg, int* fds, int nfds, bool* consumed) {
    if (!g_host.root_sc) return;
    uint32_t cnt = msg.layer_count > BIR_DISP_MAX_LAYERS ? BIR_DISP_MAX_LAYERS : msg.layer_count;
    ASurfaceTransaction* tx = ASurfaceTransaction_create();
    for (uint32_t i = 0; i < BIR_DISP_MAX_LAYERS; i++) {
        ASurfaceControl* sc = g_host.layer_scs[i];
        if (!sc) continue;
        if (i >= cnt) { ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE); continue; }
        const BirDispLayer& l = msg.layers[i];
        int fence = -1;
        if (l.fence_idx >= 0 && l.fence_idx < nfds) { fence = fds[l.fence_idx]; consumed[l.fence_idx] = true; }
        auto it = g_host.buffers.find(l.buffer_id);
        if (it == g_host.buffers.end() || !it->second.ahb) {
            if (fence >= 0) close(fence);
            ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            continue;
        }
        HostBuffer& hb = it->second;
        if (hb.mem_ptr) {
            void* dst_bits = nullptr;
            if (AHardwareBuffer_lock(hb.ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst_bits) == 0 && dst_bits) {
                AHardwareBuffer_Desc d{}; AHardwareBuffer_describe(hb.ahb, &d);
                uint32_t ds = d.stride * hb.bpp, rb = hb.width * hb.bpp;
                if (rb > ds) rb = ds; if (rb > hb.stride) rb = hb.stride;
                auto* s = static_cast<const uint8_t*>(hb.mem_ptr);
                auto* dst = static_cast<uint8_t*>(dst_bits);
                for (uint32_t y = 0; y < hb.height; y++) memcpy(dst + (size_t)y * ds, s + (size_t)y * hb.stride, rb);
                AHardwareBuffer_unlock(hb.ahb, nullptr);
            }
        }
        ASurfaceTransaction_setBuffer(tx, sc, hb.ahb, fence);
        ASurfaceTransaction_setZOrder(tx, sc, (int32_t)i);
        ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_setBufferAlpha(tx, sc, l.alpha > 0.f ? l.alpha : 1.f);
        if (l.crop[2] > 0 && l.crop[3] > 0 && l.dst[2] > 0 && l.dst[3] > 0) {
            ARect src{l.crop[0], l.crop[1], l.crop[0] + l.crop[2], l.crop[1] + l.crop[3]};
            ARect dst{l.dst[0], l.dst[1], l.dst[0] + l.dst[2], l.dst[1] + l.dst[3]};
            ASurfaceTransaction_setGeometry(tx, sc, src, dst, 0);
        }
    }
    ASurfaceTransaction_apply(tx);
    ASurfaceTransaction_delete(tx);
}

void* host_loop(void*) {
    while (g_host.running.load(std::memory_order_acquire)) {
        int cfd = accept(g_host.listen_fd, nullptr, nullptr);
        if (cfd < 0) { if (errno == EINTR) continue; break; }
        pthread_t ct{};
        pthread_create(&ct, nullptr, [](void* p) -> void* {
            int fd = *static_cast<int*>(p); delete static_cast<int*>(p);
            BirDispMsg msg{}; int fds[16]; int nfds = 0;
            while (g_host.running.load(std::memory_order_acquire) && recv_msg(fd, msg, fds, nfds)) {
                bool used[16] = {};
                if (msg.abi_version != BIR_DISP_ABI_VERSION) {
                    for (int i = 0; i < nfds; i++) close(fds[i]);
                    break;
                }
                if (msg.op == BIR_OP_DISPLAY) {
                    BirDispMsg h{}; h.abi_version = BIR_DISP_ABI_VERSION; h.op = BIR_OP_HELLO;
                    h.width = g_host.width; h.height = g_host.height; h.refresh_hz = g_host.refresh_hz; h.dpi = g_host.dpi;
                    send_msg_fd(fd, h, BIR_DISP_HEAD_SIZE, -1);
                } else if (msg.op == BIR_OP_ALLOC) {
                    BirDispMsg rep{}; rep.abi_version = BIR_DISP_ABI_VERSION; rep.op = BIR_OP_ALLOC;
                    if (msg.width > 0 && msg.height > 0) {
                        uint32_t stride = bir_row_stride((uint32_t)msg.width * 4u);
                        size_t sz = (size_t)stride * (size_t)msg.height;
                        AHardwareBuffer_Desc d{}; d.width = (uint32_t)msg.width; d.height = (uint32_t)msg.height;
                        d.layers = 1; d.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
                        d.usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                  AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
                        AHardwareBuffer* ahb = nullptr;
                        int mfd = (int)syscall(SYS_memfd_create, "bir_disp", 1);
                        void* mp = MAP_FAILED;
                        if (mfd >= 0 && ftruncate(mfd, (off_t)sz) == 0) mp = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
                        if (AHardwareBuffer_allocate(&d, &ahb) == 0 && ahb && mp != MAP_FAILED) {
                            uint64_t bid = 0;
                            {
                                std::lock_guard<std::mutex> lk(g_host.mu);
                                bid = g_host.next_buf_id++;
                                g_host.buffers[bid] = {ahb, mfd, mp, sz, (uint32_t)msg.width, (uint32_t)msg.height, stride, 4};
                            }
                            rep.buffer_id = bid; rep.stride = stride;
                            send_msg_fd(fd, rep, BIR_DISP_HEAD_SIZE, mfd);
                        } else {
                            if (mp != MAP_FAILED) munmap(mp, sz); if (mfd >= 0) close(mfd); if (ahb) AHardwareBuffer_release(ahb);
                            send_msg_fd(fd, rep, BIR_DISP_HEAD_SIZE, -1);
                        }
                    } else send_msg_fd(fd, rep, BIR_DISP_HEAD_SIZE, -1);
                } else if (msg.op == BIR_OP_FREE) {
                    std::lock_guard<std::mutex> lk(g_host.mu);
                    auto it = g_host.buffers.find(msg.buffer_id);
                    if (it != g_host.buffers.end()) { free_buf(it->second); g_host.buffers.erase(it); }
                } else if (msg.op == BIR_OP_SHOW) {
                    if (msg.layer_count > 0) {
                        std::lock_guard<std::mutex> lk(g_host.mu);
                        present_frame_locked(msg, fds, nfds, used);
                    }
                    g_host.frames_presented.fetch_add(1, std::memory_order_release);
                    BirDispMsg done{}; done.abi_version = BIR_DISP_ABI_VERSION; done.op = BIR_OP_DONE; done.seq = msg.seq;
                    send_msg_fd(fd, done, BIR_DISP_HEAD_SIZE, -1);
                } else if (msg.op == BIR_OP_FOCUS) {
                    g_host.app_in_foreground.store(msg.layer_count ? 1 : 0, std::memory_order_release);
                }
                for (int i = 0; i < nfds; i++) if (!used[i]) close(fds[i]);
            }
            close(fd);
            return nullptr;
        }, new int(cfd));
        pthread_detach(ct);
    }
    return nullptr;
}

void write_ev(int fd, uint16_t type, uint16_t code, int32_t value) {
    if (fd < 0) return;
    InputEvent ev{0, 0, type, code, value};
    (void)write(fd, &ev, sizeof(ev));
}

} // namespace

extern "C" {

JNIEXPORT jint JNICALL Java_com_berry_iparuntime_NativeBridge_nativeProtocolVersion(JNIEnv*, jclass) {
    return (jint)BIR_DISP_ABI_VERSION;
}

JNIEXPORT jstring JNICALL Java_com_berry_iparuntime_NativeBridge_nativeProbeGpuBackend(JNIEnv* env, jclass) {
    const char* name = "vulkan-sw";
    if (access("/dev/kgsl-3d0", F_OK) == 0) name = "adreno-vulkan";
    else if (access("/dev/mali0", F_OK) == 0) name = "mali-vulkan";
    return env->NewStringUTF(name);
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_NativeBridge_nativeStartDisplayHost(
    JNIEnv* env, jclass, jstring jSpaceId, jint width, jint height, jint refreshHz, jint dpi) {
    if (g_host.running.load()) return JNI_TRUE;
    const char* sid = env->GetStringUTFChars(jSpaceId, nullptr);
    std::string name = std::string("bir_disp_") + (sid ? sid : "default");
    if (sid) env->ReleaseStringUTFChars(jSpaceId, sid);

    int lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (lfd < 0) return JNI_FALSE;
    sockaddr_un addr{}; addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0'; memcpy(addr.sun_path + 1, name.c_str(), name.size());
    socklen_t alen = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + name.size());
    if (bind(lfd, reinterpret_cast<sockaddr*>(&addr), alen) != 0 || listen(lfd, 8) != 0) {
        close(lfd); return JNI_FALSE;
    }
    g_host.listen_fd = lfd;
    g_host.width = width; g_host.height = height; g_host.refresh_hz = refreshHz; g_host.dpi = dpi;
    g_host.frames_presented.store(0);
    g_host.app_in_foreground.store(1);
    g_host.running.store(true);
    pthread_create(&g_host.thread, nullptr, host_loop, nullptr);
    LOGI("iOS Wine display host started (%dx%d @ %dHz)", width, height, refreshHz);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_NativeBridge_nativeStopDisplayHost(JNIEnv*, jclass) {
    if (!g_host.running.exchange(false)) return;
    if (g_host.listen_fd >= 0) { shutdown(g_host.listen_fd, SHUT_RDWR); close(g_host.listen_fd); g_host.listen_fd = -1; }
    pthread_join(g_host.thread, nullptr);
    std::lock_guard<std::mutex> lk(g_host.mu);
    detach_surfaces_locked();
    for (auto& kv : g_host.buffers) free_buf(kv.second);
    g_host.buffers.clear();
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_NativeBridge_nativeAttachSurface(JNIEnv* env, jclass, jobject surface) {
    ANativeWindow* nw = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    std::lock_guard<std::mutex> lk(g_host.mu);
    detach_surfaces_locked();
    g_host.window = nw;
    if (nw) {
        g_host.root_sc = ASurfaceControl_createFromWindow(nw, "bir_root");
        if (g_host.root_sc) {
            for (uint32_t i = 0; i < BIR_DISP_MAX_LAYERS; i++) {
                char nm[24]; snprintf(nm, sizeof(nm), "bir_layer_%u", i);
                g_host.layer_scs[i] = ASurfaceControl_create(g_host.root_sc, nm);
            }
        }
    }
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_NativeBridge_nativeDetachSurface(JNIEnv*, jclass) {
    std::lock_guard<std::mutex> lk(g_host.mu);
    detach_surfaces_locked();
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_NativeBridge_nativeSetupInputPipes(
    JNIEnv* env, jclass, jstring jRoot) {
    const char* r = env->GetStringUTFChars(jRoot, nullptr);
    std::string root(r ? r : "");
    if (r) env->ReleaseStringUTFChars(jRoot, r);
    std::string dir = root + "/dev/input";
    mkdir((root + "/dev").c_str(), 0700);
    mkdir(dir.c_str(), 0700);
    std::string t = dir + "/event0", k = dir + "/event1";
    unlink(t.c_str()); unlink(k.c_str());
    if (mkfifo(t.c_str(), 0660) != 0 || mkfifo(k.c_str(), 0660) != 0) return JNI_FALSE;
    std::lock_guard<std::mutex> lk(g_host.mu);
    if (g_host.touch_fifo_fd >= 0) close(g_host.touch_fifo_fd);
    if (g_host.key_fifo_fd >= 0) close(g_host.key_fifo_fd);
    g_host.touch_fifo_fd = open(t.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    g_host.key_fifo_fd = open(k.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    return (g_host.touch_fifo_fd >= 0 && g_host.key_fifo_fd >= 0) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_NativeBridge_nativeSendTouch(
    JNIEnv*, jclass, jint x, jint y, jint pressed) {
    int fd = g_host.touch_fifo_fd;
    if (fd < 0) return;
    write_ev(fd, 3, 0x35, x);
    write_ev(fd, 3, 0x36, y);
    write_ev(fd, 1, 0x14a, pressed ? 1 : 0);
    write_ev(fd, 0, 0, 0);
}

JNIEXPORT void JNICALL Java_com_berry_iparuntime_NativeBridge_nativeSendKey(
    JNIEnv*, jclass, jint keycode, jint pressed) {
    int fd = g_host.key_fifo_fd;
    if (fd < 0) return;
    write_ev(fd, 1, (uint16_t)keycode, pressed ? 1 : 0);
    write_ev(fd, 0, 0, 0);
}

JNIEXPORT jlong JNICALL Java_com_berry_iparuntime_NativeBridge_nativePresentedFrames(JNIEnv*, jclass) {
    return (jlong)g_host.frames_presented.load(std::memory_order_acquire);
}

JNIEXPORT jboolean JNICALL Java_com_berry_iparuntime_NativeBridge_nativeIsAppForeground(JNIEnv*, jclass) {
    return g_host.app_in_foreground.load(std::memory_order_acquire) ? JNI_TRUE : JNI_FALSE;
}

} // extern "C"
