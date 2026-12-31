// UIKit 交互控件与键盘输入扩展：
// UITextField（焦点管理 + uikit_dispatch_text 文本输入/退格 + CoreGraphics 自动绘制）、
// UISwitch（ON/OFF 状态切换 + Emerald/Slate 背景色同步）、
// UIActivityIndicatorView（加载动画状态）与 UIAlertAction / UIAlertController（Apple Block 回调）。
#include "bir/objc.h"

#include <stdint.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

namespace {

// RGBA 打包（与 uikit.cc / coregraphics.cc 一致：低字节 R、次字节 G、再次字节 B、高字节 A）
constexpr uint32_t make_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 0xFFu) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

constexpr uint32_t kSwitchOnRgba  = make_rgba(0x10, 0xB9, 0x81, 0xFF); // Emerald #10B981
constexpr uint32_t kSwitchOffRgba = make_rgba(0x47, 0x55, 0x69, 0xFF); // Slate   #475569
constexpr uint32_t kTextFieldBg   = make_rgba(0x1E, 0x29, 0x3B, 0xFF);

struct TextFieldState {
    std::string text;
    std::string placeholder;
    bool focus_wired = false;
};

struct SwitchState {
    bool on = false;
    bool toggle_wired = false;
};

struct ActivityState {
    bool animating = false;
    bool hides_when_stopped = true;
    int64_t style = 0;
};

struct BirAlertActionObj {
    ObjcObject hdr;
    std::string title;
    int64_t style = 0;
    void* handler_block = nullptr;
    bool enabled = true;
};

// 与 uikit.cc ViewControllerObj 保持完全一致的内存布局前缀，兼容 UIViewController 继承方法
struct AlertVCBase {
    ObjcObject hdr;
    BirViewObj* view = nullptr;
    bool loaded = false;
};

struct BirAlertControllerObj {
    AlertVCBase base;
    std::string title;
    std::string message;
    int64_t preferred_style = 1; // UIAlertControllerStyleAlert
    std::vector<BirAlertActionObj*> actions;
};

std::mutex g_controls_mu;
BirViewObj* g_focused_text_field = nullptr;
std::unordered_map<const BirViewObj*, TextFieldState> g_tf_states;
std::unordered_map<const BirViewObj*, SwitchState> g_switch_states;
std::unordered_map<const BirViewObj*, ActivityState> g_activity_states;

ObjcClass* g_tf_cls = nullptr;
ObjcClass* g_switch_cls = nullptr;
ObjcClass* g_activity_cls = nullptr;
ObjcClass* g_alert_action_cls = nullptr;
ObjcClass* g_alert_ctrl_cls = nullptr;

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* str_cls = get_cls("NSString");
    if (!str_cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (o) o->text = s;
    return o;
}

void mark_uikit_dirty() {
    // 复用 uikit.cc 已导出的窗口接口，触发 g_uikit_dirty = true 通知主循环重绘
    uikit_set_key_window(uikit_get_key_window());
}

void wire_control_action(BirViewObj* v, const char* sel, uint64_t events) {
    if (!v || !sel) return;
    if (void* add_imp = bir_objc_lookup_imp(v, "addTarget:action:forControlEvents:")) {
        reinterpret_cast<void (*)(void*, const char*, void*, const char*, uint64_t)>(add_imp)(
            v, "addTarget:action:forControlEvents:", v, sel, events);
    }
}

void sync_textfield_display_locked(BirViewObj* v, const TextFieldState& st) {
    v->text = st.text.empty() ? st.placeholder : st.text;
}

TextFieldState& get_or_init_tf_locked(BirViewObj* v) {
    auto it = g_tf_states.find(v);
    if (it != g_tf_states.end()) return it->second;
    auto& st = g_tf_states[v];
    st.text = v->text;
    return st;
}

