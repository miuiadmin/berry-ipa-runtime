// ARM64 Objective-C 专用寄存器 ARC 桩路由、_OBJC_CLASS_$_* / _OBJC_METACLASS_$_* 符号解析、
// __objc_empty_cache / __objc_autoreleasePoolPush/Pop 及商业应用高频框架类注册（NetworkExtension /
// AVFoundation Capture / BackgroundTasks / CoreImage QR / Foundation / UIKit）。
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" void* bir_objc_retain_c(void* obj) {
    if (!obj) return nullptr;
    auto fn = reinterpret_cast<void* (*)(void*)>(bir_resolve_objc_symbol("objc_retain"));
    return fn ? fn(obj) : obj;
}

extern "C" void bir_objc_release_c(void* obj) {
    if (!obj) return;
    auto fn = reinterpret_cast<void (*)(void*)>(bir_resolve_objc_symbol("objc_release"));
    if (fn) fn(obj);
}

#define BIR_DECL_ARC_REG_PAIR(N)                \
    extern "C" void* bir_objc_retain_x##N(void* obj);  \
    extern "C" void  bir_objc_release_x##N(void* obj);

#ifdef BIR_ARCH_ARM64
// 真实 ARM64 汇编实现由 core/objc/objc_msg_arm64.S 提供
BIR_DECL_ARC_REG_PAIR(0)  BIR_DECL_ARC_REG_PAIR(1)  BIR_DECL_ARC_REG_PAIR(2)
BIR_DECL_ARC_REG_PAIR(3)  BIR_DECL_ARC_REG_PAIR(4)  BIR_DECL_ARC_REG_PAIR(5)
BIR_DECL_ARC_REG_PAIR(6)  BIR_DECL_ARC_REG_PAIR(7)  BIR_DECL_ARC_REG_PAIR(8)
BIR_DECL_ARC_REG_PAIR(9)  BIR_DECL_ARC_REG_PAIR(10) BIR_DECL_ARC_REG_PAIR(11)
BIR_DECL_ARC_REG_PAIR(12) BIR_DECL_ARC_REG_PAIR(13) BIR_DECL_ARC_REG_PAIR(14)
BIR_DECL_ARC_REG_PAIR(15) BIR_DECL_ARC_REG_PAIR(16) BIR_DECL_ARC_REG_PAIR(17)
BIR_DECL_ARC_REG_PAIR(18) BIR_DECL_ARC_REG_PAIR(19) BIR_DECL_ARC_REG_PAIR(20)
BIR_DECL_ARC_REG_PAIR(21) BIR_DECL_ARC_REG_PAIR(22) BIR_DECL_ARC_REG_PAIR(23)
BIR_DECL_ARC_REG_PAIR(24) BIR_DECL_ARC_REG_PAIR(25) BIR_DECL_ARC_REG_PAIR(26)
BIR_DECL_ARC_REG_PAIR(27) BIR_DECL_ARC_REG_PAIR(28)
#else
// 非 Linux/Android ARM64 宿主单测桩：转发至同一 ARC 实现
#define BIR_DEF_ARC_REG_HOST(N)                                         \
    extern "C" void* bir_objc_retain_x##N(void* obj) {                  \
        return bir_objc_retain_c(obj);                                  \
    }                                                                   \
    extern "C" void bir_objc_release_x##N(void* obj) {                  \
        bir_objc_release_c(obj);                                        \
    }
BIR_DEF_ARC_REG_HOST(0)  BIR_DEF_ARC_REG_HOST(1)  BIR_DEF_ARC_REG_HOST(2)
BIR_DEF_ARC_REG_HOST(3)  BIR_DEF_ARC_REG_HOST(4)  BIR_DEF_ARC_REG_HOST(5)
BIR_DEF_ARC_REG_HOST(6)  BIR_DEF_ARC_REG_HOST(7)  BIR_DEF_ARC_REG_HOST(8)
BIR_DEF_ARC_REG_HOST(9)  BIR_DEF_ARC_REG_HOST(10) BIR_DEF_ARC_REG_HOST(11)
BIR_DEF_ARC_REG_HOST(12) BIR_DEF_ARC_REG_HOST(13) BIR_DEF_ARC_REG_HOST(14)
BIR_DEF_ARC_REG_HOST(15) BIR_DEF_ARC_REG_HOST(16) BIR_DEF_ARC_REG_HOST(17)
BIR_DEF_ARC_REG_HOST(18) BIR_DEF_ARC_REG_HOST(19) BIR_DEF_ARC_REG_HOST(20)
BIR_DEF_ARC_REG_HOST(21) BIR_DEF_ARC_REG_HOST(22) BIR_DEF_ARC_REG_HOST(23)
BIR_DEF_ARC_REG_HOST(24) BIR_DEF_ARC_REG_HOST(25) BIR_DEF_ARC_REG_HOST(26)
BIR_DEF_ARC_REG_HOST(27) BIR_DEF_ARC_REG_HOST(28)
#undef BIR_DEF_ARC_REG_HOST
#endif
#undef BIR_DECL_ARC_REG_PAIR

