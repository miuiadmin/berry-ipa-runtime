// UIKit 洁净室实现：UIResponder / UIScreen / UIColor / UIFont / UIView / UILabel / UIButton(触摸命中路由) /
// UIViewController / UIWindow / UIApplication / UIApplicationMain -> display.h 呈像到 Android ASurfaceControl
#include "bir/automation.h"
#include "bir/cgbi.h"
#include "bir/darwin.h"
#include "bir/display.h"
#include "bir/diag.h"
#include "bir/objc.h"

#include <atomic>
#include <algorithm>
#include <cmath>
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

extern "C" int bir_is_block_ptr(void*);
namespace bir {
void bir_post_notification(const char* name, void* sender);
void invoke_block_void(void* blk);

const std::string& runtime_space_id();
const char* nsstring_to_cstr(const void* obj);

struct ButtonAction { void* target = nullptr; std::string action; uint64_t events = 0; };
using ViewControllerObj = BirViewControllerObj;

namespace {

BirViewObj* g_key_window = nullptr;
std::atomic<bool> g_uikit_quit{false};
std::atomic<bool> g_uikit_dirty{true};
ObjcObject* g_main_screen = nullptr;
ObjcObject* g_shared_app = nullptr;
void* g_app_delegate = nullptr;
std::unordered_map<const void*, void*> g_window_root_vc;
ObjcClass*  g_uiview_cls = nullptr;
std::unordered_map<const BirViewObj*, std::string> g_view_texts;
std::unordered_map<const BirViewObj*, std::vector<ButtonAction>> g_btn_actions;

struct UIRectVal { double x; double y; double w; double h; };
struct UISizeVal { double w; double h; };
struct UIPointVal { double x; double y; };
struct UIEdgeInsetsVal { double top; double left; double bottom; double right; };

void* make_ui_object(const char* name) {
    ObjcClass* cls = static_cast<ObjcClass*>(objc_get_class(name));
    return cls ? objc_alloc_object(cls) : nullptr;
}
void* make_color_obj(const char* cls_name, double r, double g, double b, double a) {
    void* obj = make_ui_object(cls_name);
    if (!obj) return nullptr;
    auto* c = static_cast<BirColorObj*>(obj);
    c->r = (float)r; c->g = (float)g; c->b = (float)b; c->a = (float)a;
    return obj;
}
void* make_ns_mutable_array() {
    ObjcClass* cls = static_cast<ObjcClass*>(objc_get_class("NSMutableArray"));
    if (!cls) return nullptr;
    if (void* imp = bir_objc_lookup_imp(cls, "alloc")) {
        auto fn = reinterpret_cast<void* (*)(void*, const char*)>(imp);
        return fn(cls, "alloc");
    }
    return nullptr;
}
void ns_array_add(void* arr, void* obj) {
    if (!arr || !obj) return;
    if (void* imp = bir_objc_lookup_imp(arr, "addObject:")) {
        reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(arr, "addObject:", obj);
    }
}
std::unordered_map<const void*, std::vector<void*>> g_layer_sublayers;
ObjcObject* g_trait_collection = nullptr;

void* imp_UIColor_white(void* cls, const char*) { return make_color_obj("UIColor", 1,1,1,1); }
void* imp_UIColor_black(void* cls, const char*) { return make_color_obj("UIColor", 0,0,0,1); }
void* imp_UIColor_clear(void* cls, const char*) { return make_color_obj("UIColor", 0,0,0,0); }
void* imp_UIColor_gray(void* cls, const char*) { return make_color_obj("UIColor", 0.5,0.5,0.5,1); }
void* imp_UIColor_lightGray(void* cls, const char*) { return make_color_obj("UIColor", 0.8,0.8,0.8,1); }
void* imp_UIColor_darkGray(void* cls, const char*) { return make_color_obj("UIColor", 0.3,0.3,0.3,1); }
void* imp_UIColor_red(void* cls, const char*) { return make_color_obj("UIColor", 1,0,0,1); }
void* imp_UIColor_green(void* cls, const char*) { return make_color_obj("UIColor", 0,1,0,1); }
void* imp_UIColor_blue(void* cls, const char*) { return make_color_obj("UIColor", 0,0.48,1,1); }
void* imp_UIColor_orange(void* cls, const char*) { return make_color_obj("UIColor", 1,0.58,0,1); }
void* imp_UIColor_yellow(void* cls, const char*) { return make_color_obj("UIColor", 1,0.8,0,1); }
void* imp_UIColor_purple(void* cls, const char*) { return make_color_obj("UIColor", 0.5,0,0.5,1); }
void* imp_UIColor_systemBlue(void* cls, const char*) { return make_color_obj("UIColor", 0,0.48,1,1); }
void* imp_UIColor_label(void* cls, const char*) { return make_color_obj("UIColor", 0,0,0,1); }
void* imp_UIColor_secLabel(void* cls, const char*) { return make_color_obj("UIColor", 0.3,0.3,0.3,1); }
void* imp_UIColor_sysBg(void* cls, const char*) { return make_color_obj("UIColor", 1,1,1,1); }
void* imp_UIColor_secBg(void* cls, const char*) { return make_color_obj("UIColor", 0.95,0.95,0.97,1); }
void* imp_UIColor_separator(void* cls, const char*) { return make_color_obj("UIColor", 0.8,0.8,0.8,1); }
void imp_UIColor_init_rgba(void* self, const char*, double r, double g, double b, double a) {
    if (!self) return;
    auto* c = static_cast<BirColorObj*>(self);
    c->r=(float)r; c->g=(float)g; c->b=(float)b; c->a=(float)a;
}
void* imp_UIColor_init_rgba_ret(void* self, const char*, double r, double g, double b, double a) {
    imp_UIColor_init_rgba(self, "", r,g,b,a); return self;
}
void* imp_UIColor_init_white_ret(void* self, const char*, double w, double a) {
    imp_UIColor_init_rgba(self, "", w,w,w,a); return self;
}
void* imp_UIColor_init_hsb_ret(void* self, const char*, double h, double s, double v, double a) {
    double c = v*s, hp = h*6.0, x = c*(1.0 - std::fabs(std::fmod(hp,2.0)-1.0));
    double r=0,g=0,b=0;
    if (hp < 1) { r=c; g=x; }
    else if (hp < 2) { r=x; g=c; }
    else if (hp < 3) { g=c; b=x; }
    else if (hp < 4) { g=x; b=c; }
    else if (hp < 5) { r=x; b=c; }
    else { r=c; b=x; }
    double m = v - c;
    imp_UIColor_init_rgba(self, "", r+m, g+m, b+m, a);
    return self;
}
void* imp_UIColor_class_white(void* cls, const char*, double w, double a) {
    return make_color_obj("UIColor", w,w,w,a);
}
void* imp_UIColor_class_hsb(void* cls, const char*, double h, double s, double v, double a) {
    void* o = make_ui_object("UIColor");
    imp_UIColor_init_hsb_ret(o, "", h,s,v,a);
    return o;
}

void* imp_UIColor_colorWithAlpha(void* self, const char*, double alpha) {
    if (!self) return nullptr;
    auto* c = static_cast<BirColorObj*>(self);
    return make_color_obj("UIColor", c->r, c->g, c->b, alpha);
}
void imp_UIColor_getRGBA(void* self, const char*, double* r, double* g, double* b, double* a) {
    auto* c = self ? static_cast<BirColorObj*>(self) : nullptr;
    if (r) *r = c ? c->r : 0.0;
    if (g) *g = c ? c->g : 0.0;
    if (b) *b = c ? c->b : 0.0;
    if (a) *a = c ? c->a : 1.0;
}
void imp_UIColor_getWhite(void* self, const char*, double* w, double* a) {
    auto* c = self ? static_cast<BirColorObj*>(self) : nullptr;
    if (w) *w = c ? (c->r + c->g + c->b) / 3.0 : 0.0;
    if (a) *a = c ? c->a : 1.0;
}
void imp_UIColor_getHSB(void* self, const char*, double* h, double* s, double* br, double* a) {
    auto* c = self ? static_cast<BirColorObj*>(self) : nullptr;
    double rr = c ? c->r : 0.0, gg = c ? c->g : 0.0, bb = c ? c->b : 0.0;
    double mx = std::max({rr,gg,bb}), mn = std::min({rr,gg,bb}), d = mx - mn;
    double hh = 0.0;
    if (d > 0.0) {
        if (mx == rr) hh = fmod((gg - bb) / d + 6.0, 6.0);
        else if (mx == gg) hh = (bb - rr) / d + 2.0;
        else hh = (rr - gg) / d + 4.0;
        hh /= 6.0;
    }
    if (h) *h = hh;
    if (s) *s = mx > 0.0 ? d / mx : 0.0;
    if (br) *br = mx;
    if (a) *a = c ? c->a : 1.0;
}
void* imp_UILabel_text(void* self, const char*) {
    if (!self) return nullptr;
    ObjcClass* sc = static_cast<ObjcClass*>(objc_get_class("NSString"));
    if (!sc) return nullptr;
    if (void* imp = bir_objc_lookup_imp(sc, "stringWithUTF8String:")) {
        return reinterpret_cast<void* (*)(void*, const char*, const char*)>(imp)(
            sc, "stringWithUTF8String:", static_cast<BirViewObj*>(self)->text.c_str());
    }
    return nullptr;
}
void* imp_UIFont_preferred(void* cls, const char*) { return make_ui_object("UIFont"); }
void* imp_UIFont_size(void* cls, const char*, double) { return make_ui_object("UIFont"); }
void* imp_UIFont_weight(void* cls, const char*, double, double) { return make_ui_object("UIFont"); }
double imp_UIFont_pointSize(void*, const char*) { return 17.0; }

UIRectVal imp_UIScreen_bounds(void*, const char*) { return {0,0,1080,2400}; }
UIRectVal imp_UIApp_statusBarFrame(void*, const char*) { return {0,0,1080,48}; }

void* imp_UIApp_applicationState(void*, const char*) { return nullptr; }
int imp_UIApp_bool0(void*, const char*) { return 0; }
void imp_UIApp_noop(void*, const char*) {}
void imp_UIView_noop(void*, const char*) {}
void imp_UIApp_noop_int(void*, const char*, void*) {}

void* imp_UIView_frame(void* self, const char*) {
    if (!self) return nullptr;
    auto& f = static_cast<BirViewObj*>(self)->frame;
    return nullptr;
}
UIRectVal imp_UIView_frame_val(void* self, const char*) {
    if (!self) return {0,0,0,0};
    auto& f = static_cast<BirViewObj*>(self)->frame;
    return {f.x,f.y,f.w,f.h};
}
UIRectVal imp_UIView_bounds_val(void* self, const char*) {
    if (!self) return {0,0,0,0};
    auto& f = static_cast<BirViewObj*>(self)->frame;
    return {0,0,f.w,f.h};
}
void imp_UIView_setBounds(void* self, const char*, double, double, double w, double h) {
    if (!self) return;
    static_cast<BirViewObj*>(self)->frame.w = w;
    static_cast<BirViewObj*>(self)->frame.h = h;
    g_uikit_dirty.store(true, std::memory_order_release);
}
UIPointVal imp_UIView_center_val(void* self, const char*) {
    if (!self) return {0,0};
    auto& f = static_cast<BirViewObj*>(self)->frame;
    return {f.x + f.w*0.5, f.y + f.h*0.5};
}
void imp_UIView_setCenter(void* self, const char*, double cx, double cy) {
    if (!self) return;
    auto& f = static_cast<BirViewObj*>(self)->frame;
    f.x = cx - f.w*0.5; f.y = cy - f.h*0.5;
    g_uikit_dirty.store(true, std::memory_order_release);
}
void imp_UIView_noop_ptr(void*, const char*, void*) {}
void imp_UIView_noop_i64(void*, const char*, int64_t) {}
int imp_UIView_int0(void*, const char*) { return 0; }
int imp_UIView_int1(void*, const char*) { return 1; }
UIEdgeInsetsVal imp_UIView_edgeZero(void*, const char*) { return {0,0,0,0}; }
void imp_UIView_insertSubviewIdx(void* self, const char*, void* sub, uint64_t idx) {
    if (!self || !sub) return;
    auto* v = static_cast<BirViewObj*>(self);
    auto* c = static_cast<BirViewObj*>(sub);
    size_t pos = (size_t)idx;
    if (pos > v->subviews.size()) pos = v->subviews.size();
    v->subviews.insert(v->subviews.begin() + (long)pos, c);
    g_uikit_dirty.store(true, std::memory_order_release);
}
void* imp_UIView_subviews(void* self, const char*) {
    void* arr = make_ns_mutable_array();
    if (!self) return arr;
    for (auto* sub : static_cast<BirViewObj*>(self)->subviews) ns_array_add(arr, sub);
    return arr;
}
void imp_UIView_addSublayer(void* self, const char*, void* layer) {
    if (self && layer) g_layer_sublayers[self].push_back(layer);
}
void* imp_UIView_sublayers(void* self, const char*) {
    void* arr = make_ns_mutable_array();
    auto it = g_layer_sublayers.find(self);
    if (it != g_layer_sublayers.end()) for (void* l : it->second) ns_array_add(arr, l);
    return arr;
}
void imp_UIView_bringToFront(void* self, const char*, void* sub) {
    if (!self || !sub) return;
    auto& v = static_cast<BirViewObj*>(self)->subviews;
    auto it = std::find(v.begin(), v.end(), sub);
    if (it != v.end()) { v.erase(it); v.push_back(static_cast<BirViewObj*>(sub)); }
    g_uikit_dirty.store(true, std::memory_order_release);
}
void imp_UIView_sendToBack(void* self, const char*, void* sub) {
    if (!self || !sub) return;
    auto& v = static_cast<BirViewObj*>(self)->subviews;
    auto it = std::find(v.begin(), v.end(), sub);
    if (it != v.end()) { v.erase(it); v.insert(v.begin(), static_cast<BirViewObj*>(sub)); }
    g_uikit_dirty.store(true, std::memory_order_release);
}
void imp_UIView_exchangeSubviews(void* self, const char*, uint64_t i, uint64_t j) {
    if (!self) return;
    auto& v = static_cast<BirViewObj*>(self)->subviews;
    if (i < v.size() && j < v.size()) std::swap(v[(size_t)i], v[(size_t)j]);
}
void imp_UIView_removeAllSubviews(void* self, const char*) {
    if (self) static_cast<BirViewObj*>(self)->subviews.clear();
}
void imp_VC_noop(void*, const char*) {}
void imp_VC_noop_ptr(void*, const char*, void*) {}
void* imp_VC_traitCollection(void*, const char*) { return g_trait_collection; }
void imp_VC_present(void* self, const char*, void*, int, void* completion) {
    if (completion && bir_is_block_ptr(completion)) bir::invoke_block_void(completion);
}
void imp_VC_dismiss(void* self, const char*, int, void* completion) {
    if (completion && bir_is_block_ptr(completion)) bir::invoke_block_void(completion);
}
int64_t imp_Trait_uiStyle(void*, const char*) { return 1; } // light
double imp_Trait_scale(void*, const char*) { return 3.0; }
int64_t imp_Trait_sizeClass(void*, const char*) { return 1; }

void* imp_UIColor_rgba(void* cls, const char*, double r, double g, double b, double a) {
    auto* c = static_cast<BirColorObj*>(objc_alloc_object(static_cast<ObjcClass*>(cls)));
    c->r = (float)r; c->g = (float)g; c->b = (float)b; c->a = (float)a;
    return c;
}

void* imp_UIView_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    static_cast<BirViewObj*>(self)->frame = {x, y, w, h};
    g_uikit_dirty.store(true, std::memory_order_release);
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
    if (self && sub) {
        objc_rt_retain(sub);
        auto* v = static_cast<BirViewObj*>(self);
        v->subviews.push_back(static_cast<BirViewObj*>(sub));
    }
    g_uikit_dirty.store(true, std::memory_order_release);
}

// UILabel / UIButton（直接写入 BirViewObj::text，由 CoreGraphics 内建字体光栅化上屏）
void imp_UILabel_setText(void* self, const char*, void* ns_str) {
    if (self) static_cast<BirViewObj*>(self)->text = nsstring_to_cstr(ns_str);
    g_uikit_dirty.store(true, std::memory_order_release);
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
    g_uikit_dirty.store(true, std::memory_order_release);
}

// UIImage / UIImageView（支持标准 PNG 与 Apple CgBI PNG 实时解码上屏）
struct BirDataObjView { ObjcObject hdr; std::vector<uint8_t> bytes; };
ObjcClass* g_uiimage_cls = nullptr;
void* imp_UIImage_namedInBundle(void*, const char*, void*, void*, void*) { return nullptr; }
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
    if (self) {
        if (img) objc_rt_retain(img);
        auto* old = static_cast<BirViewObj*>(self)->image;
        static_cast<BirViewObj*>(self)->image = static_cast<BirImageObj*>(img);
        if (old && old != img) objc_rt_release(old);
    }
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
    auto* c = static_cast<ObjcClass*>(cls);
    if (c && c->guest_layout) return objc_alloc_object(c);
    auto* n = new NavControllerObj(); n->base.hdr.isa = c; return n;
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
        objc_rt_retain(target);
        g_btn_actions[static_cast<BirViewObj*>(self)].push_back({target, action, events});
    }
}

