// 洁净室 Objective-C 2.0 运行时 + Darwin libSystem/Mach IPC + Foundation + UIKit 显示桥接
#include "macho.h"
#include "../protocol/disp.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <unordered_map>
#include <vector>

extern "C" void bir_objc_msgSend();

namespace {

// ---- 洁净室 Objective-C 2.0 类与对象模型 ----
struct BirMethod {
    std::string sel;
    void* imp = nullptr;
};

struct BirClass;
struct BirObjHeader {
    BirClass* isa = nullptr;
    int32_t   refcount = 1;
    uint32_t  kind = 0; // 0=generic, 1=NSString, 2=UIColor, 3=UIView/UIWindow
};

struct BirClass {
    BirObjHeader hdr; // 类对象自身也是对象（支持 +classMethod 分发）
    std::string name;
    BirClass* superclass = nullptr;
    std::vector<BirMethod> instance_methods;
    std::vector<BirMethod> class_methods;
    size_t extra_bytes = 0;
};

struct BirStringObj {
    BirObjHeader hdr;
    std::string text;
};

struct BirColorObj {
    BirObjHeader hdr;
    float r = 0.f, g = 0.f, b = 0.f, a = 1.f;
};

struct BirRect { double x, y, w, h; };

struct BirViewObj {
    BirObjHeader hdr;
    BirRect frame{0, 0, 1080, 2400};
    uint32_t bg_rgba = 0xFF280C12u; // 深紫默认底色
    std::vector<BirViewObj*> subviews;
};

std::unordered_map<std::string, BirClass*> g_classes;
std::unordered_map<std::string, const char*> g_selectors;
BirClass* g_meta_root = nullptr;
BirViewObj* g_key_window = nullptr;
std::string g_space_id = "default";
std::string g_bundle_dir;
std::string g_data_dir;

const char* intern_sel(const char* name) {
    if (!name) return "";
    auto it = g_selectors.find(name);
    if (it != g_selectors.end()) return it->second;
    char* dup = strdup(name);
    g_selectors[name] = dup;
    return dup;
}

BirClass* find_or_register_class(const char* name, BirClass* super, size_t extra = 0) {
    auto it = g_classes.find(name);
    if (it != g_classes.end()) return it->second;
    auto* cls = new BirClass();
    cls->hdr.isa = g_meta_root ? g_meta_root : cls;
    cls->hdr.refcount = 1000000;
    cls->name = name;
    cls->superclass = super;
    cls->extra_bytes = extra;
    g_classes[name] = cls;
    return cls;
}

void add_inst_method(BirClass* cls, const char* sel, void* imp) {
    for (auto& m : cls->instance_methods) {
        if (m.sel == sel) { m.imp = imp; return; }
    }
    cls->instance_methods.push_back({sel, imp});
}

void add_cls_method(BirClass* cls, const char* sel, void* imp) {
    for (auto& m : cls->class_methods) {
        if (m.sel == sel) { m.imp = imp; return; }
    }
    cls->class_methods.push_back({sel, imp});
}

// ---- 内置 Foundation / UIKit 方法实现 ----
void* imp_NSObject_alloc(void* cls_ptr, const char*) {
    auto* cls = static_cast<BirClass*>(cls_ptr);
    if (cls->name == "UIView" || cls->name == "UIWindow") {
        auto* v = new BirViewObj();
        v->hdr.isa = cls;
        v->hdr.kind = 3;
        return v;
    }
    if (cls->name == "UIColor") {
        auto* c = new BirColorObj();
        c->hdr.isa = cls;
        c->hdr.kind = 2;
        return c;
    }
    if (cls->name == "NSString") {
        auto* s = new BirStringObj();
        s->hdr.isa = cls;
        s->hdr.kind = 1;
        return s;
    }
    auto* obj = static_cast<BirObjHeader*>(calloc(1, sizeof(BirObjHeader) + cls->extra_bytes));
    obj->isa = cls;
    obj->refcount = 1;
    return obj;
}

void* imp_NSObject_init(void* self, const char*) { return self; }
void* imp_NSObject_new(void* cls, const char* sel) {
    void* o = imp_NSObject_alloc(cls, sel);
    return imp_NSObject_init(o, "init");
}

void* imp_NSString_withUTF8(void* cls, const char*, const char* cstr) {
    auto* s = static_cast<BirStringObj*>(imp_NSObject_alloc(cls, "alloc"));
    s->text = cstr ? cstr : "";
    return s;
}

const char* imp_NSString_UTF8(void* self, const char*) {
    if (!self) return "";
    return static_cast<BirStringObj*>(self)->text.c_str();
}

uint64_t imp_NSString_length(void* self, const char*) {
    if (!self) return 0;
    return static_cast<BirStringObj*>(self)->text.size();
}

void* imp_UIColor_rgba(void* cls, const char*, double r, double g, double b, double a) {
    auto* c = static_cast<BirColorObj*>(imp_NSObject_alloc(cls, "alloc"));
    c->r = (float)r; c->g = (float)g; c->b = (float)b; c->a = (float)a;
    return c;
}

void* imp_UIView_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    return v;
}

