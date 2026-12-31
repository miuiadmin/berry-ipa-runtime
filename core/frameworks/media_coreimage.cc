// CoreImage 实时像素滤镜引擎 + CoreMedia CMTime + AVFoundation (AVURLAsset/AVPlayerItem/AVPlayer) +
// WebKit (WKWebView HTML 纯文本提取上屏) 洁净室实现
#include "bir/objc.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {

// ---- CoreMedia CMTime (24-byte Darwin ABI) ----
struct CMTime {
    int64_t  value;
    int32_t  timescale;
    uint32_t flags;
    int64_t  epoch;
};

static_assert(sizeof(CMTime) == 24, "CMTime must match 64-bit Darwin ABI layout");

namespace {

constexpr uint32_t kBirCMTimeFlagValid            = 1u << 0;
constexpr uint32_t kBirCMTimeFlagPositiveInfinity = 1u << 2;
constexpr uint32_t kBirCMTimeFlagNegativeInfinity = 1u << 3;
constexpr uint32_t kBirCMTimeFlagIndefinite       = 1u << 4;

const CMTime kBirCMTimeZero = {0, 1, kBirCMTimeFlagValid, 0};

CMTime cm_CMTimeMake(int64_t value, int32_t timescale) {
    CMTime t{};
    t.value = value;
    t.timescale = timescale;
    t.flags = kBirCMTimeFlagValid;
    t.epoch = 0;
    return t;
}

double cm_CMTimeGetSeconds(CMTime t) {
    if ((t.flags & kBirCMTimeFlagPositiveInfinity) != 0u) return INFINITY;
    if ((t.flags & kBirCMTimeFlagNegativeInfinity) != 0u) return -INFINITY;
    if ((t.flags & kBirCMTimeFlagIndefinite) != 0u) return NAN;
    if (t.timescale == 0) return 0.0;
    return static_cast<double>(t.value) / static_cast<double>(t.timescale);
}

CMTime cm_CMTimeMakeWithSeconds(double seconds, int32_t preferred_timescale) {
    if (std::isnan(seconds)) {
        return CMTime{0, 0, kBirCMTimeFlagValid | kBirCMTimeFlagIndefinite, 0};
    }
    if (std::isinf(seconds)) {
        const uint32_t inf_flag = (seconds > 0.0) ? kBirCMTimeFlagPositiveInfinity : kBirCMTimeFlagNegativeInfinity;
        return CMTime{0, 0, kBirCMTimeFlagValid | inf_flag, 0};
    }
    int32_t ts = (preferred_timescale > 0) ? preferred_timescale : 600;
    int64_t val = static_cast<int64_t>(std::llround(seconds * static_cast<double>(ts)));
    return cm_CMTimeMake(val, ts);
}

int32_t cm_CMTimeCompare(CMTime t1, CMTime t2) {
    const double s1 = cm_CMTimeGetSeconds(t1);
    const double s2 = cm_CMTimeGetSeconds(t2);
    if (s1 < s2) return -1;
    if (s1 > s2) return 1;
    return 0;
}

// ---- ObjC Runtime Helpers ----
ObjcClass* g_ciimage_cls       = nullptr;
ObjcClass* g_cifilter_cls      = nullptr;
ObjcClass* g_cicontext_cls     = nullptr;
ObjcClass* g_avurlasset_cls    = nullptr;
ObjcClass* g_avplayeritem_cls  = nullptr;
ObjcClass* g_avplayer_cls      = nullptr;
ObjcClass* g_wkwebview_cls     = nullptr;
ObjcClass* g_wkwebconfig_cls   = nullptr;
ObjcClass* g_wknavigation_cls  = nullptr;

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

bool is_nsstring_obj(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1u) return true;
    return h->isa && (h->isa->name == "NSString" || h->isa->name == "NSConstantString" ||
                      h->isa->name == "NSMutableString");
}

double extract_number_double(void* obj, double fallback) {
    if (!obj) return fallback;
    if (void* imp = bir_objc_lookup_imp(obj, "doubleValue")) {
        return reinterpret_cast<double (*)(void*, const char*)>(imp)(obj, "doubleValue");
    }
    if (void* imp = bir_objc_lookup_imp(obj, "floatValue")) {
        return static_cast<double>(reinterpret_cast<float (*)(void*, const char*)>(imp)(obj, "floatValue"));
    }
    if (void* imp = bir_objc_lookup_imp(obj, "intValue")) {
        return static_cast<double>(reinterpret_cast<int32_t (*)(void*, const char*)>(imp)(obj, "intValue"));
    }
    if (is_nsstring_obj(obj)) {
        const char* s = nsstring_to_cstr(obj);
        if (s && s[0] != '\0') {
            char* endp = nullptr;
            double v = std::strtod(s, &endp);
            if (endp != s) return v;
        }
    }
    return fallback;
}

std::string extract_url_string(void* url_or_str) {
    if (!url_or_str) return "";
    if (void* imp = bir_objc_lookup_imp(url_or_str, "absoluteString")) {
        void* ns_s = reinterpret_cast<void* (*)(void*, const char*)>(imp)(url_or_str, "absoluteString");
        return ns_s ? std::string(nsstring_to_cstr(ns_s)) : std::string();
    }
    if (is_nsstring_obj(url_or_str)) {
        return std::string(nsstring_to_cstr(url_or_str));
    }
    return "";
}

uint8_t clamp_u8(double v) {
    if (v <= 0.0) return 0u;
    if (v >= 255.0) return 255u;
    return static_cast<uint8_t>(v + 0.5);
}

void mark_uikit_dirty() {
    uikit_set_key_window(uikit_get_key_window());
}

char ascii_tolower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

