// Foundation Formatters, Calendar, Scanner & Sandboxed NSFileHandle 洁净室实现：
// - NSDateFormatter（yyyy/MM/dd/HH/mm/ss 真实 gmtime_r/localtime_r 格式化与 yyyy-MM-dd 解析）
// - NSNumberFormatter（支持 NoStyle/Decimal/Currency/Percent/Scientific 与可配置小数精度）
// - NSDateComponents & NSCalendar（+currentCalendar, -components:fromDate:, -dateFromComponents:）
// - NSScanner（+scannerWithString:, -scanInt:, -scanDouble:, -scanString:intoString:, -isAtEnd, -scanLocation）
// - NSFileHandle（所有路径强制经 bir::translate_darwin_path 沙箱重映射）
#include "bir/darwin.h"
#include "bir/objc.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace bir {

// 与 foundation.cc / foundation_ext.cc 保持严格一致的对象内存布局
struct BirNumberObj { ObjcObject hdr; double val = 0.0; };
struct BirDataObj   { ObjcObject hdr; std::vector<uint8_t> bytes; };
struct BirDateObj   { ObjcObject hdr; double unix_sec = 0.0; };

namespace {

// NSNumberFormatterStyle 常量（对齐 Apple Foundation）
constexpr uint64_t kNumStyleNo         = 0u;
constexpr uint64_t kNumStyleDecimal    = 1u;
constexpr uint64_t kNumStyleCurrency   = 2u;
constexpr uint64_t kNumStylePercent    = 3u;
constexpr uint64_t kNumStyleScientific = 4u;

struct BirDateFormatterObj {
    ObjcObject hdr;
    std::string date_format = "yyyy-MM-dd HH:mm:ss";
    bool use_utc = true;
    uint64_t date_style = 0u;
    uint64_t time_style = 0u;
};

struct BirNumberFormatterObj {
    ObjcObject hdr;
    uint64_t number_style = kNumStyleNo;
    uint64_t min_fraction_digits = 0u;
    uint64_t max_fraction_digits = 0u;
    bool min_fraction_explicit = false;
    bool max_fraction_explicit = false;
    bool uses_grouping_separator = false;
    bool grouping_explicit = false;
};

struct BirDateComponentsObj {
    ObjcObject hdr;
    int64_t year = 0;
    int64_t month = 0;
    int64_t day = 0;
    int64_t hour = 0;
    int64_t minute = 0;
    int64_t second = 0;
    int64_t weekday = 0; // Apple 语义：1 = Sunday .. 7 = Saturday
};

struct BirCalendarObj {
    ObjcObject hdr;
    std::string identifier = "gregorian";
    bool use_utc = true;
};

struct BirScannerObj {
    ObjcObject hdr;
    std::string text;
    size_t location = 0u;
    bool case_sensitive = false;
    bool skip_whitespace = true;
};

struct BirFileHandleObj {
    ObjcObject hdr;
    int fd = -1;
};

static_assert(sizeof(BirDateFormatterObj) >= sizeof(ObjcObject),
              "BirDateFormatterObj must begin with ObjcObject");
static_assert(sizeof(BirNumberFormatterObj) >= sizeof(ObjcObject),
              "BirNumberFormatterObj must begin with ObjcObject");
static_assert(sizeof(BirDateComponentsObj) >= sizeof(ObjcObject),
              "BirDateComponentsObj must begin with ObjcObject");
static_assert(sizeof(BirCalendarObj) >= sizeof(ObjcObject),
              "BirCalendarObj must begin with ObjcObject");
static_assert(sizeof(BirScannerObj) >= sizeof(ObjcObject),
              "BirScannerObj must begin with ObjcObject");
static_assert(sizeof(BirFileHandleObj) >= sizeof(ObjcObject),
              "BirFileHandleObj must begin with ObjcObject");

ObjcClass* g_date_fmt_cls = nullptr;
ObjcClass* g_num_fmt_cls = nullptr;
ObjcClass* g_date_comp_cls = nullptr;
ObjcClass* g_calendar_cls = nullptr;
ObjcClass* g_scanner_cls = nullptr;
ObjcClass* g_file_handle_cls = nullptr;
BirCalendarObj* g_current_calendar = nullptr;

// ---- 通用 ObjC 对象构造辅助 ----

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* cls = get_cls("NSString");
    if (!cls) return nullptr;
    auto* o = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (o) o->text = s;
    return o;
}

void* make_nsnumber(double v) {
    auto* n = new BirNumberObj();
    n->hdr.isa = get_cls("NSNumber");
    n->hdr.refcount = 1;
    n->val = v;
    return n;
}

void* make_nsdate(double unix_sec) {
    auto* d = new BirDateObj();
    d->hdr.isa = get_cls("NSDate");
    d->hdr.refcount = 1;
    d->unix_sec = unix_sec;
    return d;
}

void* make_nsdata(std::vector<uint8_t>&& bytes) {
    auto* d = new BirDataObj();
    d->hdr.isa = get_cls("NSData");
    d->hdr.refcount = 1;
    d->bytes = std::move(bytes);
    return d;
}

// ---- 日历与时间分解辅助 ----