// UIViewController
void* imp_VC_alloc(void* cls, const char*) {
    auto* c = static_cast<ObjcClass*>(cls);
    if (c && c->guest_layout) return objc_alloc_object(c);
    auto* vc = new ViewControllerObj(); vc->hdr.isa = c; return vc;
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
    if (!self) return;
    auto* vc = static_cast<ViewControllerObj*>(self);
    if (v) objc_rt_retain(v);
    auto* old = vc->view;
    vc->view = static_cast<BirViewObj*>(v);
    if (old && old != v) objc_rt_release(old);
}

// UIWindow
void imp_UIWindow_setRootVC(void* self, const char*, void* vc) {
    bir_diag_log(BIR_DIAG_INFO, "uikit", "setRootVC self=%p vc=%p ra=%p", self, vc, __builtin_return_address(0));
    if (!self || !vc) return;
    objc_rt_retain(vc);
    g_window_root_vc[self] = vc;
    if (void* getV = bir_objc_lookup_imp(vc, "view")) {
        void* rootView = reinterpret_cast<void* (*)(void*, const char*)>(getV)(vc, "view");
        imp_UIView_addSubview(self, "addSubview:", rootView);
    }
}
void* imp_UIWindow_rootVC(void* self, const char*) {
    auto it = g_window_root_vc.find(self);
    void* r = it == g_window_root_vc.end() ? nullptr : it->second;
    bir_diag_log(BIR_DIAG_INFO, "uikit", "rootVC self=%p -> %p", self, r);
    return r;
}
int imp_UIWindow_isKeyWindow(void* self, const char*) { return self && self == g_key_window; }
void imp_UIWindow_makeKeyAndVisible(void* self, const char*) {
    bir_diag_log(BIR_DIAG_INFO, "uikit", "makeKeyAndVisible self=%p ra=%p", self, __builtin_return_address(0));
    g_key_window = static_cast<BirViewObj*>(self);
    g_uikit_dirty.store(true, std::memory_order_release);
}
void* imp_UIView_window(void*, const char*) {
    bir_diag_log(BIR_DIAG_INFO, "uikit", "UIView.window -> %p", g_key_window);
    return g_key_window;
}
void imp_UIApp_setDelegate(void*, const char*, void* del) { g_app_delegate = del; }
void* imp_UIApp_delegate(void*, const char*) { return g_app_delegate; }
void* imp_UIApp_keyWindow(void*, const char*) {
    bir_diag_log(BIR_DIAG_INFO, "uikit", "UIApp.keyWindow -> %p", g_key_window);
    return g_key_window;
}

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