// ---- CoreImage: CIImage / CIFilter / CIContext ----
// CIImage 直接采用 BirImageObj 内存布局，与 UIImage / CGImage 零拷贝兼容
BirImageObj* clone_image_as_class(const BirImageObj* src, ObjcClass* target_cls) {
    if (!src) return nullptr;
    auto* dst = new BirImageObj();
    dst->hdr.isa = target_cls;
    dst->hdr.refcount = 1;
    dst->hdr.kind = 0u;
    if (src->width > 0 && src->height > 0) {
        dst->width = src->width;
        dst->height = src->height;
        const size_t expected = static_cast<size_t>(dst->width) * static_cast<size_t>(dst->height) * 4u;
        dst->rgba = src->rgba;
        if (dst->rgba.size() < expected) {
            dst->rgba.resize(expected, 0u);
        }
    }
    return dst;
}

void* imp_UIImage_CGImage(void* self, const char*) {
    return self;
}

void* imp_CIImage_alloc(void* cls, const char*) {
    auto* img = new BirImageObj();
    img->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_ciimage_cls;
    return img;
}

void* imp_CIImage_new(void* cls, const char*) {
    return imp_CIImage_alloc(cls, "alloc");
}

void* imp_CIImage_withImage(void* cls, const char*, void* src_img) {
    if (!src_img) return nullptr;
    ObjcClass* target_cls = cls ? static_cast<ObjcClass*>(cls) : g_ciimage_cls;
    return clone_image_as_class(static_cast<const BirImageObj*>(src_img), target_cls);
}

void* imp_CIImage_initWithImage(void* self, const char*, void* src_img) {
    if (!self) return nullptr;
    auto* dst = static_cast<BirImageObj*>(self);
    if (!src_img) return dst;
    const auto* src = static_cast<const BirImageObj*>(src_img);
    if (src->width > 0 && src->height > 0) {
        dst->width = src->width;
        dst->height = src->height;
        const size_t expected = static_cast<size_t>(dst->width) * static_cast<size_t>(dst->height) * 4u;
        dst->rgba = src->rgba;
        if (dst->rgba.size() < expected) {
            dst->rgba.resize(expected, 0u);
        }
    } else {
        dst->width = 0;
        dst->height = 0;
        dst->rgba.clear();
    }
    return dst;
}

int64_t imp_CIImage_extentWidth(void* self, const char*) {
    return self ? static_cast<int64_t>(static_cast<const BirImageObj*>(self)->width) : 0;
}

int64_t imp_CIImage_extentHeight(void* self, const char*) {
    return self ? static_cast<int64_t>(static_cast<const BirImageObj*>(self)->height) : 0;
}

const uint8_t* imp_CIImage_rgbaBytes(void* self, const char*) {
    if (!self) return nullptr;
    const auto* img = static_cast<const BirImageObj*>(self);
    return img->rgba.empty() ? nullptr : img->rgba.data();
}

struct BirCIFilterObj {
    ObjcObject hdr;
    std::string name;
    BirImageObj* input_image = nullptr;
    double input_brightness = 0.0;
    double input_contrast   = 1.0;
    double input_saturation = 1.0;
    double input_radius     = 1.0;
    std::unordered_map<std::string, void*> extra_params;
};

void* imp_CIFilter_alloc(void* cls, const char*) {
    auto* f = new BirCIFilterObj();
    f->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_cifilter_cls;
    return f;
}

void* imp_CIFilter_new(void* cls, const char*) {
    return imp_CIFilter_alloc(cls, "alloc");
}

void* imp_CIFilter_withName(void* cls, const char*, void* ns_name) {
    auto* f = new BirCIFilterObj();
    f->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_cifilter_cls;
    f->name = ns_name ? std::string(nsstring_to_cstr(ns_name)) : std::string();
    return f;
}

void* imp_CIFilter_name(void* self, const char*) {
    return make_nsstring(self ? static_cast<const BirCIFilterObj*>(self)->name : "");
}

void imp_CIFilter_setValueForKey(void* self, const char*, void* value, void* ns_key) {
    if (!self || !ns_key) return;
    auto* f = static_cast<BirCIFilterObj*>(self);
    std::string key = nsstring_to_cstr(ns_key);
    f->extra_params[key] = value;
    if (key == "inputImage") {
        f->input_image = static_cast<BirImageObj*>(value);
    } else if (key == "inputBrightness") {
        f->input_brightness = extract_number_double(value, 0.0);
    } else if (key == "inputContrast") {
        f->input_contrast = extract_number_double(value, 1.0);
    } else if (key == "inputSaturation") {
        f->input_saturation = extract_number_double(value, 1.0);
    } else if (key == "inputRadius") {
        f->input_radius = extract_number_double(value, 1.0);
    }
}