void ensure_tf_focus_wired(BirViewObj* v) {
    if (!v) return;
    bool need_wire = false;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto& st = get_or_init_tf_locked(v);
        if (!st.focus_wired) {
            st.focus_wired = true;
            need_wire = true;
        }
    }
    if (need_wire) wire_control_action(v, "_birFocus:", 64 /* UIControlEventTouchUpInside */);
}

void ensure_switch_toggle_wired(BirViewObj* v) {
    if (!v) return;
    bool need_wire = false;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto& st = g_switch_states[v];
        if (!st.toggle_wired) {
            st.toggle_wired = true;
            need_wire = true;
        }
    }
    if (need_wire) wire_control_action(v, "_birToggle:", 4096 /* UIControlEventValueChanged */);
}

void invoke_alert_action_block(void* blk, void* action_obj) {
    if (!blk) return;
    struct RawActionBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, void*);
    };
    auto* raw_blk = static_cast<RawActionBlock*>(blk);
    if (raw_blk->invoke) {
        raw_blk->invoke(raw_blk, action_obj);
    }
}

// ---- UITextField ----
void* imp_UITextField_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_tf_cls;
    v->hdr.kind = 3;
    v->bg_rgba = kTextFieldBg;
    v->corner_radius = 8.f;
    ensure_tf_focus_wired(v);
    return v;
}

void* imp_UITextField_init(void* self, const char*) {
    if (self) ensure_tf_focus_wired(static_cast<BirViewObj*>(self));
    return self;
}

void* imp_UITextField_new(void* cls, const char*) {
    return imp_UITextField_init(imp_UITextField_alloc(cls, "alloc"), "init");
}

void* imp_UITextField_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    ensure_tf_focus_wired(v);
    mark_uikit_dirty();
    return v;
}

void imp_UITextField_setText(void* self, const char*, void* ns_str) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    std::string val = nsstring_to_cstr(ns_str);
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto& st = get_or_init_tf_locked(v);
        st.text = val;
        sync_textfield_display_locked(v, st);
    }
    mark_uikit_dirty();
}

void* imp_UITextField_text(void* self, const char*) {
    if (!self) return make_nsstring("");
    auto* v = static_cast<BirViewObj*>(self);
    std::string val;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        val = get_or_init_tf_locked(v).text;
    }
    return make_nsstring(val);
}

void imp_UITextField_setPlaceholder(void* self, const char*, void* ns_str) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    std::string ph = nsstring_to_cstr(ns_str);
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto& st = get_or_init_tf_locked(v);
        st.placeholder = ph;
        sync_textfield_display_locked(v, st);
    }
    mark_uikit_dirty();
}

void* imp_UITextField_placeholder(void* self, const char*) {
    if (!self) return make_nsstring("");
    auto* v = static_cast<BirViewObj*>(self);
    std::string ph;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        ph = get_or_init_tf_locked(v).placeholder;
    }
    return make_nsstring(ph);
}

int imp_UITextField_becomeFirstResponder(void* self, const char*) {
    if (!self) return 0;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto* v = static_cast<BirViewObj*>(self);
        (void)get_or_init_tf_locked(v);
        g_focused_text_field = v;
    }
    mark_uikit_dirty();
    return 1;
}

int imp_UITextField_resignFirstResponder(void* self, const char*) {
    if (!self) return 0;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        if (g_focused_text_field == static_cast<BirViewObj*>(self)) {
            g_focused_text_field = nullptr;
        }
    }
    mark_uikit_dirty();
    return 1;
}

int imp_UITextField_isFirstResponder(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_controls_mu);
    return (g_focused_text_field == static_cast<BirViewObj*>(self)) ? 1 : 0;
}

void imp_UITextField_birFocus(void* self, const char*, void*) {
    (void)imp_UITextField_becomeFirstResponder(self, "becomeFirstResponder");
}

// ---- UISwitch ----
void apply_switch_state(BirViewObj* v, bool on) {
    if (!v) return;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        g_switch_states[v].on = on;
        v->bg_rgba = on ? kSwitchOnRgba : kSwitchOffRgba;
    }
    mark_uikit_dirty();
}