bool is_leap_year(int64_t y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int days_in_month(int64_t y, int m) {
    static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 0;
    if (m == 2 && is_leap_year(y)) return 29;
    return kDays[m - 1];
}

// Howard Hinnant 公历转 Unix 纪元天数（线程安全、不依赖非标准 timegm）
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= (m <= 2u) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned mp = (m > 2u) ? (m - 3u) : (m + 9u);
    const unsigned doy = (153u * mp + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

bool decompose_unix_time(double unix_sec, bool use_utc, struct tm& out_tm) {
    if (!std::isfinite(unix_sec)) return false;
    time_t sec = static_cast<time_t>(std::floor(unix_sec));
    if (use_utc) {
        return gmtime_r(&sec, &out_tm) != nullptr;
    }
    return localtime_r(&sec, &out_tm) != nullptr;
}

bool compose_unix_time(int64_t year, int month, int day,
                       int hour, int minute, int second,
                       bool use_utc, double& out_unix_sec) {
    if (month < 1 || month > 12) return false;
    int max_day = days_in_month(year, month);
    if (day < 1 || day > max_day) return false;
    if (hour < 0 || hour > 23) return false;
    if (minute < 0 || minute > 59) return false;
    if (second < 0 || second > 59) return false;

    if (use_utc) {
        int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
        int64_t total_sec = days * 86400 +
                            static_cast<int64_t>(hour) * 3600 +
                            static_cast<int64_t>(minute) * 60 +
                            static_cast<int64_t>(second);
        out_unix_sec = static_cast<double>(total_sec);
        return true;
    }

    struct tm t{};
    t.tm_year = static_cast<int>(year - 1900);
    t.tm_mon = month - 1;
    t.tm_mday = day;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = second;
    t.tm_isdst = -1;
    time_t local_sec = mktime(&t);
    if (local_sec == static_cast<time_t>(-1)) return false;
    out_unix_sec = static_cast<double>(local_sec);
    return true;
}

void append_padded(std::string& out, int width, int val) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%0*d", width, val);
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

bool parse_fixed_digits(const char* s, size_t len, size_t& pos,
                        size_t min_digits, size_t max_digits, int& out_val) {
    size_t start = pos;
    int acc = 0;
    size_t count = 0u;
    while (pos < len && count < max_digits && isdigit(static_cast<unsigned char>(s[pos]))) {
        acc = acc * 10 + (s[pos] - '0');
        ++pos;
        ++count;
    }
    if (count < min_digits) {
        pos = start;
        return false;
    }
    out_val = acc;
    return true;
}

bool parse_date_with_format(const std::string& fmt, const char* input,
                            int& year, int& month, int& day,
                            int& hour, int& minute, int& second) {
    if (!input || fmt.empty()) return false;
    const size_t flen = fmt.size();
    const size_t ilen = strlen(input);
    size_t fp = 0u;
    size_t ip = 0u;

    year = 1970;
    month = 1;
    day = 1;
    hour = 0;
    minute = 0;
    second = 0;
    bool parsed_any = false;

    while (fp < flen) {
        if (fmt[fp] == '\'') {
            ++fp;
            if (fp < flen && fmt[fp] == '\'') {
                if (ip >= ilen || input[ip] != '\'') return false;
                ++fp;
                ++ip;
                continue;
            }
            while (fp < flen && fmt[fp] != '\'') {
                if (ip >= ilen || input[ip] != fmt[fp]) return false;
                ++fp;
                ++ip;
            }
            if (fp < flen && fmt[fp] == '\'') ++fp;
            continue;
        }

        if (fp + 4u <= flen && fmt.compare(fp, 4u, "yyyy") == 0) {
            if (!parse_fixed_digits(input, ilen, ip, 4u, 4u, year)) return false;
            fp += 4u;
            parsed_any = true;
        } else if (fp + 2u <= flen && fmt.compare(fp, 2u, "yy") == 0) {
            int yy = 0;
            if (!parse_fixed_digits(input, ilen, ip, 2u, 2u, yy)) return false;
            year = 2000 + yy;
            fp += 2u;
            parsed_any = true;
        } else if (fp + 2u <= flen && fmt.compare(fp, 2u, "MM") == 0) {
            if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, month)) return false;
            fp += 2u;
            parsed_any = true;
        } else if (fp + 2u <= flen && fmt.compare(fp, 2u, "dd") == 0) {
            if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, day)) return false;
            fp += 2u;
            parsed_any = true;
        } else if (fp + 2u <= flen && fmt.compare(fp, 2u, "HH") == 0) {
            if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, hour)) return false;
            fp += 2u;
            parsed_any = true;
        } else if (fp + 2u <= flen && fmt.compare(fp, 2u, "mm") == 0) {
            if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, minute)) return false;
            fp += 2u;
            parsed_any = true;
        } else if (fp + 2u <= flen && fmt.compare(fp, 2u, "ss") == 0) {
            if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, second)) return false;
            fp += 2u;
            parsed_any = true;
        } else {
            if (ip >= ilen || input[ip] != fmt[fp]) return false;
            ++fp;
            ++ip;
        }
    }

    return parsed_any && ip == ilen;
}

bool parse_iso_date_fallback(const char* input,
                             int& year, int& month, int& day,
                             int& hour, int& minute, int& second) {
    if (!input) return false;
    const size_t ilen = strlen(input);
    size_t ip = 0u;
    year = 0;
    month = 0;
    day = 0;
    hour = 0;
    minute = 0;
    second = 0;

    if (!parse_fixed_digits(input, ilen, ip, 4u, 4u, year)) return false;
    if (ip >= ilen || input[ip] != '-') return false;
    ++ip;
    if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, month)) return false;
    if (ip >= ilen || input[ip] != '-') return false;
    ++ip;
    if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, day)) return false;

    if (ip == ilen) return true;
    if (input[ip] != ' ' && input[ip] != 'T') return false;
    ++ip;
    if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, hour)) return false;
    if (ip >= ilen || input[ip] != ':') return false;
    ++ip;
    if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, minute)) return false;
    if (ip < ilen && input[ip] == ':') {
        ++ip;
        if (!parse_fixed_digits(input, ilen, ip, 1u, 2u, second)) return false;
    }
    if (ip < ilen && input[ip] == 'Z') ++ip;
    return ip == ilen;
}

// ============================================================================
// 1. NSDateFormatter
// ============================================================================

void* imp_NSDateFormatter_alloc(void* cls, const char*) {
    auto* f = new BirDateFormatterObj();
    f->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_date_fmt_cls;
    f->hdr.refcount = 1;
    return f;
}

void* imp_NSDateFormatter_init(void* self, const char*) {
    return self;
}

void imp_NSDateFormatter_setDateFormat(void* self, const char*, void* ns_fmt) {
    if (!self) return;
    static_cast<BirDateFormatterObj*>(self)->date_format = ns_fmt ? nsstring_to_cstr(ns_fmt) : "";
}

void* imp_NSDateFormatter_symbol_str(void*, const char* sel) {
    if (!sel) return make_nsstring("");
    if (strcmp(sel, "AMSymbol") == 0) return make_nsstring("AM");
    if (strcmp(sel, "PMSymbol") == 0) return make_nsstring("PM");
    return make_nsstring("");
}

void* imp_NSDateFormatter_dateFormat(void* self, const char*) {
    if (!self) return make_nsstring("");
    return make_nsstring(static_cast<BirDateFormatterObj*>(self)->date_format);
}

void imp_NSDateFormatter_setDateStyle(void* self, const char*, uint64_t style) {
    if (self) static_cast<BirDateFormatterObj*>(self)->date_style = style;
}

uint64_t imp_NSDateFormatter_dateStyle(void* self, const char*) {
    return self ? static_cast<BirDateFormatterObj*>(self)->date_style : 0u;
}

void imp_NSDateFormatter_setTimeStyle(void* self, const char*, uint64_t style) {
    if (self) static_cast<BirDateFormatterObj*>(self)->time_style = style;
}

uint64_t imp_NSDateFormatter_timeStyle(void* self, const char*) {
    return self ? static_cast<BirDateFormatterObj*>(self)->time_style : 0u;
}

void imp_NSDateFormatter_noop(void*, const char*, void*) {}