void imp_UIView_setBg(void* self, const char*, void* color_obj) {
    if (!self || !color_obj) return;
    auto* v = static_cast<BirViewObj*>(self);
    auto* c = static_cast<BirColorObj*>(color_obj);
    auto ch = [](float f) -> uint32_t {
        int iv = (int)(f * 255.f + 0.5f);
        if (iv < 0) iv = 0; if (iv > 255) iv = 255;
        return (uint32_t)iv;
    };
    v->bg_rgba = ch(c->r) | (ch(c->g) << 8) | (ch(c->b) << 16) | (ch(c->a) << 24);
}

void imp_UIView_addSubview(void* self, const char*, void* child) {
    if (!self || !child) return;
    static_cast<BirViewObj*>(self)->subviews.push_back(static_cast<BirViewObj*>(child));
}

void imp_UIWindow_makeKeyAndVisible(void* self, const char*) {
    g_key_window = static_cast<BirViewObj*>(self);
}

// ---- 显示协议连接器（对接 Android libbir_native.so 的 ASurfaceControl） ----
int connect_display_host() {
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::string name = "bir_disp_" + g_space_id;
    addr.sun_path[0] = '\0';
    memcpy(addr.sun_path + 1, name.c_str(), name.size());
    socklen_t len = (socklen_t)(offsetof(sockaddr_un, sun_path) + 1 + name.size());
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), len) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool disp_send(int fd, const BirDispMsg& m, size_t sz) {
    return send(fd, &m, sz, MSG_NOSIGNAL) == (ssize_t)sz;
}

bool disp_recv(int fd, BirDispMsg& m, int& out_fd) {
    out_fd = -1;
    iovec iov{&m, sizeof(m)};
    char cbuf[CMSG_SPACE(sizeof(int))]{};
    msghdr mh{}; mh.msg_iov = &iov; mh.msg_iovlen = 1; mh.msg_control = cbuf; mh.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(fd, &mh, 0);
    if (n < (ssize_t)BIR_DISP_HEAD_SIZE) return false;
    for (cmsghdr* cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            memcpy(&out_fd, CMSG_DATA(cm), sizeof(int));
        }
    }
    return true;
}

void paint_view(uint8_t* px, uint32_t stride, int W, int H, const BirViewObj* v, int ox, int oy) {
    if (!v) return;
    int x0 = ox + (int)v->frame.x;
    int y0 = oy + (int)v->frame.y;
    int x1 = x0 + (int)v->frame.w;
    int y1 = y0 + (int)v->frame.h;
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
    if (x1 > W) x1 = W; if (y1 > H) y1 = H;
    for (int y = y0; y < y1; y++) {
        auto* row = reinterpret_cast<uint32_t*>(px + (size_t)y * stride);
        for (int x = x0; x < x1; x++) row[x] = v->bg_rgba;
    }
    for (const auto* child : v->subviews) paint_view(px, stride, W, H, child, x0, y0);
}

// ---- Darwin BSD / Mach / ObjC / UIKit 导出桩 ----
uint32_t g_mach_task_self = 0x103u;

uint64_t darwin_mach_absolute_time() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

struct MachTimebaseInfo { uint32_t numer, denom; };
int darwin_mach_timebase_info(MachTimebaseInfo* info) {
    if (info) { info->numer = 1; info->denom = 1; }
    return 0;
}