void* imp_CIFilter_outputImage(void* self, const char*) {
    if (!self) return nullptr;
    const auto* f = static_cast<const BirCIFilterObj*>(self);
    const BirImageObj* src_img = f->input_image;
    if (!src_img || src_img->width <= 0 || src_img->height <= 0) return nullptr;

    const int w = src_img->width;
    const int h = src_img->height;
    const size_t pixel_count = static_cast<size_t>(w) * static_cast<size_t>(h);
    const size_t byte_count = pixel_count * 4u;

    std::vector<uint8_t> src_buf = src_img->rgba;
    if (src_buf.size() < byte_count) {
        src_buf.resize(byte_count, 0u);
    }

    auto* out_img = new BirImageObj();
    out_img->hdr.isa = g_ciimage_cls;
    out_img->hdr.refcount = 1;
    out_img->hdr.kind = 0u;
    out_img->width = w;
    out_img->height = h;
    out_img->rgba.resize(byte_count, 0u);

    const uint8_t* src = src_buf.data();
    uint8_t* dst = out_img->rgba.data();

    if (f->name == "CIColorInvert") {
        for (size_t i = 0; i < byte_count; i += 4u) {
            dst[i + 0] = static_cast<uint8_t>(255u - src[i + 0]);
            dst[i + 1] = static_cast<uint8_t>(255u - src[i + 1]);
            dst[i + 2] = static_cast<uint8_t>(255u - src[i + 2]);
            dst[i + 3] = src[i + 3];
        }
    } else if (f->name == "CIPhotoEffectMono") {
        for (size_t i = 0; i < byte_count; i += 4u) {
            const double luma = 0.2126 * static_cast<double>(src[i + 0]) +
                                0.7152 * static_cast<double>(src[i + 1]) +
                                0.0722 * static_cast<double>(src[i + 2]);
            const uint8_t gray = clamp_u8(luma);
            dst[i + 0] = gray;
            dst[i + 1] = gray;
            dst[i + 2] = gray;
            dst[i + 3] = src[i + 3];
        }
    } else if (f->name == "CIColorControls") {
        const double bright_delta = f->input_brightness * 255.0;
        const double contrast = f->input_contrast;
        const double sat = f->input_saturation;
        const bool apply_sat = (sat != 1.0);
        const bool apply_contrast = (contrast != 1.0);

        for (size_t i = 0; i < byte_count; i += 4u) {
            double r = static_cast<double>(src[i + 0]);
            double g = static_cast<double>(src[i + 1]);
            double b = static_cast<double>(src[i + 2]);
            if (apply_sat) {
                const double luma = 0.2126 * r + 0.7152 * g + 0.0722 * b;
                r = luma + (r - luma) * sat;
                g = luma + (g - luma) * sat;
                b = luma + (b - luma) * sat;
            }
            if (apply_contrast) {
                r = (r - 127.5) * contrast + 127.5;
                g = (g - 127.5) * contrast + 127.5;
                b = (b - 127.5) * contrast + 127.5;
            }
            dst[i + 0] = clamp_u8(r + bright_delta);
            dst[i + 1] = clamp_u8(g + bright_delta);
            dst[i + 2] = clamp_u8(b + bright_delta);
            dst[i + 3] = src[i + 3];
        }
    } else if (f->name == "CIGaussianBlur") {
        // 3x3 Box Blur（边缘 clamp-to-edge 采样）
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint32_t sum_r = 0u;
                uint32_t sum_g = 0u;
                uint32_t sum_b = 0u;
                uint32_t sum_a = 0u;
                for (int dy = -1; dy <= 1; ++dy) {
                    int ny = y + dy;
                    if (ny < 0) ny = 0;
                    else if (ny >= h) ny = h - 1;
                    const size_t row_off = static_cast<size_t>(ny) * static_cast<size_t>(w);
                    for (int dx = -1; dx <= 1; ++dx) {
                        int nx = x + dx;
                        if (nx < 0) nx = 0;
                        else if (nx >= w) nx = w - 1;
                        const size_t sidx = (row_off + static_cast<size_t>(nx)) * 4u;
                        sum_r += src[sidx + 0];
                        sum_g += src[sidx + 1];
                        sum_b += src[sidx + 2];
                        sum_a += src[sidx + 3];
                    }
                }
                const size_t didx = (static_cast<size_t>(y) * static_cast<size_t>(w) +
                                     static_cast<size_t>(x)) * 4u;
                dst[didx + 0] = static_cast<uint8_t>((sum_r + 4u) / 9u);
                dst[didx + 1] = static_cast<uint8_t>((sum_g + 4u) / 9u);
                dst[didx + 2] = static_cast<uint8_t>((sum_b + 4u) / 9u);
                dst[didx + 3] = static_cast<uint8_t>((sum_a + 4u) / 9u);
            }
        }
    } else {
        std::memcpy(dst, src, byte_count);
    }

    return out_img;
}

void* imp_CIFilter_valueForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key) return nullptr;
    auto* f = static_cast<BirCIFilterObj*>(self);
    std::string key = nsstring_to_cstr(ns_key);
    if (key == "outputImage") return imp_CIFilter_outputImage(self, "outputImage");
    if (key == "inputImage") return f->input_image;
    if (key == "name") return make_nsstring(f->name);
    auto it = f->extra_params.find(key);
    return (it != f->extra_params.end()) ? it->second : nullptr;
}

struct BirCIContextObj {
    ObjcObject hdr;
    uint32_t flags = 0u;
};

void* imp_CIContext_alloc(void* cls, const char*) {
    auto* ctx = new BirCIContextObj();
    ctx->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_cicontext_cls;
    return ctx;
}

void* imp_CIContext_context(void* cls, const char*) {
    return imp_CIContext_alloc(cls, "alloc");
}

void* imp_CIContext_contextWithOptions(void* cls, const char*, void*) {
    return imp_CIContext_alloc(cls, "alloc");
}

void* imp_CIContext_createUIImageFromCIImage(void*, const char*, void* ci_img) {
    if (!ci_img) return nullptr;
    ObjcClass* uiimg_cls = get_cls("UIImage");
    return clone_image_as_class(static_cast<const BirImageObj*>(ci_img), uiimg_cls);
}

void* imp_CIContext_createCGImageFromRect(void* self, const char*, void* ci_img,
                                          double, double, double, double) {
    return imp_CIContext_createUIImageFromCIImage(self, "createUIImageFromCIImage:", ci_img);
}

// ---- AVFoundation: AVURLAsset / AVPlayerItem / AVPlayer ----
struct BirAVURLAssetObj {
    ObjcObject hdr;
    void* url_obj = nullptr;
    void* options_obj = nullptr;
    std::string url_str;
    CMTime duration = {0, 600, kBirCMTimeFlagValid, 0};
};

struct BirAVPlayerItemObj {
    ObjcObject hdr;
    BirAVURLAssetObj* asset = nullptr;
    void* url_obj = nullptr;
    std::string url_str;
    int64_t status = 1; // AVPlayerItemStatusReadyToPlay
    CMTime duration = {0, 600, kBirCMTimeFlagValid, 0};
    CMTime current_time = {0, 600, kBirCMTimeFlagValid, 0};
};

struct BirAVPlayerObj {
    ObjcObject hdr;
    BirAVPlayerItemObj* current_item = nullptr;
    float rate = 0.0f;
    float volume = 1.0f;
    int64_t status = 1; // AVPlayerStatusReadyToPlay
    CMTime current_time = {0, 600, kBirCMTimeFlagValid, 0};
};

