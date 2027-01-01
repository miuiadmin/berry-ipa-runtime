// 商业高频 iOS 框架洁净室实现（Track A）：
// - LocalAuthentication: LAContext（面容/生物识别能力探测 + Apple Block 授权回调）
// - StoreKit: SKPaymentQueue / SKProduct / SKRequest / SKProductsRequest
// - AdSupport & AppTrackingTransparency: ASIdentifierManager / ATTrackingManager
// - SafariServices: SFSafariViewController（UIViewController 子类）
// - Photos: PHPhotoLibrary（相册授权状态 + Apple Block 授权回调）
// - MapKit: MKMapView（UIView 子类，用户定位开关 + 标注集合管理）
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace bir {
namespace {

constexpr int64_t  kLABiometryTypeFaceID = 2;
constexpr uint64_t kATTrackingStatusAuthorized = 3u;
constexpr int64_t  kPHAuthorizationStatusAuthorized = 3;
constexpr const char* kZeroAdvertisingUuid = "00000000-0000-0000-0000-000000000000";

// ---- ObjC 与 Apple Block 通用辅助 ----

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

ObjcObject* alloc_singleton(ObjcClass* cls) {
    if (!cls) return nullptr;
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

void* make_empty_nsarray() {
    ObjcClass* arr_cls = get_cls("NSArray");
    if (!arr_cls) arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    return reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
}

void* make_nsarray(const std::vector<void*>& items) {
    if (items.empty()) return make_empty_nsarray();
    ObjcClass* arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) arr_cls = get_cls("NSArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!arr) return nullptr;
    void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
    if (add_imp) {
        auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
        for (void* item : items) {
            if (item) add_fn(arr, "addObject:", item);
        }
    }
    return arr;
}

// 与 core/objc/blocks.cc 中 Apple BlockLayout 保持完全一致的前缀布局
void invoke_block_bool_error(void* blk, int success, void* err_obj) {
    if (!blk) return;
    struct RawBoolErrorBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, int, void*);
    };
    auto* raw_blk = static_cast<RawBoolErrorBlock*>(blk);
    if (raw_blk->invoke) {
        raw_blk->invoke(raw_blk, success, err_obj);
    }
}

void invoke_block_u64(void* blk, uint64_t value) {
    if (!blk) return;
    struct RawU64Block {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, uint64_t);
    };
    auto* raw_blk = static_cast<RawU64Block*>(blk);
    if (raw_blk->invoke) {
        raw_blk->invoke(raw_blk, value);
    }
}

void invoke_block_i64(void* blk, int64_t value) {
    if (!blk) return;
    struct RawI64Block {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, int64_t);
    };
    auto* raw_blk = static_cast<RawI64Block*>(blk);
    if (raw_blk->invoke) {
        raw_blk->invoke(raw_blk, value);
    }
}

// ---- 1. LocalAuthentication: LAContext ----

int imp_LAContext_canEvaluatePolicy(void*, const char*, int64_t, void** out_error) {
    if (out_error) *out_error = nullptr;
    return 1;
}

int64_t imp_LAContext_biometryType(void*, const char*) {
    return kLABiometryTypeFaceID;
}

void imp_LAContext_evaluatePolicy(void*, const char*, int64_t, void*, void* reply_blk) {
    invoke_block_bool_error(reply_blk, 1, nullptr);
}

void imp_LAContext_invalidate(void*, const char*) {}

// ---- 2. StoreKit: SKPaymentQueue / SKProduct / SKProductsRequest ----

struct SKProductState {
    std::string product_identifier;
    std::string localized_title;
    std::string localized_description;
};

struct SKProductsRequestState {
    void* product_identifiers = nullptr;
    void* delegate = nullptr;
    bool started = false;
    bool cancelled = false;
};

std::mutex g_storekit_mu;
ObjcObject* g_default_payment_queue = nullptr;
std::vector<void*> g_payment_observers;
std::atomic<uint64_t> g_restore_completed_count{0u};
std::unordered_map<const void*, SKProductState> g_sk_product_states;
std::unordered_map<const void*, SKProductsRequestState> g_sk_request_states;

