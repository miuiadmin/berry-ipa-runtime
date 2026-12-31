// iOS CoreMotion / UIKit Haptics / AudioServices / GameController 洁净室框架实现：
// - CoreMotion: CMLogItem / CMAccelerometerData / CMGyroData / CMMotionManager
//   及线程安全实时传感器更新入口 motion_update_accel / motion_update_gyro（对接 Android SensorManager）
// - UIKit Haptics: UIFeedbackGenerator / UIImpactFeedbackGenerator /
//   UINotificationFeedbackGenerator / UISelectionFeedbackGenerator
// - AudioToolbox AudioServices: AudioServicesPlaySystemSound / AudioServicesPlayAlertSound
// - GameController: GCController / GCExtendedGamepad
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <atomic>
#include <mutex>
#include <string>

namespace bir {
namespace {

struct CMAcceleration {
    double x;
    double y;
    double z;
};

struct CMRotationRate {
    double x;
    double y;
    double z;
};

struct MotionSensorState {
    double ax = 0.0;
    double ay = 0.0;
    double az = 0.0;
    double gx = 0.0;
    double gy = 0.0;
    double gz = 0.0;
};

struct BirMotionManagerObj {
    ObjcObject hdr;
    uint8_t accel_active;
    uint8_t gyro_active;
    uint8_t device_motion_active;
    double accel_update_interval;
    double gyro_update_interval;
    double device_motion_update_interval;
};

struct BirFeedbackGeneratorObj {
    ObjcObject hdr;
    int64_t style;
    uint8_t prepared;
    uint32_t trigger_count;
};

struct BirExtendedGamepadObj {
    ObjcObject hdr;
    float left_thumbstick_x;
    float left_thumbstick_y;
    int32_t button_a_pressed;
};

struct BirGCControllerObj {
    ObjcObject hdr;
    ObjcObject* extended_gamepad;
};

static_assert(sizeof(BirMotionManagerObj) >= sizeof(ObjcObject),
              "BirMotionManagerObj must start with ObjcObject header");
static_assert(sizeof(BirFeedbackGeneratorObj) >= sizeof(ObjcObject),
              "BirFeedbackGeneratorObj must start with ObjcObject header");
static_assert(sizeof(BirExtendedGamepadObj) >= sizeof(ObjcObject),
              "BirExtendedGamepadObj must start with ObjcObject header");
static_assert(sizeof(BirGCControllerObj) >= sizeof(ObjcObject),
              "BirGCControllerObj must start with ObjcObject header");

std::mutex g_motion_mu;
MotionSensorState g_motion_state{};

std::atomic<uint64_t> g_haptics_trigger_count{0u};
std::atomic<uint32_t> g_last_system_sound_id{0u};

ObjcClass* g_accel_data_cls = nullptr;
ObjcClass* g_gyro_data_cls = nullptr;
ObjcClass* g_extended_gamepad_cls = nullptr;
ObjcClass* g_gc_controller_cls = nullptr;

ObjcObject* g_accel_data = nullptr;
ObjcObject* g_gyro_data = nullptr;
ObjcObject* g_default_gamepad = nullptr;
ObjcObject* g_current_controller = nullptr;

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

void invoke_void_block(void* blk) {
    if (!blk) return;
    struct RawVoidBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*);
    };
    auto* raw_blk = static_cast<RawVoidBlock*>(blk);
    if (raw_blk->invoke) {
        raw_blk->invoke(raw_blk);
    }
}

// ---- CoreMotion: CMAccelerometerData ----
double imp_CMAccelerometerData_accelerationX(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return g_motion_state.ax;
}

double imp_CMAccelerometerData_accelerationY(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return g_motion_state.ay;
}

double imp_CMAccelerometerData_accelerationZ(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return g_motion_state.az;
}

CMAcceleration imp_CMAccelerometerData_acceleration(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return CMAcceleration{g_motion_state.ax, g_motion_state.ay, g_motion_state.az};
}

// ---- CoreMotion: CMGyroData ----
double imp_CMGyroData_rotationRateX(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return g_motion_state.gx;
}

double imp_CMGyroData_rotationRateY(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return g_motion_state.gy;
}

double imp_CMGyroData_rotationRateZ(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return g_motion_state.gz;
}