void* imp_UISwitch_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_switch_cls;
    v->hdr.kind = 3;
    v->bg_rgba = kSwitchOffRgba;
    v->corner_radius = 16.f;
    ensure_switch_toggle_wired(v);
    return v;
}

void* imp_UISwitch_init(void* self, const char*) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto& st = g_switch_states[v];
        v->bg_rgba = st.on ? kSwitchOnRgba : kSwitchOffRgba;
    }
    ensure_switch_toggle_wired(v);
    return v;
}

void* imp_UISwitch_new(void* cls, const char*) {
    return imp_UISwitch_init(imp_UISwitch_alloc(cls, "alloc"), "init");
}

void* imp_UISwitch_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    v->corner_radius = (h > 0.0) ? static_cast<float>(h * 0.5) : 16.f;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto& st = g_switch_states[v];
        v->bg_rgba = st.on ? kSwitchOnRgba : kSwitchOffRgba;
    }
    ensure_switch_toggle_wired(v);
    mark_uikit_dirty();
    return v;
}

void imp_UISwitch_setOn(void* self, const char*, int on) {
    apply_switch_state(static_cast<BirViewObj*>(self), on != 0);
}

void imp_UISwitch_setOnAnimated(void* self, const char*, int on, int) {
    apply_switch_state(static_cast<BirViewObj*>(self), on != 0);
}

int imp_UISwitch_isOn(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_controls_mu);
    auto it = g_switch_states.find(static_cast<BirViewObj*>(self));
    return (it != g_switch_states.end() && it->second.on) ? 1 : 0;
}

void imp_UISwitch_toggle(void* self, const char*, void*) {
    if (!self) return;
    auto* v = static_cast<BirViewObj*>(self);
    bool next_on = false;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        auto& st = g_switch_states[v];
        st.on = !st.on;
        next_on = st.on;
        v->bg_rgba = next_on ? kSwitchOnRgba : kSwitchOffRgba;
    }
    mark_uikit_dirty();
}

void imp_UISwitch_toggleNoArg(void* self, const char*) {
    imp_UISwitch_toggle(self, "toggle", self);
}

// ---- UIActivityIndicatorView ----
void* imp_Activity_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_activity_cls;
    v->hdr.kind = 3;
    v->corner_radius = 16.f;
    return v;
}

void* imp_Activity_new(void* cls, const char*) {
    return imp_Activity_alloc(cls, "alloc");
}

void* imp_Activity_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    v->corner_radius = (h > 0.0) ? static_cast<float>(h * 0.5) : 16.f;
    return v;
}

void* imp_Activity_initWithStyle(void* self, const char*, int64_t style) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        g_activity_states[v].style = style;
    }
    return v;
}

void imp_Activity_startAnimating(void* self, const char*) {
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        g_activity_states[static_cast<BirViewObj*>(self)].animating = true;
    }
    mark_uikit_dirty();
}

void imp_Activity_stopAnimating(void* self, const char*) {
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        g_activity_states[static_cast<BirViewObj*>(self)].animating = false;
    }
    mark_uikit_dirty();
}

int imp_Activity_isAnimating(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_controls_mu);
    auto it = g_activity_states.find(static_cast<BirViewObj*>(self));
    return (it != g_activity_states.end() && it->second.animating) ? 1 : 0;
}

void imp_Activity_setHidesWhenStopped(void* self, const char*, int hides) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_controls_mu);
    g_activity_states[static_cast<BirViewObj*>(self)].hides_when_stopped = (hides != 0);
}

int imp_Activity_hidesWhenStopped(void* self, const char*) {
    if (!self) return 1;
    std::lock_guard<std::mutex> lk(g_controls_mu);
    auto it = g_activity_states.find(static_cast<BirViewObj*>(self));
    return (it == g_activity_states.end() || it->second.hides_when_stopped) ? 1 : 0;
}