void* imp_SKPaymentQueue_defaultQueue(void*, const char*) {
    return g_default_payment_queue;
}

int imp_SKPaymentQueue_canMakePayments(void*, const char*) {
    return 1;
}

void imp_SKPaymentQueue_addTransactionObserver(void*, const char*, void* observer) {
    if (!observer) return;
    std::lock_guard<std::mutex> lk(g_storekit_mu);
    if (std::find(g_payment_observers.begin(), g_payment_observers.end(), observer) ==
        g_payment_observers.end()) {
        g_payment_observers.push_back(observer);
    }
}

void imp_SKPaymentQueue_removeTransactionObserver(void*, const char*, void* observer) {
    if (!observer) return;
    std::lock_guard<std::mutex> lk(g_storekit_mu);
    g_payment_observers.erase(
        std::remove(g_payment_observers.begin(), g_payment_observers.end(), observer),
        g_payment_observers.end());
}

void imp_SKPaymentQueue_restoreCompletedTransactions(void*, const char*) {
    g_restore_completed_count.fetch_add(1u, std::memory_order_relaxed);
}

void* imp_SKPaymentQueue_transactions(void*, const char*) {
    return make_empty_nsarray();
}

void* imp_SKProduct_productIdentifier(void* self, const char*) {
    std::string val;
    if (self) {
        std::lock_guard<std::mutex> lk(g_storekit_mu);
        auto it = g_sk_product_states.find(self);
        if (it != g_sk_product_states.end()) val = it->second.product_identifier;
    }
    return make_nsstring(val);
}

void* imp_SKProduct_localizedTitle(void* self, const char*) {
    std::string val;
    if (self) {
        std::lock_guard<std::mutex> lk(g_storekit_mu);
        auto it = g_sk_product_states.find(self);
        if (it != g_sk_product_states.end()) val = it->second.localized_title;
    }
    return make_nsstring(val);
}

void* imp_SKProduct_localizedDescription(void* self, const char*) {
    std::string val;
    if (self) {
        std::lock_guard<std::mutex> lk(g_storekit_mu);
        auto it = g_sk_product_states.find(self);
        if (it != g_sk_product_states.end()) val = it->second.localized_description;
    }
    return make_nsstring(val);
}

void* imp_SKProductsRequest_initWithProductIdentifiers(void* self, const char*, void* identifiers) {
    if (!self) return nullptr;
    {
        std::lock_guard<std::mutex> lk(g_storekit_mu);
        g_sk_request_states[self].product_identifiers = identifiers;
    }
    return self;
}

void imp_SKProductsRequest_setDelegate(void* self, const char*, void* delegate) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_storekit_mu);
    g_sk_request_states[self].delegate = delegate;
}

void* imp_SKProductsRequest_delegate(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_storekit_mu);
    auto it = g_sk_request_states.find(self);
    return (it != g_sk_request_states.end()) ? it->second.delegate : nullptr;
}

void imp_SKProductsRequest_start(void* self, const char*) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_storekit_mu);
    g_sk_request_states[self].started = true;
}

void imp_SKProductsRequest_cancel(void* self, const char*) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_storekit_mu);
    g_sk_request_states[self].cancelled = true;
}

// ---- 3. AdSupport & AppTrackingTransparency ----

std::mutex g_adsupport_mu;
ObjcObject* g_as_identifier_manager = nullptr;
void* g_advertising_uuid = nullptr;