namespace bir {
namespace {

// Apple libobjc 导出的数据锚点符号（objc_class.cache / vtable 默认零初始化占位）
alignas(16) uint64_t g_objc_empty_cache[8]{};
alignas(16) uint64_t g_objc_empty_vtable[8]{};

using ObjcHookGetClassFn = int (*)(const char* name, void** outClass);
std::atomic<ObjcHookGetClassFn> g_objc_get_class_hook{nullptr};

void rt_objc_setHook_getClass(ObjcHookGetClassFn newValue, ObjcHookGetClassFn* outOldValue) {
    ObjcHookGetClassFn old = g_objc_get_class_hook.exchange(newValue, std::memory_order_acq_rel);
    if (outOldValue) *outOldValue = old;
}

ObjcClass* lookup_registered_class(const char* name) {
    if (!name || !name[0]) return nullptr;
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* lookup_registered_metaclass(const char* name) {
    if (!name || !name[0]) return nullptr;
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_ext_symbol("objc_getMetaClass"));
    return fn ? fn(name) : nullptr;
}

void* make_nsstring(const std::string& text) {
    ObjcClass* str_cls = lookup_registered_class("NSString");
    if (!str_cls) return nullptr;
    auto* s = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (s) s->text = text;
    return s;
}

void* make_nsarray(const std::vector<void*>& items) {
    ObjcClass* arr_cls = lookup_registered_class("NSMutableArray");
    if (!arr_cls) arr_cls = lookup_registered_class("NSArray");
    if (!arr_cls) return nullptr;
    void* array_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!array_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(array_imp)(arr_cls, "array");
    if (!arr) return nullptr;
    if (!items.empty()) {
        void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
        if (add_imp) {
            auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
            for (void* it : items) {
                if (it) add_fn(arr, "addObject:", it);
            }
        }
    }
    return arr;
}

void invoke_block_error(void* blk, void* err_obj) {
    if (!blk) return;
    struct RawErrBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, void*);
    };
    auto* b = static_cast<RawErrBlock*>(blk);
    if (b->invoke) b->invoke(b, err_obj);
}

void invoke_block_obj_error(void* blk, void* obj, void* err_obj) {
    if (!blk) return;
    struct RawObjErrBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, void*, void*);
    };
    auto* b = static_cast<RawObjErrBlock*>(blk);
    if (b->invoke) b->invoke(b, obj, err_obj);
}

void invoke_block_bool(void* blk, int granted) {
    if (!blk) return;
    struct RawBoolBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, int);
    };
    auto* b = static_cast<RawBoolBlock*>(blk);
    if (b->invoke) b->invoke(b, granted);
}

// ============================================================================
// NetworkExtension 洁净室实现（NEVPNManager / NETunnelProviderManager / Protocol / Session）
// ============================================================================

struct NEProtocolState {
    std::string server_address;
    std::string provider_bundle_id;
    void* provider_configuration = nullptr;
    int disconnect_on_sleep = 0;
};

struct NEConnectionState {
    int64_t status = 1; // NEVPNStatusDisconnected = 1, Connected = 3
};

struct NEManagerState {
    void* protocol_config = nullptr;
    void* connection = nullptr;
    void* on_demand_rules = nullptr;
    std::string localized_description;
    int enabled = 0;
    int on_demand_enabled = 0;
};

std::mutex g_ne_mu;
ObjcClass* g_ne_vpn_mgr_cls = nullptr;
ObjcClass* g_ne_tunnel_mgr_cls = nullptr;
ObjcClass* g_ne_tunnel_proto_cls = nullptr;
ObjcClass* g_ne_tunnel_sess_cls = nullptr;
ObjcObject* g_ne_shared_vpn_mgr = nullptr;
std::unordered_map<const void*, NEProtocolState> g_ne_protocols;
std::unordered_map<const void*, NEConnectionState> g_ne_connections;
std::unordered_map<const void*, NEManagerState> g_ne_managers;
std::vector<void*> g_saved_tunnel_managers;

void* get_or_create_ne_connection_locked(const void* mgr) {
    auto& st = g_ne_managers[mgr];
    if (!st.connection && g_ne_tunnel_sess_cls) {
        st.connection = objc_alloc_object(g_ne_tunnel_sess_cls);
        if (st.connection) {
            static_cast<ObjcObject*>(st.connection)->refcount = 1000000;
            g_ne_connections[st.connection].status = 1;
        }
    }
    return st.connection;
}

void* imp_NEVPNManager_sharedManager(void*, const char*) {
    return g_ne_shared_vpn_mgr;
}

void imp_NEVPNManager_loadFromPrefs(void*, const char*, void* completion_blk) {
    invoke_block_error(completion_blk, nullptr);
}

void imp_NEVPNManager_saveToPrefs(void* self, const char*, void* completion_blk) {
    if (self) {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        if (std::find(g_saved_tunnel_managers.begin(), g_saved_tunnel_managers.end(), self) ==
            g_saved_tunnel_managers.end()) {
            g_saved_tunnel_managers.push_back(self);
        }
    }
    invoke_block_error(completion_blk, nullptr);
}

void imp_NEVPNManager_removeFromPrefs(void* self, const char*, void* completion_blk) {
    if (self) {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        g_saved_tunnel_managers.erase(
            std::remove(g_saved_tunnel_managers.begin(), g_saved_tunnel_managers.end(), self),
            g_saved_tunnel_managers.end());
    }
    invoke_block_error(completion_blk, nullptr);
}

