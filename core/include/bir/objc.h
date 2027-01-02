// Objective-C 2.0 洁净室运行时接口（与 ARM64 objc_msgSend 汇编对接）
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace bir {

struct ObjcMethod { std::string sel; void* imp = nullptr; };
struct ObjcClass;

struct ObjcObject {
    ObjcClass* isa = nullptr;
    int32_t    refcount = 1;
    uint32_t   kind = 0; // 0=generic, 1=NSString, 2=UIColor, 3=UIView/UIWindow, 4=NSArray
};

struct ObjcClass {
    ObjcObject hdr;
    std::string name;
    ObjcClass* superclass = nullptr;
    std::vector<ObjcMethod> instance_methods;
    std::vector<ObjcMethod> class_methods;
    size_t extra_bytes = 0;
    bool guest_layout = false; // 真实 guest ObjC/Swift 类：实例偏移从 +8 开始，引用计数走旁路表
    const void* raw_class_obj = nullptr; // guest 原始 ObjC/Swift 类对象（Swift 类可作 metadata 使用）
    void*       swift_meta_override = nullptr; // 偏移修正后的合成 Swift metadata
};

struct BirStringObj { ObjcObject hdr; std::string text; };
struct BirColorObj  { ObjcObject hdr; float r = 0.f, g = 0.f, b = 0.f, a = 1.f; };
struct BirRect      { double x = 0, y = 0, w = 0, h = 0; };
struct BirImageObj  { ObjcObject hdr; int width = 0, height = 0; std::vector<uint8_t> rgba; };
struct BirViewObj   {
    ObjcObject hdr;
    BirRect frame{0, 0, 1080, 2400};
    uint32_t bg_rgba = 0xFF26100Bu;
    uint32_t text_rgba = 0xFFFFFFFFu;
    float corner_radius = 0.f;
    std::string text;
    BirImageObj* image = nullptr;
    std::vector<BirViewObj*> subviews;
};

void objc_init_runtime();
void* objc_get_class(const char* name);
ObjcClass* objc_class_from_pointer(void* ptr);
ObjcClass* objc_class_from_isa(const void* isa);
int bir_objc_is_tracked_guest_object(const void* obj);
void objc_register_raw_class_objects(const void* raw_class, const void* raw_meta, ObjcClass* cls);
void* objc_resolve_raw_class(const void* ptr);
void* objc_swift_metadata_for_isa(const void* isa);
ObjcClass* objc_register_builtin_class(const char* name, ObjcClass* super, size_t extra = 0);
size_t objc_class_total_size(const ObjcClass* cls);
void objc_add_instance_method(ObjcClass* cls, const char* sel, void* imp);
void objc_add_class_method(ObjcClass* cls, const char* sel, void* imp);
void* objc_alloc_object(ObjcClass* cls);
void* objc_rt_retain(void* obj);
void  objc_rt_release(void* obj);
struct BirViewControllerObj { ObjcObject hdr; BirViewObj* view = nullptr; bool loaded = false; };

void register_foundation_classes();
void register_foundation_ext_classes();
void register_objc_exceptions_and_fast_enum();
void register_foundation_collections_classes();
void register_foundation_kvc_classes();
void register_foundation_archiver_classes();
void register_foundation_formatters_classes();
void register_coredata_classes();
void register_regex_class();
void register_plist_serialization_class();
void register_network_and_runloop_classes();
void register_coregraphics_classes();
void register_bezier_path_class();
void register_coretext_classes();
void register_uikit_classes();
void register_uikit_controls_classes();
void register_uikit_table_classes();
void register_uikit_containers_classes();
void register_uikit_autolayout_classes();
void register_uikit_gesture_classes();
void register_quartzcore_anim_classes();
void register_metal_classes();
void register_eagl_classes();
void register_security_and_displaylink_classes();
void register_platform_service_classes();
void register_media_and_coreimage_classes();
void register_sensors_and_game_classes();
void register_sysconfig_and_ops_classes();
void register_commercial_kit_classes();
void register_commercial_objc_classes();
void register_websocket_and_cfnet_classes();
void register_imageio_uiimage_ext();
void register_swiftui_bridge_classes();
void register_swift_foundation_combine_classes();

// SwiftUI -> UIKit 桥接
void* swiftui_make_text(const char* utf8);
void* swiftui_make_color(double r, double g, double b, double a);
void* swiftui_make_image(const char* system_name);
void* swiftui_make_stack(bool vertical, void* child_a, void* child_b);
void swiftui_apply_modifier(void* view, const char* modifier, double v1, double v2);
int swiftui_view_count();
void swiftui_reset();

// Swift Stdlib mangled 具体操作计数
size_t swift_stdlib_mangled_concrete_count();

// Combine 发布/订阅引擎与 Swift Foundation 覆盖层
void* combine_passthrough_subject_create();
void* combine_current_value_subject_create(void* initial_value);
void combine_subject_send(void* subject, void* value);
void* combine_subject_sink(void* subject, void* receive_block);
void combine_cancellable_cancel(void* cancellable);
int combine_subscriber_count(void* subject);
void* combine_current_value_get(void* subject);
void combine_reset();
void* swift_foundation_url_create(const char* utf8);
void* swift_foundation_data_create(const void* bytes, size_t len);
void* swift_foundation_json_decode(const void* bytes, size_t len);
void* swift_foundation_json_encode(void* objc_object);
void motion_update_accel(double ax, double ay, double az);
void motion_update_gyro(double gx, double gy, double gz);
size_t runloop_pump_once();
size_t displaylink_tick_vsync();
size_t coreanimation_step(double dt_sec);

void uikit_set_key_window(BirViewObj* win);
BirViewObj* uikit_get_key_window();
bool uikit_dispatch_touch(int x, int y);
bool uikit_dispatch_touch_event(int phase, int x, int y);
bool uikit_table_select_row_at(BirViewObj* table, int local_y);
void uikit_dispatch_text(const char* utf8);
void uikit_request_quit();
const char* nsstring_to_cstr(const void* obj);
void cg_paint_view_tree(uint8_t* px, uint32_t stride, int W, int H, const BirViewObj* v, int ox, int oy);

} // namespace bir

