// M8 端到端真实 ARM64 Mach-O UIKit GUI 应用呈像核验测试：
// 1) 调用纯 C++20 install_ipa_into_space 解包 DEFLATED BerryUIKitDemo.ipa，校验 CgBI 图标自动转为标准 RGBA PNG；
// 2) 启动模拟 Android ASurfaceControl 的 SOCK_SEQPACKET 宿主显示服务；
// 3) 装载并执行真实 ARM64 Mach-O UIKit GUI 二进制（UIWindow + 圆角 UILabel("IOS WINE") + 圆角 UIButton("TAP") -> UIApplicationMain）；
// 4) 在宿主显存侧逐像素核验背景靛蓝 (#1E1B4B)、标签紫蓝 (#4F46E5) + 白色文字、按钮珊瑚粉 (#FB7185) + 白色文字！
#include "bir/cgbi.h"
#include "bir/display.h"
#include "bir/ipa.h"
#include "bir/runtime.h"

#include <atomic>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "M8 UIKIT FAIL: %s\n", m); return 1; } } while (0)

namespace {

int g_lfd = -1;
std::atomic<bool> g_stop{false};
std::atomic<bool> g_pixels_verified{false};
std::atomic<int>  g_shows{0};

void send_fd(int fd, const BirDispMsg& m, int pfd) {
    iovec iov{const_cast<BirDispMsg*>(&m), BIR_DISP_HEAD_SIZE};
    msghdr mh{}; mh.msg_iov = &iov; mh.msg_iovlen = 1;
    char cb[CMSG_SPACE(sizeof(int))]{};
    if (pfd >= 0) {
        mh.msg_control = cb; mh.msg_controllen = sizeof(cb);
        cmsghdr* cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET; cm->cmsg_type = SCM_RIGHTS; cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pfd, sizeof(int));
    }
    sendmsg(fd, &mh, MSG_NOSIGNAL);
}

void* mock_android_display_host(void*) {
    int cfd = accept(g_lfd, nullptr, nullptr);
    if (cfd < 0) return nullptr;
    int mfd = -1; void* ptr = nullptr; size_t sz = 0; uint32_t st = 0;
    const int W = 512, H = 512;

    BirDispMsg m{};
    while (recv(cfd, &m, sizeof(m), 0) >= (ssize_t)BIR_DISP_HEAD_SIZE) {
        if (m.op == BIR_OP_DISPLAY) {
            BirDispMsg h{}; h.abi_version = BIR_DISP_ABI_VERSION; h.op = BIR_OP_HELLO; h.width = W; h.height = H;
            send_fd(cfd, h, -1);
        } else if (m.op == BIR_OP_ALLOC) {
            st = bir_row_stride((uint32_t)m.width * 4u);
            sz = (size_t)st * (size_t)m.height;
            mfd = (int)syscall(SYS_memfd_create, "bir_m8", 1);
            ftruncate(mfd, (off_t)sz);
            ptr = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
            BirDispMsg r{}; r.abi_version = BIR_DISP_ABI_VERSION; r.op = BIR_OP_ALLOC; r.buffer_id = 1; r.stride = st;
            send_fd(cfd, r, mfd);
        } else if (m.op == BIR_OP_SHOW && ptr) {
            auto* p = static_cast<const uint8_t*>(ptr);
            const uint8_t* bg  = p + 4 * st + 4 * 4;
            const uint8_t* lbl = p + 70 * st + 420 * 4;   // UILabel 右侧纯色区 (#4F46E5)
            const uint8_t* btn = p + 210 * st + 280 * 4;  // UIButton 右侧纯色区 (#FB7185)
            int white_lbl = 0, white_btn = 0;
            for (int y = 64; y < 144; y++) {
                const uint8_t* row = p + y * st;
                for (int x = 32; x < 400; x++) if (row[x * 4] == 255 && row[x * 4 + 1] == 255 && row[x * 4 + 2] == 255) white_lbl++;
            }
            for (int y = 200; y < 272; y++) {
                const uint8_t* row = p + y * st;
                for (int x = 64; x < 260; x++) if (row[x * 4] == 255 && row[x * 4 + 1] == 255 && row[x * 4 + 2] == 255) white_btn++;
            }
            printf("[m8_host] SHOW received! bg=(%u,%u,%u) lbl=(%u,%u,%u) btn=(%u,%u,%u) textPx=(%d,%d)\n",
                   bg[0], bg[1], bg[2], lbl[0], lbl[1], lbl[2], btn[0], btn[1], btn[2], white_lbl, white_btn);
            if (bg[0] == 30 && bg[1] == 27 && bg[2] == 75 &&
                lbl[0] == 79 && lbl[1] == 70 && lbl[2] == 229 &&
                btn[0] == 251 && btn[1] == 113 && btn[2] == 133 &&
                white_lbl > 40 && white_btn > 20) {
                g_pixels_verified.store(true);
            }
            g_shows.fetch_add(1);
            BirDispMsg dn{}; dn.abi_version = BIR_DISP_ABI_VERSION; dn.op = BIR_OP_DONE; dn.seq = m.seq;
            send_fd(cfd, dn, -1);
        } else if (m.op == BIR_OP_FREE) {
            if (ptr) { munmap(ptr, sz); ptr = nullptr; }
            if (mfd >= 0) { close(mfd); mfd = -1; }
        }
    }
    close(cfd);
    return nullptr;
}

} // namespace

