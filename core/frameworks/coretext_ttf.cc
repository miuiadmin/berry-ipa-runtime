// CoreText + FreeType Hybrid Typography Engine & NSAttributedString:
// - Dynamically probes host libfreetype (libfreetype.so / libfreetype.so.6 / libfreetype.6.dylib)
//   via dlopen with zero-header FreeType 2 C ABI structs and system Roboto/NotoSans TTF fonts
//   for anti-aliased glyph rasterization.
// - Cleanly falls back to a crisp built-in full-ASCII 5x7 glyph rasterizer drawing exclusively
//   through CGContextSetRGBFillColor + CGContextFillRect (resolved via bir_resolve_cg_symbol,
//   zero internal coupling to BirCGContext).
#include "bir/objc.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace bir {
namespace {

constexpr uint32_t kCTFontMagic = 0x4354464Eu; // "CTFN"
constexpr uint32_t kCTLineMagic = 0x43544C4Eu; // "CTLN"
constexpr uint32_t kAttrStrMagic = 0x41545354u; // "ATST"

constexpr double kDefaultFontSize = 12.0;

template <typename Fn>
void* fn_to_voidp(Fn fn) {
    void* out = nullptr;
    std::memcpy(&out, &fn, sizeof(out));
    return out;
}

template <typename Fn>
Fn voidp_to_fn(void* p) {
    Fn out = nullptr;
    if (p) std::memcpy(&out, &p, sizeof(out));
    return out;
}

template <typename Fn>
bool load_dlsym(void* handle, const char* sym_name, Fn& out) {
    void* sym = dlsym(handle, sym_name);
    if (!sym) return false;
    std::memcpy(&out, &sym, sizeof(out));
    return true;
}

ObjcClass* lookup_objc_class(const char* name) {
    auto get_cls = voidp_to_fn<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return get_cls ? static_cast<ObjcClass*>(get_cls(name)) : nullptr;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* str_cls = lookup_objc_class("NSString");
    if (!str_cls) return nullptr;
    auto* obj = static_cast<BirStringObj*>(objc_alloc_object(str_cls));
    if (obj) obj->text = s;
    return obj;
}

// ============================================================================
// CoreText Attribute Key Constants (Toll-Free Bridged CFStringRef globals)
// ============================================================================
BirStringObj g_str_font_attr{{nullptr, 1000000, 1}, "NSFont"};
BirStringObj g_str_fg_color_attr{{nullptr, 1000000, 1}, "CTForegroundColor"};
BirStringObj g_str_fg_from_ctx_attr{{nullptr, 1000000, 1}, "CTForegroundColorFromContext"};
BirStringObj g_str_ns_fg_color_attr{{nullptr, 1000000, 1}, "NSColor"};

void* g_kCTFontAttributeName = &g_str_font_attr;
void* g_kCTForegroundColorAttributeName = &g_str_fg_color_attr;
void* g_kCTForegroundColorFromContextAttributeName = &g_str_fg_from_ctx_attr;
void* g_NSFontAttributeName = &g_str_font_attr;
void* g_NSForegroundColorAttributeName = &g_str_ns_fg_color_attr;

// ============================================================================
// POD ObjC/CF Objects (allocated with calloc so CFRelease/free is 100% safe)
// ============================================================================
struct BirCTFontObj {
    ObjcObject hdr;
    uint32_t magic;
    double size;
    double ascent;
    double descent;
    double leading;
    char name[128];
};

struct BirCTLineObj {
    ObjcObject hdr;
    uint32_t magic;
};

struct BirAttrStringObj {
    ObjcObject hdr;
    uint32_t magic;
};

struct BirRange {
    uint64_t location;
    uint64_t length;
};

struct ColorRGBA {
    double r = 1.0;
    double g = 1.0;
    double b = 1.0;
    double a = 1.0;
    bool has_explicit = false;
    bool from_context = false;
};

struct AttrStringState {
    std::string text;
    void* attributes_dict = nullptr;
    BirCTFontObj* direct_font = nullptr;
    ColorRGBA direct_color{};
};

struct CTLineState {
    std::string text;
    std::vector<uint32_t> codepoints;
    std::string font_name;
    double font_size = kDefaultFontSize;
    double width = 0.0;
    double ascent = 0.0;
    double descent = 0.0;
    double leading = 0.0;
    bool used_freetype = false;
    ColorRGBA color{};
};

ObjcClass* g_nsattrstr_cls = nullptr;
ObjcClass* g_nsmutattrstr_cls = nullptr;
ObjcClass* g_ctfont_cls = nullptr;
ObjcClass* g_ctline_cls = nullptr;

std::mutex g_state_mu;
std::unordered_map<const void*, AttrStringState> g_attr_states;
std::unordered_map<const void*, CTLineState> g_line_states;

// ============================================================================
// UTF-8 Decoder
// ============================================================================
std::vector<uint32_t> decode_utf8(const std::string& s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const uint8_t b0 = static_cast<uint8_t>(s[i]);
        if (b0 < 0x80u) {
            out.push_back(b0);
            ++i;
        } else if ((b0 & 0xE0u) == 0xC0u && i + 1u < n) {
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            if ((b1 & 0xC0u) == 0x80u) {
                uint32_t cp = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) |
                              static_cast<uint32_t>(b1 & 0x3Fu);
                out.push_back(cp);
                i += 2u;
            } else {
                out.push_back(0xFFFDu);
                ++i;
            }
        } else if ((b0 & 0xF0u) == 0xE0u && i + 2u < n) {
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
                uint32_t cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                              (static_cast<uint32_t>(b1 & 0x3Fu) << 6) |
                              static_cast<uint32_t>(b2 & 0x3Fu);
                out.push_back(cp);
                i += 3u;
            } else {
                out.push_back(0xFFFDu);
                ++i;
            }
        } else if ((b0 & 0xF8u) == 0xF0u && i + 3u < n) {
            const uint8_t b1 = static_cast<uint8_t>(s[i + 1u]);
            const uint8_t b2 = static_cast<uint8_t>(s[i + 2u]);
            const uint8_t b3 = static_cast<uint8_t>(s[i + 3u]);
            if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                uint32_t cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                              (static_cast<uint32_t>(b1 & 0x3Fu) << 12) |
                              (static_cast<uint32_t>(b2 & 0x3Fu) << 6) |
                              static_cast<uint32_t>(b3 & 0x3Fu);
                out.push_back(cp);
                i += 4u;
            } else {
                out.push_back(0xFFFDu);
                ++i;
            }
        } else {
            out.push_back(0xFFFDu);
            ++i;
        }
    }
    return out;
}

// ============================================================================
// Zero-Header FreeType 2 C ABI (strictly aligned with freetype.h / ftimage.h)
// ============================================================================
struct FtGeneric {
    void* data;
    void (*finalizer)(void*);
};

struct FtVector {
    long x;
    long y;
};

struct FtBBox {
    long xMin;
    long yMin;
    long xMax;
    long yMax;
};