void* create_zero_nsuuid() {
    ObjcClass* uuid_cls = get_cls("NSUUID");
    if (!uuid_cls) return nullptr;

    void* alloc_imp = bir_objc_lookup_imp(uuid_cls, "alloc");
    if (alloc_imp) {
        void* raw = reinterpret_cast<void* (*)(void*, const char*)>(alloc_imp)(uuid_cls, "alloc");
        if (raw) {
            void* init_str_imp = bir_objc_lookup_imp(raw, "initWithUUIDString:");
            if (init_str_imp) {
                void* zero_str = make_nsstring(kZeroAdvertisingUuid);
                void* inited = reinterpret_cast<void* (*)(void*, const char*, void*)>(init_str_imp)(
                    raw, "initWithUUIDString:", zero_str);
                if (inited) {
                    static_cast<ObjcObject*>(inited)->refcount = 1000000;
                    return inited;
                }
            }
            static_cast<ObjcObject*>(raw)->refcount = 1000000;
            return raw;
        }
    }

    void* uuid_imp = bir_objc_lookup_imp(uuid_cls, "UUID");
    if (uuid_imp) {
        void* u = reinterpret_cast<void* (*)(void*, const char*)>(uuid_imp)(uuid_cls, "UUID");
        if (u) static_cast<ObjcObject*>(u)->refcount = 1000000;
        return u;
    }

    return alloc_singleton(uuid_cls);
}

void* imp_ASIdentifierManager_sharedManager(void*, const char*) {
    return g_as_identifier_manager;
}

void* imp_ASIdentifierManager_advertisingIdentifier(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_adsupport_mu);
    if (!g_advertising_uuid) {
        g_advertising_uuid = create_zero_nsuuid();
    }
    return g_advertising_uuid;
}

int imp_ASIdentifierManager_isAdvertisingTrackingEnabled(void*, const char*) {
    return 0;
}

uint64_t imp_ATTrackingManager_trackingAuthorizationStatus(void*, const char*) {
    return kATTrackingStatusAuthorized;
}

void imp_ATTrackingManager_requestTrackingAuthorization(void*, const char*, void* completion_blk) {
    invoke_block_u64(completion_blk, kATTrackingStatusAuthorized);
}

// ---- 4. SafariServices: SFSafariViewController (UIViewController 子类) ----

// 与 uikit.cc ViewControllerObj 保持完全一致的前缀布局，兼容 UIViewController 继承方法
struct SafariVCBase {
    ObjcObject hdr;
    BirViewObj* view;
    bool loaded;
};

struct BirSafariVCObj {
    SafariVCBase base;
    void* url;
    void* delegate;
};

static_assert(sizeof(BirSafariVCObj) >= sizeof(ObjcObject),
              "BirSafariVCObj must start with ObjcObject header");
static_assert(std::is_trivially_destructible_v<BirSafariVCObj>,
              "BirSafariVCObj must be trivially destructible for objc_release");

ObjcClass* g_safari_vc_cls = nullptr;

void* imp_SFSafariVC_alloc(void* cls, const char*) {
    auto* vc = static_cast<BirSafariVCObj*>(calloc(1, sizeof(BirSafariVCObj)));
    if (!vc) return nullptr;
    vc->base.hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_safari_vc_cls;
    vc->base.hdr.refcount = 1;
    vc->base.hdr.kind = 0;
    return vc;
}

void* imp_SFSafariVC_new(void* cls, const char*) {
    return imp_SFSafariVC_alloc(cls, "alloc");
}

void* imp_SFSafariVC_initWithURL(void* self, const char*, void* url) {
    if (!self) return nullptr;
    static_cast<BirSafariVCObj*>(self)->url = url;
    return self;
}

void* imp_SFSafariVC_initWithURLConfig(void* self, const char* sel, void* url, void*) {
    return imp_SFSafariVC_initWithURL(self, sel, url);
}

void* imp_SFSafariVC_URL(void* self, const char*) {
    return self ? static_cast<BirSafariVCObj*>(self)->url : nullptr;
}

void imp_SFSafariVC_setDelegate(void* self, const char*, void* delegate) {
    if (self) static_cast<BirSafariVCObj*>(self)->delegate = delegate;
}

void* imp_SFSafariVC_delegate(void* self, const char*) {
    return self ? static_cast<BirSafariVCObj*>(self)->delegate : nullptr;
}

// ---- 5. Photos: PHPhotoLibrary ----

ObjcObject* g_shared_photo_library = nullptr;

void* imp_PHPhotoLibrary_sharedPhotoLibrary(void*, const char*) {
    return g_shared_photo_library;
}

