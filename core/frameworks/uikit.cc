// UIKit 洁净室实现：UIResponder / UIScreen / UIColor / UIFont / UIView / UILabel / UIButton(触摸命中路由) /
// UIViewController / UIWindow / UIApplication / UIApplicationMain -> display.h 呈像到 Android ASurfaceControl
#include "bir/cgbi.h"
#include "bir/darwin.h"
#include "bir/display.h"
#include "bir/objc.h"

#include <atomic>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace bir {

const std::string& runtime_space_id();
const char* nsstring_to_cstr(const void* obj);

struct ButtonAction { void* target = nullptr; std::string action; uint64_t events = 0; };
struct ViewControllerObj { ObjcObject hdr; BirViewObj* view = nullptr; bool loaded = false; };

namespace {

BirViewObj* g_key_window = nullptr;
std::atomic<bool> g_uikit_quit{false};
std::atomic<bool> g_uikit_dirty{true};
ObjcObject* g_main_screen = nullptr;
ObjcObject* g_shared_app = nullptr;
ObjcClass*  g_uiview_cls = nullptr;
std::unordered_map<const BirViewObj*, std::string> g_view_texts;
std::unordered_map<const BirViewObj*, std::vector<ButtonAction>> g_btn_actions;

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

// UILabel / UIButton（直接写入 BirViewObj::text，由 CoreGraphics 内建字体光栅化上屏）
void imp_UILabel_setText(void* self, const char*, void* ns_str) {
    if (self) static_cast<BirViewObj*>(self)->text = nsstring_to_cstr(ns_str);
}
void imp_UILabel_setTextColor(void* self, const char*, void* color) {
    if (!self || !color) return;
    auto* c = static_cast<BirColorObj*>(color);
    auto ch = [](float f) -> uint32_t {
        int v = (int)(f * 255.f + 0.5f);
        return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    };
    static_cast<BirViewObj*>(self)->text_rgba = ch(c->r) | (ch(c->g) << 8) | (ch(c->b) << 16) | (ch(c->a) << 24);
}
void imp_UIButton_setTitle(void* self, const char*, void* ns_str, uint64_t) {
    if (self) static_cast<BirViewObj*>(self)->text = nsstring_to_cstr(ns_str);
}

// UIImage / UIImageView（支持标准 PNG 与 Apple CgBI PNG 实时解码上屏）
struct BirDataObjView { ObjcObject hdr; std::vector<uint8_t> bytes; };
ObjcClass* g_uiimage_cls = nullptr;
void* imp_UIImage_withData(void*, const char*, void* ns_data) {
    if (!ns_data) return nullptr;
    const auto& bytes = static_cast<const BirDataObjView*>(ns_data)->bytes;
    auto* img = new BirImageObj();
    img->hdr.isa = g_uiimage_cls;
    if (!decode_png_rgba(bytes.data(), bytes.size(), img->width, img->height, img->rgba)) {
        delete img;
        return nullptr;
    }
    return img;
}
void* imp_UIImage_withFile(void* cls, const char*, void* ns_path) {
    std::string hp;
    if (!translate_darwin_path(nsstring_to_cstr(ns_path), hp)) return nullptr;
    int fd = open(hp.c_str(), O_RDONLY);
    if (fd < 0) return nullptr;
    std::vector<uint8_t> raw;
    uint8_t buf[8192];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) raw.insert(raw.end(), buf, buf + n);
    close(fd);
    auto* img = new BirImageObj();
    img->hdr.isa = static_cast<ObjcClass*>(cls);
    if (!decode_png_rgba(raw.data(), raw.size(), img->width, img->height, img->rgba)) {
        delete img;
        return nullptr;
    }
    return img;
}
void imp_UIImageView_setImage(void* self, const char*, void* img) {
    if (self) static_cast<BirViewObj*>(self)->image = static_cast<BirImageObj*>(img);
}
void* imp_UIImageView_initWithImage(void* self, const char*, void* img) {
    if (self && img) {
        auto* v = static_cast<BirViewObj*>(self);
        auto* im = static_cast<BirImageObj*>(img);
        v->image = im;
        v->frame = {0, 0, (double)im->width, (double)im->height};
    }
    return self;
}
void* imp_UIView_layer(void* self, const char*) { return self; }
void  imp_UIView_setCornerRadius(void* self, const char*, double r) {
    if (self) static_cast<BirViewObj*>(self)->corner_radius = (float)r;
}

