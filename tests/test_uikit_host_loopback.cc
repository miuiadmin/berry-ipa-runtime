// M10 端到端真实 ARM64 Mach-O 交互式 UIKit GUI 应用双帧呈像验真：
// 1) 纯 C++20 安装 DEFLATED BerryUIKitDemo.ipa，并验证 CgBI 图标解出像素为精确的 #4F46E5 + #FB7185；
// 2) 运行真实 ARM64 Mach-O UIKit GUI 可执行文件 -> 宿主收到第 1 帧（珊瑚粉 #FB7185 按钮 "TAP"）；
// 3) 宿主向 UIButton 中心 (160, 230) 派发真实触摸事件 -> 触发 Mach-O 自身 ARM64 `onTap:` ObjC 方法；
// 4) 宿主收到第 2 帧，逐像素核验按钮已由 Mach-O 代码重绘为翡翠绿 (#10B981) 并退出！
#include "bir/cgbi.h"
#include "bir/display.h"
#include "bir/ipa.h"
#include "bir/objc.h"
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

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "M10 UIKIT FAIL: %s\n", m); return 1; } } while (0)

namespace {

int g_lfd = -1;
std::atomic<bool> g_frame1_ok{false};
std::atomic<bool> g_frame2_ok{false};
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
            mfd = (int)syscall(SYS_memfd_create, "bir_m10", 1);
            ftruncate(mfd, (off_t)sz);
            ptr = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
            BirDispMsg r{}; r.abi_version = BIR_DISP_ABI_VERSION; r.op = BIR_OP_ALLOC; r.buffer_id = 1; r.stride = st;
            send_fd(cfd, r, mfd);
        } else if (m.op == BIR_OP_SHOW && ptr) {
            auto* p = static_cast<const uint8_t*>(ptr);
            const uint8_t* bg  = p + 4 * st + 4 * 4;
            const uint8_t* lbl = p + 70 * st + 420 * 4;
            const uint8_t* btn = p + 210 * st + 280 * 4;
            int n = g_shows.fetch_add(1) + 1;
            printf("[m10_host] Frame #%d SHOW! bg=(%u,%u,%u) lbl=(%u,%u,%u) btn=(%u,%u,%u)\n",
                   n, bg[0], bg[1], bg[2], lbl[0], lbl[1], lbl[2], btn[0], btn[1], btn[2]);

            if (n == 1) {
                if (bg[0] == 30 && bg[1] == 27 && bg[2] == 75 &&
                    lbl[0] == 79 && lbl[1] == 70 && lbl[2] == 229 &&
                    btn[0] == 251 && btn[1] == 113 && btn[2] == 133) {
                    g_frame1_ok.store(true);
                }
                // 向真实 ARM64 Mach-O 创建的 UIButton 内部派发真实触摸点击！
                bir::uikit_dispatch_touch(160, 230);
            } else if (n == 2) {
                // 验证 Mach-O 自身 ARM64 `onTap:` 方法把按钮重绘成了翡翠绿 (#10B981 = 16,185,129)！
                if (btn[0] == 16 && btn[1] == 185 && btn[2] == 129) {
                    g_frame2_ok.store(true);
                }
                bir::uikit_request_quit();
            }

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
    unsetenv("BIR_ONESHOT"); // M10：启用完整双帧交互事件循环！

    std::string base = "/tmp/bir_m10_space";
    bir::InstalledIpaMeta meta{}; std::string err;
    CHECK(bir::install_ipa_into_space(base, "uikit_ci", argv[1], meta, err), err.c_str());
    CHECK(meta.bundle_id == "com.berry.uikitdemo" && !meta.icon_host_path.empty(), "IPA & icon extracted");

    // 核验纯 C++20 decode_png_rgba 还原的 Apple CgBI 图标精确 RGBA 像素（角点靛蓝 + 中心珊瑚粉）
    int icfd = open(meta.icon_host_path.c_str(), O_RDONLY);
    CHECK(icfd >= 0, "open extracted icon.png");
    std::vector<uint8_t> png_bytes;
    uint8_t ibuf[4096]; ssize_t rn;
    while ((rn = read(icfd, ibuf, sizeof(ibuf))) > 0) png_bytes.insert(png_bytes.end(), ibuf, ibuf + rn);
    close(icfd);
    int iw = 0, ih = 0; std::vector<uint8_t> rgba;
    CHECK(bir::decode_png_rgba(png_bytes.data(), png_bytes.size(), iw, ih, rgba) && iw == 32 && ih == 32, "decode_png_rgba icon");
    const uint8_t* ic_corner = rgba.data();
    const uint8_t* ic_center = rgba.data() + (16 * 32 + 16) * 4;
    CHECK(ic_corner[0] == 79 && ic_corner[1] == 70 && ic_corner[2] == 229, "CgBI icon corner indigo RGBA");
    CHECK(ic_center[0] == 251 && ic_center[1] == 113 && ic_center[2] == 133, "CgBI icon center coral RGBA");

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
    CHECK(bir_runtime_exec_macho(meta.macho_host_path.c_str(), 1, av) == 0, "exec interactive ARM64 Mach-O UIKit app");

    shutdown(g_lfd, SHUT_RDWR); close(g_lfd);
    pthread_join(th, nullptr);

    CHECK(g_shows.load() == 2 && g_frame1_ok.load() && g_frame2_ok.load(),
          "verified 2-frame interactive ARM64 Mach-O UIButton touch callback (Coral -> Emerald)!");
    printf("[m10_uikit_e2e] INTERACTIVE 2-FRAME ARM64 MACH-O UIBUTTON TOUCH -> EMERALD REPAINT + CgBI PIXELS PASSED!\n");
    return 0;
}