int darwin_sysctlbyname(const char* name, void* oldp, size_t* oldlenp, void*, size_t) {
    if (!name || !oldlenp) return -1;
    const char* val = nullptr;
    if (strcmp(name, "hw.machine") == 0) val = "iPhone15,2";
    else if (strcmp(name, "kern.osversion") == 0) val = "22A3354";
    else if (strcmp(name, "kern.ostype") == 0) val = "Darwin";
    if (!val) { errno = ENOENT; return -1; }
    size_t len = strlen(val) + 1;
    if (oldp) {
        size_t copy = (*oldlenp < len) ? *oldlenp : len;
        memcpy(oldp, val, copy);
    }
    *oldlenp = len;
    return 0;
}

void darwin_NSLog(void* ns_fmt, ...) {
    const char* fmt = ns_fmt ? static_cast<BirStringObj*>(ns_fmt)->text.c_str() : "(null)";
    fprintf(stderr, "[NSLog] %s\n", fmt);
    fflush(stderr);
}

void* darwin_objc_getClass(const char* name) {
    if (!name) return nullptr;
    auto it = g_classes.find(name);
    return (it != g_classes.end()) ? it->second : nullptr;
}

const char* darwin_sel_registerName(const char* name) { return intern_sel(name); }

void* darwin_objc_allocateClassPair(void* super, const char* name, size_t extra) {
    return find_or_register_class(name, static_cast<BirClass*>(super), extra);
}

void darwin_objc_registerClassPair(void*) {}

int darwin_class_addMethod(void* cls, const char* sel, void* imp, const char*) {
    if (!cls || !sel || !imp) return 0;
    add_inst_method(static_cast<BirClass*>(cls), sel, imp);
    return 1;
}

void* darwin_objc_retain(void* obj) {
    if (obj) static_cast<BirObjHeader*>(obj)->refcount++;
    return obj;
}

void darwin_objc_release(void* obj) {
    if (!obj) return;
    auto* h = static_cast<BirObjHeader*>(obj);
    if (h->refcount < 1000000 && --h->refcount <= 0) {
        if (h->kind == 1) delete static_cast<BirStringObj*>(obj);
        else if (h->kind == 2) delete static_cast<BirColorObj*>(obj);
        else if (h->kind == 3) delete static_cast<BirViewObj*>(obj);
        else free(obj);
    }
}

void* darwin_objc_autoreleasePoolPush() { return reinterpret_cast<void*>(0x1); }
void  darwin_objc_autoreleasePoolPop(void*) {}