int64_t imp_PHPhotoLibrary_authorizationStatus(void*, const char*) {
    return kPHAuthorizationStatusAuthorized;
}

int64_t imp_PHPhotoLibrary_authorizationStatusForAccessLevel(void*, const char*, int64_t) {
    return kPHAuthorizationStatusAuthorized;
}

void imp_PHPhotoLibrary_requestAuthorization(void*, const char*, void* handler_blk) {
    invoke_block_i64(handler_blk, kPHAuthorizationStatusAuthorized);
}

void imp_PHPhotoLibrary_requestAuthorizationForAccessLevel(void*, const char*, int64_t,
                                                           void* handler_blk) {
    invoke_block_i64(handler_blk, kPHAuthorizationStatusAuthorized);
}

// ---- 6. MapKit: MKMapView (UIView 子类) ----

struct MapViewState {
    bool shows_user_location = false;
    std::vector<void*> annotations;
};

std::mutex g_mapkit_mu;
std::unordered_map<const BirViewObj*, MapViewState> g_map_states;
ObjcClass* g_mkmapview_cls = nullptr;

void* imp_MKMapView_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_mkmapview_cls;
    v->hdr.refcount = 1;
    v->hdr.kind = 3;
    return v;
}

void* imp_MKMapView_new(void* cls, const char*) {
    return imp_MKMapView_alloc(cls, "alloc");
}

void imp_MKMapView_setShowsUserLocation(void* self, const char*, int shows) {
    if (!self) return;
    auto* v = static_cast<const BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_mapkit_mu);
    g_map_states[v].shows_user_location = (shows != 0);
}

int imp_MKMapView_showsUserLocation(void* self, const char*) {
    if (!self) return 0;
    auto* v = static_cast<const BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_mapkit_mu);
    auto it = g_map_states.find(v);
    return (it != g_map_states.end() && it->second.shows_user_location) ? 1 : 0;
}

void imp_MKMapView_addAnnotation(void* self, const char*, void* annotation) {
    if (!self || !annotation) return;
    auto* v = static_cast<const BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_mapkit_mu);
    g_map_states[v].annotations.push_back(annotation);
}

void imp_MKMapView_removeAnnotation(void* self, const char*, void* annotation) {
    if (!self || !annotation) return;
    auto* v = static_cast<const BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_mapkit_mu);
    auto it = g_map_states.find(v);
    if (it == g_map_states.end()) return;
    auto& anns = it->second.annotations;
    anns.erase(std::remove(anns.begin(), anns.end(), annotation), anns.end());
}

void* imp_MKMapView_annotations(void* self, const char*) {
    std::vector<void*> snapshot;
    if (self) {
        auto* v = static_cast<const BirViewObj*>(self);
        std::lock_guard<std::mutex> lk(g_mapkit_mu);
        auto it = g_map_states.find(v);
        if (it != g_map_states.end()) snapshot = it->second.annotations;
    }
    return make_nsarray(snapshot);
}

} // namespace