void* imp_NSDateFormatter_dateFormatFromTemplate(void*, const char*, void* tmpl, uint64_t, void* loc) {
    return tmpl;
}
void* imp_NSDateFormatter_stringFromDate(void* self, const char*, void* ns_date) {
    if (!self || !ns_date) return nullptr;
    const auto* fmt_obj = static_cast<const BirDateFormatterObj*>(self);
    const auto* date_obj = static_cast<const BirDateObj*>(ns_date);

    struct tm tm_val{};
    if (!decompose_unix_time(date_obj->unix_sec, fmt_obj->use_utc, tm_val)) {
        return nullptr;
    }

    const int year = tm_val.tm_year + 1900;
    const int month = tm_val.tm_mon + 1;
    const int day = tm_val.tm_mday;
    const int hour24 = tm_val.tm_hour;
    const int hour12 = (hour24 % 12 == 0) ? 12 : (hour24 % 12);
    const int minute = tm_val.tm_min;
    const int second = tm_val.tm_sec;

    const std::string& fmt = fmt_obj->date_format;
    std::string out;
    out.reserve(fmt.size() + 16u);

    for (size_t i = 0u; i < fmt.size();) {
        if (fmt[i] == '\'') {
            ++i;
            if (i < fmt.size() && fmt[i] == '\'') {
                out.push_back('\'');
                ++i;
                continue;
            }
            while (i < fmt.size() && fmt[i] != '\'') {
                out.push_back(fmt[i++]);
            }
            if (i < fmt.size() && fmt[i] == '\'') ++i;
            continue;
        }

        if (i + 4u <= fmt.size() && fmt.compare(i, 4u, "yyyy") == 0) {
            append_padded(out, 4, year);
            i += 4u;
        } else if (i + 2u <= fmt.size() && fmt.compare(i, 2u, "yy") == 0) {
            int yy = year % 100;
            if (yy < 0) yy += 100;
            append_padded(out, 2, yy);
            i += 2u;
        } else if (i + 2u <= fmt.size() && fmt.compare(i, 2u, "MM") == 0) {
            append_padded(out, 2, month);
            i += 2u;
        } else if (i + 2u <= fmt.size() && fmt.compare(i, 2u, "dd") == 0) {
            append_padded(out, 2, day);
            i += 2u;
        } else if (i + 2u <= fmt.size() && fmt.compare(i, 2u, "HH") == 0) {
            append_padded(out, 2, hour24);
            i += 2u;
        } else if (i + 2u <= fmt.size() && fmt.compare(i, 2u, "hh") == 0) {
            append_padded(out, 2, hour12);
            i += 2u;
        } else if (i + 2u <= fmt.size() && fmt.compare(i, 2u, "mm") == 0) {
            append_padded(out, 2, minute);
            i += 2u;
        } else if (i + 2u <= fmt.size() && fmt.compare(i, 2u, "ss") == 0) {
            append_padded(out, 2, second);
            i += 2u;
        } else {
            out.push_back(fmt[i++]);
        }
    }

    return make_nsstring(out);
}

void* imp_NSDateFormatter_dateFromString(void* self, const char*, void* ns_str) {
    if (!self || !ns_str) return nullptr;
    const auto* fmt_obj = static_cast<const BirDateFormatterObj*>(self);
    const char* s = nsstring_to_cstr(ns_str);
    if (!s || s[0] == '\0') return nullptr;

    int year = 1970, month = 1, day = 1, hour = 0, minute = 0, second = 0;
    bool ok = parse_date_with_format(fmt_obj->date_format, s, year, month, day, hour, minute, second);
    if (!ok) {
        ok = parse_iso_date_fallback(s, year, month, day, hour, minute, second);
    }
    if (!ok) return nullptr;

    double unix_sec = 0.0;
    if (!compose_unix_time(year, month, day, hour, minute, second, fmt_obj->use_utc, unix_sec)) {
        return nullptr;
    }
    return make_nsdate(unix_sec);
}

// ============================================================================
// 2. NSNumberFormatter
// ============================================================================

void* imp_NSNumberFormatter_alloc(void* cls, const char*) {
    auto* nf = new BirNumberFormatterObj();
    nf->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_num_fmt_cls;
    nf->hdr.refcount = 1;
    return nf;
}

void* imp_NSNumberFormatter_init(void* self, const char*) {
    return self;
}

void imp_NSNumberFormatter_setNumberStyle(void* self, const char*, uint64_t style) {
    if (!self) return;
    auto* nf = static_cast<BirNumberFormatterObj*>(self);
    nf->number_style = style;

    if (!nf->max_fraction_explicit) {
        switch (style) {
            case kNumStyleNo:         nf->max_fraction_digits = 0u; break;
            case kNumStyleDecimal:    nf->max_fraction_digits = 3u; break;
            case kNumStyleCurrency:   nf->max_fraction_digits = 2u; break;
            case kNumStylePercent:    nf->max_fraction_digits = 0u; break;
            case kNumStyleScientific: nf->max_fraction_digits = 6u; break;
            default:                  nf->max_fraction_digits = 3u; break;
        }
    }
    if (!nf->min_fraction_explicit) {
        nf->min_fraction_digits = (style == kNumStyleCurrency) ? 2u : 0u;
        if (nf->min_fraction_digits > nf->max_fraction_digits) {
            nf->min_fraction_digits = nf->max_fraction_digits;
        }
    }
    if (!nf->grouping_explicit) {
        nf->uses_grouping_separator = (style == kNumStyleDecimal ||
                                       style == kNumStyleCurrency ||
                                       style == kNumStylePercent);
    }
}

uint64_t imp_NSNumberFormatter_numberStyle(void* self, const char*) {
    return self ? static_cast<BirNumberFormatterObj*>(self)->number_style : 0u;
}

void imp_NSNumberFormatter_setMaximumFractionDigits(void* self, const char*, uint64_t digits) {
    if (!self) return;
    auto* nf = static_cast<BirNumberFormatterObj*>(self);
    if (digits > 15u) digits = 15u;
    nf->max_fraction_digits = digits;
    nf->max_fraction_explicit = true;
    if (nf->min_fraction_digits > nf->max_fraction_digits) {
        nf->min_fraction_digits = nf->max_fraction_digits;
    }
}

uint64_t imp_NSNumberFormatter_maximumFractionDigits(void* self, const char*) {
    return self ? static_cast<BirNumberFormatterObj*>(self)->max_fraction_digits : 0u;
}

void imp_NSNumberFormatter_setMinimumFractionDigits(void* self, const char*, uint64_t digits) {
    if (!self) return;
    auto* nf = static_cast<BirNumberFormatterObj*>(self);
    if (digits > 15u) digits = 15u;
    nf->min_fraction_digits = digits;
    nf->min_fraction_explicit = true;
    if (nf->max_fraction_digits < nf->min_fraction_digits) {
        nf->max_fraction_digits = nf->min_fraction_digits;
    }
}

uint64_t imp_NSNumberFormatter_minimumFractionDigits(void* self, const char*) {
    return self ? static_cast<BirNumberFormatterObj*>(self)->min_fraction_digits : 0u;
}

void imp_NSNumberFormatter_setUsesGroupingSeparator(void* self, const char*, int flag) {
    if (!self) return;
    auto* nf = static_cast<BirNumberFormatterObj*>(self);
    nf->uses_grouping_separator = (flag != 0);
    nf->grouping_explicit = true;
}

int imp_NSNumberFormatter_usesGroupingSeparator(void* self, const char*) {
    return (self && static_cast<BirNumberFormatterObj*>(self)->uses_grouping_separator) ? 1 : 0;
}

std::string insert_grouping_commas(const std::string& int_digits) {
    if (int_digits.size() <= 3u) return int_digits;
    std::string out;
    out.reserve(int_digits.size() + int_digits.size() / 3u);
    size_t first_group = int_digits.size() % 3u;
    if (first_group == 0u) first_group = 3u;
    out.append(int_digits, 0u, first_group);
    for (size_t i = first_group; i < int_digits.size(); i += 3u) {
        out.push_back(',');
        out.append(int_digits, i, 3u);
    }
    return out;
}