int darwin_UIApplicationMain(int, char**, void*, void* delegate_cls_name) {
    // 1. 若传入 AppDelegate 类名，实例化并调用 application:didFinishLaunchingWithOptions:
    if (delegate_cls_name) {
        const char* cname = static_cast<BirStringObj*>(delegate_cls_name)->text.c_str();
        void* dcls = darwin_objc_getClass(cname);
        if (dcls) {
            void* del = imp_NSObject_new(dcls, "new");
            void* imp = bir_objc_lookup_imp(del, "application:didFinishLaunchingWithOptions:");
            if (imp) {
                auto fn = reinterpret_cast<int (*)(void*, const char*, void*, void*)>(imp);
                fn(del, "application:didFinishLaunchingWithOptions:", nullptr, nullptr);
            }
        }
    }

    // 2. 尝试连接 Android 宿主显示服务；若在线，将 UIWindow/UIView 视图树实时呈像到 ASurfaceControl！
    int dfd = connect_display_host();
    if (dfd >= 0) {
        BirDispMsg req{}; req.abi_version = BIR_DISP_ABI_VERSION; req.op = BIR_OP_DISPLAY;
        disp_send(dfd, req, BIR_DISP_HEAD_SIZE);
        BirDispMsg hello{}; int unused_fd = -1;
        int W = 1080, H = 2400;
        if (disp_recv(dfd, hello, unused_fd) && hello.op == BIR_OP_HELLO) {
            if (hello.width > 0) W = hello.width;
            if (hello.height > 0) H = hello.height;
        }
        if (unused_fd >= 0) close(unused_fd);

        BirDispMsg alloc{}; alloc.abi_version = BIR_DISP_ABI_VERSION; alloc.op = BIR_OP_ALLOC;
        alloc.width = W; alloc.height = H; alloc.fmt = BIR_FMT_RGBA8888;
        disp_send(dfd, alloc, BIR_DISP_HEAD_SIZE);
        BirDispMsg arep{}; int mfd = -1;
        if (disp_recv(dfd, arep, mfd) && arep.buffer_id && mfd >= 0) {
            size_t sz = (size_t)arep.stride * (size_t)H;
            auto* px = static_cast<uint8_t*>(mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0));
            if (px != MAP_FAILED) {
                if (g_key_window) {
                    paint_view(px, arep.stride, W, H, g_key_window, 0, 0);
                } else {
                    for (int y = 0; y < H; y++) {
                        auto* row = reinterpret_cast<uint32_t*>(px + (size_t)y * arep.stride);
                        for (int x = 0; x < W; x++) row[x] = 0xFFD9286Du;
                    }
                }
                BirDispMsg show{}; show.abi_version = BIR_DISP_ABI_VERSION; show.op = BIR_OP_SHOW;
                show.seq = 1; show.layer_count = 1;
                show.layers[0].buffer_id = arep.buffer_id;
                show.layers[0].dst[2] = W; show.layers[0].dst[3] = H;
                show.layers[0].crop[2] = W; show.layers[0].crop[3] = H;
                show.layers[0].alpha = 1.f; show.layers[0].fence_idx = -1;
                disp_send(dfd, show, BIR_DISP_HEAD_SIZE + sizeof(BirDispLayer));
                BirDispMsg done{}; int df = -1;
                disp_recv(dfd, done, df);
                if (df >= 0) close(df);

                // 若非单帧测试模式，保持运行直到收到返回键 (KEY_BACK=158)
                const char* oneshot = getenv("BIR_ONESHOT");
                if (!oneshot || strcmp(oneshot, "1") != 0) {
                    int kfd = open((g_data_dir + "/../../dev/input/event1").c_str(), O_RDONLY | O_NONBLOCK);
                    struct Ev { int64_t s, u; uint16_t t, c; int32_t v; };
                    bool quit = false;
                    while (!quit) {
                        Ev ev{};
                        while (kfd >= 0 && read(kfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                            if (ev.t == 1 && ev.c == 158 && ev.v == 1) quit = true;
                        }
                        usleep(33000);
                    }
                    if (kfd >= 0) close(kfd);
                    BirDispMsg foc{}; foc.abi_version = BIR_DISP_ABI_VERSION; foc.op = BIR_OP_FOCUS; foc.layer_count = 0;
                    disp_send(dfd, foc, BIR_DISP_HEAD_SIZE);
                }
                munmap(px, sz);
            }
            close(mfd);
            BirDispMsg fr{}; fr.abi_version = BIR_DISP_ABI_VERSION; fr.op = BIR_OP_FREE; fr.buffer_id = arep.buffer_id;
            disp_send(dfd, fr, BIR_DISP_HEAD_SIZE);
        }
        close(dfd);
    }
    return 0;
}

} // namespace

extern "C" void* bir_objc_lookup_imp(void* obj, const char* sel) {
    if (!obj || !sel) return nullptr;
    auto* hdr = static_cast<BirObjHeader*>(obj);
    // 判定是否是类对象调用 (+classMethod) 还是实例对象调用 (-instanceMethod)
    if (hdr->isa == g_meta_root) {
        for (BirClass* c = static_cast<BirClass*>(obj); c; c = c->superclass) {
            for (const auto& m : c->class_methods) if (m.sel == sel) return m.imp;
        }
    }
    for (BirClass* c = hdr->isa; c; c = c->superclass) {
        for (const auto& m : c->instance_methods) if (m.sel == sel) return m.imp;
    }
    return nullptr;
}