BirAVURLAssetObj* make_url_asset(ObjcClass* cls, void* url, void* options) {
    auto* a = new BirAVURLAssetObj();
    a->hdr.isa = cls ? cls : g_avurlasset_cls;
    a->url_obj = url;
    a->options_obj = options;
    a->url_str = extract_url_string(url);
    return a;
}

void* imp_AVURLAsset_alloc(void* cls, const char*) {
    auto* a = new BirAVURLAssetObj();
    a->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_avurlasset_cls;
    return a;
}

void* imp_AVURLAsset_withURLOptions(void* cls, const char*, void* url, void* options) {
    return make_url_asset(static_cast<ObjcClass*>(cls), url, options);
}

void* imp_AVURLAsset_withURL(void* cls, const char*, void* url) {
    return make_url_asset(static_cast<ObjcClass*>(cls), url, nullptr);
}

void* imp_AVURLAsset_initWithURLOptions(void* self, const char*, void* url, void* options) {
    if (!self) return nullptr;
    auto* a = static_cast<BirAVURLAssetObj*>(self);
    a->url_obj = url;
    a->options_obj = options;
    a->url_str = extract_url_string(url);
    return a;
}

void* imp_AVURLAsset_URL(void* self, const char*) {
    return self ? static_cast<BirAVURLAssetObj*>(self)->url_obj : nullptr;
}

CMTime imp_AVURLAsset_duration(void* self, const char*) {
    return self ? static_cast<BirAVURLAssetObj*>(self)->duration : kBirCMTimeZero;
}

void* imp_AVPlayerItem_alloc(void* cls, const char*) {
    auto* item = new BirAVPlayerItemObj();
    item->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_avplayeritem_cls;
    return item;
}

void* imp_AVPlayerItem_initWithURL(void* self, const char*, void* url) {
    if (!self) return nullptr;
    auto* item = static_cast<BirAVPlayerItemObj*>(self);
    item->url_obj = url;
    item->url_str = extract_url_string(url);
    item->asset = make_url_asset(g_avurlasset_cls, url, nullptr);
    return item;
}

void* imp_AVPlayerItem_initWithAsset(void* self, const char*, void* asset) {
    if (!self) return nullptr;
    auto* item = static_cast<BirAVPlayerItemObj*>(self);
    item->asset = static_cast<BirAVURLAssetObj*>(asset);
    if (item->asset) {
        item->url_obj = item->asset->url_obj;
        item->url_str = item->asset->url_str;
        item->duration = item->asset->duration;
    }
    return item;
}

void* imp_AVPlayerItem_withURL(void* cls, const char*, void* url) {
    void* obj = imp_AVPlayerItem_alloc(cls, "alloc");
    return imp_AVPlayerItem_initWithURL(obj, "initWithURL:", url);
}

void* imp_AVPlayerItem_withAsset(void* cls, const char*, void* asset) {
    void* obj = imp_AVPlayerItem_alloc(cls, "alloc");
    return imp_AVPlayerItem_initWithAsset(obj, "initWithAsset:", asset);
}

void* imp_AVPlayerItem_asset(void* self, const char*) {
    return self ? static_cast<BirAVPlayerItemObj*>(self)->asset : nullptr;
}

void* imp_AVPlayerItem_URL(void* self, const char*) {
    return self ? static_cast<BirAVPlayerItemObj*>(self)->url_obj : nullptr;
}

int64_t imp_AVPlayerItem_status(void* self, const char*) {
    return self ? static_cast<BirAVPlayerItemObj*>(self)->status : 0;
}

CMTime imp_AVPlayerItem_duration(void* self, const char*) {
    return self ? static_cast<BirAVPlayerItemObj*>(self)->duration : kBirCMTimeZero;
}

CMTime imp_AVPlayerItem_currentTime(void* self, const char*) {
    return self ? static_cast<BirAVPlayerItemObj*>(self)->current_time : kBirCMTimeZero;
}

void* imp_AVPlayer_alloc(void* cls, const char*) {
    auto* p = new BirAVPlayerObj();
    p->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_avplayer_cls;
    return p;
}

void* imp_AVPlayer_new(void* cls, const char*) {
    return imp_AVPlayer_alloc(cls, "alloc");
}

void* imp_AVPlayer_initWithURL(void* self, const char*, void* url) {
    if (!self) return nullptr;
    auto* p = static_cast<BirAVPlayerObj*>(self);
    p->current_item = static_cast<BirAVPlayerItemObj*>(
        imp_AVPlayerItem_withURL(g_avplayeritem_cls, "playerItemWithURL:", url));
    p->rate = 0.0f;
    p->volume = 1.0f;
    p->current_time = cm_CMTimeMake(0, 600);
    return p;
}

void* imp_AVPlayer_initWithItem(void* self, const char*, void* item) {
    if (!self) return nullptr;
    auto* p = static_cast<BirAVPlayerObj*>(self);
    p->current_item = static_cast<BirAVPlayerItemObj*>(item);
    p->rate = 0.0f;
    p->volume = 1.0f;
    p->current_time = cm_CMTimeMake(0, 600);
    return p;
}

void* imp_AVPlayer_withURL(void* cls, const char*, void* url) {
    void* obj = imp_AVPlayer_alloc(cls, "alloc");
    return imp_AVPlayer_initWithURL(obj, "initWithURL:", url);
}

void* imp_AVPlayer_withItem(void* cls, const char*, void* item) {
    void* obj = imp_AVPlayer_alloc(cls, "alloc");
    return imp_AVPlayer_initWithItem(obj, "initWithPlayerItem:", item);
}

void imp_AVPlayer_play(void* self, const char*) {
    if (!self) return;
    static_cast<BirAVPlayerObj*>(self)->rate = 1.0f;
}

void imp_AVPlayer_pause(void* self, const char*) {
    if (!self) return;
    static_cast<BirAVPlayerObj*>(self)->rate = 0.0f;
}