// UINavigationController
struct NavControllerObj { ViewControllerObj base; std::vector<void*> stack; };
void* imp_Nav_alloc(void* cls, const char*) {
    auto* n = new NavControllerObj(); n->base.hdr.isa = static_cast<ObjcClass*>(cls); return n;
}
void* imp_Nav_initWithRoot(void* self, const char*, void* root_vc) {
    auto* n = static_cast<NavControllerObj*>(self);
    if (root_vc) n->stack.push_back(root_vc);
    return n;
}
void imp_Nav_push(void* self, const char*, void* vc, int) {
    if (self && vc) static_cast<NavControllerObj*>(self)->stack.push_back(vc);
}
void* imp_Nav_pop(void* self, const char*, int) {
    auto* n = static_cast<NavControllerObj*>(self);
    if (n->stack.size() <= 1) return nullptr;
    void* popped = n->stack.back();
    n->stack.pop_back();
    return popped;
}
void* imp_Nav_top(void* self, const char*) {
    auto* n = static_cast<NavControllerObj*>(self);
    return n->stack.empty() ? nullptr : n->stack.back();
}
void imp_Table_reloadData(void*, const char*) {}
void imp_UIButton_addTarget(void* self, const char*, void* target, const char* action, uint64_t events) {
    if (self && target && action) {
        g_btn_actions[static_cast<BirViewObj*>(self)].push_back({target, action, events});
    }
}

// UIViewController
void* imp_VC_alloc(void* cls, const char*) {
    auto* vc = new ViewControllerObj(); vc->hdr.isa = static_cast<ObjcClass*>(cls); return vc;
}
void imp_VC_loadView(void* self, const char*) {
    auto* vc = static_cast<ViewControllerObj*>(self);
    if (!vc->view) {
        vc->view = static_cast<BirViewObj*>(objc_alloc_object(g_uiview_cls));
        vc->view->frame = {0, 0, 1080, 2400};
    }
}
void imp_VC_viewDidLoad(void*, const char*) {}
void* imp_VC_view(void* self, const char*) {
    auto* vc = static_cast<ViewControllerObj*>(self);
    if (!vc->loaded) {
        vc->loaded = true;
        if (void* lv = bir_objc_lookup_imp(self, "loadView")) {
            reinterpret_cast<void (*)(void*, const char*)>(lv)(self, "loadView");
        }
        if (void* vdl = bir_objc_lookup_imp(self, "viewDidLoad")) {
            reinterpret_cast<void (*)(void*, const char*)>(vdl)(self, "viewDidLoad");
        }
    }
    return vc->view;
}
void imp_VC_setView(void* self, const char*, void* v) {
    if (self) static_cast<ViewControllerObj*>(self)->view = static_cast<BirViewObj*>(v);
}

// UIWindow
void imp_UIWindow_setRootVC(void* self, const char*, void* vc) {
    if (!self || !vc) return;
    if (void* getV = bir_objc_lookup_imp(vc, "view")) {
        void* rootView = reinterpret_cast<void* (*)(void*, const char*)>(getV)(vc, "view");
        imp_UIView_addSubview(self, "addSubview:", rootView);
    }
}
void imp_UIWindow_makeKeyAndVisible(void* self, const char*) { g_key_window = static_cast<BirViewObj*>(self); }

// UIScreen / UIApplication
void* imp_UIScreen_main(void*, const char*) { return g_main_screen; }
double imp_UIScreen_scale(void*, const char*) { return 3.0; }
void* imp_UIApp_shared(void*, const char*) { return g_shared_app; }

bool hit_test_and_fire(const BirViewObj* v, int tx, int ty, int ox, int oy) {
    if (!v) return false;
    int x0 = ox + (int)v->frame.x, y0 = oy + (int)v->frame.y;
    int x1 = x0 + (int)v->frame.w, y1 = y0 + (int)v->frame.h;
    if (tx < x0 || tx >= x1 || ty < y0 || ty >= y1) return false;
    // 子视图逆序（最上层）优先命中
    for (auto it = v->subviews.rbegin(); it != v->subviews.rend(); ++it) {
        if (hit_test_and_fire(*it, tx, ty, x0, y0)) return true;
    }
    auto ait = g_btn_actions.find(v);
    if (ait != g_btn_actions.end() && !ait->second.empty()) {
        for (const auto& act : ait->second) {
            if (void* imp = bir_objc_lookup_imp(act.target, act.action.c_str())) {
                reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(
                    act.target, act.action.c_str(), const_cast<BirViewObj*>(v));
            }
        }
        return true;
    }
    return false;
}