void* imp_NEVPNManager_connection(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    return get_or_create_ne_connection_locked(self);
}

void* imp_NEVPNManager_protocolConfiguration(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    return g_ne_managers[self].protocol_config;
}

void imp_NEVPNManager_setProtocolConfiguration(void* self, const char*, void* cfg) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_managers[self].protocol_config = cfg;
}

int imp_NEVPNManager_isEnabled(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    return g_ne_managers[self].enabled;
}

void imp_NEVPNManager_setEnabled(void* self, const char*, int v) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_managers[self].enabled = v ? 1 : 0;
}

int imp_NEVPNManager_isOnDemandEnabled(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    return g_ne_managers[self].on_demand_enabled;
}

void imp_NEVPNManager_setOnDemandEnabled(void* self, const char*, int v) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_managers[self].on_demand_enabled = v ? 1 : 0;
}

void* imp_NEVPNManager_onDemandRules(void* self, const char*) {
    if (!self) return make_nsarray({});
    std::lock_guard<std::mutex> lk(g_ne_mu);
    return g_ne_managers[self].on_demand_rules ? g_ne_managers[self].on_demand_rules
                                               : make_nsarray({});
}

void imp_NEVPNManager_setOnDemandRules(void* self, const char*, void* rules) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_managers[self].on_demand_rules = rules;
}

void* imp_NEVPNManager_localizedDescription(void* self, const char*) {
    std::string desc;
    if (self) {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        desc = g_ne_managers[self].localized_description;
    }
    return make_nsstring(desc);
}

void imp_NEVPNManager_setLocalizedDescription(void* self, const char*, void* desc) {
    if (!self) return;
    const char* c = nsstring_to_cstr(desc);
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_managers[self].localized_description = c ? c : "";
}

void imp_NETunnelProviderManager_loadAll(void*, const char*, void* completion_blk) {
    std::vector<void*> snapshot;
    {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        snapshot = g_saved_tunnel_managers;
    }
    void* managers = make_nsarray(snapshot);
    invoke_block_obj_error(completion_blk, managers, nullptr);
}

void* imp_NETunnelProviderManager_forPerAppVPN(void*, const char*) {
    return g_ne_tunnel_mgr_cls ? objc_alloc_object(g_ne_tunnel_mgr_cls) : nullptr;
}

int64_t imp_NETunnelProviderManager_routingMethod(void*, const char*) {
    return 1; // NETunnelProviderRoutingMethodDestinationIP
}

void* imp_NEProtocol_serverAddress(void* self, const char*) {
    std::string addr;
    if (self) {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        addr = g_ne_protocols[self].server_address;
    }
    return make_nsstring(addr);
}

void imp_NEProtocol_setServerAddress(void* self, const char*, void* addr) {
    if (!self) return;
    const char* c = nsstring_to_cstr(addr);
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_protocols[self].server_address = c ? c : "";
}

void* imp_NETunnelProto_bundleId(void* self, const char*) {
    std::string bid;
    if (self) {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        bid = g_ne_protocols[self].provider_bundle_id;
    }
    return make_nsstring(bid);
}

void imp_NETunnelProto_setBundleId(void* self, const char*, void* bid) {
    if (!self) return;
    const char* c = nsstring_to_cstr(bid);
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_protocols[self].provider_bundle_id = c ? c : "";
}

void* imp_NETunnelProto_config(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    return g_ne_protocols[self].provider_configuration;
}

void imp_NETunnelProto_setConfig(void* self, const char*, void* cfg) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    g_ne_protocols[self].provider_configuration = cfg;
}

int64_t imp_NEConnection_status(void* self, const char*) {
    if (!self) return 1;
    std::lock_guard<std::mutex> lk(g_ne_mu);
    return g_ne_connections[self].status;
}

int imp_NEConnection_startTunnel(void* self, const char*, void** out_error) {
    if (out_error) *out_error = nullptr;
    if (self) {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        g_ne_connections[self].status = 3; // Connected
    }
    return 1;
}

int imp_NEConnection_startTunnelOpts(void* self, const char*, void*, void** out_error) {
    return imp_NEConnection_startTunnel(self, "startVPNTunnelAndReturnError:", out_error);
}

void imp_NEConnection_stopTunnel(void* self, const char*) {
    if (self) {
        std::lock_guard<std::mutex> lk(g_ne_mu);
        g_ne_connections[self].status = 1; // Disconnected
    }
}

int imp_NETunnelSession_sendProviderMsg(void*, const char*, void*, void** out_error, void* response_blk) {
    if (out_error) *out_error = nullptr;
    if (response_blk) invoke_block_error(response_blk, nullptr);
    return 1;
}

// ============================================================================
// AVFoundation Capture / BackgroundTasks / CoreImage / Foundation / UIKit 辅助实现
// ============================================================================

ObjcObject* g_bg_scheduler_shared = nullptr;
ObjcObject* g_url_cache_shared = nullptr;
ObjcClass*  g_url_session_cfg_cls = nullptr;
ObjcClass*  g_av_photo_settings_cls = nullptr;
ObjcClass*  g_ci_detector_cls = nullptr;

