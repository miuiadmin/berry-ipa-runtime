// iOS 平台服务洁净室框架实现：
// UIDevice / NSLocale / NSTimeZone / CoreLocation (CLLocationManager) /
// UserNotifications (UNUserNotificationCenter) / AVFoundation (AVAudioSession)
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include <mutex>
#include <string>

namespace bir {
namespace {

constexpr const char* kDefaultVendorUuid = "5A4B3C2D-1E0F-4A5B-8C9D-0E1F2A3B4C5D";
constexpr int32_t kClAuthAuthorizedWhenInUse = 4;

struct BirLocationManagerObj {
    ObjcObject hdr;
    uint8_t auth_requested;
    uint8_t updating;
};

static_assert(sizeof(BirLocationManagerObj) >= sizeof(ObjcObject),
              "BirLocationManagerObj must start with ObjcObject header");

ObjcObject* g_current_device = nullptr;
ObjcObject* g_current_locale = nullptr;
ObjcObject* g_local_tz = nullptr;
ObjcObject* g_user_notif_center = nullptr;
ObjcObject* g_audio_session = nullptr;

std::mutex g_audio_mu;
std::string g_audio_category = "AVAudioSessionCategorySoloAmbient";

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

ObjcObject* alloc_singleton(ObjcClass* cls) {
    auto* obj = static_cast<ObjcObject*>(objc_alloc_object(cls));
    if (obj) obj->refcount = 1000000;
    return obj;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* str_cls = get_cls("NSString");
    if (!str_cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (o) o->text = s;
    return o;
}

bool is_nsstring_obj(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1) return true;
    return h->isa && (h->isa->name == "NSString" || h->isa->name == "NSConstantString");
}

void invoke_notif_auth_block(void* blk, int granted, void* err_obj) {
    if (!blk) return;
    struct RawNotifAuthBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, int, void*);
    };
    auto* raw_blk = static_cast<RawNotifAuthBlock*>(blk);
    if (raw_blk->invoke) {
        raw_blk->invoke(raw_blk, granted, err_obj);
    }
}

// ---- UIDevice ----
void* imp_UIDevice_currentDevice(void*, const char*) { return g_current_device; }
void* imp_UIDevice_name(void*, const char*) { return make_nsstring("iPhone"); }
void* imp_UIDevice_model(void*, const char*) { return make_nsstring("iPhone"); }
void* imp_UIDevice_systemName(void*, const char*) { return make_nsstring("iOS"); }
void* imp_UIDevice_systemVersion(void*, const char*) { return make_nsstring("18.0"); }
void* imp_UIDevice_identifierForVendor(void*, const char*) { return make_nsstring(kDefaultVendorUuid); }
int64_t imp_UIDevice_userInterfaceIdiom(void*, const char*) { return 0; /* UIUserInterfaceIdiomPhone */ }

// ---- NSLocale ----
void* imp_NSLocale_currentLocale(void*, const char*) { return g_current_locale; }
void* imp_NSLocale_localeIdentifier(void*, const char*) { return make_nsstring("zh_CN"); }

void* imp_NSLocale_preferredLanguages(void*, const char*) {
    ObjcClass* arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!arr) return nullptr;
    void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
    if (add_imp) {
        auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
        if (void* zh = make_nsstring("zh-Hans-CN")) add_fn(arr, "addObject:", zh);
        if (void* en = make_nsstring("en-US")) add_fn(arr, "addObject:", en);
    }
    return arr;
}

// ---- NSTimeZone ----
void* imp_NSTimeZone_localTimeZone(void*, const char*) { return g_local_tz; }

int64_t imp_NSTimeZone_secondsFromGMT(void*, const char*) {
    time_t now_sec = time(nullptr);
    struct tm local_tm{};
    if (localtime_r(&now_sec, &local_tm) == nullptr) return 0;
    return static_cast<int64_t>(local_tm.tm_gmtoff);
}

// ---- CoreLocation: CLLocationManager ----
int32_t imp_CL_authorizationStatus(void*, const char*) {
    return kClAuthAuthorizedWhenInUse;
}

void imp_CL_requestWhenInUseAuthorization(void* self, const char*) {
    if (!self) return;
    static_cast<BirLocationManagerObj*>(self)->auth_requested = 1;
}

void imp_CL_startUpdatingLocation(void* self, const char*) {
    if (!self) return;
    static_cast<BirLocationManagerObj*>(self)->updating = 1;
}

void imp_CL_stopUpdatingLocation(void* self, const char*) {
    if (!self) return;
    static_cast<BirLocationManagerObj*>(self)->updating = 0;
}

// ---- UserNotifications: UNUserNotificationCenter ----
void* imp_UN_currentNotificationCenter(void*, const char*) { return g_user_notif_center; }

void imp_UN_requestAuthorization(void*, const char*, uint64_t, void* completion_blk) {
    if (completion_blk) {
        invoke_notif_auth_block(completion_blk, 1, nullptr);
    }
}

// ---- AVFoundation: AVAudioSession ----
void* imp_AVAudioSession_sharedInstance(void*, const char*) { return g_audio_session; }

int imp_AVAudioSession_setCategory(void*, const char*, void* category, void** out_error) {
    if (is_nsstring_obj(category)) {
        std::lock_guard<std::mutex> lk(g_audio_mu);
        g_audio_category = nsstring_to_cstr(category);
    }
    if (out_error) *out_error = nullptr;
    return 1;
}

int imp_AVAudioSession_setCategoryWithOptions(void* self, const char* sel,
                                              void* category, uint64_t, void** out_error) {
    return imp_AVAudioSession_setCategory(self, sel, category, out_error);
}

int imp_AVAudioSession_setActive(void*, const char*, int, void** out_error) {
    if (out_error) *out_error = nullptr;
    return 1;
}