extern "C" {
void  bir_objc_msgSend();
void  bir_objc_msgSendSuper2();
void* bir_objc_lookup_imp(void* obj, const char* sel);
void* bir_objc_lookup_super2_imp(void* super_struct, const char* sel);
void* bir_resolve_symbol(const char* darwin_sym);
void* bir_resolve_dyld_symbol(const char* sym);
void* bir_get_or_create_missing_stub(const char* sym_name);
size_t bir_missing_stub_call_count(const char* sym_name);
void* bir_resolve_objc_symbol(const char* sym);
void  bir_objc_clear_deallocating(void* obj);
void* bir_resolve_objc_ext_symbol(const char* sym);
void* bir_resolve_objc_class_and_arc_symbol(const char* sym);
void* bir_resolve_objc_exc_symbol(const char* sym);
void* bir_resolve_blocks_symbol(const char* sym);
void* bir_resolve_darwin_symbol(const char* sym);
void* bir_resolve_darwin_fs_symbol(const char* sym);
void* bir_resolve_kqueue_net_symbol(const char* sym);
int   bir_kqueue_close(int kq);
void* bir_resolve_libc_ext_symbol(const char* sym);
void* bir_resolve_host_libc_symbol(const char* sym);
void* bir_resolve_syslibs_symbol(const char* sym);
void* bir_resolve_mach_symbol(const char* sym);
void* bir_resolve_dispatch_symbol(const char* sym);
void* bir_resolve_cf_symbol(const char* sym);
void* bir_resolve_cf_ext_symbol(const char* sym);
void* bir_resolve_cfnet_symbol(const char* sym);
void* bir_resolve_foundation_symbol(const char* sym);
void* bir_resolve_cg_symbol(const char* sym);
void* bir_resolve_cg_paths_symbol(const char* sym);
void* bir_resolve_imageio_symbol(const char* sym);
void* bir_resolve_coretext_symbol(const char* sym);
void* bir_resolve_uikit_symbol(const char* sym);
void* bir_resolve_metal_symbol(const char* sym);
size_t bir_metal_embedded_spirv_words(uint32_t* out_magic);
void* bir_resolve_gles_symbol(const char* sym);
void* bir_resolve_audio_symbol(const char* sym);
void* bir_resolve_haptics_symbol(const char* sym);
void* bir_resolve_coremedia_symbol(const char* sym);
void* bir_resolve_security_symbol(const char* sym);
void* bir_resolve_sysconfig_symbol(const char* sym);
void* bir_resolve_compression_crypto_symbol(const char* sym);
void* bir_resolve_sqlite_symbol(const char* sym);
void* bir_resolve_swift_symbol(const char* sym);
void* bir_resolve_swift_ext_symbol(const char* sym);
void* bir_resolve_swift_stdlib_symbol(const char* sym);
void* bir_resolve_swift_full_symbol(const char* sym);
void* bir_resolve_swiftui_symbol(const char* sym);
void* bir_resolve_swift_stdlib_mangled(const char* sym);
void* bir_resolve_swift_foundation_combine_symbol(const char* sym);
void* bir_resolve_swift_concurrency_dispatch_symbol(const char* sym);
void* bir_resolve_compilerrt_and_consts_symbol(const char* sym);
void* bir_resolve_loaded_dylib_symbol(const char* sym);
void* bir_resolve_tlv_symbol(const char* sym);
}

// Swift Concurrency / Dispatch / os overlay 辅助入口（全局命名空间）
bool rt_swift_task_isCurrentExecutor(const void* executor);
void rt_swift_task_enqueueMainExecutor(void*, void*);
void rt_swift_task_reportUnexpectedExecutor();
void rt_swift_task_enqueue(void*, void*);
void rt_swift_task_asyncMainDrainQueue();
void* rt_swift_task_getMainExecutor();
void* rt_dispatch_queue_main_getter();
void* rt_dispatch_queue_global_getter();
void rt_dispatch_queue_async_op(void*, void*, void*, void*, void*, void*);
void rt_dispatch_queue_async_after_op(void*, void*, void*, void*, void*, void*);
void rt_dispatch_queue_sync_op(void*, void*, void*, void*, void*, void*);
uint64_t rt_dispatch_time_now();
double rt_dispatch_time_interval();
void* rt_os_logger_init(void*, void*, void*, void*);
void rt_os_logger_log(void*, void*, void*, void*, void*, void*, void*, void*);
void* rt_os_log_store_init(void*, void*, void*, void*);
void* rt_os_log_store_provider();