int64_t imp_AVCaptureDevice_authStatus(void*, const char*, void*) {
    return 3; // AVAuthorizationStatusAuthorized
}

void imp_AVCaptureDevice_requestAccess(void*, const char*, void*, void* handler_blk) {
    invoke_block_bool(handler_blk, 1);
}

void* imp_AVCaptureDevice_defaultDevice(void* cls, const char*, void*) {
    return cls ? objc_alloc_object(static_cast<ObjcClass*>(cls)) : nullptr;
}

void* imp_AVCapturePhotoSettings_photoSettings(void*, const char*) {
    return g_av_photo_settings_cls ? objc_alloc_object(g_av_photo_settings_cls) : nullptr;
}

void* imp_BGTaskScheduler_shared(void*, const char*) {
    return g_bg_scheduler_shared;
}

int imp_BGTaskScheduler_registerTask(void*, const char*, void*, void*, void*) {
    return 1;
}

int imp_BGTaskScheduler_submitTask(void*, const char*, void*, void** out_error) {
    if (out_error) *out_error = nullptr;
    return 1;
}
void imp_BGTaskScheduler_getPending(void*, const char*, void* completion_blk) {
    invoke_block_obj_error(completion_blk, make_nsarray({}), nullptr);
}
void imp_NSURLSessionCfg_setNoop(void*, const char*, void*) {}

void* imp_CIDetector_detectorOfType(void*, const char*, void*, void*, void*) {
    return g_ci_detector_cls ? objc_alloc_object(g_ci_detector_cls) : nullptr;
}

void* imp_CIDetector_featuresInImage(void*, const char*, void*) {
    return make_nsarray({});
}

void* imp_NSURLCache_shared(void*, const char*) {
    return g_url_cache_shared;
}

void* imp_NSURLSessionCfg_factory(void*, const char*) {
    return g_url_session_cfg_cls ? objc_alloc_object(g_url_session_cfg_cls) : nullptr;
}

void* imp_NSURLSessionCfg_bgFactory(void*, const char*, void*) {
    return g_url_session_cfg_cls ? objc_alloc_object(g_url_session_cfg_cls) : nullptr;
}

void* imp_NSByteCountFormatter_str(void*, const char*, int64_t byte_count, int64_t) {
    char buf[64];
    if (byte_count >= 1024ll * 1024ll) {
        snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(byte_count) / (1024.0 * 1024.0));
    } else if (byte_count >= 1024ll) {
        snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(byte_count) / 1024.0);
    } else {
        snprintf(buf, sizeof(buf), "%lld bytes", static_cast<long long>(byte_count));
    }
    return make_nsstring(buf);
}

void* imp_NSBlockOperation_withBlock(void* cls, const char*, void* blk) {
    void* op = cls ? objc_alloc_object(static_cast<ObjcClass*>(cls)) : nullptr;
    if (blk) {
        struct RawVoidBlock {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*);
        };
        auto* b = static_cast<RawVoidBlock*>(blk);
        if (b->invoke) b->invoke(b);
    }
    return op;
}

// ============================================================================
// ARM64 寄存器编号表查表解析（_objc_retain_x0..28 / _objc_release_x0..28）
// ============================================================================

void* const kRetainRegTable[29] = {
    reinterpret_cast<void*>(bir_objc_retain_x0),  reinterpret_cast<void*>(bir_objc_retain_x1),
    reinterpret_cast<void*>(bir_objc_retain_x2),  reinterpret_cast<void*>(bir_objc_retain_x3),
    reinterpret_cast<void*>(bir_objc_retain_x4),  reinterpret_cast<void*>(bir_objc_retain_x5),
    reinterpret_cast<void*>(bir_objc_retain_x6),  reinterpret_cast<void*>(bir_objc_retain_x7),
    reinterpret_cast<void*>(bir_objc_retain_x8),  reinterpret_cast<void*>(bir_objc_retain_x9),
    reinterpret_cast<void*>(bir_objc_retain_x10), reinterpret_cast<void*>(bir_objc_retain_x11),
    reinterpret_cast<void*>(bir_objc_retain_x12), reinterpret_cast<void*>(bir_objc_retain_x13),
    reinterpret_cast<void*>(bir_objc_retain_x14), reinterpret_cast<void*>(bir_objc_retain_x15),
    reinterpret_cast<void*>(bir_objc_retain_x16), reinterpret_cast<void*>(bir_objc_retain_x17),
    reinterpret_cast<void*>(bir_objc_retain_x18), reinterpret_cast<void*>(bir_objc_retain_x19),
    reinterpret_cast<void*>(bir_objc_retain_x20), reinterpret_cast<void*>(bir_objc_retain_x21),
    reinterpret_cast<void*>(bir_objc_retain_x22), reinterpret_cast<void*>(bir_objc_retain_x23),
    reinterpret_cast<void*>(bir_objc_retain_x24), reinterpret_cast<void*>(bir_objc_retain_x25),
    reinterpret_cast<void*>(bir_objc_retain_x26), reinterpret_cast<void*>(bir_objc_retain_x27),
    reinterpret_cast<void*>(bir_objc_retain_x28),
};