float imp_AVPlayer_rate(void* self, const char*) {
    return self ? static_cast<BirAVPlayerObj*>(self)->rate : 0.0f;
}

void imp_AVPlayer_setRate(void* self, const char*, float rate) {
    if (!self) return;
    static_cast<BirAVPlayerObj*>(self)->rate = rate;
}

void imp_AVPlayer_setVolume(void* self, const char*, float vol) {
    if (!self) return;
    if (vol < 0.0f) vol = 0.0f;
    else if (vol > 1.0f) vol = 1.0f;
    static_cast<BirAVPlayerObj*>(self)->volume = vol;
}

float imp_AVPlayer_volume(void* self, const char*) {
    return self ? static_cast<BirAVPlayerObj*>(self)->volume : 0.0f;
}

void imp_AVPlayer_seekToTime(void* self, const char*, CMTime target_time) {
    if (!self) return;
    auto* p = static_cast<BirAVPlayerObj*>(self);
    p->current_time = target_time;
    if (p->current_item) {
        p->current_item->current_time = target_time;
    }
}

void imp_AVPlayer_seekToTimeCompletion(void* self, const char*, CMTime target_time, void* completion_blk) {
    imp_AVPlayer_seekToTime(self, "seekToTime:", target_time);
    if (completion_blk) {
        struct RawBoolBlock {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, int);
        };
        auto* blk = static_cast<RawBoolBlock*>(completion_blk);
        if (blk->invoke) blk->invoke(blk, 1);
    }
}

CMTime imp_AVPlayer_currentTime(void* self, const char*) {
    return self ? static_cast<BirAVPlayerObj*>(self)->current_time : kBirCMTimeZero;
}

void* imp_AVPlayer_currentItem(void* self, const char*) {
    return self ? static_cast<BirAVPlayerObj*>(self)->current_item : nullptr;
}

void imp_AVPlayer_replaceCurrentItem(void* self, const char*, void* item) {
    if (!self) return;
    auto* p = static_cast<BirAVPlayerObj*>(self);
    p->current_item = static_cast<BirAVPlayerItemObj*>(item);
    p->current_time = cm_CMTimeMake(0, 600);
}

int64_t imp_AVPlayer_status(void* self, const char*) {
    return self ? static_cast<BirAVPlayerObj*>(self)->status : 0;
}

// ---- WebKit: WKWebView (subclass of UIView) ----
struct WebViewState {
    std::string title;
    std::string html;
    std::string url_str;
    void* url_obj = nullptr;
};

std::mutex g_webview_mu;
std::unordered_map<const BirViewObj*, WebViewState> g_webview_states;

bool iequals_at(const std::string& s, size_t pos, const char* lit) {
    const size_t n = std::strlen(lit);
    if (pos + n > s.size()) return false;
    for (size_t i = 0; i < n; ++i) {
        if (ascii_tolower(s[pos + i]) != ascii_tolower(lit[i])) return false;
    }
    return true;
}

size_t find_ci(const std::string& haystack, const char* needle, size_t start) {
    const size_t n = std::strlen(needle);
    if (n == 0 || start + n > haystack.size()) return std::string::npos;
    for (size_t i = start; i + n <= haystack.size(); ++i) {
        if (iequals_at(haystack, i, needle)) return i;
    }
    return std::string::npos;
}