extern "C" void bir_init_frameworks(const char* bundle_dir, const char* data_dir, const char* space_id) {
    g_bundle_dir = bundle_dir ? bundle_dir : "";
    g_data_dir = data_dir ? data_dir : "";
    g_space_id = (space_id && space_id[0]) ? space_id : "default";

    g_meta_root = new BirClass();
    g_meta_root->name = "<MetaClass>";
    g_meta_root->hdr.isa = g_meta_root;

    BirClass* nsObj = find_or_register_class("NSObject", nullptr);
    add_cls_method(nsObj, "alloc", reinterpret_cast<void*>(imp_NSObject_alloc));
    add_cls_method(nsObj, "new", reinterpret_cast<void*>(imp_NSObject_new));
    add_inst_method(nsObj, "init", reinterpret_cast<void*>(imp_NSObject_init));

    BirClass* nsStr = find_or_register_class("NSString", nsObj);
    add_cls_method(nsStr, "stringWithUTF8String:", reinterpret_cast<void*>(imp_NSString_withUTF8));
    add_inst_method(nsStr, "UTF8String", reinterpret_cast<void*>(imp_NSString_UTF8));
    add_inst_method(nsStr, "length", reinterpret_cast<void*>(imp_NSString_length));

    BirClass* uiColor = find_or_register_class("UIColor", nsObj);
    add_cls_method(uiColor, "colorWithRed:green:blue:alpha:", reinterpret_cast<void*>(imp_UIColor_rgba));

    BirClass* uiView = find_or_register_class("UIView", nsObj);
    add_inst_method(uiView, "initWithFrame:", reinterpret_cast<void*>(imp_UIView_initWithFrame));
    add_inst_method(uiView, "setBackgroundColor:", reinterpret_cast<void*>(imp_UIView_setBg));
    add_inst_method(uiView, "addSubview:", reinterpret_cast<void*>(imp_UIView_addSubview));

    BirClass* uiWin = find_or_register_class("UIWindow", uiView);
    add_inst_method(uiWin, "makeKeyAndVisible", reinterpret_cast<void*>(imp_UIWindow_makeKeyAndVisible));
}

extern "C" void* bir_resolve_symbol(const char* sym) {
    if (!sym) return nullptr;
    // Darwin C/ObjC 符号默认带前导 '_'
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    if (strcmp(s, "objc_msgSend") == 0) return reinterpret_cast<void*>(bir_objc_msgSend);
    if (strcmp(s, "objc_getClass") == 0) return reinterpret_cast<void*>(darwin_objc_getClass);
    if (strcmp(s, "sel_registerName") == 0) return reinterpret_cast<void*>(darwin_sel_registerName);
    if (strcmp(s, "objc_allocateClassPair") == 0) return reinterpret_cast<void*>(darwin_objc_allocateClassPair);
    if (strcmp(s, "objc_registerClassPair") == 0) return reinterpret_cast<void*>(darwin_objc_registerClassPair);
    if (strcmp(s, "class_addMethod") == 0) return reinterpret_cast<void*>(darwin_class_addMethod);
    if (strcmp(s, "objc_retain") == 0) return reinterpret_cast<void*>(darwin_objc_retain);
    if (strcmp(s, "objc_release") == 0) return reinterpret_cast<void*>(darwin_objc_release);
    if (strcmp(s, "objc_autoreleasePoolPush") == 0) return reinterpret_cast<void*>(darwin_objc_autoreleasePoolPush);
    if (strcmp(s, "objc_autoreleasePoolPop") == 0) return reinterpret_cast<void*>(darwin_objc_autoreleasePoolPop);

    if (strcmp(s, "mach_task_self_") == 0) return &g_mach_task_self;
    if (strcmp(s, "mach_absolute_time") == 0) return reinterpret_cast<void*>(darwin_mach_absolute_time);
    if (strcmp(s, "mach_timebase_info") == 0) return reinterpret_cast<void*>(darwin_mach_timebase_info);
    if (strcmp(s, "sysctlbyname") == 0) return reinterpret_cast<void*>(darwin_sysctlbyname);
    if (strcmp(s, "NSLog") == 0) return reinterpret_cast<void*>(darwin_NSLog);
    if (strcmp(s, "UIApplicationMain") == 0) return reinterpret_cast<void*>(darwin_UIApplicationMain);

    if (strcmp(s, "printf") == 0) return reinterpret_cast<void*>(printf);
    if (strcmp(s, "puts") == 0) return reinterpret_cast<void*>(puts);
    if (strcmp(s, "malloc") == 0) return reinterpret_cast<void*>(malloc);
    if (strcmp(s, "calloc") == 0) return reinterpret_cast<void*>(calloc);
    if (strcmp(s, "free") == 0) return reinterpret_cast<void*>(free);
    if (strcmp(s, "memcpy") == 0) return reinterpret_cast<void*>(memcpy);
    if (strcmp(s, "strlen") == 0) return reinterpret_cast<void*>(strlen);
    if (strcmp(s, "strcmp") == 0) return reinterpret_cast<void*>(strcmp);
    return nullptr;
}