void* const kReleaseRegTable[29] = {
    reinterpret_cast<void*>(bir_objc_release_x0),  reinterpret_cast<void*>(bir_objc_release_x1),
    reinterpret_cast<void*>(bir_objc_release_x2),  reinterpret_cast<void*>(bir_objc_release_x3),
    reinterpret_cast<void*>(bir_objc_release_x4),  reinterpret_cast<void*>(bir_objc_release_x5),
    reinterpret_cast<void*>(bir_objc_release_x6),  reinterpret_cast<void*>(bir_objc_release_x7),
    reinterpret_cast<void*>(bir_objc_release_x8),  reinterpret_cast<void*>(bir_objc_release_x9),
    reinterpret_cast<void*>(bir_objc_release_x10), reinterpret_cast<void*>(bir_objc_release_x11),
    reinterpret_cast<void*>(bir_objc_release_x12), reinterpret_cast<void*>(bir_objc_release_x13),
    reinterpret_cast<void*>(bir_objc_release_x14), reinterpret_cast<void*>(bir_objc_release_x15),
    reinterpret_cast<void*>(bir_objc_release_x16), reinterpret_cast<void*>(bir_objc_release_x17),
    reinterpret_cast<void*>(bir_objc_release_x18), reinterpret_cast<void*>(bir_objc_release_x19),
    reinterpret_cast<void*>(bir_objc_release_x20), reinterpret_cast<void*>(bir_objc_release_x21),
    reinterpret_cast<void*>(bir_objc_release_x22), reinterpret_cast<void*>(bir_objc_release_x23),
    reinterpret_cast<void*>(bir_objc_release_x24), reinterpret_cast<void*>(bir_objc_release_x25),
    reinterpret_cast<void*>(bir_objc_release_x26), reinterpret_cast<void*>(bir_objc_release_x27),
    reinterpret_cast<void*>(bir_objc_release_x28),
};

int parse_arm64_reg_index(const char* digits) {
    if (!digits || digits[0] < '0' || digits[0] > '9') return -1;
    int val = digits[0] - '0';
    if (digits[1] == '\0') return val;
    if (digits[1] < '0' || digits[1] > '9' || digits[2] != '\0') return -1;
    if (digits[0] == '0') return -1;
    val = val * 10 + (digits[1] - '0');
    return (val >= 0 && val <= 28) ? val : -1;
}

} // namespace