void* imp_NSNumberFormatter_stringFromNumber(void* self, const char*, void* ns_num) {
    if (!self || !ns_num) return nullptr;
    const auto* nf = static_cast<const BirNumberFormatterObj*>(self);
    const double raw = static_cast<const BirNumberObj*>(ns_num)->val;

    if (std::isnan(raw)) return make_nsstring("NaN");
    if (std::isinf(raw)) return make_nsstring(raw < 0.0 ? "-inf" : "inf");

    const int max_frac = static_cast<int>(nf->max_fraction_digits > 15u ? 15u : nf->max_fraction_digits);
    const size_t min_frac = static_cast<size_t>(nf->min_fraction_digits > static_cast<uint64_t>(max_frac)
                                                    ? static_cast<uint64_t>(max_frac)
                                                    : nf->min_fraction_digits);

    if (nf->number_style == kNumStyleScientific) {
        char buf[64];
        int n = snprintf(buf, sizeof(buf), "%.*E", max_frac, raw == 0.0 ? 0.0 : raw);
        if (n <= 0) return make_nsstring("0");
        std::string s(buf, static_cast<size_t>(n));
        size_t epos = s.find('E');
        size_t dot = s.find('.');
        if (dot != std::string::npos && epos != std::string::npos && dot < epos) {
            size_t end_frac = epos;
            while (end_frac > dot + 1u + min_frac && s[end_frac - 1u] == '0') {
                --end_frac;
            }
            if (end_frac == dot + 1u && min_frac == 0u) end_frac = dot;
            s.erase(end_frac, epos - end_frac);
        }
        return make_nsstring(s);
    }

    double val = (nf->number_style == kNumStylePercent) ? (raw * 100.0) : raw;
    bool negative = std::signbit(val) != 0;
    double abs_val = std::fabs(val);

    char buf[512];
    int n = snprintf(buf, sizeof(buf), "%.*f", max_frac, abs_val);
    if (n <= 0) return make_nsstring("0");
    if (static_cast<size_t>(n) >= sizeof(buf)) {
        n = static_cast<int>(sizeof(buf) - 1u);
    }

    std::string formatted(buf, static_cast<size_t>(n));
    std::string int_part;
    std::string frac_part;
    size_t dot = formatted.find('.');
    if (dot == std::string::npos) {
        int_part = formatted;
    } else {
        int_part = formatted.substr(0u, dot);
        frac_part = formatted.substr(dot + 1u);
    }

    // 去除超出 min_fraction_digits 的尾部多余 '0'
    while (frac_part.size() > min_frac && !frac_part.empty() && frac_part.back() == '0') {
        frac_part.pop_back();
    }

    // 避免输出 "-0" 或 "-0.00"
    bool all_zero = true;
    for (char c : int_part) {
        if (c != '0') { all_zero = false; break; }
    }
    if (all_zero) {
        for (char c : frac_part) {
            if (c != '0') { all_zero = false; break; }
        }
    }
    if (all_zero) negative = false;

    if (nf->uses_grouping_separator) {
        int_part = insert_grouping_commas(int_part);
    }

    std::string out;
    out.reserve(int_part.size() + frac_part.size() + 4u);
    if (negative) out.push_back('-');
    if (nf->number_style == kNumStyleCurrency) out.push_back('$');
    out += int_part;
    if (!frac_part.empty()) {
        out.push_back('.');
        out += frac_part;
    }
    if (nf->number_style == kNumStylePercent) out.push_back('%');

    return make_nsstring(out);
}

void* imp_NSNumberFormatter_numberFromString(void* self, const char*, void* ns_str) {
    if (!self || !ns_str) return nullptr;
    const char* s = nsstring_to_cstr(ns_str);
    if (!s) return nullptr;

    std::string cleaned;
    bool has_percent = false;
    for (const char* p = s; *p != '\0'; ++p) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (isspace(c) || c == ',' || c == '$') continue;
        if (c == '%') { has_percent = true; continue; }
        cleaned.push_back(static_cast<char>(c));
    }
    if (cleaned.empty()) return nullptr;

    char* endp = nullptr;
    double v = strtod(cleaned.c_str(), &endp);
    if (!endp || endp != cleaned.c_str() + cleaned.size()) return nullptr;
    if (has_percent) v /= 100.0;
    return make_nsnumber(v);
}

// ============================================================================
// 3. NSDateComponents & NSCalendar
// ============================================================================

void* imp_NSDateComponents_alloc(void* cls, const char*) {
    auto* c = new BirDateComponentsObj();
    c->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_date_comp_cls;
    c->hdr.refcount = 1;
    return c;
}

void* imp_NSDateComponents_init(void* self, const char*) { return self; }

int64_t imp_NSDateComponents_year(void* self, const char*)    { return self ? static_cast<BirDateComponentsObj*>(self)->year : 0; }
int64_t imp_NSDateComponents_month(void* self, const char*)   { return self ? static_cast<BirDateComponentsObj*>(self)->month : 0; }
int64_t imp_NSDateComponents_day(void* self, const char*)     { return self ? static_cast<BirDateComponentsObj*>(self)->day : 0; }
int64_t imp_NSDateComponents_hour(void* self, const char*)    { return self ? static_cast<BirDateComponentsObj*>(self)->hour : 0; }
int64_t imp_NSDateComponents_minute(void* self, const char*)  { return self ? static_cast<BirDateComponentsObj*>(self)->minute : 0; }
int64_t imp_NSDateComponents_second(void* self, const char*)  { return self ? static_cast<BirDateComponentsObj*>(self)->second : 0; }
int64_t imp_NSDateComponents_weekday(void* self, const char*) { return self ? static_cast<BirDateComponentsObj*>(self)->weekday : 0; }

void imp_NSDateComponents_setYear(void* self, const char*, int64_t v)    { if (self) static_cast<BirDateComponentsObj*>(self)->year = v; }
void imp_NSDateComponents_setMonth(void* self, const char*, int64_t v)   { if (self) static_cast<BirDateComponentsObj*>(self)->month = v; }
void imp_NSDateComponents_setDay(void* self, const char*, int64_t v)     { if (self) static_cast<BirDateComponentsObj*>(self)->day = v; }
void imp_NSDateComponents_setHour(void* self, const char*, int64_t v)    { if (self) static_cast<BirDateComponentsObj*>(self)->hour = v; }
void imp_NSDateComponents_setMinute(void* self, const char*, int64_t v)  { if (self) static_cast<BirDateComponentsObj*>(self)->minute = v; }
void imp_NSDateComponents_setSecond(void* self, const char*, int64_t v)  { if (self) static_cast<BirDateComponentsObj*>(self)->second = v; }
void imp_NSDateComponents_setWeekday(void* self, const char*, int64_t v) { if (self) static_cast<BirDateComponentsObj*>(self)->weekday = v; }

void* imp_NSCalendar_alloc(void* cls, const char*) {
    auto* cal = new BirCalendarObj();
    cal->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_calendar_cls;
    cal->hdr.refcount = 1;
    return cal;
}

void* imp_NSCalendar_init(void* self, const char*) { return self; }

void* imp_NSCalendar_currentCalendar(void*, const char*) {
    return g_current_calendar;
}

void* imp_NSCalendar_calendarWithIdentifier(void* cls, const char*, void* ns_id) {
    auto* cal = new BirCalendarObj();
    cal->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_calendar_cls;
    cal->hdr.refcount = 1;
    cal->identifier = ns_id ? nsstring_to_cstr(ns_id) : "gregorian";
    return cal;
}