std::string decode_html_entities(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '&') {
            const size_t semi = in.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 10u) {
                const std::string ent = in.substr(i + 1, semi - i - 1);
                if (ent == "amp") { out.push_back('&'); i = semi; continue; }
                if (ent == "lt") { out.push_back('<'); i = semi; continue; }
                if (ent == "gt") { out.push_back('>'); i = semi; continue; }
                if (ent == "quot") { out.push_back('"'); i = semi; continue; }
                if (ent == "apos" || ent == "#39") { out.push_back('\''); i = semi; continue; }
                if (ent == "nbsp") { out.push_back(' '); i = semi; continue; }
                if (ent.size() >= 2 && ent[0] == '#') {
                    unsigned long cp = 0;
                    char* endp = nullptr;
                    if (ent[1] == 'x' || ent[1] == 'X') {
                        cp = std::strtoul(ent.c_str() + 2, &endp, 16);
                    } else {
                        cp = std::strtoul(ent.c_str() + 1, &endp, 10);
                    }
                    if (endp && *endp == '\0' && cp >= 32u && cp <= 126u) {
                        out.push_back(static_cast<char>(cp));
                        i = semi;
                        continue;
                    }
                }
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string collapse_and_trim_whitespace(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prev_space = true;
    for (char c : s) {
        if (is_ascii_space(c)) {
            if (!prev_space) {
                out.push_back(' ');
                prev_space = true;
            }
        } else {
            out.push_back(c);
            prev_space = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

bool is_block_tag_name(const std::string& tag) {
    return tag == "p" || tag == "div" || tag == "br" || tag == "hr" ||
           tag == "h1" || tag == "h2" || tag == "h3" || tag == "h4" || tag == "h5" || tag == "h6" ||
           tag == "li" || tag == "ul" || tag == "ol" || tag == "tr" || tag == "td" || tag == "th" ||
           tag == "section" || tag == "article" || tag == "header" || tag == "footer" ||
           tag == "nav" || tag == "blockquote" || tag == "pre" || tag == "title" || tag == "body";
}

void parse_html_visible_text_and_title(const std::string& html,
                                       std::string& out_visible_text,
                                       std::string& out_title) {
    out_title.clear();
    out_visible_text.clear();

    // 提取 <title>...</title>
    size_t title_open = find_ci(html, "<title", 0);
    if (title_open != std::string::npos) {
        size_t gt = html.find('>', title_open);
        if (gt != std::string::npos) {
            size_t title_close = find_ci(html, "</title>", gt + 1);
            if (title_close != std::string::npos && title_close > gt + 1) {
                out_title = collapse_and_trim_whitespace(
                    decode_html_entities(html.substr(gt + 1, title_close - (gt + 1))));
            }
        }
    }

    // 剥离 HTML 标签、注释、script/style/title 块，并保留块级空白分隔
    std::string raw_text;
    raw_text.reserve(html.size());
    size_t i = 0;
    const size_t len = html.size();

    while (i < len) {
        if (html[i] == '<') {
            if (i + 4 <= len && html.compare(i, 4, "<!--") == 0) {
                size_t end_comment = html.find("-->", i + 4);
                i = (end_comment == std::string::npos) ? len : (end_comment + 3);
                continue;
            }
            size_t gt = html.find('>', i + 1);
            if (gt == std::string::npos) {
                break;
            }
            // 解析标签名
            size_t p = i + 1;
            bool is_closing = false;
            while (p < gt && is_ascii_space(html[p])) ++p;
            if (p < gt && html[p] == '/') {
                is_closing = true;
                ++p;
                while (p < gt && is_ascii_space(html[p])) ++p;
            }
            std::string tag;
            while (p < gt && !is_ascii_space(html[p]) && html[p] != '/' && html[p] != '>') {
                tag.push_back(ascii_tolower(html[p]));
                ++p;
            }

            if (!is_closing && (tag == "script" || tag == "style" || tag == "title")) {
                std::string close_pat = "</" + tag + ">";
                size_t close_pos = find_ci(html, close_pat.c_str(), gt + 1);
                i = (close_pos == std::string::npos) ? len : (close_pos + close_pat.size());
                continue;
            }
            if (is_block_tag_name(tag)) {
                raw_text.push_back(' ');
            }
            i = gt + 1;
        } else {
            raw_text.push_back(html[i]);
            ++i;
        }
    }

    out_visible_text = collapse_and_trim_whitespace(decode_html_entities(raw_text));
    if (out_visible_text.empty() && !out_title.empty()) {
        out_visible_text = out_title;
    }
}

void* make_wknavigation() {
    if (!g_wknavigation_cls) return nullptr;
    return objc_alloc_object(g_wknavigation_cls);
}

void* imp_WKWebView_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_wkwebview_cls;
    v->hdr.kind = 3u;
    v->bg_rgba = 0xFFFFFFFFu;
    v->text_rgba = 0xFF111827u;
    return v;
}

void* imp_WKWebView_new(void* cls, const char*) {
    return imp_WKWebView_alloc(cls, "alloc");
}

void* imp_WKWebView_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    return v;
}

void* imp_WKWebView_initWithFrameConfig(void* self, const char*, double x, double y, double w, double h, void*) {
    return imp_WKWebView_initWithFrame(self, "initWithFrame:", x, y, w, h);
}

void* imp_WKWebView_loadHTMLString(void* self, const char*, void* ns_html, void* base_url) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    const std::string html = ns_html ? std::string(nsstring_to_cstr(ns_html)) : std::string();
    std::string plain_text;
    std::string doc_title;
    parse_html_visible_text_and_title(html, plain_text, doc_title);
    const std::string base_str = extract_url_string(base_url);

    {
        std::lock_guard<std::mutex> lk(g_webview_mu);
        auto& st = g_webview_states[v];
        st.html = html;
        st.title = doc_title;
        if (base_url) {
            st.url_obj = base_url;
            st.url_str = base_str;
        }
        v->text = plain_text;
    }
    mark_uikit_dirty();
    return make_wknavigation();
}

void* imp_WKWebView_loadRequest(void* self, const char*, void* ns_req) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    void* url_obj = nullptr;
    std::string url_str;

    if (ns_req) {
        if (void* url_imp = bir_objc_lookup_imp(ns_req, "URL")) {
            url_obj = reinterpret_cast<void* (*)(void*, const char*)>(url_imp)(ns_req, "URL");
            url_str = extract_url_string(url_obj);
        } else {
            url_obj = ns_req;
            url_str = extract_url_string(ns_req);
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_webview_mu);
        auto& st = g_webview_states[v];
        st.url_obj = url_obj;
        st.url_str = url_str;
        if (!url_str.empty()) {
            st.title = url_str;
            v->text = url_str;
        }
    }
    mark_uikit_dirty();
    return make_wknavigation();
}

void* imp_WKWebView_title(void* self, const char*) {
    if (!self) return make_nsstring("");
    std::string t;
    {
        std::lock_guard<std::mutex> lk(g_webview_mu);
        auto it = g_webview_states.find(static_cast<const BirViewObj*>(self));
        if (it != g_webview_states.end()) t = it->second.title;
    }
    return make_nsstring(t);
}

void* imp_WKWebView_URL(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_webview_mu);
    auto it = g_webview_states.find(static_cast<const BirViewObj*>(self));
    return (it != g_webview_states.end()) ? it->second.url_obj : nullptr;
}

int imp_WKWebView_isLoading(void*, const char*) { return 0; }
void* imp_WKWebView_noopNav(void*, const char*) { return nullptr; }
void imp_WKWebView_stopLoading(void*, const char*) {}

} // namespace