CMRotationRate imp_CMGyroData_rotationRate(void*, const char*) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    return CMRotationRate{g_motion_state.gx, g_motion_state.gy, g_motion_state.gz};
}

// ---- CoreMotion: CMMotionManager ----
int imp_CMMotionManager_isAccelerometerAvailable(void*, const char*) { return 1; }
int imp_CMMotionManager_isGyroAvailable(void*, const char*) { return 1; }
int imp_CMMotionManager_isDeviceMotionAvailable(void*, const char*) { return 1; }

int imp_CMMotionManager_isAccelerometerActive(void* self, const char*) {
    return (self && static_cast<BirMotionManagerObj*>(self)->accel_active != 0u) ? 1 : 0;
}

int imp_CMMotionManager_isGyroActive(void* self, const char*) {
    return (self && static_cast<BirMotionManagerObj*>(self)->gyro_active != 0u) ? 1 : 0;
}

int imp_CMMotionManager_isDeviceMotionActive(void* self, const char*) {
    return (self && static_cast<BirMotionManagerObj*>(self)->device_motion_active != 0u) ? 1 : 0;
}

void imp_CMMotionManager_startAccelerometerUpdates(void* self, const char*) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->accel_active = 1u;
}

void imp_CMMotionManager_stopAccelerometerUpdates(void* self, const char*) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->accel_active = 0u;
}

void imp_CMMotionManager_startGyroUpdates(void* self, const char*) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->gyro_active = 1u;
}

void imp_CMMotionManager_stopGyroUpdates(void* self, const char*) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->gyro_active = 0u;
}

void imp_CMMotionManager_startDeviceMotionUpdates(void* self, const char*) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->device_motion_active = 1u;
}

void imp_CMMotionManager_stopDeviceMotionUpdates(void* self, const char*) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->device_motion_active = 0u;
}

void imp_CMMotionManager_setAccelInterval(void* self, const char*, double interval) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->accel_update_interval = interval;
}

double imp_CMMotionManager_accelInterval(void* self, const char*) {
    return self ? static_cast<BirMotionManagerObj*>(self)->accel_update_interval : 0.0;
}

void imp_CMMotionManager_setGyroInterval(void* self, const char*, double interval) {
    if (!self) return;
    static_cast<BirMotionManagerObj*>(self)->gyro_update_interval = interval;
}

double imp_CMMotionManager_gyroInterval(void* self, const char*) {
    return self ? static_cast<BirMotionManagerObj*>(self)->gyro_update_interval : 0.0;
}

void* imp_CMMotionManager_accelerometerData(void*, const char*) {
    if (!g_accel_data && g_accel_data_cls) {
        g_accel_data = alloc_singleton(g_accel_data_cls);
    }
    return g_accel_data;
}

void* imp_CMMotionManager_gyroData(void*, const char*) {
    if (!g_gyro_data && g_gyro_data_cls) {
        g_gyro_data = alloc_singleton(g_gyro_data_cls);
    }
    return g_gyro_data;
}

// ---- UIKit Haptics ----
void imp_UIFeedbackGenerator_prepare(void* self, const char*) {
    if (!self) return;
    static_cast<BirFeedbackGeneratorObj*>(self)->prepared = 1u;
}

void* imp_UIImpactFeedbackGenerator_initWithStyle(void* self, const char*, int64_t style) {
    if (!self) return nullptr;
    auto* gen = static_cast<BirFeedbackGeneratorObj*>(self);
    gen->style = style;
    return self;
}

void imp_UIImpactFeedbackGenerator_impactOccurred(void* self, const char*) {
    if (self) {
        static_cast<BirFeedbackGeneratorObj*>(self)->trigger_count++;
    }
    g_haptics_trigger_count.fetch_add(1u, std::memory_order_relaxed);
}

void imp_UIImpactFeedbackGenerator_impactOccurredWithIntensity(void* self, const char*, double) {
    if (self) {
        static_cast<BirFeedbackGeneratorObj*>(self)->trigger_count++;
    }
    g_haptics_trigger_count.fetch_add(1u, std::memory_order_relaxed);
}

void imp_UINotificationFeedbackGenerator_notificationOccurred(void* self, const char*, int64_t) {
    if (self) {
        static_cast<BirFeedbackGeneratorObj*>(self)->trigger_count++;
    }
    g_haptics_trigger_count.fetch_add(1u, std::memory_order_relaxed);
}

