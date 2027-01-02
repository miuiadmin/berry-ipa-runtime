// dyld 符号总路由表：按 Wine 模块分层依次解析 ObjC / Darwin BSD / Mach / GCD / Foundation / UIKit / Metal
#include "bir/objc.h"
#include "bir/runtime.h"
#include "bir/diag.h"

#include <stdlib.h>
#include <string.h>

namespace bir {
void set_runtime_config(const BirRuntimeConfig* cfg);
}

extern "C" void bir_runtime_init(const struct BirRuntimeConfig* cfg) {
    bir_diag_log(BIR_DIAG_INFO, "runtime", "init start version=%s space=%s bundle=%s data=%s",
                 bir_runtime_version(),
                 (cfg && cfg->space_id) ? cfg->space_id : "(default)",
                 (cfg && cfg->bundle_dir) ? cfg->bundle_dir : "(none)",
                 (cfg && cfg->data_dir) ? cfg->data_dir : "(none)");
    bir::set_runtime_config(cfg);
    bir::objc_init_runtime();
    bir::register_foundation_classes();
    bir::register_foundation_ext_classes();
    bir::register_objc_exceptions_and_fast_enum();
    bir::register_foundation_collections_classes();
    bir::register_foundation_kvc_classes();
    bir::register_regex_class();
    bir::register_network_and_runloop_classes();
    bir::register_coregraphics_classes();
    bir::register_uikit_classes();
    bir::register_uikit_controls_classes();
    bir::register_plist_serialization_class();
    bir::register_coretext_classes();
    bir::register_uikit_table_classes();
    bir::register_uikit_gesture_classes();
    bir::register_quartzcore_anim_classes();
    bir::register_metal_classes();
    bir::register_eagl_classes();
    bir::register_security_and_displaylink_classes();
    bir::register_platform_service_classes();
    bir::register_bezier_path_class();
    bir::register_media_and_coreimage_classes();
    bir::register_sensors_and_game_classes();
    bir::register_sysconfig_and_ops_classes();
    bir::register_foundation_archiver_classes();
    bir::register_foundation_formatters_classes();
    bir::register_coredata_classes();
    bir::register_uikit_containers_classes();
    bir::register_uikit_autolayout_classes();
    bir::register_commercial_kit_classes();
    bir::register_commercial_objc_classes();
    bir::register_websocket_and_cfnet_classes();
    bir::register_imageio_uiimage_ext();
    bir::register_swiftui_bridge_classes();
    bir::register_swift_foundation_combine_classes();
    bir_diag_log(BIR_DIAG_INFO, "runtime", "init done");
}

extern "C" void* bir_resolve_objc_constant_symbol(const char* s);
extern "C" void* bir_resolve_platform_service_symbol(const char* s);

extern "C" void* bir_resolve_symbol(const char* darwin_sym) {
    if (!darwin_sym) return nullptr;
    const char* s = (darwin_sym[0] == '_') ? darwin_sym + 1 : darwin_sym;
    // 优先命中应用内嵌已装载的第三方 .framework / .dylib 导出符号
    if (void* p = bir_resolve_loaded_dylib_symbol(s)) return p;
    if (void* p = bir_resolve_dyld_symbol(s)) return p;
    if (void* p = bir_resolve_tlv_symbol(s)) return p;
    // 优先命中 _OBJC_CLASS_$_* / _OBJC_METACLASS_$_* / ARM64 _objc_retain/release_xN 等高频符号
    if (void* p = bir_resolve_objc_class_and_arc_symbol(darwin_sym)) return p;
    if (void* p = bir_resolve_objc_symbol(s)) return p;
    if (void* p = bir_resolve_objc_ext_symbol(s)) return p;
    if (void* p = bir_resolve_objc_exc_symbol(s)) return p;
    if (void* p = bir_resolve_blocks_symbol(s)) return p;
    if (void* p = bir_resolve_swift_symbol(s)) return p;
    if (void* p = bir_resolve_swift_ext_symbol(s)) return p;
    if (void* p = bir_resolve_swift_stdlib_symbol(darwin_sym)) return p;
    if (void* p = bir_resolve_swift_full_symbol(darwin_sym)) return p;
    if (void* p = bir_resolve_swift_stdlib_mangled(s)) return p;
    if (void* p = bir_resolve_swiftui_symbol(s)) return p;
    if (void* p = bir_resolve_swift_foundation_combine_symbol(s)) return p;
    if (void* p = bir_resolve_swift_concurrency_dispatch_symbol(s)) return p;
    if (void* p = bir_resolve_mach_symbol(s)) return p;
    if (void* p = bir_resolve_kqueue_net_symbol(s)) return p;
    if (void* p = bir_resolve_dispatch_symbol(s)) return p;
    if (void* p = bir_resolve_cf_symbol(s)) return p;
    if (void* p = bir_resolve_cf_ext_symbol(s)) return p;
    if (void* p = bir_resolve_cfnet_symbol(s)) return p;
    if (void* p = bir_resolve_foundation_symbol(s)) return p;
    if (void* p = bir_resolve_cg_paths_symbol(s)) return p;
    if (void* p = bir_resolve_cg_symbol(s)) return p;
    if (void* p = bir_resolve_imageio_symbol(s)) return p;
    if (void* p = bir_resolve_coretext_symbol(s)) return p;
    if (void* p = bir_resolve_uikit_symbol(s)) return p;
    if (void* p = bir_resolve_metal_symbol(s)) return p;
    if (void* p = bir_resolve_gles_symbol(s)) return p;
    if (void* p = bir_resolve_audio_symbol(s)) return p;
    if (void* p = bir_resolve_haptics_symbol(s)) return p;
    if (void* p = bir_resolve_coremedia_symbol(s)) return p;
    if (void* p = bir_resolve_security_symbol(s)) return p;
    if (void* p = bir_resolve_sysconfig_symbol(s)) return p;
    if (void* p = bir_resolve_compression_crypto_symbol(s)) return p;
    if (void* p = bir_resolve_sqlite_symbol(s)) return p;
    if (void* p = bir_resolve_compilerrt_and_consts_symbol(darwin_sym)) return p;
    if (void* p = bir_resolve_syslibs_symbol(darwin_sym)) return p;
    if (void* p = bir_resolve_syslibs_symbol(s)) return p;
    if (void* p = bir_resolve_darwin_fs_symbol(s)) return p;
    if (void* p = bir_resolve_darwin_symbol(s)) return p;
    if (void* p = bir_resolve_libc_ext_symbol(darwin_sym)) return p;
    if (void* p = bir_resolve_libc_ext_symbol(s)) return p;
    if (void* p = bir_resolve_platform_service_symbol(s)) return p;
    if (void* p = bir_resolve_objc_constant_symbol(s)) return p;
    if (void* p = bir_resolve_host_libc_symbol(s)) return p;

    const char* stub_missing = getenv("BIR_STUB_MISSING");
    if (stub_missing && strcmp(stub_missing, "1") == 0) {
        return bir_get_or_create_missing_stub(darwin_sym);
    }
    return nullptr;
}