struct FtBitmap {
    unsigned int rows;
    unsigned int width;
    int pitch;
    unsigned char* buffer;
    unsigned short num_grays;
    unsigned char pixel_mode;
    unsigned char palette_mode;
    void* palette;
};

struct FtGlyphMetrics {
    long width;
    long height;
    long horiBearingX;
    long horiBearingY;
    long horiAdvance;
    long vertBearingX;
    long vertBearingY;
    long vertAdvance;
};

struct FtGlyphSlotRec {
    void* library;
    void* face;
    void* next;
    unsigned int glyph_index;
    FtGeneric generic;
    FtGlyphMetrics metrics;
    long linearHoriAdvance;
    long linearVertAdvance;
    FtVector advance;
    unsigned int format;
    FtBitmap bitmap;
    int bitmap_left;
    int bitmap_top;
};

struct FtSizeMetrics {
    unsigned short x_ppem;
    unsigned short y_ppem;
    long x_scale;
    long y_scale;
    long ascender;
    long descender;
    long height;
    long max_advance;
};

struct FtSizeRec {
    void* face;
    FtGeneric generic;
    FtSizeMetrics metrics;
    void* internal;
};

struct FtFaceRec {
    long num_faces;
    long face_index;
    long face_flags;
    long style_flags;
    long num_glyphs;
    char* family_name;
    char* style_name;
    int num_fixed_sizes;
    void* available_sizes;
    int num_charmaps;
    void* charmaps;
    FtGeneric generic;
    FtBBox bbox;
    unsigned short units_per_EM;
    short ascender;
    short descender;
    short height;
    short max_advance_width;
    short max_advance_height;
    short underline_position;
    short underline_thickness;
    FtGlyphSlotRec* glyph;
    FtSizeRec* size;
    void* charmap;
};

constexpr int32_t kFtLoadDefault = 0x0;
constexpr int32_t kFtLoadRender  = 0x4;
constexpr unsigned char kFtPixelModeMono = 1u;
constexpr unsigned char kFtPixelModeGray = 2u;

using PfnFtInitFreeType  = int (*)(void**);
using PfnFtDoneFreeType  = int (*)(void*);
using PfnFtNewFace       = int (*)(void*, const char*, long, FtFaceRec**);
using PfnFtDoneFace      = int (*)(FtFaceRec*);
using PfnFtSetCharSize   = int (*)(FtFaceRec*, long, long, unsigned int, unsigned int);
using PfnFtSetPixelSizes = int (*)(FtFaceRec*, unsigned int, unsigned int);
using PfnFtLoadChar      = int (*)(FtFaceRec*, unsigned long, int32_t);

struct FreeTypeRuntime {
    bool probed = false;
    bool available = false;
    void* dl_handle = nullptr;
    void* ft_library = nullptr;

    PfnFtInitFreeType  init_ft = nullptr;
    PfnFtDoneFreeType  done_ft = nullptr;
    PfnFtNewFace       new_face = nullptr;
    PfnFtDoneFace      done_face = nullptr;
    PfnFtSetCharSize   set_char_size = nullptr;
    PfnFtSetPixelSizes set_pixel_sizes = nullptr;
    PfnFtLoadChar      load_char = nullptr;

    FtFaceRec* regular_face = nullptr;
    FtFaceRec* bold_face = nullptr;
    FtFaceRec* mono_face = nullptr;
};

std::mutex g_ft_mu;
FreeTypeRuntime g_ft;