void* imp_NSCalendar_calendarIdentifier(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirCalendarObj*>(self)->identifier : "gregorian");
}

void* imp_NSCalendar_componentsFromDate(void* self, const char*, uint64_t, void* ns_date) {
    if (!ns_date) return nullptr;
    const bool use_utc = self ? static_cast<const BirCalendarObj*>(self)->use_utc : true;
    const auto* d = static_cast<const BirDateObj*>(ns_date);

    struct tm tm_val{};
    if (!decompose_unix_time(d->unix_sec, use_utc, tm_val)) return nullptr;

    auto* comp = new BirDateComponentsObj();
    comp->hdr.isa = g_date_comp_cls;
    comp->hdr.refcount = 1;
    comp->year = static_cast<int64_t>(tm_val.tm_year) + 1900;
    comp->month = static_cast<int64_t>(tm_val.tm_mon) + 1;
    comp->day = static_cast<int64_t>(tm_val.tm_mday);
    comp->hour = static_cast<int64_t>(tm_val.tm_hour);
    comp->minute = static_cast<int64_t>(tm_val.tm_min);
    comp->second = static_cast<int64_t>(tm_val.tm_sec);
    comp->weekday = static_cast<int64_t>(tm_val.tm_wday) + 1;
    return comp;
}

void* imp_NSCalendar_dateFromComponents(void* self, const char*, void* ns_comp) {
    if (!ns_comp) return nullptr;
    const bool use_utc = self ? static_cast<const BirCalendarObj*>(self)->use_utc : true;
    const auto* c = static_cast<const BirDateComponentsObj*>(ns_comp);

    int64_t y = (c->year != 0) ? c->year : 1970;
    int m = (c->month != 0) ? static_cast<int>(c->month) : 1;
    int d = (c->day != 0) ? static_cast<int>(c->day) : 1;
    int h = static_cast<int>(c->hour);
    int mi = static_cast<int>(c->minute);
    int s = static_cast<int>(c->second);

    double unix_sec = 0.0;
    if (!compose_unix_time(y, m, d, h, mi, s, use_utc, unix_sec)) return nullptr;
    return make_nsdate(unix_sec);
}

// ============================================================================
// 4. NSScanner
// ============================================================================

size_t scanner_skipped_pos(const BirScannerObj* sc) {
    size_t p = sc->location;
    if (sc->skip_whitespace) {
        while (p < sc->text.size() && isspace(static_cast<unsigned char>(sc->text[p]))) {
            ++p;
        }
    }
    return p;
}

void* imp_NSScanner_alloc(void* cls, const char*) {
    auto* sc = new BirScannerObj();
    sc->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_scanner_cls;
    sc->hdr.refcount = 1;
    return sc;
}

void* imp_NSScanner_init(void* self, const char*) { return self; }

void* imp_NSScanner_initWithString(void* self, const char*, void* ns_str) {
    if (!self) return nullptr;
    auto* sc = static_cast<BirScannerObj*>(self);
    sc->text = ns_str ? nsstring_to_cstr(ns_str) : "";
    sc->location = 0u;
    return sc;
}

void* imp_NSScanner_scannerWithString(void* cls, const char*, void* ns_str) {
    auto* sc = new BirScannerObj();
    sc->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_scanner_cls;
    sc->hdr.refcount = 1;
    sc->text = ns_str ? nsstring_to_cstr(ns_str) : "";
    sc->location = 0u;
    return sc;
}

void* imp_NSScanner_string(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirScannerObj*>(self)->text : "");
}

uint64_t imp_NSScanner_scanLocation(void* self, const char*) {
    return self ? static_cast<uint64_t>(static_cast<BirScannerObj*>(self)->location) : 0u;
}

void imp_NSScanner_setScanLocation(void* self, const char*, uint64_t loc) {
    if (!self) return;
    auto* sc = static_cast<BirScannerObj*>(self);
    sc->location = (loc <= sc->text.size()) ? static_cast<size_t>(loc) : sc->text.size();
}

int imp_NSScanner_isAtEnd(void* self, const char*) {
    if (!self) return 1;
    const auto* sc = static_cast<const BirScannerObj*>(self);
    return (scanner_skipped_pos(sc) >= sc->text.size()) ? 1 : 0;
}

void imp_NSScanner_setCaseSensitive(void* self, const char*, int flag) {
    if (self) static_cast<BirScannerObj*>(self)->case_sensitive = (flag != 0);
}

int imp_NSScanner_caseSensitive(void* self, const char*) {
    return (self && static_cast<BirScannerObj*>(self)->case_sensitive) ? 1 : 0;
}

int imp_NSScanner_scanInt(void* self, const char*, int32_t* out_val) {
    if (!self) return 0;
    auto* sc = static_cast<BirScannerObj*>(self);
    size_t p = scanner_skipped_pos(sc);
    if (p >= sc->text.size()) return 0;

    size_t check = p;
    if (sc->text[check] == '+' || sc->text[check] == '-') ++check;
    if (check >= sc->text.size() || !isdigit(static_cast<unsigned char>(sc->text[check]))) {
        return 0;
    }

    errno = 0;
    char* endp = nullptr;
    const char* base = sc->text.c_str();
    long long v = strtoll(base + p, &endp, 10);
    if (!endp || endp == base + p) return 0;

    int32_t clamped = 0;
    if (errno == ERANGE || v > static_cast<long long>(INT32_MAX)) {
        clamped = (sc->text[p] == '-') ? INT32_MIN : INT32_MAX;
    } else if (v < static_cast<long long>(INT32_MIN)) {
        clamped = INT32_MIN;
    } else {
        clamped = static_cast<int32_t>(v);
    }

    if (out_val) *out_val = clamped;
    sc->location = static_cast<size_t>(endp - base);
    return 1;
}

int imp_NSScanner_scanInteger(void* self, const char*, int64_t* out_val) {
    if (!self) return 0;
    auto* sc = static_cast<BirScannerObj*>(self);
    size_t p = scanner_skipped_pos(sc);
    if (p >= sc->text.size()) return 0;

    size_t check = p;
    if (sc->text[check] == '+' || sc->text[check] == '-') ++check;
    if (check >= sc->text.size() || !isdigit(static_cast<unsigned char>(sc->text[check]))) {
        return 0;
    }

    errno = 0;
    char* endp = nullptr;
    const char* base = sc->text.c_str();
    long long v = strtoll(base + p, &endp, 10);
    if (!endp || endp == base + p) return 0;

    if (out_val) *out_val = static_cast<int64_t>(v);
    sc->location = static_cast<size_t>(endp - base);
    return 1;
}