void register_commercial_objc_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* resp  = objc_register_builtin_class("UIResponder", nsObj);
    auto* view  = objc_register_builtin_class("UIView", resp);
    auto* vc    = objc_register_builtin_class("UIViewController", resp);
    auto* nav   = objc_register_builtin_class("UINavigationController", vc);
    auto* layer = objc_register_builtin_class("CALayer", nsObj);
    auto* nsData = objc_register_builtin_class("NSData", nsObj);

    // 1. Swift/ObjC 互操作根类
    (void)objc_register_builtin_class("_TtCs12_SwiftObject", nullptr);

    // 2. NetworkExtension
    auto* neProto = objc_register_builtin_class("NEVPNProtocol", nsObj);
    objc_add_instance_method(neProto, "serverAddress", reinterpret_cast<void*>(imp_NEProtocol_serverAddress));
    objc_add_instance_method(neProto, "setServerAddress:", reinterpret_cast<void*>(imp_NEProtocol_setServerAddress));

    g_ne_tunnel_proto_cls = objc_register_builtin_class("NETunnelProviderProtocol", neProto);
    objc_add_instance_method(g_ne_tunnel_proto_cls, "providerBundleIdentifier",
                             reinterpret_cast<void*>(imp_NETunnelProto_bundleId));
    objc_add_instance_method(g_ne_tunnel_proto_cls, "setProviderBundleIdentifier:",
                             reinterpret_cast<void*>(imp_NETunnelProto_setBundleId));
    objc_add_instance_method(g_ne_tunnel_proto_cls, "providerConfiguration",
                             reinterpret_cast<void*>(imp_NETunnelProto_config));
    objc_add_instance_method(g_ne_tunnel_proto_cls, "setProviderConfiguration:",
                             reinterpret_cast<void*>(imp_NETunnelProto_setConfig));

    auto* neConn = objc_register_builtin_class("NEVPNConnection", nsObj);
    objc_add_instance_method(neConn, "status", reinterpret_cast<void*>(imp_NEConnection_status));
    objc_add_instance_method(neConn, "startVPNTunnelAndReturnError:",
                             reinterpret_cast<void*>(imp_NEConnection_startTunnel));
    objc_add_instance_method(neConn, "startVPNTunnelWithOptions:andReturnError:",
                             reinterpret_cast<void*>(imp_NEConnection_startTunnelOpts));
    objc_add_instance_method(neConn, "stopVPNTunnel", reinterpret_cast<void*>(imp_NEConnection_stopTunnel));

    g_ne_tunnel_sess_cls = objc_register_builtin_class("NETunnelProviderSession", neConn);
    objc_add_instance_method(g_ne_tunnel_sess_cls, "sendProviderMessage:returnError:responseHandler:",
                             reinterpret_cast<void*>(imp_NETunnelSession_sendProviderMsg));

    g_ne_vpn_mgr_cls = objc_register_builtin_class("NEVPNManager", nsObj);
    objc_add_class_method(g_ne_vpn_mgr_cls, "sharedManager", reinterpret_cast<void*>(imp_NEVPNManager_sharedManager));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "loadFromPreferencesWithCompletionHandler:",
                             reinterpret_cast<void*>(imp_NEVPNManager_loadFromPrefs));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "saveToPreferencesWithCompletionHandler:",
                             reinterpret_cast<void*>(imp_NEVPNManager_saveToPrefs));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "removeFromPreferencesWithCompletionHandler:",
                             reinterpret_cast<void*>(imp_NEVPNManager_removeFromPrefs));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "connection", reinterpret_cast<void*>(imp_NEVPNManager_connection));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "protocolConfiguration",
                             reinterpret_cast<void*>(imp_NEVPNManager_protocolConfiguration));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "setProtocolConfiguration:",
                             reinterpret_cast<void*>(imp_NEVPNManager_setProtocolConfiguration));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "isEnabled", reinterpret_cast<void*>(imp_NEVPNManager_isEnabled));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "setEnabled:", reinterpret_cast<void*>(imp_NEVPNManager_setEnabled));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "isOnDemandEnabled",
                             reinterpret_cast<void*>(imp_NEVPNManager_isOnDemandEnabled));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "setOnDemandEnabled:",
                             reinterpret_cast<void*>(imp_NEVPNManager_setOnDemandEnabled));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "onDemandRules",
                             reinterpret_cast<void*>(imp_NEVPNManager_onDemandRules));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "setOnDemandRules:",
                             reinterpret_cast<void*>(imp_NEVPNManager_setOnDemandRules));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "localizedDescription",
                             reinterpret_cast<void*>(imp_NEVPNManager_localizedDescription));
    objc_add_instance_method(g_ne_vpn_mgr_cls, "setLocalizedDescription:",
                             reinterpret_cast<void*>(imp_NEVPNManager_setLocalizedDescription));
    if (!g_ne_shared_vpn_mgr) {
        g_ne_shared_vpn_mgr = static_cast<ObjcObject*>(objc_alloc_object(g_ne_vpn_mgr_cls));
        if (g_ne_shared_vpn_mgr) g_ne_shared_vpn_mgr->refcount = 1000000;
    }

    g_ne_tunnel_mgr_cls = objc_register_builtin_class("NETunnelProviderManager", g_ne_vpn_mgr_cls);
    objc_add_class_method(g_ne_tunnel_mgr_cls, "loadAllFromPreferencesWithCompletionHandler:",
                          reinterpret_cast<void*>(imp_NETunnelProviderManager_loadAll));
    objc_add_class_method(g_ne_tunnel_mgr_cls, "forPerAppVPN",
                          reinterpret_cast<void*>(imp_NETunnelProviderManager_forPerAppVPN));
    objc_add_instance_method(g_ne_tunnel_mgr_cls, "routingMethod",
                             reinterpret_cast<void*>(imp_NETunnelProviderManager_routingMethod));

    auto* neRule = objc_register_builtin_class("NEOnDemandRule", nsObj);
    (void)objc_register_builtin_class("NEOnDemandRuleConnect", neRule);
    (void)objc_register_builtin_class("NEOnDemandRuleDisconnect", neRule);
    (void)objc_register_builtin_class("NEOnDemandRuleIgnore", neRule);
    (void)objc_register_builtin_class("NEOnDemandRuleEvaluateConnection", neRule);

    // 3. AVFoundation Capture & Metadata (Camera / QR Scanning)
    (void)objc_register_builtin_class("AVCaptureSession", nsObj);
    auto* avDev = objc_register_builtin_class("AVCaptureDevice", nsObj);
    objc_add_class_method(avDev, "authorizationStatusForMediaType:",
                          reinterpret_cast<void*>(imp_AVCaptureDevice_authStatus));
    objc_add_class_method(avDev, "requestAccessForMediaType:completionHandler:",
                          reinterpret_cast<void*>(imp_AVCaptureDevice_requestAccess));
    objc_add_class_method(avDev, "defaultDeviceWithMediaType:",
                          reinterpret_cast<void*>(imp_AVCaptureDevice_defaultDevice));
    auto* avIn = objc_register_builtin_class("AVCaptureInput", nsObj);
    (void)objc_register_builtin_class("AVCaptureDeviceInput", avIn);
    auto* avOut = objc_register_builtin_class("AVCaptureOutput", nsObj);
    (void)objc_register_builtin_class("AVCaptureMetadataOutput", avOut);
    (void)objc_register_builtin_class("AVCapturePhotoOutput", avOut);
    g_av_photo_settings_cls = objc_register_builtin_class("AVCapturePhotoSettings", nsObj);
    objc_add_class_method(g_av_photo_settings_cls, "photoSettings",
                          reinterpret_cast<void*>(imp_AVCapturePhotoSettings_photoSettings));
    (void)objc_register_builtin_class("AVCaptureConnection", nsObj);
    (void)objc_register_builtin_class("AVCaptureVideoPreviewLayer", layer);
    auto* avMeta = objc_register_builtin_class("AVMetadataObject", nsObj);
    (void)objc_register_builtin_class("AVMetadataMachineReadableCodeObject", avMeta);

    // 4. BackgroundTasks
    auto* bgTask = objc_register_builtin_class("BGTask", nsObj);
    (void)objc_register_builtin_class("BGAppRefreshTask", bgTask);
    (void)objc_register_builtin_class("BGProcessingTask", bgTask);
    auto* bgReq = objc_register_builtin_class("BGTaskRequest", nsObj);
    (void)objc_register_builtin_class("BGAppRefreshTaskRequest", bgReq);
    (void)objc_register_builtin_class("BGProcessingTaskRequest", bgReq);
    auto* bgSched = objc_register_builtin_class("BGTaskScheduler", nsObj);
    objc_add_class_method(bgSched, "sharedScheduler", reinterpret_cast<void*>(imp_BGTaskScheduler_shared));
    objc_add_instance_method(bgSched, "registerForTaskWithIdentifier:usingQueue:launchHandler:",
                             reinterpret_cast<void*>(imp_BGTaskScheduler_registerTask));
    objc_add_instance_method(bgSched, "submitTaskRequest:error:",
                             reinterpret_cast<void*>(imp_BGTaskScheduler_submitTask));
    objc_add_instance_method(bgSched, "getPendingTaskRequestsWithCompletionHandler:",
                             reinterpret_cast<void*>(imp_BGTaskScheduler_getPending));
    if (!g_bg_scheduler_shared) {
        g_bg_scheduler_shared = static_cast<ObjcObject*>(objc_alloc_object(bgSched));
        if (g_bg_scheduler_shared) g_bg_scheduler_shared->refcount = 1000000;
    }

    // 5. CoreImage Feature Detection (QR)
    g_ci_detector_cls = objc_register_builtin_class("CIDetector", nsObj);
    objc_add_class_method(g_ci_detector_cls, "detectorOfType:context:options:",
                          reinterpret_cast<void*>(imp_CIDetector_detectorOfType));
    objc_add_instance_method(g_ci_detector_cls, "featuresInImage:",
                             reinterpret_cast<void*>(imp_CIDetector_featuresInImage));
    auto* ciFeat = objc_register_builtin_class("CIFeature", nsObj);
    (void)objc_register_builtin_class("CIQRCodeFeature", ciFeat);

    // 6. Foundation / Dispatch / OS Log 补齐类
    auto* nsOp = objc_register_builtin_class("NSOperation", nsObj);
    auto* nsBlockOp = objc_register_builtin_class("NSBlockOperation", nsOp);
    objc_add_class_method(nsBlockOp, "blockOperationWithBlock:",
                          reinterpret_cast<void*>(imp_NSBlockOperation_withBlock));
    auto* nsBcf = objc_register_builtin_class("NSByteCountFormatter", nsObj);
    objc_add_class_method(nsBcf, "stringFromByteCount:countStyle:",
                          reinterpret_cast<void*>(imp_NSByteCountFormatter_str));
    (void)objc_register_builtin_class("NSMutableData", nsData);
    (void)objc_register_builtin_class("NSTextCheckingResult", nsObj);
    auto* nsUrlCache = objc_register_builtin_class("NSURLCache", nsObj);
    objc_add_class_method(nsUrlCache, "sharedURLCache", reinterpret_cast<void*>(imp_NSURLCache_shared));
    if (!g_url_cache_shared) {
        g_url_cache_shared = static_cast<ObjcObject*>(objc_alloc_object(nsUrlCache));
        if (g_url_cache_shared) g_url_cache_shared->refcount = 1000000;
    }
    g_url_session_cfg_cls = objc_register_builtin_class("NSURLSessionConfiguration", nsObj);
    objc_add_instance_method(g_url_session_cfg_cls, "setSharedContainerIdentifier:", reinterpret_cast<void*>(imp_NSURLSessionCfg_setNoop));
    objc_add_instance_method(g_url_session_cfg_cls, "setDiscretionary:", reinterpret_cast<void*>(imp_NSURLSessionCfg_setNoop));
    objc_add_class_method(g_url_session_cfg_cls, "defaultSessionConfiguration",
                          reinterpret_cast<void*>(imp_NSURLSessionCfg_factory));
    objc_add_class_method(g_url_session_cfg_cls, "ephemeralSessionConfiguration",
                          reinterpret_cast<void*>(imp_NSURLSessionCfg_factory));
    objc_add_class_method(g_url_session_cfg_cls, "backgroundSessionConfigurationWithIdentifier:",
                          reinterpret_cast<void*>(imp_NSURLSessionCfg_bgFactory));
    (void)objc_register_builtin_class("NSURLResponse", nsObj);
    auto* nsUrlTask = objc_register_builtin_class("NSURLSessionTask", nsObj);
    (void)objc_register_builtin_class("NSURLSessionUploadTask", nsUrlTask);
    (void)objc_register_builtin_class("NSURLSessionDownloadTask", nsUrlTask);

    auto* osObj = objc_register_builtin_class("OS_object", nsObj);
    auto* osDisp = objc_register_builtin_class("OS_dispatch_object", osObj);
    (void)objc_register_builtin_class("OS_dispatch_queue", osDisp);
    (void)objc_register_builtin_class("OS_dispatch_source", osDisp);
    (void)objc_register_builtin_class("OS_os_log", osObj);

    // 7. UIKit 补齐类
    (void)objc_register_builtin_class("UICollectionReusableView", view);
    (void)objc_register_builtin_class("UIActivity", nsObj);
    (void)objc_register_builtin_class("UIActivityViewController", vc);
    (void)objc_register_builtin_class("UIImagePickerController", nav);
    (void)objc_register_builtin_class("UITouch", nsObj);
    (void)objc_register_builtin_class("UIEvent", nsObj);
    (void)objc_register_builtin_class("UIScene", resp);
    (void)objc_register_builtin_class("UIWindowScene", resp);
    (void)objc_register_builtin_class("UIBarButtonItem", nsObj);
    (void)objc_register_builtin_class("UINavigationBar", view);
    (void)objc_register_builtin_class("UINavigationItem", nsObj);
    (void)objc_register_builtin_class("UITabBar", view);
    (void)objc_register_builtin_class("UIToolbar", view);
    (void)objc_register_builtin_class("UITextView", view);
    (void)objc_register_builtin_class("UISearchBar", view);
    (void)objc_register_builtin_class("UIRefreshControl", view);
    (void)objc_register_builtin_class("UIPageControl", view);
    (void)objc_register_builtin_class("UIVisualEffectView", view);
    (void)objc_register_builtin_class("UIBlurEffect", nsObj);
    (void)objc_register_builtin_class("UIImageSymbolConfiguration", nsObj);
}

} // namespace bir