bool str_contains_icase(const std::string& hay, const char* needle) {
    if (!needle || needle[0] == '\0') return false;
    const size_t nlen = std::strlen(needle);
    if (hay.size() < nlen) return false;
    for (size_t i = 0; i + nlen <= hay.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < nlen; ++j) {
            unsigned char a = static_cast<unsigned char>(hay[i + j]);
            unsigned char b = static_cast<unsigned char>(needle[j]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

FtFaceRec* try_open_first_face_locked(const char* const* paths, size_t count) {
    if (!g_ft.ft_library || !g_ft.new_face) return nullptr;
    for (size_t i = 0; i < count; ++i) {
        FtFaceRec* face = nullptr;
        if (g_ft.new_face(g_ft.ft_library, paths[i], 0L, &face) == 0 && face) {
            return face;
        }
    }
    return nullptr;
}

void probe_freetype_locked() {
    if (g_ft.probed) return;
    g_ft.probed = true;

    const char* force_fb = std::getenv("BIR_CORETEXT_FORCE_FALLBACK");
    if (force_fb && force_fb[0] == '1' && force_fb[1] == '\0') {
        return;
    }

    static const char* const kLibCandidates[] = {
        "libfreetype.so",
        "libfreetype.so.6",
        "libfreetype.6.dylib",
        "/opt/homebrew/lib/libfreetype.6.dylib",
        "/usr/local/lib/libfreetype.6.dylib",
    };

    void* h = nullptr;
    for (const char* lib : kLibCandidates) {
        h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
        if (h) break;
    }
    if (!h) return;

    bool ok = true;
    ok &= load_dlsym(h, "FT_Init_FreeType", g_ft.init_ft);
    ok &= load_dlsym(h, "FT_Done_FreeType", g_ft.done_ft);
    ok &= load_dlsym(h, "FT_New_Face", g_ft.new_face);
    ok &= load_dlsym(h, "FT_Done_Face", g_ft.done_face);
    ok &= load_dlsym(h, "FT_Set_Char_Size", g_ft.set_char_size);
    ok &= load_dlsym(h, "FT_Set_Pixel_Sizes", g_ft.set_pixel_sizes);
    ok &= load_dlsym(h, "FT_Load_Char", g_ft.load_char);

    if (!ok || g_ft.init_ft(&g_ft.ft_library) != 0 || !g_ft.ft_library) {
        dlclose(h);
        g_ft.dl_handle = nullptr;
        g_ft.ft_library = nullptr;
        return;
    }

    g_ft.dl_handle = h;

    static const char* const kRegularFonts[] = {
        "/system/fonts/Roboto-Regular.ttf",
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/NotoSans-Regular.ttf",
        "/system/fonts/NotoSansCJK-Regular.ttc",
        "/system/fonts/DroidSans.ttf",
        "/usr/share/fonts/truetype/roboto/unhinted/RobotoTTF/Roboto-Regular.ttf",
        "/usr/share/fonts/truetype/roboto/Roboto-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/Roboto-Regular.ttf",
        "/usr/share/fonts/TTF/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Helvetica.ttc",
        "/System/Library/Fonts/SFNS.ttf",
    };
    static const char* const kBoldFonts[] = {
        "/system/fonts/Roboto-Bold.ttf",
        "/system/fonts/NotoSans-Bold.ttf",
        "/usr/share/fonts/truetype/roboto/unhinted/RobotoTTF/Roboto-Bold.ttf",
        "/usr/share/fonts/truetype/roboto/Roboto-Bold.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
    };
    static const char* const kMonoFonts[] = {
        "/system/fonts/DroidSansMono.ttf",
        "/system/fonts/RobotoMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
        "/System/Library/Fonts/Supplemental/Courier New.ttf",
    };

    g_ft.regular_face = try_open_first_face_locked(
        kRegularFonts, sizeof(kRegularFonts) / sizeof(kRegularFonts[0]));
    g_ft.bold_face = try_open_first_face_locked(
        kBoldFonts, sizeof(kBoldFonts) / sizeof(kBoldFonts[0]));
    g_ft.mono_face = try_open_first_face_locked(
        kMonoFonts, sizeof(kMonoFonts) / sizeof(kMonoFonts[0]));

    if (g_ft.regular_face || g_ft.bold_face || g_ft.mono_face) {
        g_ft.available = true;
    }
}

FtFaceRec* select_ft_face_locked(const std::string& font_name) {
    probe_freetype_locked();
    if (!g_ft.available) return nullptr;
    if ((str_contains_icase(font_name, "mono") ||
         str_contains_icase(font_name, "courier") ||
         str_contains_icase(font_name, "menlo")) &&
        g_ft.mono_face) {
        return g_ft.mono_face;
    }
    if ((str_contains_icase(font_name, "bold") ||
         str_contains_icase(font_name, "heavy") ||
         str_contains_icase(font_name, "black")) &&
        g_ft.bold_face) {
        return g_ft.bold_face;
    }
    if (g_ft.regular_face) return g_ft.regular_face;
    if (g_ft.bold_face) return g_ft.bold_face;
    return g_ft.mono_face;
}

bool set_ft_size_locked(FtFaceRec* face, double pt_size) {
    if (!face || !g_ft.set_char_size) return false;
    double clamped = std::clamp(pt_size, 1.0, 1024.0);
    long f26_6 = static_cast<long>(std::llround(clamped * 64.0));
    if (f26_6 < 64L) f26_6 = 64L;
    if (g_ft.set_char_size(face, 0L, f26_6, 72u, 72u) == 0) {
        return true;
    }
    unsigned int px = static_cast<unsigned int>(std::max(1.0, std::round(clamped)));
    return g_ft.set_pixel_sizes && g_ft.set_pixel_sizes(face, 0u, px) == 0;
}

void compute_fallback_font_metrics(double size, double& ascent, double& descent, double& leading) {
    ascent = size * 0.80;
    descent = size * 0.20;
    leading = 0.0;
}

void compute_font_metrics(const std::string& font_name, double size,
                          double& ascent, double& descent, double& leading) {
    std::lock_guard<std::mutex> lk(g_ft_mu);
    FtFaceRec* face = select_ft_face_locked(font_name);
    if (face && set_ft_size_locked(face, size) && face->size) {
        const FtSizeMetrics& m = face->size->metrics;
        double a = static_cast<double>(m.ascender) / 64.0;
        double d = static_cast<double>(-m.descender) / 64.0;
        double h = static_cast<double>(m.height) / 64.0;
        if (a > 0.0 && std::isfinite(a)) {
            ascent = a;
            descent = (d >= 0.0 && std::isfinite(d)) ? d : (size * 0.20);
            double lead = h - (ascent + descent);
            leading = (lead > 0.0 && std::isfinite(lead)) ? lead : 0.0;
            return;
        }
    }
    compute_fallback_font_metrics(size, ascent, descent, leading);
}

// ============================================================================
// Crisp Built-in 5x7 Full Printable ASCII Glyph Table (0x20 .. 0x7E)
// Bit 4 = leftmost column, bit 0 = rightmost column, 7 rows top-to-bottom.
// ============================================================================
const uint8_t* glyph_5x7_bitmap(uint32_t cp) {
    static const uint8_t kTofu[7] = {0x1F, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1F};
    static const uint8_t kAscii[95][7] = {
        {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' 0x20
        {0x04,0x04,0x04,0x04,0x04,0x00,0x04}, // '!' 0x21
        {0x0A,0x0A,0x0A,0x00,0x00,0x00,0x00}, // '"' 0x22
        {0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A}, // '#' 0x23
        {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04}, // '$' 0x24
        {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, // '%' 0x25
        {0x08,0x14,0x14,0x08,0x15,0x12,0x0D}, // '&' 0x26
        {0x06,0x04,0x08,0x00,0x00,0x00,0x00}, // ''' 0x27
        {0x02,0x04,0x08,0x08,0x08,0x04,0x02}, // '(' 0x28
        {0x08,0x04,0x02,0x02,0x02,0x04,0x08}, // ')' 0x29
        {0x00,0x04,0x15,0x0E,0x15,0x04,0x00}, // '*' 0x2A
        {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}, // '+' 0x2B
        {0x00,0x00,0x00,0x00,0x06,0x04,0x08}, // ',' 0x2C
        {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}, // '-' 0x2D
        {0x00,0x00,0x00,0x00,0x00,0x06,0x06}, // '.' 0x2E
        {0x01,0x01,0x02,0x04,0x08,0x10,0x10}, // '/' 0x2F
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // '0' 0x30
        {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // '1' 0x31
        {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, // '2' 0x32
        {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}, // '3' 0x33
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // '4' 0x34
        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // '5' 0x35
        {0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E}, // '6' 0x36
        {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // '7' 0x37
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // '8' 0x38
        {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // '9' 0x39
        {0x00,0x06,0x06,0x00,0x06,0x06,0x00}, // ':' 0x3A
        {0x00,0x06,0x06,0x00,0x06,0x04,0x08}, // ';' 0x3B
        {0x02,0x04,0x08,0x10,0x08,0x04,0x02}, // '<' 0x3C
        {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}, // '=' 0x3D
        {0x08,0x04,0x02,0x01,0x02,0x04,0x08}, // '>' 0x3E
        {0x0E,0x11,0x01,0x06,0x04,0x00,0x04}, // '?' 0x3F
        {0x0E,0x11,0x17,0x15,0x17,0x10,0x0E}, // '@' 0x40
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, // 'A' 0x41
        {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, // 'B' 0x42
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, // 'C' 0x43
        {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, // 'D' 0x44
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, // 'E' 0x45
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, // 'F' 0x46
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, // 'G' 0x47
        {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, // 'H' 0x48
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, // 'I' 0x49
        {0x07,0x02,0x02,0x02,0x12,0x12,0x0C}, // 'J' 0x4A
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, // 'K' 0x4B
        {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, // 'L' 0x4C
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, // 'M' 0x4D
        {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, // 'N' 0x4E
        {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, // 'O' 0x4F
        {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, // 'P' 0x50
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, // 'Q' 0x51
        {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, // 'R' 0x52
        {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, // 'S' 0x53
        {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, // 'T' 0x54
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, // 'U' 0x55
        {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, // 'V' 0x56
        {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, // 'W' 0x57
        {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, // 'X' 0x58
        {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, // 'Y' 0x59
        {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, // 'Z' 0x5A
        {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}, // '[' 0x5B
        {0x10,0x10,0x08,0x04,0x02,0x01,0x01}, // '\' 0x5C
        {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}, // ']' 0x5D
        {0x04,0x0A,0x11,0x00,0x00,0x00,0x00}, // '^' 0x5E
        {0x00,0x00,0x00,0x00,0x00,0x00,0x1F}, // '_' 0x5F
        {0x08,0x04,0x02,0x00,0x00,0x00,0x00}, // '`' 0x60
        {0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F}, // 'a' 0x61
        {0x10,0x10,0x1E,0x11,0x11,0x11,0x1E}, // 'b' 0x62
        {0x00,0x00,0x0E,0x11,0x10,0x11,0x0E}, // 'c' 0x63
        {0x01,0x01,0x0F,0x11,0x11,0x11,0x0F}, // 'd' 0x64
        {0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E}, // 'e' 0x65
        {0x06,0x08,0x1E,0x08,0x08,0x08,0x08}, // 'f' 0x66
        {0x00,0x0F,0x11,0x11,0x0F,0x01,0x0E}, // 'g' 0x67
        {0x10,0x10,0x1E,0x11,0x11,0x11,0x11}, // 'h' 0x68
        {0x04,0x00,0x0C,0x04,0x04,0x04,0x0E}, // 'i' 0x69
        {0x02,0x00,0x06,0x02,0x02,0x12,0x0C}, // 'j' 0x6A
        {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, // 'k' 0x6B
        {0x0C,0x04,0x04,0x04,0x04,0x04,0x0E}, // 'l' 0x6C
        {0x00,0x00,0x1A,0x15,0x15,0x11,0x11}, // 'm' 0x6D
        {0x00,0x00,0x1E,0x11,0x11,0x11,0x11}, // 'n' 0x6E
        {0x00,0x00,0x0E,0x11,0x11,0x11,0x0E}, // 'o' 0x6F
        {0x00,0x00,0x1E,0x11,0x11,0x1E,0x10}, // 'p' 0x70
        {0x00,0x00,0x0F,0x11,0x11,0x0F,0x01}, // 'q' 0x71
        {0x00,0x00,0x16,0x19,0x10,0x10,0x10}, // 'r' 0x72
        {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E}, // 's' 0x73
        {0x08,0x08,0x1E,0x08,0x08,0x09,0x06}, // 't' 0x74
        {0x00,0x00,0x11,0x11,0x11,0x13,0x0D}, // 'u' 0x75
        {0x00,0x00,0x11,0x11,0x11,0x0A,0x04}, // 'v' 0x76
        {0x00,0x00,0x11,0x11,0x15,0x15,0x0A}, // 'w' 0x77
        {0x00,0x00,0x11,0x0A,0x04,0x0A,0x11}, // 'x' 0x78
        {0x00,0x00,0x11,0x11,0x0F,0x01,0x0E}, // 'y' 0x79
        {0x00,0x00,0x1F,0x02,0x04,0x08,0x1F}, // 'z' 0x7A
        {0x02,0x04,0x04,0x08,0x04,0x04,0x02}, // '{' 0x7B
        {0x04,0x04,0x04,0x04,0x04,0x04,0x04}, // '|' 0x7C
        {0x08,0x04,0x04,0x02,0x04,0x04,0x08}, // '}' 0x7D
        {0x00,0x00,0x08,0x15,0x02,0x00,0x00}, // '~' 0x7E
    };
    if (cp >= 0x20u && cp <= 0x7Eu) {
        return kAscii[cp - 0x20u];
    }
    return kTofu;
}

// ============================================================================
// Attribute Dictionary Inspection Helpers (zero coupling to BirDictObj)
// ============================================================================
void* dict_lookup_cstr(void* dict, const char* key_cstr) {
    if (!dict || !key_cstr) return nullptr;
    BirStringObj tmp_key{{nullptr, 1000000, 1}, key_cstr};
    if (void* imp = bir_objc_lookup_imp(dict, "objectForKey:")) {
        auto fn = voidp_to_fn<void* (*)(void*, const char*, void*)>(imp);
        return fn(dict, "objectForKey:", &tmp_key);
    }
    auto cf_get = voidp_to_fn<const void* (*)(const void*, const void*)>(
        bir_resolve_cf_symbol("CFDictionaryGetValue"));
    if (cf_get) {
        return const_cast<void*>(cf_get(dict, &tmp_key));
    }
    return nullptr;
}

BirCTFontObj* extract_font_from_attrs(void* attrs_dict) {
    if (!attrs_dict) return nullptr;
    static const char* const kFontKeys[] = {
        "NSFont",
        "CTFont",
        "kCTFontAttributeName",
        "NSFontAttributeName",
        "font",
    };
    for (const char* k : kFontKeys) {
        void* v = dict_lookup_cstr(attrs_dict, k);
        if (!v) continue;
        auto* f = static_cast<BirCTFontObj*>(v);
        if (f->magic == kCTFontMagic) return f;
    }
    return nullptr;
}

ColorRGBA extract_color_from_attrs(void* attrs_dict) {
    ColorRGBA res{};
    if (!attrs_dict) return res;

    if (void* from_ctx = dict_lookup_cstr(attrs_dict, "CTForegroundColorFromContext")) {
        if (void* imp = bir_objc_lookup_imp(from_ctx, "intValue")) {
            auto fn = voidp_to_fn<int32_t (*)(void*, const char*)>(imp);
            if (fn(from_ctx, "intValue") != 0) {
                res.from_context = true;
            }
        }
    }

    static const char* const kColorKeys[] = {
        "CTForegroundColor",
        "NSColor",
        "kCTForegroundColorAttributeName",
        "NSForegroundColorAttributeName",
        "color",
    };
    for (const char* k : kColorKeys) {
        void* v = dict_lookup_cstr(attrs_dict, k);
        if (!v) continue;
        auto* hdr = static_cast<ObjcObject*>(v);
        if (hdr->kind == 2u || (hdr->isa && hdr->isa->name == "UIColor")) {
            auto* c = static_cast<BirColorObj*>(v);
            res.r = std::clamp(static_cast<double>(c->r), 0.0, 1.0);
            res.g = std::clamp(static_cast<double>(c->g), 0.0, 1.0);
            res.b = std::clamp(static_cast<double>(c->b), 0.0, 1.0);
            res.a = std::clamp(static_cast<double>(c->a), 0.0, 1.0);
            res.has_explicit = true;
            break;
        }
    }
    return res;
}

// ============================================================================
// CoreGraphics Function Table (resolved exclusively via bir_resolve_cg_symbol)
// ============================================================================
using PfnCgSetRgbFill = void (*)(void*, double, double, double, double);
using PfnCgFillRect   = void (*)(void*, double, double, double, double);
using PfnCgSaveGState = void (*)(void*);
using PfnCgRestGState = void (*)(void*);

struct CgDrawApi {
    PfnCgSetRgbFill set_rgb_fill = nullptr;
    PfnCgFillRect   fill_rect = nullptr;
    PfnCgSaveGState save_gstate = nullptr;
    PfnCgRestGState restore_gstate = nullptr;
};

CgDrawApi resolve_cg_draw_api() {
    CgDrawApi api{};
    api.set_rgb_fill = voidp_to_fn<PfnCgSetRgbFill>(bir_resolve_cg_symbol("CGContextSetRGBFillColor"));
    api.fill_rect = voidp_to_fn<PfnCgFillRect>(bir_resolve_cg_symbol("CGContextFillRect"));
    api.save_gstate = voidp_to_fn<PfnCgSaveGState>(bir_resolve_cg_symbol("CGContextSaveGState"));
    api.restore_gstate = voidp_to_fn<PfnCgRestGState>(bir_resolve_cg_symbol("CGContextRestoreGState"));
    return api;
}

// ============================================================================
// NSAttributedString & NSMutableAttributedString Objective-C Methods
// ============================================================================
void* imp_NSAttrStr_alloc(void* cls, const char*) {
    auto* obj = static_cast<BirAttrStringObj*>(std::calloc(1, sizeof(BirAttrStringObj)));
    if (!obj) return nullptr;
    obj->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_nsattrstr_cls;
    obj->hdr.refcount = 1;
    obj->hdr.kind = 0;
    obj->magic = kAttrStrMagic;
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        g_attr_states[obj] = AttrStringState{};
    }
    return obj;
}

void* imp_NSAttrStr_init(void* self, const char*) {
    if (!self) return nullptr;
    auto* obj = static_cast<BirAttrStringObj*>(self);
    obj->magic = kAttrStrMagic;
    std::lock_guard<std::mutex> lk(g_state_mu);
    auto& st = g_attr_states[self];
    st.text.clear();
    st.attributes_dict = nullptr;
    st.direct_font = nullptr;
    st.direct_color = ColorRGBA{};
    return self;
}

void* imp_NSAttrStr_new(void* cls, const char*) {
    return imp_NSAttrStr_init(imp_NSAttrStr_alloc(cls, "alloc"), "init");
}

void* imp_NSAttrStr_initWithString(void* self, const char*, void* ns_str) {
    if (!self) return nullptr;
    auto* obj = static_cast<BirAttrStringObj*>(self);
    obj->magic = kAttrStrMagic;
    std::string txt = ns_str ? std::string(nsstring_to_cstr(ns_str)) : std::string();
    std::lock_guard<std::mutex> lk(g_state_mu);
    AttrStringState& st = g_attr_states[self];
    st.text = std::move(txt);
    st.attributes_dict = nullptr;
    st.direct_font = nullptr;
    st.direct_color = ColorRGBA{};
    return self;
}

void* imp_NSAttrStr_initWithStringAttrs(void* self, const char*, void* ns_str, void* attrs_dict) {
    if (!self) return nullptr;
    auto* obj = static_cast<BirAttrStringObj*>(self);
    obj->magic = kAttrStrMagic;
    std::string txt = ns_str ? std::string(nsstring_to_cstr(ns_str)) : std::string();
    BirCTFontObj* font = extract_font_from_attrs(attrs_dict);
    ColorRGBA col = extract_color_from_attrs(attrs_dict);
    std::lock_guard<std::mutex> lk(g_state_mu);
    AttrStringState& st = g_attr_states[self];
    st.text = std::move(txt);
    if (attrs_dict) bir::objc_rt_retain(attrs_dict);
    st.attributes_dict = attrs_dict;
    st.direct_font = font;
    st.direct_color = col;
    return self;
}

void* imp_NSAttrStr_string(void* self, const char*) {
    std::string txt;
    if (self) {
        std::lock_guard<std::mutex> lk(g_state_mu);
        auto it = g_attr_states.find(self);
        if (it != g_attr_states.end()) txt = it->second.text;
    }
    return make_nsstring(txt);
}

uint64_t imp_NSAttrStr_length(void* self, const char*) {
    if (!self) return 0u;
    std::lock_guard<std::mutex> lk(g_state_mu);
    auto it = g_attr_states.find(self);
    return (it != g_attr_states.end()) ? static_cast<uint64_t>(it->second.text.size()) : 0u;
}

void* imp_NSAttrStr_attrsAtIndex(void* self, const char*, uint64_t, BirRange* eff_range) {
    void* dict = nullptr;
    uint64_t len = 0u;
    if (self) {
        std::lock_guard<std::mutex> lk(g_state_mu);
        auto it = g_attr_states.find(self);
        if (it != g_attr_states.end()) {
            dict = it->second.attributes_dict;
            len = static_cast<uint64_t>(it->second.text.size());
        }
    }
    if (eff_range) {
        eff_range->location = 0u;
        eff_range->length = len;
    }
    return dict;
}

void* imp_NSAttrStr_attrAtIndex(void* self, const char*, void* attr_name, uint64_t, BirRange* eff_range) {
    void* dict = imp_NSAttrStr_attrsAtIndex(self, "attributesAtIndex:effectiveRange:", 0u, eff_range);
    if (!dict || !attr_name) return nullptr;
    return dict_lookup_cstr(dict, nsstring_to_cstr(attr_name));
}

int imp_NSAttrStr_isEqual(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !other) return 0;
    std::lock_guard<std::mutex> lk(g_state_mu);
    auto it1 = g_attr_states.find(self);
    auto it2 = g_attr_states.find(other);
    if (it1 == g_attr_states.end() || it2 == g_attr_states.end()) return 0;
    return (it1->second.text == it2->second.text) ? 1 : 0;
}

void* imp_NSAttrStr_copy(void* self, const char*) {
    if (!self) return nullptr;
    AttrStringState snap;
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        auto it = g_attr_states.find(self);
        if (it != g_attr_states.end()) snap = it->second;
    }
    void* dup = imp_NSAttrStr_alloc(g_nsattrstr_cls, "alloc");
    if (dup) {
        std::lock_guard<std::mutex> lk(g_state_mu);
        g_attr_states[dup] = std::move(snap);
    }
    return dup;
}

void* imp_NSAttrStr_copyWithZone(void* self, const char*, void*) {
    return imp_NSAttrStr_copy(self, "copy");
}

void imp_NSMutAttrStr_append(void* self, const char*, void* other) {
    if (!self || !other) return;
    std::lock_guard<std::mutex> lk(g_state_mu);
    auto it_other = g_attr_states.find(other);
    if (it_other != g_attr_states.end()) {
        g_attr_states[self].text += it_other->second.text;
    }
}

// ============================================================================
// CoreText C API Implementation
// ============================================================================
void* ct_FontCreateWithName(const void* cf_name, double size, const void* /*matrix*/) {
    if (!std::isfinite(size) || size <= 0.0) {
        size = kDefaultFontSize;
    }
    const char* raw_name = cf_name ? nsstring_to_cstr(cf_name) : nullptr;
    std::string fname = (raw_name && raw_name[0] != '\0') ? std::string(raw_name) : std::string("Helvetica");

    auto* f = static_cast<BirCTFontObj*>(std::calloc(1, sizeof(BirCTFontObj)));
    if (!f) return nullptr;
    f->hdr.isa = g_ctfont_cls;
    f->hdr.refcount = 1;
    f->hdr.kind = 0;
    f->magic = kCTFontMagic;
    f->size = size;

    size_t copy_len = std::min(fname.size(), sizeof(f->name) - 1u);
    std::memcpy(f->name, fname.data(), copy_len);
    f->name[copy_len] = '\0';

    compute_font_metrics(fname, size, f->ascent, f->descent, f->leading);
    return f;
}

double ct_FontGetSize(const void* font) {
    if (!font) return 0.0;
    auto* f = static_cast<const BirCTFontObj*>(font);
    if (f->magic != kCTFontMagic) return 0.0;
    return f->size;
}

double ct_FontGetAscent(const void* font) {
    if (!font) return 0.0;
    auto* f = static_cast<const BirCTFontObj*>(font);
    if (f->magic != kCTFontMagic) return 0.0;
    return f->ascent;
}

double ct_FontGetDescent(const void* font) {
    if (!font) return 0.0;
    auto* f = static_cast<const BirCTFontObj*>(font);
    if (f->magic != kCTFontMagic) return 0.0;
    return f->descent;
}

double ct_FontGetLeading(const void* font) {
    if (!font) return 0.0;
    auto* f = static_cast<const BirCTFontObj*>(font);
    if (f->magic != kCTFontMagic) return 0.0;
    return f->leading;
}

void* ct_FontCopyName(const void* font) {
    if (!font) return make_nsstring("");
    auto* f = static_cast<const BirCTFontObj*>(font);
    if (f->magic != kCTFontMagic) return make_nsstring("");
    return make_nsstring(f->name);
}

void* ct_FontCreateUIFontForLanguage(uint32_t /*uiType*/, double size, const void* /*language*/) {
    return ct_FontCreateWithName(nullptr, size > 0.0 ? size : kDefaultFontSize, nullptr);
}

void* cf_AttributedStringCreate(const void* /*alloc*/, const void* cf_str, const void* cf_attrs) {
    void* obj = imp_NSAttrStr_alloc(g_nsattrstr_cls, "alloc");
    return imp_NSAttrStr_initWithStringAttrs(
        obj, "initWithString:attributes:",
        const_cast<void*>(cf_str), const_cast<void*>(cf_attrs));
}

const void* cf_AttributedStringGetString(const void* attr_str) {
    return imp_NSAttrStr_string(const_cast<void*>(attr_str), "string");
}

int64_t cf_AttributedStringGetLength(const void* attr_str) {
    return static_cast<int64_t>(imp_NSAttrStr_length(const_cast<void*>(attr_str), "length"));
}

void measure_line_state(CTLineState& ls) {
    ls.codepoints = decode_utf8(ls.text);
    ls.used_freetype = false;

    {
        std::lock_guard<std::mutex> lk(g_ft_mu);
        FtFaceRec* face = select_ft_face_locked(ls.font_name);
        if (face && set_ft_size_locked(face, ls.font_size) && face->size && g_ft.load_char) {
            const FtSizeMetrics& m = face->size->metrics;
            double a = static_cast<double>(m.ascender) / 64.0;
            double d = static_cast<double>(-m.descender) / 64.0;
            double h = static_cast<double>(m.height) / 64.0;
            if (a > 0.0 && std::isfinite(a)) {
                ls.ascent = a;
                ls.descent = (d >= 0.0 && std::isfinite(d)) ? d : (ls.font_size * 0.20);
                double lead = h - (ls.ascent + ls.descent);
                ls.leading = (lead > 0.0 && std::isfinite(lead)) ? lead : 0.0;

                double total_w = 0.0;
                bool all_ok = true;
                for (uint32_t cp : ls.codepoints) {
                    if (g_ft.load_char(face, static_cast<unsigned long>(cp), kFtLoadDefault) == 0 &&
                        face->glyph) {
                        double adv = static_cast<double>(face->glyph->advance.x) / 64.0;
                        if (adv < 0.0 || !std::isfinite(adv)) adv = ls.font_size * (6.0 / 7.0);
                        total_w += adv;
                    } else {
                        all_ok = false;
                        break;
                    }
                }
                if (all_ok) {
                    ls.width = total_w;
                    ls.used_freetype = true;
                    return;
                }
            }
        }
    }

    // Crisp built-in 5x7 fallback metrics: 7 units cap height, 6 units advance (5 glyph + 1 spacing)
    compute_fallback_font_metrics(ls.font_size, ls.ascent, ls.descent, ls.leading);
    const double unit = ls.font_size / 7.0;
    ls.width = static_cast<double>(ls.codepoints.size()) * 6.0 * unit;
}

void* ct_LineCreateWithAttributedString(const void* attr_str) {
    auto* line = static_cast<BirCTLineObj*>(std::calloc(1, sizeof(BirCTLineObj)));
    if (!line) return nullptr;
    line->hdr.isa = g_ctline_cls;
    line->hdr.refcount = 1;
    line->hdr.kind = 0;
    line->magic = kCTLineMagic;

    CTLineState ls{};
    ls.font_name = "Helvetica";
    ls.font_size = kDefaultFontSize;

    if (attr_str) {
        bool found_attr = false;
        AttrStringState snap{};
        {
            std::lock_guard<std::mutex> lk(g_state_mu);
            auto it = g_attr_states.find(attr_str);
            if (it != g_attr_states.end()) {
                snap = it->second;
                found_attr = true;
            }
        }

        if (found_attr) {
            ls.text = snap.text;
            BirCTFontObj* font = snap.direct_font ? snap.direct_font : extract_font_from_attrs(snap.attributes_dict);
            if (font && font->magic == kCTFontMagic) {
                ls.font_size = font->size;
                if (font->name[0] != '\0') ls.font_name = font->name;
            }
            if (snap.direct_color.has_explicit || snap.direct_color.from_context) {
                ls.color = snap.direct_color;
            } else if (snap.attributes_dict) {
                ls.color = extract_color_from_attrs(snap.attributes_dict);
            }
        } else {
            // Gracefully accept a plain NSString/CFString if passed directly
            auto* hdr = static_cast<const ObjcObject*>(attr_str);
            if (hdr->kind == 1u ||
                (hdr->isa && (hdr->isa->name == "NSString" || hdr->isa->name == "NSConstantString"))) {
                ls.text = nsstring_to_cstr(attr_str);
            }
        }
    }

    measure_line_state(ls);
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        g_line_states[line] = std::move(ls);
    }
    return line;
}

double ct_LineGetTypographicBounds(const void* line, double* ascent, double* descent, double* leading) {
    if (ascent) *ascent = 0.0;
    if (descent) *descent = 0.0;
    if (leading) *leading = 0.0;
    if (!line) return 0.0;

    auto* l = static_cast<const BirCTLineObj*>(line);
    if (l->magic != kCTLineMagic) return 0.0;

    std::lock_guard<std::mutex> lk(g_state_mu);
    auto it = g_line_states.find(line);
    if (it == g_line_states.end()) return 0.0;

    const CTLineState& ls = it->second;
    if (ascent) *ascent = ls.ascent;
    if (descent) *descent = ls.descent;
    if (leading) *leading = ls.leading;
    return ls.width;
}

int64_t ct_LineGetGlyphCount(const void* line) {
    if (!line) return 0;
    auto* l = static_cast<const BirCTLineObj*>(line);
    if (l->magic != kCTLineMagic) return 0;
    std::lock_guard<std::mutex> lk(g_state_mu);
    auto it = g_line_states.find(line);
    return (it != g_line_states.end()) ? static_cast<int64_t>(it->second.codepoints.size()) : 0;
}

// ============================================================================
// Hybrid Glyph Rasterization via CoreGraphics C API (ZERO BirCGContext coupling)
// ============================================================================
void draw_5x7_fallback(const CTLineState& ls, void* ctx, const CgDrawApi& cg) {
    const double unit = ls.font_size / 7.0;
    const double advance = 6.0 * unit;

    if (cg.save_gstate) cg.save_gstate(ctx);
    if (!ls.color.from_context) {
        cg.set_rgb_fill(ctx, ls.color.r, ls.color.g, ls.color.b, ls.color.a);
    }

    double pen_x = 0.0;
    for (uint32_t cp : ls.codepoints) {
        const uint8_t* bits = glyph_5x7_bitmap(cp);
        for (int row = 0; row < 7; ++row) {
            const uint8_t row_mask = bits[row];
            if (row_mask == 0u) continue;
            const double y0 = std::floor(static_cast<double>(row) * unit);
            const double y1 = std::floor(static_cast<double>(row + 1) * unit);
            const double rh = std::max(1.0, y1 - y0);

            int col = 0;
            while (col < 5) {
                if ((row_mask & static_cast<uint8_t>(1u << (4 - col))) == 0u) {
                    ++col;
                    continue;
                }
                int run_end = col + 1;
                while (run_end < 5 &&
                       (row_mask & static_cast<uint8_t>(1u << (4 - run_end))) != 0u) {
                    ++run_end;
                }
                const double x0 = std::floor(pen_x + static_cast<double>(col) * unit);
                const double x1 = std::floor(pen_x + static_cast<double>(run_end) * unit);
                const double rw = std::max(static_cast<double>(run_end - col), x1 - x0);
                cg.fill_rect(ctx, x0, y0, rw, rh);
                col = run_end;
            }
        }
        pen_x += advance;
    }

    if (cg.restore_gstate) cg.restore_gstate(ctx);
}

bool try_draw_freetype(const CTLineState& ls, void* ctx, const CgDrawApi& cg) {
    std::lock_guard<std::mutex> lk(g_ft_mu);
    FtFaceRec* face = select_ft_face_locked(ls.font_name);
    if (!face || !set_ft_size_locked(face, ls.font_size) || !g_ft.load_char) {
        return false;
    }

    const double baseline_y = std::ceil(ls.ascent);
    double pen_x = 0.0;
    int last_cov = -1;
    bool drew_any_or_spaces = false;

    if (cg.save_gstate) cg.save_gstate(ctx);

    for (uint32_t cp : ls.codepoints) {
        if (g_ft.load_char(face, static_cast<unsigned long>(cp), kFtLoadRender) != 0 || !face->glyph) {
            if (cg.restore_gstate) cg.restore_gstate(ctx);
            return false;
        }
        drew_any_or_spaces = true;

        const FtGlyphSlotRec* slot = face->glyph;
        const FtBitmap& bmp = slot->bitmap;
        const double gx0 = std::round(pen_x) + static_cast<double>(slot->bitmap_left);
        const double gy0 = baseline_y - static_cast<double>(slot->bitmap_top);

        if (bmp.buffer && bmp.width > 0u && bmp.rows > 0u) {
            const int abs_pitch = (bmp.pitch >= 0) ? bmp.pitch : -bmp.pitch;
            for (unsigned int r = 0u; r < bmp.rows; ++r) {
                const unsigned int src_row = (bmp.pitch >= 0) ? r : (bmp.rows - 1u - r);
                const unsigned char* row_ptr =
                    bmp.buffer + static_cast<size_t>(src_row) * static_cast<size_t>(abs_pitch);

                unsigned int c = 0u;
                while (c < bmp.width) {
                    int cov = 0;
                    if (bmp.pixel_mode == kFtPixelModeGray) {
                        cov = static_cast<int>(row_ptr[c]);
                    } else if (bmp.pixel_mode == kFtPixelModeMono) {
                        cov = ((row_ptr[c >> 3u] & (0x80u >> (c & 7u))) != 0u) ? 255 : 0;
                    } else {
                        cov = static_cast<int>(row_ptr[c]);
                    }

                    if (cov == 0) {
                        ++c;
                        continue;
                    }

                    unsigned int run_end = c + 1u;
                    while (run_end < bmp.width) {
                        int next_cov = 0;
                        if (bmp.pixel_mode == kFtPixelModeGray) {
                            next_cov = static_cast<int>(row_ptr[run_end]);
                        } else if (bmp.pixel_mode == kFtPixelModeMono) {
                            next_cov = ((row_ptr[run_end >> 3u] & (0x80u >> (run_end & 7u))) != 0u) ? 255 : 0;
                        } else {
                            next_cov = static_cast<int>(row_ptr[run_end]);
                        }
                        if (next_cov != cov) break;
                        ++run_end;
                    }

                    if (cov != last_cov) {
                        const double alpha = ls.color.a * (static_cast<double>(cov) / 255.0);
                        cg.set_rgb_fill(ctx, ls.color.r, ls.color.g, ls.color.b, alpha);
                        last_cov = cov;
                    }
                    cg.fill_rect(ctx,
                                 gx0 + static_cast<double>(c),
                                 gy0 + static_cast<double>(r),
                                 static_cast<double>(run_end - c),
                                 1.0);
                    c = run_end;
                }
            }
        }

        double adv = static_cast<double>(slot->advance.x) / 64.0;
        if (adv < 0.0 || !std::isfinite(adv)) adv = ls.font_size * (6.0 / 7.0);
        pen_x += adv;
    }

    if (cg.restore_gstate) cg.restore_gstate(ctx);
    return drew_any_or_spaces || ls.codepoints.empty();
}

void ct_LineDraw(const void* line, void* cg_ctx) {
    if (!line || !cg_ctx) return;
    auto* l = static_cast<const BirCTLineObj*>(line);
    if (l->magic != kCTLineMagic) return;

    CTLineState ls{};
    {
        std::lock_guard<std::mutex> lk(g_state_mu);
        auto it = g_line_states.find(line);
        if (it == g_line_states.end()) return;
        ls = it->second;
    }
    if (ls.codepoints.empty()) return;

    CgDrawApi cg = resolve_cg_draw_api();
    if (!cg.set_rgb_fill || !cg.fill_rect) return;

    if (ls.used_freetype && !ls.color.from_context) {
        if (try_draw_freetype(ls, cg_ctx, cg)) {
            return;
        }
    }
    draw_5x7_fallback(ls, cg_ctx, cg);
}

} // namespace

void register_coretext_classes() {
    auto* ns_obj = objc_register_builtin_class("NSObject", nullptr);
    auto* ns_str = lookup_objc_class("NSString");
    if (ns_str) {
        g_str_font_attr.hdr.isa = ns_str;
        g_str_fg_color_attr.hdr.isa = ns_str;
        g_str_fg_from_ctx_attr.hdr.isa = ns_str;
        g_str_ns_fg_color_attr.hdr.isa = ns_str;
    }

    g_nsattrstr_cls = objc_register_builtin_class("NSAttributedString", ns_obj);
    objc_add_class_method(g_nsattrstr_cls, "alloc", fn_to_voidp(&imp_NSAttrStr_alloc));
    objc_add_class_method(g_nsattrstr_cls, "new", fn_to_voidp(&imp_NSAttrStr_new));
    objc_add_instance_method(g_nsattrstr_cls, "init", fn_to_voidp(&imp_NSAttrStr_init));
    objc_add_instance_method(g_nsattrstr_cls, "initWithString:", fn_to_voidp(&imp_NSAttrStr_initWithString));
    objc_add_instance_method(g_nsattrstr_cls, "initWithString:attributes:",
                             fn_to_voidp(&imp_NSAttrStr_initWithStringAttrs));
    objc_add_instance_method(g_nsattrstr_cls, "string", fn_to_voidp(&imp_NSAttrStr_string));
    objc_add_instance_method(g_nsattrstr_cls, "length", fn_to_voidp(&imp_NSAttrStr_length));
    objc_add_instance_method(g_nsattrstr_cls, "attributesAtIndex:effectiveRange:",
                             fn_to_voidp(&imp_NSAttrStr_attrsAtIndex));
    objc_add_instance_method(g_nsattrstr_cls, "attribute:atIndex:effectiveRange:",
                             fn_to_voidp(&imp_NSAttrStr_attrAtIndex));
    objc_add_instance_method(g_nsattrstr_cls, "isEqualToAttributedString:",
                             fn_to_voidp(&imp_NSAttrStr_isEqual));
    objc_add_instance_method(g_nsattrstr_cls, "copy", fn_to_voidp(&imp_NSAttrStr_copy));
    objc_add_instance_method(g_nsattrstr_cls, "copyWithZone:", fn_to_voidp(&imp_NSAttrStr_copyWithZone));

    g_nsmutattrstr_cls = objc_register_builtin_class("NSMutableAttributedString", g_nsattrstr_cls);
    objc_add_class_method(g_nsmutattrstr_cls, "alloc", fn_to_voidp(&imp_NSAttrStr_alloc));
    objc_add_class_method(g_nsmutattrstr_cls, "new", fn_to_voidp(&imp_NSAttrStr_new));
    objc_add_instance_method(g_nsmutattrstr_cls, "appendAttributedString:",
                             fn_to_voidp(&imp_NSMutAttrStr_append));

    g_ctfont_cls = objc_register_builtin_class("CTFont", ns_obj);
    g_ctline_cls = objc_register_builtin_class("CTLine", ns_obj);
}

} // namespace bir

extern "C" void* bir_resolve_coretext_symbol(const char* sym) {
    if (!sym) return nullptr;
    if (sym[0] == '_') ++sym;

    if (std::strcmp(sym, "CTFontCreateWithName") == 0)
        return bir::fn_to_voidp(&bir::ct_FontCreateWithName);
    if (std::strcmp(sym, "CTFontGetSize") == 0)
        return bir::fn_to_voidp(&bir::ct_FontGetSize);
    if (std::strcmp(sym, "CTFontGetAscent") == 0)
        return bir::fn_to_voidp(&bir::ct_FontGetAscent);
    if (std::strcmp(sym, "CTFontGetDescent") == 0)
        return bir::fn_to_voidp(&bir::ct_FontGetDescent);
    if (std::strcmp(sym, "CTFontGetLeading") == 0)
        return bir::fn_to_voidp(&bir::ct_FontGetLeading);
    if (std::strcmp(sym, "CTFontCopyFullName") == 0)
        return bir::fn_to_voidp(&bir::ct_FontCopyName);
    if (std::strcmp(sym, "CTFontCopyFamilyName") == 0)
        return bir::fn_to_voidp(&bir::ct_FontCopyName);
    if (std::strcmp(sym, "CTFontCreateUIFontForLanguage") == 0)
        return bir::fn_to_voidp(&bir::ct_FontCreateUIFontForLanguage);

    if (std::strcmp(sym, "CTLineCreateWithAttributedString") == 0)
        return bir::fn_to_voidp(&bir::ct_LineCreateWithAttributedString);
    if (std::strcmp(sym, "CTLineGetTypographicBounds") == 0)
        return bir::fn_to_voidp(&bir::ct_LineGetTypographicBounds);
    if (std::strcmp(sym, "CTLineDraw") == 0)
        return bir::fn_to_voidp(&bir::ct_LineDraw);
    if (std::strcmp(sym, "CTLineGetGlyphCount") == 0)
        return bir::fn_to_voidp(&bir::ct_LineGetGlyphCount);

    if (std::strcmp(sym, "CFAttributedStringCreate") == 0)
        return bir::fn_to_voidp(&bir::cf_AttributedStringCreate);
    if (std::strcmp(sym, "CFAttributedStringGetString") == 0)
        return bir::fn_to_voidp(&bir::cf_AttributedStringGetString);
    if (std::strcmp(sym, "CFAttributedStringGetLength") == 0)
        return bir::fn_to_voidp(&bir::cf_AttributedStringGetLength);

    if (std::strcmp(sym, "kCTFontAttributeName") == 0)
        return &bir::g_kCTFontAttributeName;
    if (std::strcmp(sym, "kCTForegroundColorAttributeName") == 0)
        return &bir::g_kCTForegroundColorAttributeName;
    if (std::strcmp(sym, "kCTForegroundColorFromContextAttributeName") == 0)
        return &bir::g_kCTForegroundColorFromContextAttributeName;
    if (std::strcmp(sym, "NSFontAttributeName") == 0)
        return &bir::g_NSFontAttributeName;
    if (std::strcmp(sym, "NSForegroundColorAttributeName") == 0)
        return &bir::g_NSForegroundColorAttributeName;

    return nullptr;
}