int imp_NSScanner_scanDouble(void* self, const char*, double* out_val) {
    if (!self) return 0;
    auto* sc = static_cast<BirScannerObj*>(self);
    size_t p = scanner_skipped_pos(sc);
    if (p >= sc->text.size()) return 0;

    size_t check = p;
    bool neg = false;
    if (sc->text[check] == '+' || sc->text[check] == '-') {
        neg = (sc->text[check] == '-');
        ++check;
    }
    if (check >= sc->text.size()) return 0;

    unsigned char first = static_cast<unsigned char>(sc->text[check]);
    bool valid_start = isdigit(first) != 0 ||
                       (first == '.' && check + 1u < sc->text.size() &&
                        isdigit(static_cast<unsigned char>(sc->text[check + 1u])) != 0);
    if (!valid_start) return 0;

    // 防止 C99 strtod 将 "0x..." 当作十六进制浮点解析（Apple scanDouble: 仅认十进制，在 'x' 处停止）
    if (first == '0' && check + 1u < sc->text.size() &&
        (sc->text[check + 1u] == 'x' || sc->text[check + 1u] == 'X')) {
        if (out_val) *out_val = neg ? -0.0 : 0.0;
        sc->location = check + 1u;
        return 1;
    }

    char* endp = nullptr;
    const char* base = sc->text.c_str();
    double v = strtod(base + p, &endp);
    if (!endp || endp == base + p) return 0;

    if (out_val) *out_val = v;
    sc->location = static_cast<size_t>(endp - base);
    return 1;
}

int imp_NSScanner_scanFloat(void* self, const char*, float* out_val) {
    double tmp = 0.0;
    int ok = imp_NSScanner_scanDouble(self, "scanDouble:", &tmp);
    if (ok && out_val) *out_val = static_cast<float>(tmp);
    return ok;
}

bool match_slice(const char* a, const char* b, size_t len, bool case_sensitive) {
    if (case_sensitive) {
        return memcmp(a, b, len) == 0;
    }
    for (size_t i = 0u; i < len; ++i) {
        if (tolower(static_cast<unsigned char>(a[i])) !=
            tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

int imp_NSScanner_scanStringIntoString(void* self, const char*, void* ns_target, void** out_str) {
    if (!self || !ns_target) return 0;
    auto* sc = static_cast<BirScannerObj*>(self);
    const char* target = nsstring_to_cstr(ns_target);
    if (!target) return 0;
    size_t tlen = strlen(target);
    if (tlen == 0u) return 0;

    size_t p = scanner_skipped_pos(sc);
    if (p + tlen > sc->text.size()) return 0;

    if (!match_slice(sc->text.data() + p, target, tlen, sc->case_sensitive)) {
        return 0;
    }

    if (out_str) {
        *out_str = make_nsstring(sc->text.substr(p, tlen));
    }
    sc->location = p + tlen;
    return 1;
}

int imp_NSScanner_scanUpToStringIntoString(void* self, const char*, void* ns_stop, void** out_str) {
    if (!self || !ns_stop) return 0;
    auto* sc = static_cast<BirScannerObj*>(self);
    const char* stop = nsstring_to_cstr(ns_stop);
    if (!stop) return 0;
    size_t slen = strlen(stop);

    size_t p = scanner_skipped_pos(sc);
    if (p >= sc->text.size()) return 0;

    size_t found = sc->text.size();
    if (slen > 0u) {
        for (size_t i = p; i + slen <= sc->text.size(); ++i) {
            if (match_slice(sc->text.data() + i, stop, slen, sc->case_sensitive)) {
                found = i;
                break;
            }
        }
    }
    if (found == p) return 0;

    if (out_str) {
        *out_str = make_nsstring(sc->text.substr(p, found - p));
    }
    sc->location = found;
    return 1;
}

// ============================================================================
// 5. NSFileHandle（所有路径强制经 bir::translate_darwin_path 沙箱化）
// ============================================================================

void* make_file_handle(void* cls, int fd) {
    auto* fh = new BirFileHandleObj();
    fh->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_file_handle_cls;
    fh->hdr.refcount = 1;
    fh->fd = fd;
    return fh;
}

void* imp_NSFileHandle_alloc(void* cls, const char*) {
    return make_file_handle(cls, -1);
}

void* imp_NSFileHandle_init(void* self, const char*) { return self; }

void* imp_NSFileHandle_forReadingAtPath(void* cls, const char*, void* ns_path) {
    if (!ns_path) return nullptr;
    std::string host_path;
    if (!bir::translate_darwin_path(nsstring_to_cstr(ns_path), host_path)) return nullptr;
    int fd = open(host_path.c_str(), O_RDONLY);
    if (fd < 0) return nullptr;
    return make_file_handle(cls, fd);
}

void* imp_NSFileHandle_forWritingAtPath(void* cls, const char*, void* ns_path) {
    if (!ns_path) return nullptr;
    std::string host_path;
    if (!bir::translate_darwin_path(nsstring_to_cstr(ns_path), host_path)) return nullptr;
    int fd = open(host_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return nullptr;
    return make_file_handle(cls, fd);
}

void* imp_NSFileHandle_forUpdatingAtPath(void* cls, const char*, void* ns_path) {
    if (!ns_path) return nullptr;
    std::string host_path;
    if (!bir::translate_darwin_path(nsstring_to_cstr(ns_path), host_path)) return nullptr;
    int fd = open(host_path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) return nullptr;
    return make_file_handle(cls, fd);
}

void* imp_NSFileHandle_readDataToEndOfFile(void* self, const char*) {
    std::vector<uint8_t> out;
    if (!self) return make_nsdata(std::move(out));
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd < 0) return make_nsdata(std::move(out));

    uint8_t chunk[4096];
    for (;;) {
        ssize_t n = read(fh->fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        out.insert(out.end(), chunk, chunk + n);
    }
    return make_nsdata(std::move(out));
}

void* imp_NSFileHandle_readDataOfLength(void* self, const char*, uint64_t length) {
    std::vector<uint8_t> out;
    if (!self || length == 0u) return make_nsdata(std::move(out));
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd < 0) return make_nsdata(std::move(out));

    uint8_t chunk[4096];
    uint64_t remaining = length;
    while (remaining > 0u) {
        size_t want = (remaining < sizeof(chunk)) ? static_cast<size_t>(remaining) : sizeof(chunk);
        ssize_t n = read(fh->fd, chunk, want);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        out.insert(out.end(), chunk, chunk + n);
        remaining -= static_cast<uint64_t>(n);
    }
    return make_nsdata(std::move(out));
}

void imp_NSFileHandle_writeData(void* self, const char*, void* ns_data) {
    if (!self || !ns_data) return;
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd < 0) return;

    const auto& bytes = static_cast<const BirDataObj*>(ns_data)->bytes;
    size_t written = 0u;
    while (written < bytes.size()) {
        ssize_t n = write(fh->fd, bytes.data() + written, bytes.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        written += static_cast<size_t>(n);
    }
}

void imp_NSFileHandle_closeFile(void* self, const char*) {
    if (!self) return;
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd >= 0) {
        close(fh->fd);
        fh->fd = -1;
    }
}

uint64_t imp_NSFileHandle_seekToEndOfFile(void* self, const char*) {
    if (!self) return 0u;
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd < 0) return 0u;
    off_t pos = lseek(fh->fd, 0, SEEK_END);
    return (pos > 0) ? static_cast<uint64_t>(pos) : 0u;
}

void imp_NSFileHandle_seekToFileOffset(void* self, const char*, uint64_t offset) {
    if (!self) return;
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd >= 0) {
        (void)lseek(fh->fd, static_cast<off_t>(offset), SEEK_SET);
    }
}

uint64_t imp_NSFileHandle_offsetInFile(void* self, const char*) {
    if (!self) return 0u;
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd < 0) return 0u;
    off_t pos = lseek(fh->fd, 0, SEEK_CUR);
    return (pos > 0) ? static_cast<uint64_t>(pos) : 0u;
}