// ---- UIAlertAction ----
void* imp_AlertAction_alloc(void* cls, const char*) {
    auto* a = new BirAlertActionObj();
    a->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_alert_action_cls;
    return a;
}

void* imp_AlertAction_new(void* cls, const char*) {
    return imp_AlertAction_alloc(cls, "alloc");
}

void* imp_AlertAction_make(void* cls, const char*, void* ns_title, int64_t style, void* handler_blk) {
    auto* a = new BirAlertActionObj();
    a->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_alert_action_cls;
    a->title = nsstring_to_cstr(ns_title);
    a->style = style;
    auto blk_copy_fn = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("_Block_copy"));
    a->handler_block = (handler_blk && blk_copy_fn) ? blk_copy_fn(handler_blk) : handler_blk;
    a->enabled = true;
    return a;
}

void* imp_AlertAction_title(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirAlertActionObj*>(self)->title : "");
}

int64_t imp_AlertAction_style(void* self, const char*) {
    return self ? static_cast<BirAlertActionObj*>(self)->style : 0;
}

void imp_AlertAction_setEnabled(void* self, const char*, int enabled) {
    if (self) static_cast<BirAlertActionObj*>(self)->enabled = (enabled != 0);
}

int imp_AlertAction_isEnabled(void* self, const char*) {
    return (self && static_cast<BirAlertActionObj*>(self)->enabled) ? 1 : 0;
}

// ---- UIAlertController ----
void* imp_AlertCtrl_alloc(void* cls, const char*) {
    auto* c = new BirAlertControllerObj();
    c->base.hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_alert_ctrl_cls;
    return c;
}

void* imp_AlertCtrl_new(void* cls, const char*) {
    return imp_AlertCtrl_alloc(cls, "alloc");
}

void* imp_AlertCtrl_make(void* cls, const char*, void* ns_title, void* ns_msg, int64_t style) {
    auto* c = new BirAlertControllerObj();
    c->base.hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_alert_ctrl_cls;
    c->title = nsstring_to_cstr(ns_title);
    c->message = nsstring_to_cstr(ns_msg);
    c->preferred_style = style;
    return c;
}

void imp_AlertCtrl_addAction(void* self, const char*, void* action) {
    if (!self || !action) return;
    static_cast<BirAlertControllerObj*>(self)->actions.push_back(static_cast<BirAlertActionObj*>(action));
}

void imp_AlertCtrl_triggerAtIndex(void* self, const char*, uint64_t idx) {
    if (!self) return;
    auto* c = static_cast<BirAlertControllerObj*>(self);
    if (idx >= c->actions.size()) return;
    BirAlertActionObj* act = c->actions[static_cast<size_t>(idx)];
    if (!act || !act->enabled) return;
    void* blk = act->handler_block;
    if (blk) invoke_alert_action_block(blk, act);
    mark_uikit_dirty();
}

void* imp_AlertCtrl_title(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirAlertControllerObj*>(self)->title : "");
}

void* imp_AlertCtrl_message(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirAlertControllerObj*>(self)->message : "");
}

int64_t imp_AlertCtrl_preferredStyle(void* self, const char*) {
    return self ? static_cast<BirAlertControllerObj*>(self)->preferred_style : 1;
}

void* imp_AlertCtrl_actions(void* self, const char*) {
    ObjcClass* arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!self || !arr) return arr;
    void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
    if (!add_imp) return arr;
    auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
    auto* c = static_cast<BirAlertControllerObj*>(self);
    for (auto* act : c->actions) {
        add_fn(arr, "addObject:", act);
    }
    return arr;
}

} // namespace