int imp_AVAudioSession_setActiveWithOptions(void* self, const char* sel,
                                            int active, uint64_t, void** out_error) {
    return imp_AVAudioSession_setActive(self, sel, active, out_error);
}

void* imp_AVAudioSession_category(void*, const char*) {
    std::string cat;
    {
        std::lock_guard<std::mutex> lk(g_audio_mu);
        cat = g_audio_category;
    }
    return make_nsstring(cat);
}

} // namespace

void register_platform_service_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // UIDevice
    auto* dev_cls = objc_register_builtin_class("UIDevice", nsObj);
    objc_add_class_method(dev_cls, "currentDevice", reinterpret_cast<void*>(imp_UIDevice_currentDevice));
    objc_add_instance_method(dev_cls, "name", reinterpret_cast<void*>(imp_UIDevice_name));
    objc_add_instance_method(dev_cls, "model", reinterpret_cast<void*>(imp_UIDevice_model));
    objc_add_instance_method(dev_cls, "localizedModel", reinterpret_cast<void*>(imp_UIDevice_model));
    objc_add_instance_method(dev_cls, "systemName", reinterpret_cast<void*>(imp_UIDevice_systemName));
    objc_add_instance_method(dev_cls, "systemVersion", reinterpret_cast<void*>(imp_UIDevice_systemVersion));
    objc_add_instance_method(dev_cls, "identifierForVendor",
                             reinterpret_cast<void*>(imp_UIDevice_identifierForVendor));
    objc_add_instance_method(dev_cls, "userInterfaceIdiom",
                             reinterpret_cast<void*>(imp_UIDevice_userInterfaceIdiom));
    if (!g_current_device) g_current_device = alloc_singleton(dev_cls);

    // NSLocale
    auto* loc_cls = objc_register_builtin_class("NSLocale", nsObj);
    objc_add_class_method(loc_cls, "currentLocale", reinterpret_cast<void*>(imp_NSLocale_currentLocale));
    objc_add_class_method(loc_cls, "autoupdatingCurrentLocale",
                          reinterpret_cast<void*>(imp_NSLocale_currentLocale));
    objc_add_class_method(loc_cls, "preferredLanguages",
                          reinterpret_cast<void*>(imp_NSLocale_preferredLanguages));
    objc_add_instance_method(loc_cls, "localeIdentifier",
                             reinterpret_cast<void*>(imp_NSLocale_localeIdentifier));
    if (!g_current_locale) g_current_locale = alloc_singleton(loc_cls);

    // NSTimeZone
    auto* tz_cls = objc_register_builtin_class("NSTimeZone", nsObj);
    objc_add_class_method(tz_cls, "localTimeZone", reinterpret_cast<void*>(imp_NSTimeZone_localTimeZone));
    objc_add_class_method(tz_cls, "systemTimeZone", reinterpret_cast<void*>(imp_NSTimeZone_localTimeZone));
    objc_add_instance_method(tz_cls, "secondsFromGMT",
                             reinterpret_cast<void*>(imp_NSTimeZone_secondsFromGMT));
    if (!g_local_tz) g_local_tz = alloc_singleton(tz_cls);

    // CLLocationManager
    auto* cl_cls = objc_register_builtin_class(
        "CLLocationManager", nsObj, sizeof(BirLocationManagerObj) - sizeof(ObjcObject));
    objc_add_class_method(cl_cls, "authorizationStatus",
                          reinterpret_cast<void*>(imp_CL_authorizationStatus));
    objc_add_instance_method(cl_cls, "authorizationStatus",
                             reinterpret_cast<void*>(imp_CL_authorizationStatus));
    objc_add_instance_method(cl_cls, "requestWhenInUseAuthorization",
                             reinterpret_cast<void*>(imp_CL_requestWhenInUseAuthorization));
    objc_add_instance_method(cl_cls, "startUpdatingLocation",
                             reinterpret_cast<void*>(imp_CL_startUpdatingLocation));
    objc_add_instance_method(cl_cls, "stopUpdatingLocation",
                             reinterpret_cast<void*>(imp_CL_stopUpdatingLocation));

    // UNUserNotificationCenter
    auto* un_cls = objc_register_builtin_class("UNUserNotificationCenter", nsObj);
    objc_add_class_method(un_cls, "currentNotificationCenter",
                          reinterpret_cast<void*>(imp_UN_currentNotificationCenter));
    objc_add_instance_method(un_cls, "requestAuthorizationWithOptions:completionHandler:",
                             reinterpret_cast<void*>(imp_UN_requestAuthorization));
    if (!g_user_notif_center) g_user_notif_center = alloc_singleton(un_cls);

    // AVAudioSession
    auto* av_cls = objc_register_builtin_class("AVAudioSession", nsObj);
    objc_add_class_method(av_cls, "sharedInstance",
                          reinterpret_cast<void*>(imp_AVAudioSession_sharedInstance));
    objc_add_instance_method(av_cls, "setCategory:error:",
                             reinterpret_cast<void*>(imp_AVAudioSession_setCategory));
    objc_add_instance_method(av_cls, "setCategory:withOptions:error:",
                             reinterpret_cast<void*>(imp_AVAudioSession_setCategoryWithOptions));
    objc_add_instance_method(av_cls, "setActive:error:",
                             reinterpret_cast<void*>(imp_AVAudioSession_setActive));
    objc_add_instance_method(av_cls, "setActive:withOptions:error:",
                             reinterpret_cast<void*>(imp_AVAudioSession_setActiveWithOptions));
    objc_add_instance_method(av_cls, "category",
                             reinterpret_cast<void*>(imp_AVAudioSession_category));
    if (!g_audio_session) g_audio_session = alloc_singleton(av_cls);
}

} // namespace bir