void imp_NSFileHandle_truncateFileAtOffset(void* self, const char*, uint64_t offset) {
    if (!self) return;
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd >= 0) {
        (void)ftruncate(fh->fd, static_cast<off_t>(offset));
    }
}

void imp_NSFileHandle_synchronizeFile(void* self, const char*) {
    if (!self) return;
    auto* fh = static_cast<BirFileHandleObj*>(self);
    if (fh->fd >= 0) {
        (void)fsync(fh->fd);
    }
}

int32_t imp_NSFileHandle_fileDescriptor(void* self, const char*) {
    return self ? static_cast<BirFileHandleObj*>(self)->fd : -1;
}

} // namespace

void register_foundation_formatters_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // NSDateFormatter
    g_date_fmt_cls = objc_register_builtin_class("NSDateFormatter", nsObj);
    objc_add_class_method(g_date_fmt_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSDateFormatter_alloc));
    objc_add_class_method(g_date_fmt_cls, "new",
                          reinterpret_cast<void*>(imp_NSDateFormatter_alloc));
    objc_add_class_method(g_date_fmt_cls, "dateFormatFromTemplate:options:locale:",
                          reinterpret_cast<void*>(imp_NSDateFormatter_dateFormatFromTemplate));
    objc_add_instance_method(g_date_fmt_cls, "init",
                             reinterpret_cast<void*>(imp_NSDateFormatter_init));
    objc_add_instance_method(g_date_fmt_cls, "setDateFormat:",
                             reinterpret_cast<void*>(imp_NSDateFormatter_setDateFormat));
    objc_add_instance_method(g_date_fmt_cls, "dateFormat",
                             reinterpret_cast<void*>(imp_NSDateFormatter_dateFormat));
    objc_add_instance_method(g_date_fmt_cls, "setDateStyle:",
                             reinterpret_cast<void*>(imp_NSDateFormatter_setDateStyle));
    objc_add_instance_method(g_date_fmt_cls, "dateStyle",
                             reinterpret_cast<void*>(imp_NSDateFormatter_dateStyle));
    objc_add_instance_method(g_date_fmt_cls, "setTimeStyle:",
                             reinterpret_cast<void*>(imp_NSDateFormatter_setTimeStyle));
    objc_add_instance_method(g_date_fmt_cls, "timeStyle",
                             reinterpret_cast<void*>(imp_NSDateFormatter_timeStyle));
    objc_add_instance_method(g_date_fmt_cls, "AMSymbol",
                             reinterpret_cast<void*>(imp_NSDateFormatter_symbol_str));
    objc_add_instance_method(g_date_fmt_cls, "PMSymbol",
                             reinterpret_cast<void*>(imp_NSDateFormatter_symbol_str));
    objc_add_instance_method(g_date_fmt_cls, "setLocale:",
                             reinterpret_cast<void*>(imp_NSDateFormatter_noop));
    objc_add_instance_method(g_date_fmt_cls, "setTimeZone:",
                             reinterpret_cast<void*>(imp_NSDateFormatter_noop));
    objc_add_instance_method(g_date_fmt_cls, "stringFromDate:",
                             reinterpret_cast<void*>(imp_NSDateFormatter_stringFromDate));
    objc_add_instance_method(g_date_fmt_cls, "dateFromString:",
                             reinterpret_cast<void*>(imp_NSDateFormatter_dateFromString));

    // NSNumberFormatter
    g_num_fmt_cls = objc_register_builtin_class("NSNumberFormatter", nsObj);
    objc_add_class_method(g_num_fmt_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSNumberFormatter_alloc));
    objc_add_class_method(g_num_fmt_cls, "new",
                          reinterpret_cast<void*>(imp_NSNumberFormatter_alloc));
    objc_add_instance_method(g_num_fmt_cls, "init",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_init));
    objc_add_instance_method(g_num_fmt_cls, "setNumberStyle:",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_setNumberStyle));
    objc_add_instance_method(g_num_fmt_cls, "numberStyle",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_numberStyle));
    objc_add_instance_method(g_num_fmt_cls, "setMaximumFractionDigits:",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_setMaximumFractionDigits));
    objc_add_instance_method(g_num_fmt_cls, "maximumFractionDigits",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_maximumFractionDigits));
    objc_add_instance_method(g_num_fmt_cls, "setMinimumFractionDigits:",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_setMinimumFractionDigits));
    objc_add_instance_method(g_num_fmt_cls, "minimumFractionDigits",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_minimumFractionDigits));
    objc_add_instance_method(g_num_fmt_cls, "setUsesGroupingSeparator:",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_setUsesGroupingSeparator));
    objc_add_instance_method(g_num_fmt_cls, "usesGroupingSeparator",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_usesGroupingSeparator));
    objc_add_instance_method(g_num_fmt_cls, "stringFromNumber:",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_stringFromNumber));
    objc_add_instance_method(g_num_fmt_cls, "numberFromString:",
                             reinterpret_cast<void*>(imp_NSNumberFormatter_numberFromString));

    // NSDateComponents
    g_date_comp_cls = objc_register_builtin_class("NSDateComponents", nsObj);
    objc_add_class_method(g_date_comp_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSDateComponents_alloc));
    objc_add_class_method(g_date_comp_cls, "new",
                          reinterpret_cast<void*>(imp_NSDateComponents_alloc));
    objc_add_instance_method(g_date_comp_cls, "init",
                             reinterpret_cast<void*>(imp_NSDateComponents_init));
    objc_add_instance_method(g_date_comp_cls, "year",
                             reinterpret_cast<void*>(imp_NSDateComponents_year));
    objc_add_instance_method(g_date_comp_cls, "month",
                             reinterpret_cast<void*>(imp_NSDateComponents_month));
    objc_add_instance_method(g_date_comp_cls, "day",
                             reinterpret_cast<void*>(imp_NSDateComponents_day));
    objc_add_instance_method(g_date_comp_cls, "hour",
                             reinterpret_cast<void*>(imp_NSDateComponents_hour));
    objc_add_instance_method(g_date_comp_cls, "minute",
                             reinterpret_cast<void*>(imp_NSDateComponents_minute));
    objc_add_instance_method(g_date_comp_cls, "second",
                             reinterpret_cast<void*>(imp_NSDateComponents_second));
    objc_add_instance_method(g_date_comp_cls, "weekday",
                             reinterpret_cast<void*>(imp_NSDateComponents_weekday));
    objc_add_instance_method(g_date_comp_cls, "setYear:",
                             reinterpret_cast<void*>(imp_NSDateComponents_setYear));
    objc_add_instance_method(g_date_comp_cls, "setMonth:",
                             reinterpret_cast<void*>(imp_NSDateComponents_setMonth));
    objc_add_instance_method(g_date_comp_cls, "setDay:",
                             reinterpret_cast<void*>(imp_NSDateComponents_setDay));
    objc_add_instance_method(g_date_comp_cls, "setHour:",
                             reinterpret_cast<void*>(imp_NSDateComponents_setHour));
    objc_add_instance_method(g_date_comp_cls, "setMinute:",
                             reinterpret_cast<void*>(imp_NSDateComponents_setMinute));
    objc_add_instance_method(g_date_comp_cls, "setSecond:",
                             reinterpret_cast<void*>(imp_NSDateComponents_setSecond));
    objc_add_instance_method(g_date_comp_cls, "setWeekday:",
                             reinterpret_cast<void*>(imp_NSDateComponents_setWeekday));

    // NSCalendar
    g_calendar_cls = objc_register_builtin_class("NSCalendar", nsObj);
    objc_add_class_method(g_calendar_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSCalendar_alloc));
    objc_add_class_method(g_calendar_cls, "new",
                          reinterpret_cast<void*>(imp_NSCalendar_alloc));
    objc_add_class_method(g_calendar_cls, "currentCalendar",
                          reinterpret_cast<void*>(imp_NSCalendar_currentCalendar));
    objc_add_class_method(g_calendar_cls, "autoupdatingCurrentCalendar",
                          reinterpret_cast<void*>(imp_NSCalendar_currentCalendar));
    objc_add_class_method(g_calendar_cls, "calendarWithIdentifier:",
                          reinterpret_cast<void*>(imp_NSCalendar_calendarWithIdentifier));
    objc_add_instance_method(g_calendar_cls, "init",
                             reinterpret_cast<void*>(imp_NSCalendar_init));
    objc_add_instance_method(g_calendar_cls, "calendarIdentifier",
                             reinterpret_cast<void*>(imp_NSCalendar_calendarIdentifier));
    objc_add_instance_method(g_calendar_cls, "components:fromDate:",
                             reinterpret_cast<void*>(imp_NSCalendar_componentsFromDate));
    objc_add_instance_method(g_calendar_cls, "dateFromComponents:",
                             reinterpret_cast<void*>(imp_NSCalendar_dateFromComponents));
    if (!g_current_calendar) {
        g_current_calendar = new BirCalendarObj();
        g_current_calendar->hdr.isa = g_calendar_cls;
        g_current_calendar->hdr.refcount = 1000000;
    }

    // NSScanner
    g_scanner_cls = objc_register_builtin_class("NSScanner", nsObj);
    objc_add_class_method(g_scanner_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSScanner_alloc));
    objc_add_class_method(g_scanner_cls, "new",
                          reinterpret_cast<void*>(imp_NSScanner_alloc));
    objc_add_class_method(g_scanner_cls, "scannerWithString:",
                          reinterpret_cast<void*>(imp_NSScanner_scannerWithString));
    objc_add_instance_method(g_scanner_cls, "init",
                             reinterpret_cast<void*>(imp_NSScanner_init));
    objc_add_instance_method(g_scanner_cls, "initWithString:",
                             reinterpret_cast<void*>(imp_NSScanner_initWithString));
    objc_add_instance_method(g_scanner_cls, "string",
                             reinterpret_cast<void*>(imp_NSScanner_string));
    objc_add_instance_method(g_scanner_cls, "scanLocation",
                             reinterpret_cast<void*>(imp_NSScanner_scanLocation));
    objc_add_instance_method(g_scanner_cls, "setScanLocation:",
                             reinterpret_cast<void*>(imp_NSScanner_setScanLocation));
    objc_add_instance_method(g_scanner_cls, "isAtEnd",
                             reinterpret_cast<void*>(imp_NSScanner_isAtEnd));
    objc_add_instance_method(g_scanner_cls, "setCaseSensitive:",
                             reinterpret_cast<void*>(imp_NSScanner_setCaseSensitive));
    objc_add_instance_method(g_scanner_cls, "caseSensitive",
                             reinterpret_cast<void*>(imp_NSScanner_caseSensitive));
    objc_add_instance_method(g_scanner_cls, "scanInt:",
                             reinterpret_cast<void*>(imp_NSScanner_scanInt));
    objc_add_instance_method(g_scanner_cls, "scanInteger:",
                             reinterpret_cast<void*>(imp_NSScanner_scanInteger));
    objc_add_instance_method(g_scanner_cls, "scanDouble:",
                             reinterpret_cast<void*>(imp_NSScanner_scanDouble));
    objc_add_instance_method(g_scanner_cls, "scanFloat:",
                             reinterpret_cast<void*>(imp_NSScanner_scanFloat));
    objc_add_instance_method(g_scanner_cls, "scanString:intoString:",
                             reinterpret_cast<void*>(imp_NSScanner_scanStringIntoString));
    objc_add_instance_method(g_scanner_cls, "scanUpToString:intoString:",
                             reinterpret_cast<void*>(imp_NSScanner_scanUpToStringIntoString));

    // NSFileHandle
    g_file_handle_cls = objc_register_builtin_class("NSFileHandle", nsObj);
    objc_add_class_method(g_file_handle_cls, "alloc",
                          reinterpret_cast<void*>(imp_NSFileHandle_alloc));
    objc_add_class_method(g_file_handle_cls, "new",
                          reinterpret_cast<void*>(imp_NSFileHandle_alloc));
    objc_add_class_method(g_file_handle_cls, "fileHandleForReadingAtPath:",
                          reinterpret_cast<void*>(imp_NSFileHandle_forReadingAtPath));
    objc_add_class_method(g_file_handle_cls, "fileHandleForWritingAtPath:",
                          reinterpret_cast<void*>(imp_NSFileHandle_forWritingAtPath));
    objc_add_class_method(g_file_handle_cls, "fileHandleForUpdatingAtPath:",
                          reinterpret_cast<void*>(imp_NSFileHandle_forUpdatingAtPath));
    objc_add_instance_method(g_file_handle_cls, "init",
                             reinterpret_cast<void*>(imp_NSFileHandle_init));
    objc_add_instance_method(g_file_handle_cls, "readDataToEndOfFile",
                             reinterpret_cast<void*>(imp_NSFileHandle_readDataToEndOfFile));
    objc_add_instance_method(g_file_handle_cls, "readDataOfLength:",
                             reinterpret_cast<void*>(imp_NSFileHandle_readDataOfLength));
    objc_add_instance_method(g_file_handle_cls, "writeData:",
                             reinterpret_cast<void*>(imp_NSFileHandle_writeData));
    objc_add_instance_method(g_file_handle_cls, "closeFile",
                             reinterpret_cast<void*>(imp_NSFileHandle_closeFile));
    objc_add_instance_method(g_file_handle_cls, "seekToEndOfFile",
                             reinterpret_cast<void*>(imp_NSFileHandle_seekToEndOfFile));
    objc_add_instance_method(g_file_handle_cls, "seekToFileOffset:",
                             reinterpret_cast<void*>(imp_NSFileHandle_seekToFileOffset));
    objc_add_instance_method(g_file_handle_cls, "offsetInFile",
                             reinterpret_cast<void*>(imp_NSFileHandle_offsetInFile));
    objc_add_instance_method(g_file_handle_cls, "truncateFileAtOffset:",
                             reinterpret_cast<void*>(imp_NSFileHandle_truncateFileAtOffset));
    objc_add_instance_method(g_file_handle_cls, "synchronizeFile",
                             reinterpret_cast<void*>(imp_NSFileHandle_synchronizeFile));
    objc_add_instance_method(g_file_handle_cls, "fileDescriptor",
                             reinterpret_cast<void*>(imp_NSFileHandle_fileDescriptor));
}

} // namespace bir