void uikit_dispatch_text(const char* utf8) {
    if (!utf8 || utf8[0] == '\0') return;
    bool touched = false;
    {
        std::lock_guard<std::mutex> lk(g_controls_mu);
        BirViewObj* focused = g_focused_text_field;
        if (!focused) return;
        auto& st = get_or_init_tf_locked(focused);
        for (const char* p = utf8; *p != '\0'; ++p) {
            unsigned char ch = static_cast<unsigned char>(*p);
            if (ch == '\b' || ch == 0x7Fu) {
                if (!st.text.empty()) {
                    // 按完整 UTF-8 码点退格（先剥离 10xxxxxx 续字节，再移除首字节）
                    while (!st.text.empty() &&
                           (static_cast<unsigned char>(st.text.back()) & 0xC0u) == 0x80u) {
                        st.text.pop_back();
                    }
                    if (!st.text.empty()) st.text.pop_back();
                }
            } else {
                st.text.push_back(*p);
            }
        }
        sync_textfield_display_locked(focused, st);
        touched = true;
    }
    if (touched) mark_uikit_dirty();
}

void register_uikit_controls_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* resp  = objc_register_builtin_class("UIResponder", nsObj);
    auto* view  = objc_register_builtin_class("UIView", resp);
    auto* ctrl  = objc_register_builtin_class("UIControl", view);
    auto* vc    = objc_register_builtin_class("UIViewController", resp);

    g_tf_cls = objc_register_builtin_class("UITextField", ctrl);
    objc_add_class_method(g_tf_cls, "alloc", reinterpret_cast<void*>(imp_UITextField_alloc));
    objc_add_class_method(g_tf_cls, "new", reinterpret_cast<void*>(imp_UITextField_new));
    objc_add_instance_method(g_tf_cls, "init", reinterpret_cast<void*>(imp_UITextField_init));
    objc_add_instance_method(g_tf_cls, "initWithFrame:", reinterpret_cast<void*>(imp_UITextField_initWithFrame));
    objc_add_instance_method(g_tf_cls, "setText:", reinterpret_cast<void*>(imp_UITextField_setText));
    objc_add_instance_method(g_tf_cls, "text", reinterpret_cast<void*>(imp_UITextField_text));
    objc_add_instance_method(g_tf_cls, "setPlaceholder:", reinterpret_cast<void*>(imp_UITextField_setPlaceholder));
    objc_add_instance_method(g_tf_cls, "placeholder", reinterpret_cast<void*>(imp_UITextField_placeholder));
    objc_add_instance_method(g_tf_cls, "becomeFirstResponder",
                             reinterpret_cast<void*>(imp_UITextField_becomeFirstResponder));
    objc_add_instance_method(g_tf_cls, "resignFirstResponder",
                             reinterpret_cast<void*>(imp_UITextField_resignFirstResponder));
    objc_add_instance_method(g_tf_cls, "isFirstResponder",
                             reinterpret_cast<void*>(imp_UITextField_isFirstResponder));
    objc_add_instance_method(g_tf_cls, "_birFocus:", reinterpret_cast<void*>(imp_UITextField_birFocus));

    g_switch_cls = objc_register_builtin_class("UISwitch", ctrl);
    objc_add_class_method(g_switch_cls, "alloc", reinterpret_cast<void*>(imp_UISwitch_alloc));
    objc_add_class_method(g_switch_cls, "new", reinterpret_cast<void*>(imp_UISwitch_new));
    objc_add_instance_method(g_switch_cls, "init", reinterpret_cast<void*>(imp_UISwitch_init));
    objc_add_instance_method(g_switch_cls, "initWithFrame:", reinterpret_cast<void*>(imp_UISwitch_initWithFrame));
    objc_add_instance_method(g_switch_cls, "setOn:", reinterpret_cast<void*>(imp_UISwitch_setOn));
    objc_add_instance_method(g_switch_cls, "setOn:animated:", reinterpret_cast<void*>(imp_UISwitch_setOnAnimated));
    objc_add_instance_method(g_switch_cls, "isOn", reinterpret_cast<void*>(imp_UISwitch_isOn));
    objc_add_instance_method(g_switch_cls, "toggle", reinterpret_cast<void*>(imp_UISwitch_toggleNoArg));
    objc_add_instance_method(g_switch_cls, "_birToggle:", reinterpret_cast<void*>(imp_UISwitch_toggle));

    g_activity_cls = objc_register_builtin_class("UIActivityIndicatorView", view);
    objc_add_class_method(g_activity_cls, "alloc", reinterpret_cast<void*>(imp_Activity_alloc));
    objc_add_class_method(g_activity_cls, "new", reinterpret_cast<void*>(imp_Activity_new));
    objc_add_instance_method(g_activity_cls, "initWithFrame:", reinterpret_cast<void*>(imp_Activity_initWithFrame));
    objc_add_instance_method(g_activity_cls, "initWithActivityIndicatorStyle:",
                             reinterpret_cast<void*>(imp_Activity_initWithStyle));
    objc_add_instance_method(g_activity_cls, "startAnimating", reinterpret_cast<void*>(imp_Activity_startAnimating));
    objc_add_instance_method(g_activity_cls, "stopAnimating", reinterpret_cast<void*>(imp_Activity_stopAnimating));
    objc_add_instance_method(g_activity_cls, "isAnimating", reinterpret_cast<void*>(imp_Activity_isAnimating));
    objc_add_instance_method(g_activity_cls, "setHidesWhenStopped:",
                             reinterpret_cast<void*>(imp_Activity_setHidesWhenStopped));
    objc_add_instance_method(g_activity_cls, "hidesWhenStopped",
                             reinterpret_cast<void*>(imp_Activity_hidesWhenStopped));

    g_alert_action_cls = objc_register_builtin_class("UIAlertAction", nsObj);
    objc_add_class_method(g_alert_action_cls, "alloc", reinterpret_cast<void*>(imp_AlertAction_alloc));
    objc_add_class_method(g_alert_action_cls, "new", reinterpret_cast<void*>(imp_AlertAction_new));
    objc_add_class_method(g_alert_action_cls, "actionWithTitle:style:handler:",
                          reinterpret_cast<void*>(imp_AlertAction_make));
    objc_add_instance_method(g_alert_action_cls, "title", reinterpret_cast<void*>(imp_AlertAction_title));
    objc_add_instance_method(g_alert_action_cls, "style", reinterpret_cast<void*>(imp_AlertAction_style));
    objc_add_instance_method(g_alert_action_cls, "setEnabled:", reinterpret_cast<void*>(imp_AlertAction_setEnabled));
    objc_add_instance_method(g_alert_action_cls, "isEnabled", reinterpret_cast<void*>(imp_AlertAction_isEnabled));

    g_alert_ctrl_cls = objc_register_builtin_class("UIAlertController", vc);
    objc_add_class_method(g_alert_ctrl_cls, "alloc", reinterpret_cast<void*>(imp_AlertCtrl_alloc));
    objc_add_class_method(g_alert_ctrl_cls, "new", reinterpret_cast<void*>(imp_AlertCtrl_new));
    objc_add_class_method(g_alert_ctrl_cls, "alertControllerWithTitle:message:preferredStyle:",
                          reinterpret_cast<void*>(imp_AlertCtrl_make));
    objc_add_instance_method(g_alert_ctrl_cls, "addAction:", reinterpret_cast<void*>(imp_AlertCtrl_addAction));
    objc_add_instance_method(g_alert_ctrl_cls, "triggerActionAtIndex:",
                             reinterpret_cast<void*>(imp_AlertCtrl_triggerAtIndex));
    objc_add_instance_method(g_alert_ctrl_cls, "title", reinterpret_cast<void*>(imp_AlertCtrl_title));
    objc_add_instance_method(g_alert_ctrl_cls, "message", reinterpret_cast<void*>(imp_AlertCtrl_message));
    objc_add_instance_method(g_alert_ctrl_cls, "preferredStyle",
                             reinterpret_cast<void*>(imp_AlertCtrl_preferredStyle));
    objc_add_instance_method(g_alert_ctrl_cls, "actions", reinterpret_cast<void*>(imp_AlertCtrl_actions));
}

} // namespace bir
