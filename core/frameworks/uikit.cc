// UIKit 洁净室实现（UIColor / UIView / UIWindow / UIApplicationMain -> display.h 呈像到宿主 ASurfaceControl）
#include "bir/display.h"
#include "bir/objc.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>

namespace bir {

const std::string& runtime_space_id();
const std::string& runtime_data_dir();

namespace {

BirViewObj* g_key_window = nullptr;

void* imp_UIColor_rgba(void* cls, const char*, double r, double g, double b, double a) {
    auto* c = static_cast<BirColorObj*>(objc_alloc_object(static_cast<ObjcClass*>(cls)));
    c->r = (float)r; c->g = (float)g; c->b = (float)b; c->a = (float)a;
    return c;
}
void* imp_UIView_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    static_cast<BirViewObj*>(self)->frame = {x, y, w, h};
    return self;
}
void imp_UIView_setBg(void* self, const char*, void* color) {
    if (!self || !color) return;
    auto* c = static_cast<BirColorObj*>(color);
    auto ch = [](float f) -> uint32_t {
        int v = (int)(f * 255.f + 0.5f);
        return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    };
    static_cast<BirViewObj*>(self)->bg_rgba = ch(c->r) | (ch(c->g) << 8) | (ch(c->b) << 16) | (ch(c->a) << 24);
}
void imp_UIView_addSubview(void* self, const char*, void* sub) {
    if (self && sub) static_cast<BirViewObj*>(self)->subviews.push_back(static_cast<BirViewObj*>(sub));
}
void imp_UIWindow_makeKeyAndVisible(void* self, const char*) {
    g_key_window = static_cast<BirViewObj*>(self);
}

int connect_host() {
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{}; addr.sun_family = AF_UNIX;
    std::string nm = "bir_disp_" + runtime_space_id();
    addr.sun_path[0] = '\0'; memcpy(addr.sun_path + 1, nm.c_str(), nm.size());
    socklen_t al = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + nm.size());
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), al) != 0) { close(fd); return -1; }
    return fd;
}

bool recv_disp(int fd, BirDispMsg& m, int& out_fd) {
    out_fd = -1;
    iovec iov{&m, sizeof(m)};
    char cbuf[CMSG_SPACE(sizeof(int))]{};
    msghdr mh{}; mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    if (recvmsg(fd, &mh, 0) < (ssize_t)BIR_DISP_HEAD_SIZE) return false;
    for (cmsghdr* cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) memcpy(&out_fd, CMSG_DATA(cm), sizeof(int));
    }
    return true;
}

int darwin_UIApplicationMain(int, char**, void*, void* delegate_name) {
    if (delegate_name) {
        const char* cname = static_cast<BirStringObj*>(delegate_name)->text.c_str();
        auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
        if (void* dcls = getCls ? getCls(cname) : nullptr) {
            void* del = objc_alloc_object(static_cast<ObjcClass*>(dcls));
            if (void* imp = bir_objc_lookup_imp(del, "application:didFinishLaunchingWithOptions:")) {
                reinterpret_cast<int (*)(void*, const char*, void*, void*)>(imp)(
                    del, "application:didFinishLaunchingWithOptions:", nullptr, nullptr);
            }
        }
    }

    int dfd = connect_host();
    if (dfd >= 0) {
        BirDispMsg req{}; req.abi_version = BIR_DISP_ABI_VERSION; req.op = BIR_OP_DISPLAY;
        send(dfd, &req, BIR_DISP_HEAD_SIZE, MSG_NOSIGNAL);
        BirDispMsg h{}; int uf = -1;
        int W = 1080, H = 2400;
        if (recv_disp(dfd, h, uf) && h.op == BIR_OP_HELLO) {
            if (h.width > 0) W = h.width; if (h.height > 0) H = h.height;
        }
        if (uf >= 0) close(uf);

        BirDispMsg al{}; al.abi_version = BIR_DISP_ABI_VERSION; al.op = BIR_OP_ALLOC;
        al.width = W; al.height = H; al.fmt = BIR_FMT_RGBA8888;
        send(dfd, &al, BIR_DISP_HEAD_SIZE, MSG_NOSIGNAL);
        BirDispMsg rep{}; int mfd = -1;
        if (recv_disp(dfd, rep, mfd) && rep.buffer_id && mfd >= 0) {
            size_t sz = (size_t)rep.stride * (size_t)H;
            auto* px = static_cast<uint8_t*>(mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0));
            if (px != MAP_FAILED) {
                if (g_key_window) cg_paint_view_tree(px, rep.stride, W, H, g_key_window, 0, 0);
                BirDispMsg sh{}; sh.abi_version = BIR_DISP_ABI_VERSION; sh.op = BIR_OP_SHOW;
                sh.seq = 1; sh.layer_count = 1;
                sh.layers[0].buffer_id = rep.buffer_id;
                sh.layers[0].dst[2] = W; sh.layers[0].dst[3] = H;
                sh.layers[0].crop[2] = W; sh.layers[0].crop[3] = H;
                sh.layers[0].alpha = 1.f; sh.layers[0].fence_idx = -1;
                send(dfd, &sh, BIR_DISP_HEAD_SIZE + sizeof(BirDispLayer), MSG_NOSIGNAL);
                BirDispMsg dn{}; int df = -1; recv_disp(dfd, dn, df); if (df >= 0) close(df);
                munmap(px, sz);
            }
            close(mfd);
            BirDispMsg fr{}; fr.abi_version = BIR_DISP_ABI_VERSION; fr.op = BIR_OP_FREE; fr.buffer_id = rep.buffer_id;
            send(dfd, &fr, BIR_DISP_HEAD_SIZE, MSG_NOSIGNAL);
        }
        close(dfd);
    }
    return 0;
}

} // namespace

void uikit_set_key_window(BirViewObj* win) { g_key_window = win; }
BirViewObj* uikit_get_key_window() { return g_key_window; }

void register_uikit_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* col = objc_register_builtin_class("UIColor", nsObj);
    objc_add_class_method(col, "colorWithRed:green:blue:alpha:", reinterpret_cast<void*>(imp_UIColor_rgba));

    auto* view = objc_register_builtin_class("UIView", nsObj);
    objc_add_instance_method(view, "initWithFrame:", reinterpret_cast<void*>(imp_UIView_initWithFrame));
    objc_add_instance_method(view, "setBackgroundColor:", reinterpret_cast<void*>(imp_UIView_setBg));
    objc_add_instance_method(view, "addSubview:", reinterpret_cast<void*>(imp_UIView_addSubview));

    auto* win = objc_register_builtin_class("UIWindow", view);
    objc_add_instance_method(win, "makeKeyAndVisible", reinterpret_cast<void*>(imp_UIWindow_makeKeyAndVisible));
}

} // namespace bir

extern "C" void* bir_resolve_uikit_symbol(const char* s) {
    if (strcmp(s, "UIApplicationMain") == 0) return reinterpret_cast<void*>(bir::darwin_UIApplicationMain);
    return nullptr;
}