void register_commercial_kit_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* resp  = objc_register_builtin_class("UIResponder", nsObj);
    auto* view  = objc_register_builtin_class("UIView", resp);
    auto* vc    = objc_register_builtin_class("UIViewController", resp);

    // 1. LocalAuthentication: LAContext
    auto* la_cls = objc_register_builtin_class("LAContext", nsObj);
    objc_add_instance_method(la_cls, "canEvaluatePolicy:error:",
                             reinterpret_cast<void*>(imp_LAContext_canEvaluatePolicy));
    objc_add_instance_method(la_cls, "biometryType",
                             reinterpret_cast<void*>(imp_LAContext_biometryType));
    objc_add_instance_method(la_cls, "evaluatePolicy:localizedReason:reply:",
                             reinterpret_cast<void*>(imp_LAContext_evaluatePolicy));
    objc_add_instance_method(la_cls, "invalidate",
                             reinterpret_cast<void*>(imp_LAContext_invalidate));

    // 2. StoreKit: SKPaymentQueue / SKProduct / SKRequest / SKProductsRequest
    auto* pq_cls = objc_register_builtin_class("SKPaymentQueue", nsObj);
    objc_add_class_method(pq_cls, "defaultQueue",
                          reinterpret_cast<void*>(imp_SKPaymentQueue_defaultQueue));
    objc_add_class_method(pq_cls, "canMakePayments",
                          reinterpret_cast<void*>(imp_SKPaymentQueue_canMakePayments));
    objc_add_instance_method(pq_cls, "addTransactionObserver:",
                             reinterpret_cast<void*>(imp_SKPaymentQueue_addTransactionObserver));
    objc_add_instance_method(pq_cls, "removeTransactionObserver:",
                             reinterpret_cast<void*>(imp_SKPaymentQueue_removeTransactionObserver));
    objc_add_instance_method(pq_cls, "restoreCompletedTransactions",
                             reinterpret_cast<void*>(imp_SKPaymentQueue_restoreCompletedTransactions));
    objc_add_instance_method(pq_cls, "transactions",
                             reinterpret_cast<void*>(imp_SKPaymentQueue_transactions));
    if (!g_default_payment_queue) g_default_payment_queue = alloc_singleton(pq_cls);

    auto* prod_cls = objc_register_builtin_class("SKProduct", nsObj);
    objc_add_instance_method(prod_cls, "productIdentifier",
                             reinterpret_cast<void*>(imp_SKProduct_productIdentifier));
    objc_add_instance_method(prod_cls, "localizedTitle",
                             reinterpret_cast<void*>(imp_SKProduct_localizedTitle));
    objc_add_instance_method(prod_cls, "localizedDescription",
                             reinterpret_cast<void*>(imp_SKProduct_localizedDescription));

    auto* sk_req_cls = objc_register_builtin_class("SKRequest", nsObj);
    objc_add_instance_method(sk_req_cls, "setDelegate:",
                             reinterpret_cast<void*>(imp_SKProductsRequest_setDelegate));
    objc_add_instance_method(sk_req_cls, "delegate",
                             reinterpret_cast<void*>(imp_SKProductsRequest_delegate));
    objc_add_instance_method(sk_req_cls, "start",
                             reinterpret_cast<void*>(imp_SKProductsRequest_start));
    objc_add_instance_method(sk_req_cls, "cancel",
                             reinterpret_cast<void*>(imp_SKProductsRequest_cancel));

    auto* prod_req_cls = objc_register_builtin_class("SKProductsRequest", sk_req_cls);
    objc_add_instance_method(prod_req_cls, "initWithProductIdentifiers:",
                             reinterpret_cast<void*>(imp_SKProductsRequest_initWithProductIdentifiers));
    objc_add_instance_method(prod_req_cls, "setDelegate:",
                             reinterpret_cast<void*>(imp_SKProductsRequest_setDelegate));
    objc_add_instance_method(prod_req_cls, "delegate",
                             reinterpret_cast<void*>(imp_SKProductsRequest_delegate));
    objc_add_instance_method(prod_req_cls, "start",
                             reinterpret_cast<void*>(imp_SKProductsRequest_start));
    objc_add_instance_method(prod_req_cls, "cancel",
                             reinterpret_cast<void*>(imp_SKProductsRequest_cancel));

    // 3. AdSupport & AppTrackingTransparency: ASIdentifierManager / ATTrackingManager
    auto* as_cls = objc_register_builtin_class("ASIdentifierManager", nsObj);
    objc_add_class_method(as_cls, "sharedManager",
                          reinterpret_cast<void*>(imp_ASIdentifierManager_sharedManager));
    objc_add_instance_method(as_cls, "advertisingIdentifier",
                             reinterpret_cast<void*>(imp_ASIdentifierManager_advertisingIdentifier));
    objc_add_instance_method(
        as_cls, "isAdvertisingTrackingEnabled",
        reinterpret_cast<void*>(imp_ASIdentifierManager_isAdvertisingTrackingEnabled));
    if (!g_as_identifier_manager) g_as_identifier_manager = alloc_singleton(as_cls);

    auto* att_cls = objc_register_builtin_class("ATTrackingManager", nsObj);
    objc_add_class_method(att_cls, "trackingAuthorizationStatus",
                          reinterpret_cast<void*>(imp_ATTrackingManager_trackingAuthorizationStatus));
    objc_add_class_method(att_cls, "requestTrackingAuthorizationWithCompletionHandler:",
                          reinterpret_cast<void*>(imp_ATTrackingManager_requestTrackingAuthorization));

    // 4. SafariServices: SFSafariViewController (UIViewController 子类)
    g_safari_vc_cls = objc_register_builtin_class(
        "SFSafariViewController", vc, sizeof(BirSafariVCObj) - sizeof(ObjcObject));
    objc_add_class_method(g_safari_vc_cls, "alloc",
                          reinterpret_cast<void*>(imp_SFSafariVC_alloc));
    objc_add_class_method(g_safari_vc_cls, "new",
                          reinterpret_cast<void*>(imp_SFSafariVC_new));
    objc_add_instance_method(g_safari_vc_cls, "initWithURL:",
                             reinterpret_cast<void*>(imp_SFSafariVC_initWithURL));
    objc_add_instance_method(g_safari_vc_cls, "initWithURL:configuration:",
                             reinterpret_cast<void*>(imp_SFSafariVC_initWithURLConfig));
    objc_add_instance_method(g_safari_vc_cls, "URL",
                             reinterpret_cast<void*>(imp_SFSafariVC_URL));
    objc_add_instance_method(g_safari_vc_cls, "setDelegate:",
                             reinterpret_cast<void*>(imp_SFSafariVC_setDelegate));
    objc_add_instance_method(g_safari_vc_cls, "delegate",
                             reinterpret_cast<void*>(imp_SFSafariVC_delegate));

    // 5. Photos: PHPhotoLibrary
    auto* ph_cls = objc_register_builtin_class("PHPhotoLibrary", nsObj);
    objc_add_class_method(ph_cls, "sharedPhotoLibrary",
                          reinterpret_cast<void*>(imp_PHPhotoLibrary_sharedPhotoLibrary));
    objc_add_class_method(ph_cls, "authorizationStatus",
                          reinterpret_cast<void*>(imp_PHPhotoLibrary_authorizationStatus));
    objc_add_class_method(
        ph_cls, "authorizationStatusForAccessLevel:",
        reinterpret_cast<void*>(imp_PHPhotoLibrary_authorizationStatusForAccessLevel));
    objc_add_class_method(ph_cls, "requestAuthorization:",
                          reinterpret_cast<void*>(imp_PHPhotoLibrary_requestAuthorization));
    objc_add_class_method(
        ph_cls, "requestAuthorizationForAccessLevel:handler:",
        reinterpret_cast<void*>(imp_PHPhotoLibrary_requestAuthorizationForAccessLevel));
    if (!g_shared_photo_library) g_shared_photo_library = alloc_singleton(ph_cls);

    // 6. MapKit: MKMapView (UIView 子类)
    g_mkmapview_cls = objc_register_builtin_class("MKMapView", view);
    objc_add_class_method(g_mkmapview_cls, "alloc",
                          reinterpret_cast<void*>(imp_MKMapView_alloc));
    objc_add_class_method(g_mkmapview_cls, "new",
                          reinterpret_cast<void*>(imp_MKMapView_new));
    objc_add_instance_method(g_mkmapview_cls, "setShowsUserLocation:",
                             reinterpret_cast<void*>(imp_MKMapView_setShowsUserLocation));
    objc_add_instance_method(g_mkmapview_cls, "showsUserLocation",
                             reinterpret_cast<void*>(imp_MKMapView_showsUserLocation));
    objc_add_instance_method(g_mkmapview_cls, "addAnnotation:",
                             reinterpret_cast<void*>(imp_MKMapView_addAnnotation));
    objc_add_instance_method(g_mkmapview_cls, "removeAnnotation:",
                             reinterpret_cast<void*>(imp_MKMapView_removeAnnotation));
    objc_add_instance_method(g_mkmapview_cls, "annotations",
                             reinterpret_cast<void*>(imp_MKMapView_annotations));
}

} // namespace bir