extern "C" void* bir_resolve_objc_class_and_arc_symbol(const char* sym) {
    if (!sym || !sym[0]) return nullptr;

    // 规范化：去除最多 1 个 Mach-O 前导 '_' 以匹配常规符号，同时保留原始双下划线检测
    const char* s = (sym[0] == '_') ? sym + 1 : sym;

    // 1. _OBJC_CLASS_$_<ClassName> / OBJC_CLASS_$_<ClassName>
    static constexpr const char kClassPrefix[] = "OBJC_CLASS_$_";
    static constexpr size_t kClassPrefixLen = sizeof(kClassPrefix) - 1;
    if (strncmp(s, kClassPrefix, kClassPrefixLen) == 0) {
        return bir::lookup_registered_class(s + kClassPrefixLen);
    }

    // 2. _OBJC_METACLASS_$_<ClassName> / OBJC_METACLASS_$_<ClassName>
    static constexpr const char kMetaPrefix[] = "OBJC_METACLASS_$_";
    static constexpr size_t kMetaPrefixLen = sizeof(kMetaPrefix) - 1;
    if (strncmp(s, kMetaPrefix, kMetaPrefixLen) == 0) {
        return bir::lookup_registered_metaclass(s + kMetaPrefixLen);
    }

    // 3. ARM64 专用寄存器 ARC 桩：_objc_retain_xN / _objc_release_xN (N=0..28)
    static constexpr const char kRetainXPrefix[] = "objc_retain_x";
    static constexpr size_t kRetainXPrefixLen = sizeof(kRetainXPrefix) - 1;
    if (strncmp(s, kRetainXPrefix, kRetainXPrefixLen) == 0) {
        int idx = bir::parse_arm64_reg_index(s + kRetainXPrefixLen);
        return (idx >= 0) ? bir::kRetainRegTable[idx] : nullptr;
    }

    static constexpr const char kReleaseXPrefix[] = "objc_release_x";
    static constexpr size_t kReleaseXPrefixLen = sizeof(kReleaseXPrefix) - 1;
    if (strncmp(s, kReleaseXPrefix, kReleaseXPrefixLen) == 0) {
        int idx = bir::parse_arm64_reg_index(s + kReleaseXPrefixLen);
        return (idx >= 0) ? bir::kReleaseRegTable[idx] : nullptr;
    }

    // 4. Apple libobjc 双下划线/高频底层符号（__objc_empty_cache, __objc_autoreleasePoolPush/Pop 等）
    const char* s2 = (s[0] == '_') ? s + 1 : s;
    if (strcmp(s2, "objc_empty_cache") == 0) {
        return bir::g_objc_empty_cache;
    }
    if (strcmp(s2, "objc_empty_vtable") == 0) {
        return bir::g_objc_empty_vtable;
    }
    if (strcmp(s2, "objc_autoreleasePoolPush") == 0) {
        return bir_resolve_objc_symbol("objc_autoreleasePoolPush");
    }
    if (strcmp(s2, "objc_autoreleasePoolPop") == 0) {
        return bir_resolve_objc_symbol("objc_autoreleasePoolPop");
    }
    if (strcmp(s, "objc_setHook_getClass") == 0) {
        return reinterpret_cast<void*>(bir::rt_objc_setHook_getClass);
    }
    if (strcmp(s, "objc_msgSend_stret") == 0 || strcmp(s, "objc_msgSend_fpret") == 0) {
        return reinterpret_cast<void*>(bir_objc_msgSend);
    }
    if (strcmp(s, "objc_msgSendSuper2_stret") == 0) {
        return reinterpret_cast<void*>(bir_objc_msgSendSuper2);
    }

    return nullptr;
}