int connect_host() {
#ifdef SOCK_CLOEXEC
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
#else
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd >= 0) fcntl(fd, F_SETFD, FD_CLOEXEC);
#endif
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
        const char* cname = nsstring_to_cstr(delegate_name);
        auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
        if (void* dcls = getCls ? getCls(cname) : nullptr) {
            void* del = objc_alloc_object(static_cast<ObjcClass*>(dcls));
            if (del) {
                if (void* init_imp = bir_objc_lookup_imp(del, "init")) {
                    using InitFn = void* (*)(void*, const char*);
                    void* inited = reinterpret_cast<InitFn>(init_imp)(del, "init");
                    if (inited) del = inited;
                }
            }
            if (void* imp = bir_objc_lookup_imp(del, "application:didFinishLaunchingWithOptions:")) {
                reinterpret_cast<int (*)(void*, const char*, void*, void*)>(imp)(
                    del, "application:didFinishLaunchingWithOptions:", g_shared_app, nullptr);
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
                g_uikit_quit.store(false, std::memory_order_release);
                g_uikit_dirty.store(true, std::memory_order_release);
                const char* oneshot = getenv("BIR_ONESHOT");
                bool is_oneshot = (oneshot && strcmp(oneshot, "1") == 0);
                uint64_t seq = 1;

                while (!g_uikit_quit.load(std::memory_order_acquire)) {
                    runloop_pump_once();
                    if (displaylink_tick_vsync() > 0) g_uikit_dirty.store(true, std::memory_order_release);
                    if (coreanimation_step(0.016) > 0) g_uikit_dirty.store(true, std::memory_order_release);

                    if (g_uikit_dirty.exchange(false, std::memory_order_acq_rel)) {
                        if (g_key_window) cg_paint_view_tree(px, rep.stride, W, H, g_key_window, 0, 0);
                        BirDispMsg sh{}; sh.abi_version = BIR_DISP_ABI_VERSION; sh.op = BIR_OP_SHOW;
                        sh.seq = seq++; sh.layer_count = 1;
                        sh.layers[0].buffer_id = rep.buffer_id;
                        sh.layers[0].dst[2] = W; sh.layers[0].dst[3] = H;
                        sh.layers[0].crop[2] = W; sh.layers[0].crop[3] = H;
                        sh.layers[0].alpha = 1.f; sh.layers[0].fence_idx = -1;
                        send(dfd, &sh, BIR_DISP_HEAD_SIZE + sizeof(BirDispLayer), MSG_NOSIGNAL);
                        BirDispMsg dn{}; int df = -1; recv_disp(dfd, dn, df); if (df >= 0) close(df);
                    }
                    if (is_oneshot) break;
                    usleep(16000);
                }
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

void uikit_set_key_window(BirViewObj* win) { g_key_window = win; g_uikit_dirty.store(true); }
BirViewObj* uikit_get_key_window() { return g_key_window; }
bool uikit_dispatch_touch(int x, int y) {
    bool hit = hit_test_and_fire(g_key_window, x, y, 0, 0);
    if (hit) g_uikit_dirty.store(true, std::memory_order_release);
    return hit;
}
void uikit_request_quit() { g_uikit_quit.store(true, std::memory_order_release); }

void register_uikit_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* resp  = objc_register_builtin_class("UIResponder", nsObj);

    auto* col = objc_register_builtin_class("UIColor", nsObj);
    objc_add_class_method(col, "colorWithRed:green:blue:alpha:", reinterpret_cast<void*>(imp_UIColor_rgba));

    objc_register_builtin_class("UIFont", nsObj);

    g_uiview_cls = objc_register_builtin_class("UIView", resp);
    objc_add_instance_method(g_uiview_cls, "initWithFrame:", reinterpret_cast<void*>(imp_UIView_initWithFrame));
    objc_add_instance_method(g_uiview_cls, "setBackgroundColor:", reinterpret_cast<void*>(imp_UIView_setBg));
    objc_add_instance_method(g_uiview_cls, "addSubview:", reinterpret_cast<void*>(imp_UIView_addSubview));
    objc_add_instance_method(g_uiview_cls, "layer", reinterpret_cast<void*>(imp_UIView_layer));
    objc_add_instance_method(g_uiview_cls, "setCornerRadius:", reinterpret_cast<void*>(imp_UIView_setCornerRadius));

    auto* lbl = objc_register_builtin_class("UILabel", g_uiview_cls);
    objc_add_instance_method(lbl, "setText:", reinterpret_cast<void*>(imp_UILabel_setText));
    objc_add_instance_method(lbl, "setTextColor:", reinterpret_cast<void*>(imp_UILabel_setTextColor));

    g_uiimage_cls = objc_register_builtin_class("UIImage", nsObj);
    objc_add_class_method(g_uiimage_cls, "imageWithData:", reinterpret_cast<void*>(imp_UIImage_withData));
    objc_add_class_method(g_uiimage_cls, "imageWithContentsOfFile:", reinterpret_cast<void*>(imp_UIImage_withFile));

    auto* imgv = objc_register_builtin_class("UIImageView", g_uiview_cls);
    objc_add_instance_method(imgv, "setImage:", reinterpret_cast<void*>(imp_UIImageView_setImage));
    objc_add_instance_method(imgv, "initWithImage:", reinterpret_cast<void*>(imp_UIImageView_initWithImage));

    auto* scroll = objc_register_builtin_class("UIScrollView", g_uiview_cls);
    auto* table  = objc_register_builtin_class("UITableView", scroll);
    objc_add_instance_method(table, "reloadData", reinterpret_cast<void*>(imp_Table_reloadData));

    auto* ctrl = objc_register_builtin_class("UIControl", g_uiview_cls);
    objc_add_instance_method(ctrl, "addTarget:action:forControlEvents:", reinterpret_cast<void*>(imp_UIButton_addTarget));
    auto* btn = objc_register_builtin_class("UIButton", ctrl);
    objc_add_instance_method(btn, "setTitle:forState:", reinterpret_cast<void*>(imp_UIButton_setTitle));

    auto* vc = objc_register_builtin_class("UIViewController", resp);
    objc_add_class_method(vc, "alloc", reinterpret_cast<void*>(imp_VC_alloc));
    objc_add_instance_method(vc, "loadView", reinterpret_cast<void*>(imp_VC_loadView));
    objc_add_instance_method(vc, "viewDidLoad", reinterpret_cast<void*>(imp_VC_viewDidLoad));
    objc_add_instance_method(vc, "view", reinterpret_cast<void*>(imp_VC_view));
    objc_add_instance_method(vc, "setView:", reinterpret_cast<void*>(imp_VC_setView));

    auto* nav = objc_register_builtin_class("UINavigationController", vc);
    objc_add_class_method(nav, "alloc", reinterpret_cast<void*>(imp_Nav_alloc));
    objc_add_instance_method(nav, "initWithRootViewController:", reinterpret_cast<void*>(imp_Nav_initWithRoot));
    objc_add_instance_method(nav, "pushViewController:animated:", reinterpret_cast<void*>(imp_Nav_push));
    objc_add_instance_method(nav, "popViewControllerAnimated:", reinterpret_cast<void*>(imp_Nav_pop));
    objc_add_instance_method(nav, "topViewController", reinterpret_cast<void*>(imp_Nav_top));

    auto* win = objc_register_builtin_class("UIWindow", g_uiview_cls);
    objc_add_instance_method(win, "setRootViewController:", reinterpret_cast<void*>(imp_UIWindow_setRootVC));
    objc_add_instance_method(win, "makeKeyAndVisible", reinterpret_cast<void*>(imp_UIWindow_makeKeyAndVisible));

    auto* scr = objc_register_builtin_class("UIScreen", nsObj);
    objc_add_class_method(scr, "mainScreen", reinterpret_cast<void*>(imp_UIScreen_main));
    objc_add_instance_method(scr, "scale", reinterpret_cast<void*>(imp_UIScreen_scale));
    g_main_screen = static_cast<ObjcObject*>(objc_alloc_object(scr));

    auto* app = objc_register_builtin_class("UIApplication", resp);
    objc_add_class_method(app, "sharedApplication", reinterpret_cast<void*>(imp_UIApp_shared));
    g_shared_app = static_cast<ObjcObject*>(objc_alloc_object(app));
}

} // namespace bir

extern "C" void* bir_resolve_uikit_symbol(const char* s) {
    if (strcmp(s, "UIApplicationMain") == 0) return reinterpret_cast<void*>(bir::darwin_UIApplicationMain);
    return nullptr;
}