extern "C" void bir_foundation_set_main_thread_current();
int darwin_UIApplicationMain(int, char**, void*, void* delegate_name) {
    bir_foundation_set_main_thread_current();
    if (delegate_name) {
        const char* cname = nsstring_to_cstr(delegate_name);
        auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
        auto regSel = reinterpret_cast<const char* (*)(const char*)>(bir_resolve_objc_symbol("sel_registerName"));
        const char* init_sel = regSel ? regSel("init") : "init";
        const char* will_finish_sel = regSel ? regSel("application:willFinishLaunchingWithOptions:")
                                             : "application:willFinishLaunchingWithOptions:";
        const char* did_finish_sel = regSel ? regSel("application:didFinishLaunchingWithOptions:")
                                            : "application:didFinishLaunchingWithOptions:";
        const char* did_active_sel = regSel ? regSel("applicationDidBecomeActive:")
                                            : "applicationDidBecomeActive:";
        const char* will_fg_sel = regSel ? regSel("applicationWillEnterForeground:")
                                         : "applicationWillEnterForeground:";
        if (void* dcls = getCls ? getCls(cname) : nullptr) {
            void* del = objc_alloc_object(static_cast<ObjcClass*>(dcls));
            if (del) {
                if (void* init_imp = bir_objc_lookup_imp(del, init_sel)) {
                    using InitFn = void* (*)(void*, const char*);
                    void* inited = reinterpret_cast<InitFn>(init_imp)(del, init_sel);
                    if (inited) del = inited;
                }
            }
            g_app_delegate = del;
            if (void* imp = bir_objc_lookup_imp(del, will_finish_sel)) {
                bir_diag_log(BIR_DIAG_INFO, "uikit", "call %s delegate=%p", will_finish_sel, del);
                reinterpret_cast<int (*)(void*, const char*, void*, void*)>(imp)(
                    del, will_finish_sel, g_shared_app, nullptr);
            }
            if (void* imp = bir_objc_lookup_imp(del, did_finish_sel)) {
                bir_diag_log(BIR_DIAG_INFO, "uikit", "call %s delegate=%p imp=%p", did_finish_sel, del, imp);
                reinterpret_cast<int (*)(void*, const char*, void*, void*)>(imp)(
                    del, did_finish_sel, g_shared_app, nullptr);
            }
            bir_post_notification("UIApplicationDidFinishLaunchingNotification", g_shared_app);
            if (void* imp = bir_objc_lookup_imp(del, did_active_sel)) {
                bir_diag_log(BIR_DIAG_INFO, "uikit", "call %s delegate=%p app=%p imp=%p",
                             did_active_sel, del, g_shared_app, imp);
                reinterpret_cast<void (*)(void*, const char*, void*)>(imp)(
                    del, did_active_sel, g_shared_app);
            }
            bir_post_notification("UIApplicationDidBecomeActiveNotification", g_shared_app);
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
                        uikit_cache_tree_snapshot();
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
    uikit_cache_tree_snapshot();
    return 0;
}

} // namespace

void uikit_set_key_window(BirViewObj* win) { g_key_window = win; g_uikit_dirty.store(true); }
BirViewObj* uikit_get_key_window() { return g_key_window; }
bool uikit_view_has_actions(const BirViewObj* v) {
    auto it = g_btn_actions.find(v);
    return it != g_btn_actions.end() && !it->second.empty();
}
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
    objc_add_class_method(col, "whiteColor", reinterpret_cast<void*>(imp_UIColor_white));
    objc_add_class_method(col, "blackColor", reinterpret_cast<void*>(imp_UIColor_black));
    objc_add_class_method(col, "clearColor", reinterpret_cast<void*>(imp_UIColor_clear));
    objc_add_class_method(col, "grayColor", reinterpret_cast<void*>(imp_UIColor_gray));
    objc_add_class_method(col, "lightGrayColor", reinterpret_cast<void*>(imp_UIColor_lightGray));
    objc_add_class_method(col, "darkGrayColor", reinterpret_cast<void*>(imp_UIColor_darkGray));
    objc_add_class_method(col, "redColor", reinterpret_cast<void*>(imp_UIColor_red));
    objc_add_class_method(col, "greenColor", reinterpret_cast<void*>(imp_UIColor_green));
    objc_add_class_method(col, "blueColor", reinterpret_cast<void*>(imp_UIColor_blue));
    objc_add_class_method(col, "orangeColor", reinterpret_cast<void*>(imp_UIColor_orange));
    objc_add_class_method(col, "yellowColor", reinterpret_cast<void*>(imp_UIColor_yellow));
    objc_add_class_method(col, "purpleColor", reinterpret_cast<void*>(imp_UIColor_purple));
    objc_add_class_method(col, "systemBlueColor", reinterpret_cast<void*>(imp_UIColor_systemBlue));
    objc_add_class_method(col, "labelColor", reinterpret_cast<void*>(imp_UIColor_label));
    objc_add_class_method(col, "secondaryLabelColor", reinterpret_cast<void*>(imp_UIColor_secLabel));
    objc_add_class_method(col, "systemBackgroundColor", reinterpret_cast<void*>(imp_UIColor_sysBg));
    objc_add_class_method(col, "secondarySystemBackgroundColor", reinterpret_cast<void*>(imp_UIColor_secBg));
    objc_add_class_method(col, "separatorColor", reinterpret_cast<void*>(imp_UIColor_separator));
    objc_add_class_method(col, "colorWithWhite:alpha:", reinterpret_cast<void*>(imp_UIColor_class_white));
    objc_add_class_method(col, "colorWithHue:saturation:brightness:alpha:", reinterpret_cast<void*>(imp_UIColor_class_hsb));
    objc_add_instance_method(col, "colorWithAlphaComponent:", reinterpret_cast<void*>(imp_UIColor_colorWithAlpha));
    objc_add_instance_method(col, "getRed:green:blue:alpha:", reinterpret_cast<void*>(imp_UIColor_getRGBA));
    objc_add_instance_method(col, "getWhite:alpha:", reinterpret_cast<void*>(imp_UIColor_getWhite));
    objc_add_instance_method(col, "getHue:saturation:brightness:alpha:", reinterpret_cast<void*>(imp_UIColor_getHSB));
    objc_add_instance_method(col, "initWithRed:green:blue:alpha:", reinterpret_cast<void*>(imp_UIColor_init_rgba_ret));
    objc_add_instance_method(col, "initWithWhite:alpha:", reinterpret_cast<void*>(imp_UIColor_init_white_ret));
    objc_add_instance_method(col, "initWithHue:saturation:brightness:alpha:", reinterpret_cast<void*>(imp_UIColor_init_hsb_ret));

    auto* font = objc_register_builtin_class("UIFont", nsObj);
    objc_add_class_method(font, "preferredFontForTextStyle:", reinterpret_cast<void*>(imp_UIFont_preferred));
    objc_add_class_method(font, "systemFontOfSize:", reinterpret_cast<void*>(imp_UIFont_size));
    objc_add_class_method(font, "boldSystemFontOfSize:", reinterpret_cast<void*>(imp_UIFont_size));
    objc_add_class_method(font, "italicSystemFontOfSize:", reinterpret_cast<void*>(imp_UIFont_size));
    objc_add_class_method(font, "fontWithName:size:", reinterpret_cast<void*>(imp_UIFont_size));
    objc_add_class_method(font, "systemFontOfSize:weight:", reinterpret_cast<void*>(imp_UIFont_weight));
    objc_add_class_method(font, "monospacedDigitSystemFontOfSize:weight:", reinterpret_cast<void*>(imp_UIFont_weight));
    objc_add_instance_method(font, "pointSize", reinterpret_cast<void*>(imp_UIFont_pointSize));
    objc_add_instance_method(font, "fontWithSize:", reinterpret_cast<void*>(imp_UIFont_size));

    g_uiview_cls = objc_register_builtin_class("UIView", resp);
    objc_add_instance_method(g_uiview_cls, "initWithFrame:", reinterpret_cast<void*>(imp_UIView_initWithFrame));
    objc_add_instance_method(g_uiview_cls, "setBackgroundColor:", reinterpret_cast<void*>(imp_UIView_setBg));
    objc_add_instance_method(g_uiview_cls, "addSubview:", reinterpret_cast<void*>(imp_UIView_addSubview));
    objc_add_instance_method(g_uiview_cls, "layer", reinterpret_cast<void*>(imp_UIView_layer));
    objc_add_instance_method(g_uiview_cls, "setCornerRadius:", reinterpret_cast<void*>(imp_UIView_setCornerRadius));
    objc_add_instance_method(g_uiview_cls, "frame", reinterpret_cast<void*>(imp_UIView_frame_val));
    objc_add_instance_method(g_uiview_cls, "bounds", reinterpret_cast<void*>(imp_UIView_bounds_val));
    objc_add_instance_method(g_uiview_cls, "setBounds:", reinterpret_cast<void*>(imp_UIView_setBounds));
    objc_add_instance_method(g_uiview_cls, "center", reinterpret_cast<void*>(imp_UIView_center_val));
    objc_add_instance_method(g_uiview_cls, "setCenter:", reinterpret_cast<void*>(imp_UIView_setCenter));
    objc_add_instance_method(g_uiview_cls, "setOpaque:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(g_uiview_cls, "isOpaque", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(g_uiview_cls, "setUserInteractionEnabled:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(g_uiview_cls, "isUserInteractionEnabled", reinterpret_cast<void*>(imp_UIView_int1));
    objc_add_instance_method(g_uiview_cls, "setClipsToBounds:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(g_uiview_cls, "clipsToBounds", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(g_uiview_cls, "insertSubview:atIndex:", reinterpret_cast<void*>(imp_UIView_insertSubviewIdx));
    objc_add_instance_method(g_uiview_cls, "insertSubview:belowSubview:", reinterpret_cast<void*>(imp_UIView_noop_ptr));
    objc_add_instance_method(g_uiview_cls, "insertSubview:aboveSubview:", reinterpret_cast<void*>(imp_UIView_noop_ptr));
    objc_add_instance_method(g_uiview_cls, "bringSubviewToFront:", reinterpret_cast<void*>(imp_UIView_bringToFront));
    objc_add_instance_method(g_uiview_cls, "sendSubviewToBack:", reinterpret_cast<void*>(imp_UIView_sendToBack));
    objc_add_instance_method(g_uiview_cls, "exchangeSubviewAtIndex:withSubviewAtIndex:", reinterpret_cast<void*>(imp_UIView_exchangeSubviews));
    objc_add_instance_method(g_uiview_cls, "subviews", reinterpret_cast<void*>(imp_UIView_subviews));
    objc_add_instance_method(g_uiview_cls, "setNeedsLayout", reinterpret_cast<void*>(imp_UIView_noop));
    objc_add_instance_method(g_uiview_cls, "layoutIfNeeded", reinterpret_cast<void*>(imp_UIView_noop));
    objc_add_instance_method(g_uiview_cls, "layoutSubviews", reinterpret_cast<void*>(imp_UIView_noop));
    objc_add_instance_method(g_uiview_cls, "setNeedsDisplay", reinterpret_cast<void*>(imp_UIView_noop));
    objc_add_instance_method(g_uiview_cls, "setNeedsDisplayInRect:", reinterpret_cast<void*>(imp_UIView_noop));
    objc_add_instance_method(g_uiview_cls, "setContentMode:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(g_uiview_cls, "contentMode", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(g_uiview_cls, "setAutoresizingMask:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(g_uiview_cls, "setTranslatesAutoresizingMaskIntoConstraints:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(g_uiview_cls, "setNeedsUpdateConstraints", reinterpret_cast<void*>(imp_UIView_noop));
    objc_add_instance_method(g_uiview_cls, "updateConstraintsIfNeeded", reinterpret_cast<void*>(imp_UIView_noop));
    objc_add_instance_method(g_uiview_cls, "addSublayer:", reinterpret_cast<void*>(imp_UIView_addSublayer));
    objc_add_instance_method(g_uiview_cls, "sublayers", reinterpret_cast<void*>(imp_UIView_sublayers));
    objc_add_instance_method(g_uiview_cls, "safeAreaInsets", reinterpret_cast<void*>(imp_UIView_edgeZero));

    auto* lbl = objc_register_builtin_class("UILabel", g_uiview_cls);
    objc_add_instance_method(lbl, "setText:", reinterpret_cast<void*>(imp_UILabel_setText));
    objc_add_instance_method(lbl, "setTextColor:", reinterpret_cast<void*>(imp_UILabel_setTextColor));
    objc_add_instance_method(lbl, "text", reinterpret_cast<void*>(imp_UILabel_text));

    g_uiimage_cls = objc_register_builtin_class("UIImage", nsObj);
    objc_add_class_method(g_uiimage_cls, "imageWithData:", reinterpret_cast<void*>(imp_UIImage_withData));
    objc_add_class_method(g_uiimage_cls, "imageWithContentsOfFile:", reinterpret_cast<void*>(imp_UIImage_withFile));
    objc_add_class_method(g_uiimage_cls, "imageNamed:inBundle:compatibleWithTraitCollection:", reinterpret_cast<void*>(imp_UIImage_namedInBundle));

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
    objc_add_instance_method(vc, "setExtendedLayoutIncludesOpaqueBars:", reinterpret_cast<void*>(imp_VC_noop));
    objc_add_instance_method(vc, "extendedLayoutIncludesOpaqueBars", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(vc, "setEdgesForExtendedLayout:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(vc, "edgesForExtendedLayout", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(vc, "traitCollection", reinterpret_cast<void*>(imp_VC_traitCollection));
    objc_add_instance_method(vc, "viewWillAppear:", reinterpret_cast<void*>(imp_VC_noop));
    objc_add_instance_method(vc, "viewDidAppear:", reinterpret_cast<void*>(imp_VC_noop));
    objc_add_instance_method(vc, "viewWillDisappear:", reinterpret_cast<void*>(imp_VC_noop));
    objc_add_instance_method(vc, "viewDidDisappear:", reinterpret_cast<void*>(imp_VC_noop));
    objc_add_instance_method(vc, "addChildViewController:", reinterpret_cast<void*>(imp_VC_noop_ptr));
    objc_add_instance_method(vc, "removeFromParentViewController", reinterpret_cast<void*>(imp_VC_noop));
    objc_add_instance_method(vc, "didMoveToParentViewController:", reinterpret_cast<void*>(imp_VC_noop_ptr));
    objc_add_instance_method(vc, "setAutomaticallyAdjustsScrollViewInsets:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(vc, "preferredStatusBarStyle", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(vc, "setNeedsStatusBarAppearanceUpdate", reinterpret_cast<void*>(imp_VC_noop));
    objc_add_instance_method(vc, "presentViewController:animated:completion:", reinterpret_cast<void*>(imp_VC_present));
    objc_add_instance_method(vc, "dismissViewControllerAnimated:completion:", reinterpret_cast<void*>(imp_VC_dismiss));
    objc_add_instance_method(vc, "setModalPresentationStyle:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(vc, "modalPresentationStyle", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(vc, "navigationController", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(vc, "tabBarController", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(vc, "parentViewController", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(vc, "setTitle:", reinterpret_cast<void*>(imp_VC_noop_ptr));
    objc_add_instance_method(vc, "title", reinterpret_cast<void*>(imp_UIView_int0));

    auto* nav = objc_register_builtin_class("UINavigationController", vc);
    objc_add_class_method(nav, "alloc", reinterpret_cast<void*>(imp_Nav_alloc));
    objc_add_instance_method(nav, "initWithRootViewController:", reinterpret_cast<void*>(imp_Nav_initWithRoot));
    objc_add_instance_method(nav, "pushViewController:animated:", reinterpret_cast<void*>(imp_Nav_push));
    objc_add_instance_method(nav, "popViewControllerAnimated:", reinterpret_cast<void*>(imp_Nav_pop));
    objc_add_instance_method(nav, "topViewController", reinterpret_cast<void*>(imp_Nav_top));

    auto* win = objc_register_builtin_class("UIWindow", g_uiview_cls);
    objc_add_instance_method(win, "setRootViewController:", reinterpret_cast<void*>(imp_UIWindow_setRootVC));
    objc_add_instance_method(win, "rootViewController", reinterpret_cast<void*>(imp_UIWindow_rootVC));
    objc_add_instance_method(win, "isKeyWindow", reinterpret_cast<void*>(imp_UIWindow_isKeyWindow));
    objc_add_instance_method(win, "makeKeyAndVisible", reinterpret_cast<void*>(imp_UIWindow_makeKeyAndVisible));
    objc_add_instance_method(win, "windowScene", reinterpret_cast<void*>(imp_UIView_int0));
    objc_add_instance_method(win, "safeAreaInsets", reinterpret_cast<void*>(imp_UIView_edgeZero));
    objc_add_instance_method(g_uiview_cls, "window", reinterpret_cast<void*>(imp_UIView_window));

    auto* trait = objc_register_builtin_class("UITraitCollection", nsObj);
    objc_add_instance_method(trait, "userInterfaceStyle", reinterpret_cast<void*>(imp_Trait_uiStyle));
    objc_add_instance_method(trait, "displayScale", reinterpret_cast<void*>(imp_Trait_scale));
    objc_add_instance_method(trait, "horizontalSizeClass", reinterpret_cast<void*>(imp_Trait_sizeClass));
    objc_add_instance_method(trait, "verticalSizeClass", reinterpret_cast<void*>(imp_Trait_sizeClass));
    g_trait_collection = static_cast<ObjcObject*>(objc_alloc_object(trait));

    auto* scr = objc_register_builtin_class("UIScreen", nsObj);
    objc_add_class_method(scr, "mainScreen", reinterpret_cast<void*>(imp_UIScreen_main));
    objc_add_instance_method(scr, "scale", reinterpret_cast<void*>(imp_UIScreen_scale));
    objc_add_instance_method(scr, "nativeScale", reinterpret_cast<void*>(imp_UIScreen_scale));
    objc_add_instance_method(scr, "bounds", reinterpret_cast<void*>(imp_UIScreen_bounds));
    objc_add_instance_method(scr, "nativeBounds", reinterpret_cast<void*>(imp_UIScreen_bounds));
    g_main_screen = static_cast<ObjcObject*>(objc_alloc_object(scr));

    auto* app = objc_register_builtin_class("UIApplication", resp);
    objc_add_class_method(app, "sharedApplication", reinterpret_cast<void*>(imp_UIApp_shared));
    objc_add_instance_method(app, "setDelegate:", reinterpret_cast<void*>(imp_UIApp_setDelegate));
    objc_add_instance_method(app, "delegate", reinterpret_cast<void*>(imp_UIApp_delegate));
    objc_add_instance_method(app, "keyWindow", reinterpret_cast<void*>(imp_UIApp_keyWindow));
    objc_add_instance_method(app, "applicationState", reinterpret_cast<void*>(imp_UIApp_applicationState));
    objc_add_instance_method(app, "statusBarFrame", reinterpret_cast<void*>(imp_UIApp_statusBarFrame));
    objc_add_instance_method(app, "isStatusBarHidden", reinterpret_cast<void*>(imp_UIApp_bool0));
    objc_add_instance_method(app, "setStatusBarHidden:", reinterpret_cast<void*>(imp_UIApp_noop));
    objc_add_instance_method(app, "setStatusBarHidden:animated:", reinterpret_cast<void*>(imp_UIApp_noop_int));
    objc_add_instance_method(app, "setStatusBarStyle:animated:", reinterpret_cast<void*>(imp_UIApp_noop_int));
    objc_add_instance_method(app, "statusBarStyle", reinterpret_cast<void*>(imp_UIApp_bool0));
    objc_add_instance_method(app, "setApplicationIconBadgeNumber:", reinterpret_cast<void*>(imp_UIView_noop_i64));
    objc_add_instance_method(app, "setShortcutItems:", reinterpret_cast<void*>(imp_UIView_noop_ptr));
    objc_add_instance_method(app, "registerForRemoteNotifications", reinterpret_cast<void*>(imp_UIApp_noop));
    objc_add_instance_method(app, "isRegisteredForRemoteNotifications", reinterpret_cast<void*>(imp_UIApp_bool0));
    objc_add_instance_method(app, "beginIgnoringInteractionEvents", reinterpret_cast<void*>(imp_UIApp_noop));
    objc_add_instance_method(app, "endIgnoringInteractionEvents", reinterpret_cast<void*>(imp_UIApp_noop));
    objc_add_instance_method(app, "isIgnoringInteractionEvents", reinterpret_cast<void*>(imp_UIApp_bool0));
    g_shared_app = static_cast<ObjcObject*>(objc_alloc_object(app));
}

} // namespace bir

namespace {
struct BirCGSizeHFA { double width; double height; };
struct BirCGRectHFA { double x; double y; double width; double height; };
int uia_is_voiceover(void) { return 0; }
int uia_is_bold(void) { return 0; }
int uia_is_invert(void) { return 0; }
int uia_is_reduce_motion(void) { return 0; }
int uia_is_reduce_transparency(void) { return 0; }
int uia_is_speak_selection(void) { return 0; }
int uia_prefers_crossfade(void) { return 0; }
int uia_is_switch_control(void) { return 0; }
int uia_is_mono_audio(void) { return 0; }
int uia_is_closed_captioning(void) { return 0; }
int uia_is_grayscale(void) { return 0; }
int uia_is_guided_access(void) { return 0; }
int uia_is_darker_colors(void) { return 0; }
int uia_is_assistive_touch(void) { return 0; }
void uia_post_notification(long, void*) {}
BirCGRectHFA uia_convert_frame(BirCGRectHFA r, void*) { return r; }
void uigraphics_begin_image_context_with_options(BirCGSizeHFA, int, double) {}
void uigraphics_end_image_context(void) {}
void uigraphics_push_context(void* ctx) { (void)ctx; }
void uigraphics_pop_context(void) {}
void uirect_fill(BirCGRectHFA r) { (void)r; }
void* uigraphics_get_image_from_current_context(void) { return nullptr; }
void* uigraphics_get_current_context(void) { return nullptr; }
void uigraphics_begin_pdf_context(void*, BirCGRectHFA) {}
void uigraphics_end_pdf_context(void) {}

alignas(16) double g_ui_edge_insets_zero[4] = {0.0, 0.0, 0.0, 0.0};
double g_ui_view_no_intrinsic_metric = -1.0;
double g_ui_layout_fitting_compressed_size[2] = {0.0, 0.0};
double g_ui_layout_fitting_size[2] = {1.0, 1.0};
} // namespace

extern "C" void* bir_resolve_uikit_symbol(const char* s) {
    if (strcmp(s, "UIApplicationMain") == 0) return reinterpret_cast<void*>(bir::darwin_UIApplicationMain);
    if (strcmp(s, "UIAccessibilityIsVoiceOverRunning") == 0) return reinterpret_cast<void*>(uia_is_voiceover);
    if (strcmp(s, "UIAccessibilityIsBoldTextEnabled") == 0) return reinterpret_cast<void*>(uia_is_bold);
    if (strcmp(s, "UIAccessibilityIsInvertColorsEnabled") == 0) return reinterpret_cast<void*>(uia_is_invert);
    if (strcmp(s, "UIAccessibilityIsReduceMotionEnabled") == 0) return reinterpret_cast<void*>(uia_is_reduce_motion);
    if (strcmp(s, "UIAccessibilityIsReduceTransparencyEnabled") == 0) return reinterpret_cast<void*>(uia_is_reduce_transparency);
    if (strcmp(s, "UIAccessibilityIsSpeakSelectionEnabled") == 0) return reinterpret_cast<void*>(uia_is_speak_selection);
    if (strcmp(s, "UIAccessibilityPrefersCrossFadeTransitions") == 0) return reinterpret_cast<void*>(uia_prefers_crossfade);
    if (strcmp(s, "UIAccessibilityIsSwitchControlRunning") == 0) return reinterpret_cast<void*>(uia_is_switch_control);
    if (strcmp(s, "UIAccessibilityIsMonoAudioEnabled") == 0) return reinterpret_cast<void*>(uia_is_mono_audio);
    if (strcmp(s, "UIAccessibilityIsClosedCaptioningEnabled") == 0) return reinterpret_cast<void*>(uia_is_closed_captioning);
    if (strcmp(s, "UIAccessibilityIsGrayscaleEnabled") == 0) return reinterpret_cast<void*>(uia_is_grayscale);
    if (strcmp(s, "UIAccessibilityIsGuidedAccessEnabled") == 0) return reinterpret_cast<void*>(uia_is_guided_access);
    if (strcmp(s, "UIAccessibilityIsDarkerSystemColorsEnabled") == 0) return reinterpret_cast<void*>(uia_is_darker_colors);
    if (strcmp(s, "UIAccessibilityIsAssistiveTouchRunning") == 0) return reinterpret_cast<void*>(uia_is_assistive_touch);
    if (strcmp(s, "UIAccessibilityPostNotification") == 0) return reinterpret_cast<void*>(uia_post_notification);
    if (strcmp(s, "UIAccessibilityConvertFrameToScreenCoordinates") == 0) return reinterpret_cast<void*>(uia_convert_frame);
    if (strcmp(s, "UIGraphicsBeginImageContextWithOptions") == 0) return reinterpret_cast<void*>(uigraphics_begin_image_context_with_options);
    if (strcmp(s, "UIGraphicsEndImageContext") == 0) return reinterpret_cast<void*>(uigraphics_end_image_context);
    if (strcmp(s, "UIGraphicsPushContext") == 0) return reinterpret_cast<void*>(uigraphics_push_context);
    if (strcmp(s, "UIGraphicsPopContext") == 0) return reinterpret_cast<void*>(uigraphics_pop_context);
    if (strcmp(s, "UIRectFill") == 0) return reinterpret_cast<void*>(uirect_fill);
    if (strcmp(s, "UIGraphicsGetImageFromCurrentImageContext") == 0) return reinterpret_cast<void*>(uigraphics_get_image_from_current_context);
    if (strcmp(s, "UIGraphicsGetCurrentContext") == 0) return reinterpret_cast<void*>(uigraphics_get_current_context);
    if (strcmp(s, "UIGraphicsBeginPDFContextToData") == 0) return reinterpret_cast<void*>(uigraphics_begin_pdf_context);
    if (strcmp(s, "UIGraphicsEndPDFContext") == 0) return reinterpret_cast<void*>(uigraphics_end_pdf_context);
    if (strcmp(s, "UIEdgeInsetsZero") == 0) return &g_ui_edge_insets_zero;
    if (strcmp(s, "UIViewNoIntrinsicMetric") == 0) return &g_ui_view_no_intrinsic_metric;
    if (strcmp(s, "UILayoutFittingCompressedSize") == 0) return &g_ui_layout_fitting_compressed_size;
    if (strcmp(s, "UILayoutFittingExpandedSize") == 0) return &g_ui_layout_fitting_size;
    // UIAccessibilityTraits 常量（extern const UIAccessibilityTraits 变量；GOT 需指向变量单元）
    {
        struct TraitConst { const char* name; uint64_t value; };
        static const TraitConst kTraits[] = {
            {"UIAccessibilityTraitNone", 0ull},
            {"UIAccessibilityTraitButton", 1ull << 0},
            {"UIAccessibilityTraitLink", 1ull << 1},
            {"UIAccessibilityTraitSearchField", 1ull << 2},
            {"UIAccessibilityTraitImage", 1ull << 3},
            {"UIAccessibilityTraitSelected", 1ull << 4},
            {"UIAccessibilityTraitPlaysSound", 1ull << 5},
            {"UIAccessibilityTraitKeyboardKey", 1ull << 6},
            {"UIAccessibilityTraitStaticText", 1ull << 7},
            {"UIAccessibilityTraitSummaryElement", 1ull << 8},
            {"UIAccessibilityTraitNotEnabled", 1ull << 9},
            {"UIAccessibilityTraitUpdatesFrequently", 1ull << 10},
            {"UIAccessibilityTraitStartsMediaSession", 1ull << 11},
            {"UIAccessibilityTraitAdjustable", 1ull << 12},
            {"UIAccessibilityTraitAllowsDirectInteraction", 1ull << 13},
            {"UIAccessibilityTraitCausesPageTurn", 1ull << 14},
            {"UIAccessibilityTraitTabBar", 1ull << 15},
            {"UIAccessibilityTraitHeader", 1ull << 16},
        };
        const char* nm = (s[0] == '_' && s[1]) ? s + 1 : s;
        for (const auto& t : kTraits) {
            if (strcmp(nm, t.name) == 0) {
                auto& slot = *new uint64_t(t.value);
                return &slot;
            }
        }
    }
    return nullptr;
}