void register_media_and_coreimage_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* resp  = objc_register_builtin_class("UIResponder", nsObj);
    auto* view  = objc_register_builtin_class("UIView", resp);
    auto* uiimg = objc_register_builtin_class("UIImage", nsObj);
    objc_add_instance_method(uiimg, "CGImage", reinterpret_cast<void*>(imp_UIImage_CGImage));

    // ---- CoreImage: CIImage ----
    g_ciimage_cls = objc_register_builtin_class("CIImage", nsObj);
    objc_add_class_method(g_ciimage_cls, "alloc", reinterpret_cast<void*>(imp_CIImage_alloc));
    objc_add_class_method(g_ciimage_cls, "new", reinterpret_cast<void*>(imp_CIImage_new));
    objc_add_class_method(g_ciimage_cls, "imageWithCGImage:", reinterpret_cast<void*>(imp_CIImage_withImage));
    objc_add_class_method(g_ciimage_cls, "imageWithUIImage:", reinterpret_cast<void*>(imp_CIImage_withImage));
    objc_add_class_method(g_ciimage_cls, "imageWithImage:", reinterpret_cast<void*>(imp_CIImage_withImage));
    objc_add_instance_method(g_ciimage_cls, "initWithCGImage:", reinterpret_cast<void*>(imp_CIImage_initWithImage));
    objc_add_instance_method(g_ciimage_cls, "initWithUIImage:", reinterpret_cast<void*>(imp_CIImage_initWithImage));
    objc_add_instance_method(g_ciimage_cls, "initWithImage:", reinterpret_cast<void*>(imp_CIImage_initWithImage));
    objc_add_instance_method(g_ciimage_cls, "extentWidth", reinterpret_cast<void*>(imp_CIImage_extentWidth));
    objc_add_instance_method(g_ciimage_cls, "extentHeight", reinterpret_cast<void*>(imp_CIImage_extentHeight));
    objc_add_instance_method(g_ciimage_cls, "rgbaBytes", reinterpret_cast<void*>(imp_CIImage_rgbaBytes));

    // ---- CoreImage: CIFilter ----
    g_cifilter_cls = objc_register_builtin_class("CIFilter", nsObj);
    objc_add_class_method(g_cifilter_cls, "alloc", reinterpret_cast<void*>(imp_CIFilter_alloc));
    objc_add_class_method(g_cifilter_cls, "new", reinterpret_cast<void*>(imp_CIFilter_new));
    objc_add_class_method(g_cifilter_cls, "filterWithName:", reinterpret_cast<void*>(imp_CIFilter_withName));
    objc_add_instance_method(g_cifilter_cls, "name", reinterpret_cast<void*>(imp_CIFilter_name));
    objc_add_instance_method(g_cifilter_cls, "setValue:forKey:",
                             reinterpret_cast<void*>(imp_CIFilter_setValueForKey));
    objc_add_instance_method(g_cifilter_cls, "valueForKey:",
                             reinterpret_cast<void*>(imp_CIFilter_valueForKey));
    objc_add_instance_method(g_cifilter_cls, "outputImage",
                             reinterpret_cast<void*>(imp_CIFilter_outputImage));

    // ---- CoreImage: CIContext ----
    g_cicontext_cls = objc_register_builtin_class("CIContext", nsObj);
    objc_add_class_method(g_cicontext_cls, "alloc", reinterpret_cast<void*>(imp_CIContext_alloc));
    objc_add_class_method(g_cicontext_cls, "new", reinterpret_cast<void*>(imp_CIContext_context));
    objc_add_class_method(g_cicontext_cls, "context", reinterpret_cast<void*>(imp_CIContext_context));
    objc_add_class_method(g_cicontext_cls, "contextWithOptions:",
                          reinterpret_cast<void*>(imp_CIContext_contextWithOptions));
    objc_add_instance_method(g_cicontext_cls, "createUIImageFromCIImage:",
                             reinterpret_cast<void*>(imp_CIContext_createUIImageFromCIImage));
    objc_add_instance_method(g_cicontext_cls, "createCGImage:fromRect:",
                             reinterpret_cast<void*>(imp_CIContext_createCGImageFromRect));

    // ---- AVFoundation: AVURLAsset ----
    g_avurlasset_cls = objc_register_builtin_class("AVURLAsset", nsObj);
    objc_add_class_method(g_avurlasset_cls, "alloc", reinterpret_cast<void*>(imp_AVURLAsset_alloc));
    objc_add_class_method(g_avurlasset_cls, "URLAssetWithURL:options:",
                          reinterpret_cast<void*>(imp_AVURLAsset_withURLOptions));
    objc_add_class_method(g_avurlasset_cls, "assetWithURL:",
                          reinterpret_cast<void*>(imp_AVURLAsset_withURL));
    objc_add_instance_method(g_avurlasset_cls, "initWithURL:options:",
                             reinterpret_cast<void*>(imp_AVURLAsset_initWithURLOptions));
    objc_add_instance_method(g_avurlasset_cls, "URL", reinterpret_cast<void*>(imp_AVURLAsset_URL));
    objc_add_instance_method(g_avurlasset_cls, "duration", reinterpret_cast<void*>(imp_AVURLAsset_duration));

    // ---- AVFoundation: AVPlayerItem ----
    g_avplayeritem_cls = objc_register_builtin_class("AVPlayerItem", nsObj);
    objc_add_class_method(g_avplayeritem_cls, "alloc", reinterpret_cast<void*>(imp_AVPlayerItem_alloc));
    objc_add_class_method(g_avplayeritem_cls, "playerItemWithURL:",
                          reinterpret_cast<void*>(imp_AVPlayerItem_withURL));
    objc_add_class_method(g_avplayeritem_cls, "playerItemWithAsset:",
                          reinterpret_cast<void*>(imp_AVPlayerItem_withAsset));
    objc_add_instance_method(g_avplayeritem_cls, "initWithURL:",
                             reinterpret_cast<void*>(imp_AVPlayerItem_initWithURL));
    objc_add_instance_method(g_avplayeritem_cls, "initWithAsset:",
                             reinterpret_cast<void*>(imp_AVPlayerItem_initWithAsset));
    objc_add_instance_method(g_avplayeritem_cls, "asset", reinterpret_cast<void*>(imp_AVPlayerItem_asset));
    objc_add_instance_method(g_avplayeritem_cls, "URL", reinterpret_cast<void*>(imp_AVPlayerItem_URL));
    objc_add_instance_method(g_avplayeritem_cls, "status", reinterpret_cast<void*>(imp_AVPlayerItem_status));
    objc_add_instance_method(g_avplayeritem_cls, "duration", reinterpret_cast<void*>(imp_AVPlayerItem_duration));
    objc_add_instance_method(g_avplayeritem_cls, "currentTime",
                             reinterpret_cast<void*>(imp_AVPlayerItem_currentTime));

    // ---- AVFoundation: AVPlayer ----
    g_avplayer_cls = objc_register_builtin_class("AVPlayer", nsObj);
    objc_add_class_method(g_avplayer_cls, "alloc", reinterpret_cast<void*>(imp_AVPlayer_alloc));
    objc_add_class_method(g_avplayer_cls, "new", reinterpret_cast<void*>(imp_AVPlayer_new));
    objc_add_class_method(g_avplayer_cls, "playerWithURL:",
                          reinterpret_cast<void*>(imp_AVPlayer_withURL));
    objc_add_class_method(g_avplayer_cls, "playerWithPlayerItem:",
                          reinterpret_cast<void*>(imp_AVPlayer_withItem));
    objc_add_instance_method(g_avplayer_cls, "initWithURL:",
                             reinterpret_cast<void*>(imp_AVPlayer_initWithURL));
    objc_add_instance_method(g_avplayer_cls, "initWithPlayerItem:",
                             reinterpret_cast<void*>(imp_AVPlayer_initWithItem));
    objc_add_instance_method(g_avplayer_cls, "play", reinterpret_cast<void*>(imp_AVPlayer_play));
    objc_add_instance_method(g_avplayer_cls, "pause", reinterpret_cast<void*>(imp_AVPlayer_pause));
    objc_add_instance_method(g_avplayer_cls, "rate", reinterpret_cast<void*>(imp_AVPlayer_rate));
    objc_add_instance_method(g_avplayer_cls, "setRate:", reinterpret_cast<void*>(imp_AVPlayer_setRate));
    objc_add_instance_method(g_avplayer_cls, "setVolume:", reinterpret_cast<void*>(imp_AVPlayer_setVolume));
    objc_add_instance_method(g_avplayer_cls, "volume", reinterpret_cast<void*>(imp_AVPlayer_volume));
    objc_add_instance_method(g_avplayer_cls, "seekToTime:", reinterpret_cast<void*>(imp_AVPlayer_seekToTime));
    objc_add_instance_method(g_avplayer_cls, "seekToTime:completionHandler:",
                             reinterpret_cast<void*>(imp_AVPlayer_seekToTimeCompletion));
    objc_add_instance_method(g_avplayer_cls, "currentTime", reinterpret_cast<void*>(imp_AVPlayer_currentTime));
    objc_add_instance_method(g_avplayer_cls, "currentItem", reinterpret_cast<void*>(imp_AVPlayer_currentItem));
    objc_add_instance_method(g_avplayer_cls, "replaceCurrentItemWithPlayerItem:",
                             reinterpret_cast<void*>(imp_AVPlayer_replaceCurrentItem));
    objc_add_instance_method(g_avplayer_cls, "status", reinterpret_cast<void*>(imp_AVPlayer_status));

    // ---- WebKit: WKWebView / WKWebViewConfiguration / WKNavigation ----
    g_wkwebconfig_cls  = objc_register_builtin_class("WKWebViewConfiguration", nsObj);
    g_wknavigation_cls = objc_register_builtin_class("WKNavigation", nsObj);

    g_wkwebview_cls = objc_register_builtin_class("WKWebView", view);
    objc_add_class_method(g_wkwebview_cls, "alloc", reinterpret_cast<void*>(imp_WKWebView_alloc));
    objc_add_class_method(g_wkwebview_cls, "new", reinterpret_cast<void*>(imp_WKWebView_new));
    objc_add_instance_method(g_wkwebview_cls, "initWithFrame:",
                             reinterpret_cast<void*>(imp_WKWebView_initWithFrame));
    objc_add_instance_method(g_wkwebview_cls, "initWithFrame:configuration:",
                             reinterpret_cast<void*>(imp_WKWebView_initWithFrameConfig));
    objc_add_instance_method(g_wkwebview_cls, "loadHTMLString:baseURL:",
                             reinterpret_cast<void*>(imp_WKWebView_loadHTMLString));
    objc_add_instance_method(g_wkwebview_cls, "loadRequest:",
                             reinterpret_cast<void*>(imp_WKWebView_loadRequest));
    objc_add_instance_method(g_wkwebview_cls, "title", reinterpret_cast<void*>(imp_WKWebView_title));
    objc_add_instance_method(g_wkwebview_cls, "URL", reinterpret_cast<void*>(imp_WKWebView_URL));
    objc_add_instance_method(g_wkwebview_cls, "isLoading", reinterpret_cast<void*>(imp_WKWebView_isLoading));
    objc_add_instance_method(g_wkwebview_cls, "reload", reinterpret_cast<void*>(imp_WKWebView_noopNav));
    objc_add_instance_method(g_wkwebview_cls, "stopLoading", reinterpret_cast<void*>(imp_WKWebView_stopLoading));
    objc_add_instance_method(g_wkwebview_cls, "goBack", reinterpret_cast<void*>(imp_WKWebView_noopNav));
    objc_add_instance_method(g_wkwebview_cls, "goForward", reinterpret_cast<void*>(imp_WKWebView_noopNav));
}

} // namespace bir

extern "C" void* bir_resolve_coremedia_symbol(const char* sym) {
    if (!sym) return nullptr;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    if (std::strcmp(s, "CMTimeMake") == 0) {
        return reinterpret_cast<void*>(bir::cm_CMTimeMake);
    }
    if (std::strcmp(s, "CMTimeGetSeconds") == 0) {
        return reinterpret_cast<void*>(bir::cm_CMTimeGetSeconds);
    }
    if (std::strcmp(s, "CMTimeMakeWithSeconds") == 0) {
        return reinterpret_cast<void*>(bir::cm_CMTimeMakeWithSeconds);
    }
    if (std::strcmp(s, "CMTimeCompare") == 0) {
        return reinterpret_cast<void*>(bir::cm_CMTimeCompare);
    }
    if (std::strcmp(s, "kCMTimeZero") == 0) {
        return const_cast<bir::CMTime*>(&bir::kBirCMTimeZero);
    }
    return nullptr;
}