void imp_UISelectionFeedbackGenerator_selectionChanged(void* self, const char*) {
    if (self) {
        static_cast<BirFeedbackGeneratorObj*>(self)->trigger_count++;
    }
    g_haptics_trigger_count.fetch_add(1u, std::memory_order_relaxed);
}

// ---- AudioToolbox AudioServices ----
void bir_AudioServicesPlaySystemSound(uint32_t sound_id) {
    g_last_system_sound_id.store(sound_id, std::memory_order_relaxed);
    g_haptics_trigger_count.fetch_add(1u, std::memory_order_relaxed);
}

void bir_AudioServicesPlayAlertSound(uint32_t sound_id) {
    g_last_system_sound_id.store(sound_id, std::memory_order_relaxed);
    g_haptics_trigger_count.fetch_add(1u, std::memory_order_relaxed);
}

void bir_AudioServicesPlaySystemSoundWithCompletion(uint32_t sound_id, void* completion_blk) {
    bir_AudioServicesPlaySystemSound(sound_id);
    invoke_void_block(completion_blk);
}

void bir_AudioServicesPlayAlertSoundWithCompletion(uint32_t sound_id, void* completion_blk) {
    bir_AudioServicesPlayAlertSound(sound_id);
    invoke_void_block(completion_blk);
}

// ---- GameController: GCExtendedGamepad & GCController ----
float imp_GCExtendedGamepad_leftThumbstickX(void* self, const char*) {
    return self ? static_cast<BirExtendedGamepadObj*>(self)->left_thumbstick_x : 0.0f;
}

float imp_GCExtendedGamepad_leftThumbstickY(void* self, const char*) {
    return self ? static_cast<BirExtendedGamepadObj*>(self)->left_thumbstick_y : 0.0f;
}

int imp_GCExtendedGamepad_buttonAPressed(void* self, const char*) {
    return (self && static_cast<BirExtendedGamepadObj*>(self)->button_a_pressed != 0) ? 1 : 0;
}

void* imp_GCController_current(void*, const char*) {
    return g_current_controller;
}

void* imp_GCController_controllers(void*, const char*) {
    ObjcClass* arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) arr_cls = get_cls("NSArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!arr) return nullptr;
    if (g_current_controller) {
        void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
        if (add_imp) {
            reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp)(
                arr, "addObject:", g_current_controller);
        }
    }
    return arr;
}

void* imp_GCController_vendorName(void*, const char*) {
    return make_nsstring("Berry Virtual Gamepad");
}

void* imp_GCController_extendedGamepad(void* self, const char*) {
    if (self) {
        auto* ctrl = static_cast<BirGCControllerObj*>(self);
        if (ctrl->extended_gamepad) return ctrl->extended_gamepad;
    }
    return g_default_gamepad;
}

} // namespace

void motion_update_accel(double ax, double ay, double az) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    g_motion_state.ax = ax;
    g_motion_state.ay = ay;
    g_motion_state.az = az;
}

void motion_update_gyro(double gx, double gy, double gz) {
    std::lock_guard<std::mutex> lk(g_motion_mu);
    g_motion_state.gx = gx;
    g_motion_state.gy = gy;
    g_motion_state.gz = gz;
}