int main(int argc, char** argv) {
    CHECK(argc >= 2, "usage: bir_uikit_e2e <BerryUIKitDemo.ipa>");
    setenv("BIR_ONESHOT", "1", 1);

    // 1. 纯 C++20 安装 DEFLATED .ipa 并校验 CgBI PNG 图标已还原为标准 PNG
    std::string base = "/tmp/bir_m8_space";
    bir::InstalledIpaMeta meta{}; std::string err;
    CHECK(bir::install_ipa_into_space(base, "uikit_ci", argv[1], meta, err), err.c_str());
    CHECK(meta.bundle_id == "com.berry.uikitdemo" && !meta.icon_host_path.empty(), "IPA & icon extracted");
    int icfd = open(meta.icon_host_path.c_str(), O_RDONLY);
    CHECK(icfd >= 0, "open extracted icon.png");
    uint8_t ihdr[32]{}; (void)read(icfd, ihdr, sizeof(ihdr)); close(icfd);
    CHECK(!bir::is_cgbi_png(ihdr, sizeof(ihdr)) && memcmp(ihdr + 12, "IHDR", 4) == 0, "CgBI icon converted to standard RGBA PNG");

    // 2. 启动宿主显示服务并执行真实 ARM64 Mach-O UIKit GUI 二进制
    g_lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    sockaddr_un addr{}; addr.sun_family = AF_UNIX;
    const char* sname = "bir_disp_uikit_ci";
    addr.sun_path[0] = '\0'; memcpy(addr.sun_path + 1, sname, strlen(sname));
    CHECK(bind(g_lfd, reinterpret_cast<sockaddr*>(&addr), (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + strlen(sname))) == 0 &&
          listen(g_lfd, 4) == 0, "bind display host");
    pthread_t th{};
    pthread_create(&th, nullptr, mock_android_display_host, nullptr);

    BirRuntimeConfig cfg{"uikit_ci", meta.macho_host_path.c_str(), base.c_str(), ""};
    bir_runtime_init(&cfg);
    char* av[2] = {const_cast<char*>(meta.macho_host_path.c_str()), nullptr};
    CHECK(bir_runtime_exec_macho(meta.macho_host_path.c_str(), 1, av) == 0, "exec real ARM64 Mach-O UIKit app");

    shutdown(g_lfd, SHUT_RDWR); close(g_lfd);
    pthread_join(th, nullptr);

    CHECK(g_shows.load() == 1 && g_pixels_verified.load(), "host verified exact UIKit Window + Rounded Label + Button + Text pixels!");
    printf("[m8_uikit_e2e] REAL ARM64 MACH-O UIKIT IPA -> C++20 RUNTIME -> HOST PIXELS PASSED!\n");
    return 0;
}