void register_sensors_and_game_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // CoreMotion: CMLogItem / CMAccelerometerData / CMGyroData / CMMotionManager
    auto* log_item_cls = objc_register_builtin_class("CMLogItem", nsObj);

    g_accel_data_cls = objc_register_builtin_class("CMAccelerometerData", log_item_cls);
    objc_add_instance_method(g_accel_data_cls, "accelerationX",
                             reinterpret_cast<void*>(imp_CMAccelerometerData_accelerationX));
    objc_add_instance_method(g_accel_data_cls, "accelerationY",
                             reinterpret_cast<void*>(imp_CMAccelerometerData_accelerationY));
    objc_add_instance_method(g_accel_data_cls, "accelerationZ",
                             reinterpret_cast<void*>(imp_CMAccelerometerData_accelerationZ));
    objc_add_instance_method(g_accel_data_cls, "acceleration",
                             reinterpret_cast<void*>(imp_CMAccelerometerData_acceleration));
    if (!g_accel_data) g_accel_data = alloc_singleton(g_accel_data_cls);

    g_gyro_data_cls = objc_register_builtin_class("CMGyroData", log_item_cls);
    objc_add_instance_method(g_gyro_data_cls, "rotationRateX",
                             reinterpret_cast<void*>(imp_CMGyroData_rotationRateX));
    objc_add_instance_method(g_gyro_data_cls, "rotationRateY",
                             reinterpret_cast<void*>(imp_CMGyroData_rotationRateY));
    objc_add_instance_method(g_gyro_data_cls, "rotationRateZ",
                             reinterpret_cast<void*>(imp_CMGyroData_rotationRateZ));
    objc_add_instance_method(g_gyro_data_cls, "rotationRate",
                             reinterpret_cast<void*>(imp_CMGyroData_rotationRate));
    if (!g_gyro_data) g_gyro_data = alloc_singleton(g_gyro_data_cls);

    auto* mm_cls = objc_register_builtin_class(
        "CMMotionManager", nsObj, sizeof(BirMotionManagerObj) - sizeof(ObjcObject));
    objc_add_instance_method(mm_cls, "isAccelerometerAvailable",
                             reinterpret_cast<void*>(imp_CMMotionManager_isAccelerometerAvailable));
    objc_add_instance_method(mm_cls, "isGyroAvailable",
                             reinterpret_cast<void*>(imp_CMMotionManager_isGyroAvailable));
    objc_add_instance_method(mm_cls, "isDeviceMotionAvailable",
                             reinterpret_cast<void*>(imp_CMMotionManager_isDeviceMotionAvailable));
    objc_add_instance_method(mm_cls, "isAccelerometerActive",
                             reinterpret_cast<void*>(imp_CMMotionManager_isAccelerometerActive));
    objc_add_instance_method(mm_cls, "isGyroActive",
                             reinterpret_cast<void*>(imp_CMMotionManager_isGyroActive));
    objc_add_instance_method(mm_cls, "isDeviceMotionActive",
                             reinterpret_cast<void*>(imp_CMMotionManager_isDeviceMotionActive));
    objc_add_instance_method(mm_cls, "startAccelerometerUpdates",
                             reinterpret_cast<void*>(imp_CMMotionManager_startAccelerometerUpdates));
    objc_add_instance_method(mm_cls, "stopAccelerometerUpdates",
                             reinterpret_cast<void*>(imp_CMMotionManager_stopAccelerometerUpdates));
    objc_add_instance_method(mm_cls, "startGyroUpdates",
                             reinterpret_cast<void*>(imp_CMMotionManager_startGyroUpdates));
    objc_add_instance_method(mm_cls, "stopGyroUpdates",
                             reinterpret_cast<void*>(imp_CMMotionManager_stopGyroUpdates));
    objc_add_instance_method(mm_cls, "startDeviceMotionUpdates",
                             reinterpret_cast<void*>(imp_CMMotionManager_startDeviceMotionUpdates));
    objc_add_instance_method(mm_cls, "stopDeviceMotionUpdates",
                             reinterpret_cast<void*>(imp_CMMotionManager_stopDeviceMotionUpdates));
    objc_add_instance_method(mm_cls, "setAccelerometerUpdateInterval:",
                             reinterpret_cast<void*>(imp_CMMotionManager_setAccelInterval));
    objc_add_instance_method(mm_cls, "accelerometerUpdateInterval",
                             reinterpret_cast<void*>(imp_CMMotionManager_accelInterval));
    objc_add_instance_method(mm_cls, "setGyroUpdateInterval:",
                             reinterpret_cast<void*>(imp_CMMotionManager_setGyroInterval));
    objc_add_instance_method(mm_cls, "gyroUpdateInterval",
                             reinterpret_cast<void*>(imp_CMMotionManager_gyroInterval));
    objc_add_instance_method(mm_cls, "accelerometerData",
                             reinterpret_cast<void*>(imp_CMMotionManager_accelerometerData));
    objc_add_instance_method(mm_cls, "gyroData",
                             reinterpret_cast<void*>(imp_CMMotionManager_gyroData));

    // UIKit Haptics: UIFeedbackGenerator & 子类
    constexpr size_t kFeedbackExtra = sizeof(BirFeedbackGeneratorObj) - sizeof(ObjcObject);

    auto* feedback_cls = objc_register_builtin_class("UIFeedbackGenerator", nsObj, kFeedbackExtra);
    objc_add_instance_method(feedback_cls, "prepare",
                             reinterpret_cast<void*>(imp_UIFeedbackGenerator_prepare));

    auto* impact_cls = objc_register_builtin_class(
        "UIImpactFeedbackGenerator", feedback_cls, kFeedbackExtra);
    objc_add_instance_method(impact_cls, "initWithStyle:",
                             reinterpret_cast<void*>(imp_UIImpactFeedbackGenerator_initWithStyle));
    objc_add_instance_method(impact_cls, "impactOccurred",
                             reinterpret_cast<void*>(imp_UIImpactFeedbackGenerator_impactOccurred));
    objc_add_instance_method(
        impact_cls, "impactOccurredWithIntensity:",
        reinterpret_cast<void*>(imp_UIImpactFeedbackGenerator_impactOccurredWithIntensity));

    auto* notif_cls = objc_register_builtin_class(
        "UINotificationFeedbackGenerator", feedback_cls, kFeedbackExtra);
    objc_add_instance_method(
        notif_cls, "notificationOccurred:",
        reinterpret_cast<void*>(imp_UINotificationFeedbackGenerator_notificationOccurred));

    auto* selection_cls = objc_register_builtin_class(
        "UISelectionFeedbackGenerator", feedback_cls, kFeedbackExtra);
    objc_add_instance_method(
        selection_cls, "selectionChanged",
        reinterpret_cast<void*>(imp_UISelectionFeedbackGenerator_selectionChanged));

    // GameController: GCExtendedGamepad & GCController
    g_extended_gamepad_cls = objc_register_builtin_class(
        "GCExtendedGamepad", nsObj, sizeof(BirExtendedGamepadObj) - sizeof(ObjcObject));
    objc_add_instance_method(g_extended_gamepad_cls, "leftThumbstickX",
                             reinterpret_cast<void*>(imp_GCExtendedGamepad_leftThumbstickX));
    objc_add_instance_method(g_extended_gamepad_cls, "leftThumbstickY",
                             reinterpret_cast<void*>(imp_GCExtendedGamepad_leftThumbstickY));
    objc_add_instance_method(g_extended_gamepad_cls, "buttonAPressed",
                             reinterpret_cast<void*>(imp_GCExtendedGamepad_buttonAPressed));
    if (!g_default_gamepad) g_default_gamepad = alloc_singleton(g_extended_gamepad_cls);

    g_gc_controller_cls = objc_register_builtin_class(
        "GCController", nsObj, sizeof(BirGCControllerObj) - sizeof(ObjcObject));
    objc_add_class_method(g_gc_controller_cls, "controllers",
                          reinterpret_cast<void*>(imp_GCController_controllers));
    objc_add_class_method(g_gc_controller_cls, "current",
                          reinterpret_cast<void*>(imp_GCController_current));
    objc_add_instance_method(g_gc_controller_cls, "vendorName",
                             reinterpret_cast<void*>(imp_GCController_vendorName));
    objc_add_instance_method(g_gc_controller_cls, "extendedGamepad",
                             reinterpret_cast<void*>(imp_GCController_extendedGamepad));
    if (!g_current_controller) {
        g_current_controller = alloc_singleton(g_gc_controller_cls);
        if (g_current_controller) {
            reinterpret_cast<BirGCControllerObj*>(g_current_controller)->extended_gamepad =
                g_default_gamepad;
        }
    }
}

} // namespace bir

extern "C" void* bir_resolve_haptics_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    if (strcmp(s, "AudioServicesPlaySystemSound") == 0) {
        return reinterpret_cast<void*>(bir::bir_AudioServicesPlaySystemSound);
    }
    if (strcmp(s, "AudioServicesPlayAlertSound") == 0) {
        return reinterpret_cast<void*>(bir::bir_AudioServicesPlayAlertSound);
    }
    if (strcmp(s, "AudioServicesPlaySystemSoundWithCompletion") == 0) {
        return reinterpret_cast<void*>(bir::bir_AudioServicesPlaySystemSoundWithCompletion);
    }
    if (strcmp(s, "AudioServicesPlayAlertSoundWithCompletion") == 0) {
        return reinterpret_cast<void*>(bir::bir_AudioServicesPlayAlertSoundWithCompletion);
    }
    return nullptr;
}
