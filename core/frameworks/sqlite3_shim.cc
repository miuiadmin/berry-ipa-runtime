// Hybrid libsqlite3.dylib compatibility layer for Berry IPA Runtime:
// 1. Always translates guest iOS database paths via bir::translate_darwin_path() (preserving ":memory:").
// 2. Dynamically probes host libsqlite3 (libsqlite3.so / libsqlite3.so.0 / libsqlite3.dylib) via dlopen;
//    when available, forwards all C API calls directly to the native SQLite3 library.
// 3. When no host libsqlite3 shared library is present (e.g., minimal Alpine/Android containers),
//    seamlessly falls back to a clean-room pure-C++20 embedded SQL table engine supporting
//    CREATE/DROP TABLE, INSERT, SELECT (WHERE/ORDER BY/LIMIT/OFFSET/DISTINCT/aggregates),
//    UPDATE, DELETE, transactions, PRAGMA, parameter binding (?/?N/:name), and step/column_* iteration.
#include "bir/diag.h"
#include "bir/darwin.h"
#include "bir/objc.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {
namespace {

// ---- SQLite3 ABI constants ----
constexpr int kSqliteOk         = 0;
constexpr int kSqliteError      = 1;
constexpr int kSqliteAbort      = 4;
constexpr int kSqliteReadOnly   = 8;
constexpr int kSqliteCantOpen   = 14;
constexpr int kSqliteConstraint = 19;
constexpr int kSqliteMisuse     = 21;
constexpr int kSqliteRange      = 25;
constexpr int kSqliteRow        = 100;
constexpr int kSqliteDone       = 101;

constexpr int kSqliteTypeInteger = 1;
constexpr int kSqliteTypeFloat   = 2;
constexpr int kSqliteTypeText    = 3;
constexpr int kSqliteTypeBlob    = 4;
constexpr int kSqliteTypeNull    = 5;

constexpr int kSqliteOpenReadOnly  = 0x00000001;
constexpr int kSqliteOpenReadWrite = 0x00000002;
constexpr int kSqliteOpenCreate    = 0x00000004;

using SqliteDestructor = void (*)(void*);
using SqliteExecCallback = int (*)(void*, int, char**, char**);

inline bool is_transient_destructor(SqliteDestructor d) {
    return reinterpret_cast<uintptr_t>(d) == static_cast<uintptr_t>(-1);
}

template <typename Fn>
void* fn_to_voidp(Fn fn) {
    void* out = nullptr;
    std::memcpy(&out, &fn, sizeof(out));
    return out;
}

template <typename Fn>
bool load_dlsym(void* handle, const char* name, Fn& out) {
    void* sym = dlsym(handle, name);
    if (!sym) return false;
    std::memcpy(&out, &sym, sizeof(out));
    return true;
}

// ---- Path translation helper ----
bool translate_sqlite_path(const char* filename, std::string& out_path) {
    if (!filename || filename[0] == '\0') {
        out_path.clear();
        return true;
    }
    if (std::strcmp(filename, ":memory:") == 0) {
        out_path = ":memory:";
        return true;
    }
    if (std::strncmp(filename, "file:", 5) == 0) {
        const char* body = filename + 5;
        const char* qmark = std::strchr(body, '?');
        std::string raw_path = qmark
            ? std::string(body, static_cast<size_t>(qmark - body))
            : std::string(body);
        std::string query = qmark ? std::string(qmark) : std::string();
        if (raw_path.empty() || raw_path == ":memory:") {
            out_path = filename;
            return true;
        }
        std::string host_path;
        if (!bir::translate_darwin_path(raw_path.c_str(), host_path)) {
            return false;
        }
        out_path = "file:" + host_path + query;
        return true;
    }
    return bir::translate_darwin_path(filename, out_path);
}

// ============================================================================
// Part 1: Dynamic Host Native libsqlite3 Loader
// ============================================================================
struct NativeSqliteApi {
    void* handle = nullptr;
    bool  loaded = false;

    int (*open)(const char*, void**) = nullptr;
    int (*open_v2)(const char*, void**, int, const char*) = nullptr;
    int (*close)(void*) = nullptr;
    int (*close_v2)(void*) = nullptr;
    int (*exec)(void*, const char*, SqliteExecCallback, void*, char**) = nullptr;
    void (*free_fn)(void*) = nullptr;
    const char* (*errmsg)(void*) = nullptr;
    int (*errcode)(void*) = nullptr;
    int (*extended_errcode)(void*) = nullptr;
    int (*changes)(void*) = nullptr;
    int (*total_changes)(void*) = nullptr;
    int64_t (*last_insert_rowid)(void*) = nullptr;
    int (*busy_timeout)(void*, int) = nullptr;

    int (*prepare_v2)(void*, const char*, int, void**, const char**) = nullptr;
    int (*prepare_v3)(void*, const char*, int, unsigned int, void**, const char**) = nullptr;
    int (*step)(void*) = nullptr;
    int (*reset)(void*) = nullptr;
    int (*finalize)(void*) = nullptr;
    void* (*db_handle)(void*) = nullptr;

    int (*bind_text)(void*, int, const char*, int, SqliteDestructor) = nullptr;
    int (*bind_int)(void*, int, int) = nullptr;
    int (*bind_int64)(void*, int, int64_t) = nullptr;
    int (*bind_double)(void*, int, double) = nullptr;
    int (*bind_blob)(void*, int, const void*, int, SqliteDestructor) = nullptr;
    int (*bind_null)(void*, int) = nullptr;
    int (*clear_bindings)(void*) = nullptr;
    int (*bind_parameter_count)(void*) = nullptr;
    int (*bind_parameter_index)(void*, const char*) = nullptr;

    int (*column_count)(void*) = nullptr;
    int (*column_type)(void*, int) = nullptr;
    const unsigned char* (*column_text)(void*, int) = nullptr;
    int (*column_int)(void*, int) = nullptr;
    int64_t (*column_int64)(void*, int) = nullptr;
    double (*column_double)(void*, int) = nullptr;
    const void* (*column_blob)(void*, int) = nullptr;
    int (*column_bytes)(void*, int) = nullptr;
    const char* (*column_name)(void*, int) = nullptr;

    const char* (*libversion)() = nullptr;
    int (*libversion_number)() = nullptr;
};

NativeSqliteApi g_native_api;
std::once_flag  g_native_once;

void init_native_sqlite() {
    const char* force_fb = std::getenv("BIR_SQLITE_FORCE_FALLBACK");
    if (force_fb && force_fb[0] == '1' && force_fb[1] == '\0') {
        g_native_api.loaded = false;
        return;
    }

    static const char* const kCandidates[] = {
        "libsqlite3.so",
        "libsqlite3.so.0",
        "libsqlite3.dylib",
        "/usr/lib/libsqlite3.dylib",
    };

    void* h = nullptr;
    for (const char* lib : kCandidates) {
        h = dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
        if (h) break;
    }
    if (!h) {
        g_native_api.loaded = false;
        return;
    }

    NativeSqliteApi api{};
    api.handle = h;
    bool ok = true;
    ok &= load_dlsym(h, "sqlite3_open", api.open);
    ok &= load_dlsym(h, "sqlite3_open_v2", api.open_v2);
    ok &= load_dlsym(h, "sqlite3_close", api.close);
    ok &= load_dlsym(h, "sqlite3_exec", api.exec);
    ok &= load_dlsym(h, "sqlite3_free", api.free_fn);
    ok &= load_dlsym(h, "sqlite3_errmsg", api.errmsg);
    ok &= load_dlsym(h, "sqlite3_changes", api.changes);
    ok &= load_dlsym(h, "sqlite3_last_insert_rowid", api.last_insert_rowid);
    ok &= load_dlsym(h, "sqlite3_prepare_v2", api.prepare_v2);
    ok &= load_dlsym(h, "sqlite3_step", api.step);
    ok &= load_dlsym(h, "sqlite3_reset", api.reset);
    ok &= load_dlsym(h, "sqlite3_finalize", api.finalize);
    ok &= load_dlsym(h, "sqlite3_bind_text", api.bind_text);
    ok &= load_dlsym(h, "sqlite3_bind_int", api.bind_int);
    ok &= load_dlsym(h, "sqlite3_bind_int64", api.bind_int64);
    ok &= load_dlsym(h, "sqlite3_bind_double", api.bind_double);
    ok &= load_dlsym(h, "sqlite3_bind_blob", api.bind_blob);
    ok &= load_dlsym(h, "sqlite3_bind_null", api.bind_null);
    ok &= load_dlsym(h, "sqlite3_column_count", api.column_count);
    ok &= load_dlsym(h, "sqlite3_column_type", api.column_type);
    ok &= load_dlsym(h, "sqlite3_column_text", api.column_text);
    ok &= load_dlsym(h, "sqlite3_column_int", api.column_int);
    ok &= load_dlsym(h, "sqlite3_column_int64", api.column_int64);
    ok &= load_dlsym(h, "sqlite3_column_double", api.column_double);
    ok &= load_dlsym(h, "sqlite3_column_blob", api.column_blob);
    ok &= load_dlsym(h, "sqlite3_column_bytes", api.column_bytes);

    if (!ok) {
        dlclose(h);
        g_native_api.loaded = false;
        return;
    }

    // Optional / newer symbols
    if (!load_dlsym(h, "sqlite3_close_v2", api.close_v2)) {
        api.close_v2 = api.close;
    }
    load_dlsym(h, "sqlite3_errcode", api.errcode);
    load_dlsym(h, "sqlite3_extended_errcode", api.extended_errcode);
    load_dlsym(h, "sqlite3_total_changes", api.total_changes);
    load_dlsym(h, "sqlite3_busy_timeout", api.busy_timeout);
    load_dlsym(h, "sqlite3_prepare_v3", api.prepare_v3);
    load_dlsym(h, "sqlite3_db_handle", api.db_handle);
    load_dlsym(h, "sqlite3_clear_bindings", api.clear_bindings);
    load_dlsym(h, "sqlite3_bind_parameter_count", api.bind_parameter_count);
    load_dlsym(h, "sqlite3_bind_parameter_index", api.bind_parameter_index);
    load_dlsym(h, "sqlite3_column_name", api.column_name);
    load_dlsym(h, "sqlite3_libversion", api.libversion);
    load_dlsym(h, "sqlite3_libversion_number", api.libversion_number);

    api.loaded = true;
    g_native_api = api;
}

const NativeSqliteApi& native_api() {
    std::call_once(g_native_once, init_native_sqlite);
    return g_native_api;
}

// ============================================================================
// Part 2: Clean-Room Pure-C++20 Embedded SQL Table Engine (Fallback)
// ============================================================================

std::string ascii_lower(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

std::string ascii_upper(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        out.push_back(static_cast<char>(std::toupper(ch)));
    }
    return out;
}

struct SqlValue {
    int type = kSqliteTypeNull;
    int64_t int_val = 0;
    double  real_val = 0.0;
    std::string text_val;
    std::vector<uint8_t> blob_val;

    static SqlValue make_null() {
        return SqlValue{};
    }
    static SqlValue make_int(int64_t v) {
        SqlValue sv;
        sv.type = kSqliteTypeInteger;
        sv.int_val = v;
        return sv;
    }
    static SqlValue make_real(double v) {
        SqlValue sv;
        sv.type = kSqliteTypeFloat;
        sv.real_val = v;
        return sv;
    }
    static SqlValue make_text(std::string v) {
        SqlValue sv;
        sv.type = kSqliteTypeText;
        sv.text_val = std::move(v);
        return sv;
    }
    static SqlValue make_blob(std::vector<uint8_t> v) {
        SqlValue sv;
        sv.type = kSqliteTypeBlob;
        sv.blob_val = std::move(v);
        return sv;
    }

    int64_t as_int64() const {
        switch (type) {
            case kSqliteTypeInteger: return int_val;
            case kSqliteTypeFloat:   return static_cast<int64_t>(real_val);
            case kSqliteTypeText: {
                if (text_val.empty()) return 0;
                char* endp = nullptr;
                long long v = std::strtoll(text_val.c_str(), &endp, 10);
                return static_cast<int64_t>(v);
            }
            default: return 0;
        }
    }

    double as_double() const {
        switch (type) {
            case kSqliteTypeInteger: return static_cast<double>(int_val);
            case kSqliteTypeFloat:   return real_val;
            case kSqliteTypeText: {
                if (text_val.empty()) return 0.0;
                char* endp = nullptr;
                return std::strtod(text_val.c_str(), &endp);
            }
            default: return 0.0;
        }
    }

    std::string as_text() const {
        switch (type) {
            case kSqliteTypeNull: return std::string();
            case kSqliteTypeInteger: {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(int_val));
                return std::string(buf);
            }
            case kSqliteTypeFloat: {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.15g", real_val);
                return std::string(buf);
            }
            case kSqliteTypeText:
                return text_val;
            case kSqliteTypeBlob:
                return std::string(reinterpret_cast<const char*>(blob_val.data()), blob_val.size());
            default:
                return std::string();
        }
    }

    bool is_truthy() const {
        switch (type) {
            case kSqliteTypeNull:    return false;
            case kSqliteTypeInteger: return int_val != 0;
            case kSqliteTypeFloat:   return real_val != 0.0;
            case kSqliteTypeText:    return as_double() != 0.0;
            case kSqliteTypeBlob:    return false;
            default:                 return false;
        }
    }
};

// SQLite storage-class ordering: NULL < (INT/REAL) < TEXT < BLOB
int compare_sql_values(const SqlValue& a, const SqlValue& b) {
    auto rank = [](int t) -> int {
        switch (t) {
            case kSqliteTypeNull:    return 0;
            case kSqliteTypeInteger: return 1;
            case kSqliteTypeFloat:   return 1;
            case kSqliteTypeText:    return 2;
            case kSqliteTypeBlob:    return 3;
            default:                 return 0;
        }
    };
    int ra = rank(a.type);
    int rb = rank(b.type);
    if (ra != rb) return (ra < rb) ? -1 : 1;

    if (ra == 0) return 0;
    if (ra == 1) {
        if (a.type == kSqliteTypeInteger && b.type == kSqliteTypeInteger) {
            if (a.int_val < b.int_val) return -1;
            if (a.int_val > b.int_val) return 1;
            return 0;
        }
        double da = a.as_double();
        double db = b.as_double();
        if (da < db) return -1;
        if (da > db) return 1;
        return 0;
    }
    if (ra == 2) {
        int c = a.text_val.compare(b.text_val);
        return (c < 0) ? -1 : (c > 0 ? 1 : 0);
    }
    size_t min_len = std::min(a.blob_val.size(), b.blob_val.size());
    if (min_len > 0) {
        int c = std::memcmp(a.blob_val.data(), b.blob_val.data(), min_len);
        if (c != 0) return (c < 0) ? -1 : 1;
    }
    if (a.blob_val.size() < b.blob_val.size()) return -1;
    if (a.blob_val.size() > b.blob_val.size()) return 1;
    return 0;
}

bool sql_like_match(const char* pat, const char* str) {
    while (*pat) {
        if (*pat == '%') {
            while (*pat == '%') ++pat;
            if (!*pat) return true;
            while (*str) {
                if (sql_like_match(pat, str)) return true;
                ++str;
            }
            return false;
        }
        if (!*str) return false;
        if (*pat == '_' ||
            std::tolower(static_cast<unsigned char>(*pat)) ==
                std::tolower(static_cast<unsigned char>(*str))) {
            ++pat;
            ++str;
        } else {
            return false;
        }
    }
    return *str == '\0';
}

// ---- Table schema & data ----
struct ColumnDef {
    std::string name;
    std::string name_lower;
    std::string type_affinity;
    bool is_primary_key = false;
    bool is_integer_pk  = false;
    bool not_null       = false;
    bool has_default    = false;
    SqlValue default_val;
};

struct TableRow {
    int64_t rowid = 0;
    std::vector<SqlValue> values;
};

struct SqlTable {
    std::string name;
    std::string name_lower;
    std::vector<ColumnDef> columns;
    std::vector<TableRow>  rows;
    int64_t next_rowid = 1;

    int find_column(const std::string& col_name) const {
        std::string lo = ascii_lower(col_name);
        for (size_t i = 0; i < columns.size(); ++i) {
            if (columns[i].name_lower == lo) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    int integer_pk_column() const {
        for (size_t i = 0; i < columns.size(); ++i) {
            if (columns[i].is_integer_pk) return static_cast<int>(i);
        }
        return -1;
    }

    int primary_key_column() const {
        for (size_t i = 0; i < columns.size(); ++i) {
            if (columns[i].is_primary_key) return static_cast<int>(i);
        }
        return -1;
    }
};

// ---- Embedded database persistence (simple binary format for file-backed DBs) ----
constexpr char kPersistMagic[8] = {'B', 'I', 'R', 'S', 'Q', 'L', '0', '1'};

void write_u32(FILE* f, uint32_t v) { std::fwrite(&v, sizeof(v), 1, f); }
void write_i64(FILE* f, int64_t v)  { std::fwrite(&v, sizeof(v), 1, f); }
void write_f64(FILE* f, double v)   { std::fwrite(&v, sizeof(v), 1, f); }
void write_str(FILE* f, const std::string& s) {
    write_u32(f, static_cast<uint32_t>(s.size()));
    if (!s.empty()) std::fwrite(s.data(), 1, s.size(), f);
}

bool read_u32(FILE* f, uint32_t& v) { return std::fread(&v, sizeof(v), 1, f) == 1; }
bool read_i64(FILE* f, int64_t& v)  { return std::fread(&v, sizeof(v), 1, f) == 1; }
bool read_f64(FILE* f, double& v)   { return std::fread(&v, sizeof(v), 1, f) == 1; }
bool read_str(FILE* f, std::string& s) {
    uint32_t n = 0;
    if (!read_u32(f, n) || n > (64u * 1024u * 1024u)) return false;
    s.resize(n);
    return n == 0 || std::fread(s.data(), 1, n, f) == n;
}

void write_value(FILE* f, const SqlValue& v) {
    uint8_t t = static_cast<uint8_t>(v.type);
    std::fwrite(&t, 1, 1, f);
    switch (v.type) {
        case kSqliteTypeInteger: write_i64(f, v.int_val); break;
        case kSqliteTypeFloat:   write_f64(f, v.real_val); break;
        case kSqliteTypeText:    write_str(f, v.text_val); break;
        case kSqliteTypeBlob: {
            write_u32(f, static_cast<uint32_t>(v.blob_val.size()));
            if (!v.blob_val.empty()) {
                std::fwrite(v.blob_val.data(), 1, v.blob_val.size(), f);
            }
            break;
        }
        default: break;
    }
}

bool read_value(FILE* f, SqlValue& v) {
    uint8_t t = 0;
    if (std::fread(&t, 1, 1, f) != 1) return false;
    v = SqlValue::make_null();
    v.type = static_cast<int>(t);
    switch (v.type) {
        case kSqliteTypeNull:    return true;
        case kSqliteTypeInteger: return read_i64(f, v.int_val);
        case kSqliteTypeFloat:   return read_f64(f, v.real_val);
        case kSqliteTypeText:    return read_str(f, v.text_val);
        case kSqliteTypeBlob: {
            uint32_t n = 0;
            if (!read_u32(f, n) || n > (64u * 1024u * 1024u)) return false;
            v.blob_val.resize(n);
            return n == 0 || std::fread(v.blob_val.data(), 1, n, f) == n;
        }
        default: return false;
    }
}

struct EmbeddedDb {
    std::mutex mu;
    std::string file_path; // empty or ":memory:" means in-memory only
    bool read_only = false;
    bool in_transaction = false;
    bool dirty = false;

    std::unordered_map<std::string, SqlTable> tables;
    std::unordered_map<std::string, SqlTable> tx_snapshot;

    int last_errcode = kSqliteOk;
    std::string last_errmsg = "not an error";
    int last_changes = 0;
    int total_changes = 0;
    int64_t last_insert_rowid = 0;

    void set_ok() {
        last_errcode = kSqliteOk;
        last_errmsg = "not an error";
    }

    int set_error(int code, std::string msg) {
        last_errcode = code;
        last_errmsg = std::move(msg);
        return code;
    }

    bool is_file_backed() const {
        return !file_path.empty() && file_path != ":memory:";
    }

    bool persist_to_disk() {
        if (!is_file_backed() || read_only || !dirty) return true;
        FILE* f = std::fopen(file_path.c_str(), "wb");
        if (!f) return false;
        std::fwrite(kPersistMagic, 1, sizeof(kPersistMagic), f);
        write_u32(f, static_cast<uint32_t>(tables.size()));
        for (const auto& kv : tables) {
            const SqlTable& t = kv.second;
            write_str(f, t.name);
            write_i64(f, t.next_rowid);
            write_u32(f, static_cast<uint32_t>(t.columns.size()));
            for (const ColumnDef& c : t.columns) {
                write_str(f, c.name);
                write_str(f, c.type_affinity);
                uint8_t flags = static_cast<uint8_t>(
                    (c.is_primary_key ? 1u : 0u) |
                    (c.is_integer_pk ? 2u : 0u) |
                    (c.not_null ? 4u : 0u) |
                    (c.has_default ? 8u : 0u));
                std::fwrite(&flags, 1, 1, f);
                if (c.has_default) write_value(f, c.default_val);
            }
            write_u32(f, static_cast<uint32_t>(t.rows.size()));
            for (const TableRow& r : t.rows) {
                write_i64(f, r.rowid);
                write_u32(f, static_cast<uint32_t>(r.values.size()));
                for (const SqlValue& val : r.values) {
                    write_value(f, val);
                }
            }
        }
        std::fclose(f);
        dirty = false;
        return true;
    }

    bool load_from_disk() {
        if (!is_file_backed()) return true;
        FILE* f = std::fopen(file_path.c_str(), "rb");
        if (!f) return false;

        std::fseek(f, 0, SEEK_END);
        long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (sz == 0) {
            std::fclose(f);
            return true;
        }

        char magic[8]{};
        if (std::fread(magic, 1, sizeof(magic), f) != sizeof(magic) ||
            std::memcmp(magic, kPersistMagic, sizeof(kPersistMagic)) != 0) {
            std::fclose(f);
            return false;
        }

        uint32_t num_tables = 0;
        if (!read_u32(f, num_tables)) { std::fclose(f); return false; }

        std::unordered_map<std::string, SqlTable> loaded;
        for (uint32_t ti = 0; ti < num_tables; ++ti) {
            SqlTable t;
            if (!read_str(f, t.name) || !read_i64(f, t.next_rowid)) {
                std::fclose(f);
                return false;
            }
            t.name_lower = ascii_lower(t.name);
            uint32_t num_cols = 0;
            if (!read_u32(f, num_cols)) { std::fclose(f); return false; }
            t.columns.resize(num_cols);
            for (uint32_t ci = 0; ci < num_cols; ++ci) {
                ColumnDef& c = t.columns[ci];
                uint8_t flags = 0;
                if (!read_str(f, c.name) || !read_str(f, c.type_affinity) ||
                    std::fread(&flags, 1, 1, f) != 1) {
                    std::fclose(f);
                    return false;
                }
                c.name_lower = ascii_lower(c.name);
                c.is_primary_key = (flags & 1u) != 0;
                c.is_integer_pk  = (flags & 2u) != 0;
                c.not_null       = (flags & 4u) != 0;
                c.has_default    = (flags & 8u) != 0;
                if (c.has_default && !read_value(f, c.default_val)) {
                    std::fclose(f);
                    return false;
                }
            }
            uint32_t num_rows = 0;
            if (!read_u32(f, num_rows)) { std::fclose(f); return false; }
            t.rows.resize(num_rows);
            for (uint32_t ri = 0; ri < num_rows; ++ri) {
                TableRow& r = t.rows[ri];
                uint32_t nv = 0;
                if (!read_i64(f, r.rowid) || !read_u32(f, nv)) {
                    std::fclose(f);
                    return false;
                }
                r.values.resize(nv);
                for (uint32_t vi = 0; vi < nv; ++vi) {
                    if (!read_value(f, r.values[vi])) {
                        std::fclose(f);
                        return false;
                    }
                }
            }
            loaded[t.name_lower] = std::move(t);
        }
        std::fclose(f);
        tables = std::move(loaded);
        return true;
    }
};

struct EmbeddedDbHandle {
    std::shared_ptr<EmbeddedDb> db;
};

// ---- SQL Lexer ----
enum class TokKind {
    Eof,
    Ident,
    IntLit,
    RealLit,
    StrLit,
    BlobLit,
    Param,      // ? or ?N or :name / @name / $name
    LParen,
    RParen,
    Comma,
    Semicolon,
    Dot,
    Star,
    Plus,
    Minus,
    Slash,
    Percent,
    Concat,     // ||
    Eq,         // = or ==
    Neq,        // != or <>
    Lt,
    Le,
    Gt,
    Ge,
    Invalid,
};

struct Token {
    TokKind kind = TokKind::Eof;
    std::string text;
    int64_t int_val = 0;
    double  real_val = 0.0;
    std::vector<uint8_t> blob_val;
    int param_index = 0; // 1-based for Param tokens
    size_t pos = 0;
};

struct LexResult {
    std::vector<Token> tokens;
    std::unordered_map<std::string, int> named_params;
    int max_param_index = 0;
    size_t tail_offset = 0; // offset right after first ';' or end of input
    bool ok = true;
    std::string err;
};

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

LexResult lex_single_statement(const char* sql, size_t len) {
    LexResult res;
    size_t i = 0;
    int next_anon_param = 1;

    while (i < len) {
        // Skip whitespace
        while (i < len && std::isspace(static_cast<unsigned char>(sql[i]))) ++i;
        if (i >= len) break;

        // Skip -- line comments
        if (sql[i] == '-' && i + 1 < len && sql[i + 1] == '-') {
            i += 2;
            while (i < len && sql[i] != '\n') ++i;
            continue;
        }
        // Skip /* block comments */
        if (sql[i] == '/' && i + 1 < len && sql[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(sql[i] == '*' && sql[i + 1] == '/')) ++i;
            if (i + 1 >= len) {
                res.ok = false;
                res.err = "unterminated block comment";
                return res;
            }
            i += 2;
            continue;
        }

        size_t start = i;
        char c = sql[i];

        if (c == ';') {
            ++i;
            if (res.tokens.empty()) {
                // Skip leading empty statements
                continue;
            }
            res.tail_offset = i;
            return res;
        }

        // Single-quoted string literal
        if (c == '\'') {
            ++i;
            std::string s;
            bool closed = false;
            while (i < len) {
                if (sql[i] == '\'') {
                    if (i + 1 < len && sql[i + 1] == '\'') {
                        s.push_back('\'');
                        i += 2;
                    } else {
                        ++i;
                        closed = true;
                        break;
                    }
                } else {
                    s.push_back(sql[i++]);
                }
            }
            if (!closed) {
                res.ok = false;
                res.err = "unterminated string literal";
                return res;
            }
            Token tok;
            tok.kind = TokKind::StrLit;
            tok.text = std::move(s);
            tok.pos = start;
            res.tokens.push_back(std::move(tok));
            continue;
        }

        // Blob literal X'...' or x'...'
        if ((c == 'X' || c == 'x') && i + 1 < len && sql[i + 1] == '\'') {
            i += 2;
            std::vector<uint8_t> bytes;
            bool closed = false;
            std::string hex_chars;
            while (i < len) {
                if (sql[i] == '\'') {
                    ++i;
                    closed = true;
                    break;
                }
                hex_chars.push_back(sql[i++]);
            }
            if (!closed || (hex_chars.size() % 2u) != 0) {
                res.ok = false;
                res.err = "invalid blob literal";
                return res;
            }
            bytes.reserve(hex_chars.size() / 2u);
            for (size_t k = 0; k < hex_chars.size(); k += 2) {
                int hi = hex_digit(hex_chars[k]);
                int lo = hex_digit(hex_chars[k + 1]);
                if (hi < 0 || lo < 0) {
                    res.ok = false;
                    res.err = "invalid hex digit in blob literal";
                    return res;
                }
                bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
            }
            Token tok;
            tok.kind = TokKind::BlobLit;
            tok.blob_val = std::move(bytes);
            tok.pos = start;
            res.tokens.push_back(std::move(tok));
            continue;
        }

        // Quoted identifier: "...", `...`, [...]
        if (c == '"' || c == '`' || c == '[') {
            char end_ch = (c == '[') ? ']' : c;
            ++i;
            std::string id;
            bool closed = false;
            while (i < len) {
                if (sql[i] == end_ch) {
                    if (end_ch != ']' && i + 1 < len && sql[i + 1] == end_ch) {
                        id.push_back(end_ch);
                        i += 2;
                    } else {
                        ++i;
                        closed = true;
                        break;
                    }
                } else {
                    id.push_back(sql[i++]);
                }
            }
            if (!closed) {
                res.ok = false;
                res.err = "unterminated quoted identifier";
                return res;
            }
            Token tok;
            tok.kind = TokKind::Ident;
            tok.text = std::move(id);
            tok.pos = start;
            res.tokens.push_back(std::move(tok));
            continue;
        }

        // Parameter placeholders: ?, ?NNN, :name, @name, $name
        if (c == '?') {
            ++i;
            int idx = 0;
            if (i < len && std::isdigit(static_cast<unsigned char>(sql[i]))) {
                while (i < len && std::isdigit(static_cast<unsigned char>(sql[i]))) {
                    idx = idx * 10 + (sql[i] - '0');
                    ++i;
                }
                if (idx <= 0) {
                    res.ok = false;
                    res.err = "invalid parameter index";
                    return res;
                }
                if (idx >= next_anon_param) next_anon_param = idx + 1;
            } else {
                idx = next_anon_param++;
            }
            if (idx > res.max_param_index) res.max_param_index = idx;
            Token tok;
            tok.kind = TokKind::Param;
            tok.text = std::string(sql + start, i - start);
            tok.param_index = idx;
            tok.pos = start;
            res.tokens.push_back(std::move(tok));
            continue;
        }
        if (c == ':' || c == '@' || c == '$') {
            ++i;
            while (i < len &&
                   (std::isalnum(static_cast<unsigned char>(sql[i])) || sql[i] == '_')) {
                ++i;
            }
            std::string pname(sql + start, i - start);
            auto it = res.named_params.find(pname);
            int idx = 0;
            if (it != res.named_params.end()) {
                idx = it->second;
            } else {
                idx = next_anon_param++;
                res.named_params[pname] = idx;
            }
            if (idx > res.max_param_index) res.max_param_index = idx;
            Token tok;
            tok.kind = TokKind::Param;
            tok.text = std::move(pname);
            tok.param_index = idx;
            tok.pos = start;
            res.tokens.push_back(std::move(tok));
            continue;
        }

        // Numeric literal
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '.' && i + 1 < len && std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
            bool is_float = false;
            while (i < len && std::isdigit(static_cast<unsigned char>(sql[i]))) ++i;
            if (i < len && sql[i] == '.') {
                is_float = true;
                ++i;
                while (i < len && std::isdigit(static_cast<unsigned char>(sql[i]))) ++i;
            }
            if (i < len && (sql[i] == 'e' || sql[i] == 'E')) {
                is_float = true;
                ++i;
                if (i < len && (sql[i] == '+' || sql[i] == '-')) ++i;
                while (i < len && std::isdigit(static_cast<unsigned char>(sql[i]))) ++i;
            }
            std::string num(sql + start, i - start);
            Token tok;
            tok.text = num;
            tok.pos = start;
            if (is_float) {
                tok.kind = TokKind::RealLit;
                char* endp = nullptr;
                tok.real_val = std::strtod(num.c_str(), &endp);
            } else {
                tok.kind = TokKind::IntLit;
                char* endp = nullptr;
                tok.int_val = static_cast<int64_t>(std::strtoll(num.c_str(), &endp, 10));
            }
            res.tokens.push_back(std::move(tok));
            continue;
        }

        // Bare identifier or keyword
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            while (i < len &&
                   (std::isalnum(static_cast<unsigned char>(sql[i])) || sql[i] == '_')) {
                ++i;
            }
            Token tok;
            tok.kind = TokKind::Ident;
            tok.text = std::string(sql + start, i - start);
            tok.pos = start;
            res.tokens.push_back(std::move(tok));
            continue;
        }

        // Multi-character operators
        auto push_op = [&](TokKind k, size_t n) {
            Token tok;
            tok.kind = k;
            tok.text = std::string(sql + start, n);
            tok.pos = start;
            res.tokens.push_back(std::move(tok));
            i += n;
        };

        if (c == '|' && i + 1 < len && sql[i + 1] == '|') { push_op(TokKind::Concat, 2); continue; }
        if (c == '=' && i + 1 < len && sql[i + 1] == '=') { push_op(TokKind::Eq, 2); continue; }
        if (c == '!' && i + 1 < len && sql[i + 1] == '=') { push_op(TokKind::Neq, 2); continue; }
        if (c == '<' && i + 1 < len && sql[i + 1] == '>') { push_op(TokKind::Neq, 2); continue; }
        if (c == '<' && i + 1 < len && sql[i + 1] == '=') { push_op(TokKind::Le, 2); continue; }
        if (c == '>' && i + 1 < len && sql[i + 1] == '=') { push_op(TokKind::Ge, 2); continue; }

        switch (c) {
            case '(': push_op(TokKind::LParen, 1); continue;
            case ')': push_op(TokKind::RParen, 1); continue;
            case ',': push_op(TokKind::Comma, 1); continue;
            case '.': push_op(TokKind::Dot, 1); continue;
            case '*': push_op(TokKind::Star, 1); continue;
            case '+': push_op(TokKind::Plus, 1); continue;
            case '-': push_op(TokKind::Minus, 1); continue;
            case '/': push_op(TokKind::Slash, 1); continue;
            case '%': push_op(TokKind::Percent, 1); continue;
            case '=': push_op(TokKind::Eq, 1); continue;
            case '<': push_op(TokKind::Lt, 1); continue;
            case '>': push_op(TokKind::Gt, 1); continue;
            default:
                res.ok = false;
                res.err = std::string("unexpected character: ") + c;
                return res;
        }
    }

    res.tail_offset = i;
    return res;
}

// ---- AST for Expressions and Statements ----
enum class ExprKind {
    Literal,
    Param,
    Column,
    Unary,
    Binary,
    IsNull,
    Aggregate,
};

enum class UnaryOp { Neg, Pos, Not };
enum class BinOp {
    Add, Sub, Mul, Div, Mod, Concat,
    Eq, Neq, Lt, Le, Gt, Ge,
    Like, NotLike,
    And, Or,
};
enum class AggOp { CountStar, Count, Sum, Min, Max, Avg };

struct Expr {
    ExprKind kind = ExprKind::Literal;
    SqlValue literal;
    int param_index = 0;
    std::string table_qual;
    std::string col_name;
    UnaryOp unary_op = UnaryOp::Pos;
    BinOp bin_op = BinOp::Eq;
    bool negate_is_null = false;
    AggOp agg_op = AggOp::CountStar;
    std::unique_ptr<Expr> left;
    std::unique_ptr<Expr> right;
};

enum class StmtKind {
    NoOp,
    CreateTable,
    DropTable,
    Insert,
    Select,
    Update,
    Delete,
    BeginTx,
    CommitTx,
    RollbackTx,
};

enum class ConflictPolicy { Abort, Replace, Ignore };

struct SelectItem {
    bool is_star = false;
    std::unique_ptr<Expr> expr;
    std::string alias;
    std::string raw_label;
};

struct OrderByItem {
    std::unique_ptr<Expr> expr;
    bool desc = false;
};

struct ParsedStmt {
    StmtKind kind = StmtKind::NoOp;
    std::string table_name;
    bool if_not_exists = false;
    bool if_exists = false;
    ConflictPolicy conflict = ConflictPolicy::Abort;

    // CREATE TABLE
    std::vector<ColumnDef> create_cols;

    // INSERT
    std::vector<std::string> insert_cols;
    std::vector<std::vector<std::unique_ptr<Expr>>> insert_rows;

    // SELECT
    bool select_distinct = false;
    std::vector<SelectItem> select_items;
    std::unique_ptr<Expr> where_expr;
    std::vector<OrderByItem> order_by;
    bool has_limit = false;
    std::unique_ptr<Expr> limit_expr;
    bool has_offset = false;
    std::unique_ptr<Expr> offset_expr;

    // UPDATE
    std::vector<std::pair<std::string, std::unique_ptr<Expr>>> update_sets;
};

// ---- Recursive Descent SQL Parser ----
class SqlParser {
public:
    explicit SqlParser(const std::vector<Token>& toks) : toks_(toks) {}

    bool parse(ParsedStmt& out, std::string& err) {
        if (at_end()) {
            out.kind = StmtKind::NoOp;
            return true;
        }
        if (match_kw("CREATE")) return parse_create(out, err);
        if (match_kw("DROP"))   return parse_drop(out, err);
        if (match_kw("INSERT")) return parse_insert(out, err);
        if (match_kw("REPLACE")) {
            out.conflict = ConflictPolicy::Replace;
            return parse_insert_after_verb(out, err);
        }
        if (match_kw("SELECT")) return parse_select(out, err);
        if (match_kw("UPDATE")) return parse_update(out, err);
        if (match_kw("DELETE")) return parse_delete(out, err);
        if (match_kw("BEGIN")) {
            out.kind = StmtKind::BeginTx;
            return true;
        }
        if (match_kw("COMMIT") || match_kw("END")) {
            out.kind = StmtKind::CommitTx;
            return true;
        }
        if (match_kw("ROLLBACK")) {
            out.kind = StmtKind::RollbackTx;
            return true;
        }
        if (match_kw("PRAGMA")) {
            out.kind = StmtKind::NoOp;
            return true;
        }
        err = "unsupported SQL statement near '" + peek().text + "'";
        return false;
    }

private:
    const std::vector<Token>& toks_;
    size_t pos_ = 0;

    bool at_end() const { return pos_ >= toks_.size(); }
    const Token& peek(size_t offset = 0) const {
        static const Token kEof{};
        return (pos_ + offset < toks_.size()) ? toks_[pos_ + offset] : kEof;
    }
    const Token& advance() {
        const Token& t = peek();
        if (pos_ < toks_.size()) ++pos_;
        return t;
    }
    bool check(TokKind k) const { return !at_end() && peek().kind == k; }
    bool match(TokKind k) {
        if (check(k)) { advance(); return true; }
        return false;
    }
    bool check_kw(const char* kw, size_t offset = 0) const {
        if (pos_ + offset >= toks_.size()) return false;
        const Token& t = toks_[pos_ + offset];
        return t.kind == TokKind::Ident && ascii_upper(t.text) == kw;
    }
    bool match_kw(const char* kw) {
        if (check_kw(kw)) { advance(); return true; }
        return false;
    }
    bool expect_ident(std::string& out, std::string& err, const char* what) {
        if (!check(TokKind::Ident)) {
            err = std::string("expected ") + what;
            return false;
        }
        out = advance().text;
        return true;
    }

    bool parse_create(ParsedStmt& out, std::string& err) {
        // Accept CREATE [UNIQUE] INDEX ... as NoOp
        if (match_kw("UNIQUE") || check_kw("INDEX")) {
            if (match_kw("INDEX")) {
                out.kind = StmtKind::NoOp;
                return true;
            }
            err = "expected INDEX after CREATE UNIQUE";
            return false;
        }
        match_kw("TEMP");
        match_kw("TEMPORARY");
        if (!match_kw("TABLE")) {
            err = "expected TABLE after CREATE";
            return false;
        }
        out.kind = StmtKind::CreateTable;
        if (match_kw("IF")) {
            if (!match_kw("NOT") || !match_kw("EXISTS")) {
                err = "expected NOT EXISTS after IF";
                return false;
            }
            out.if_not_exists = true;
        }
        if (!expect_ident(out.table_name, err, "table name")) return false;
        if (!match(TokKind::LParen)) {
            err = "expected '(' in CREATE TABLE";
            return false;
        }

        while (!at_end() && !check(TokKind::RParen)) {
            // Skip table-level constraints
            if (check_kw("PRIMARY") || check_kw("UNIQUE") || check_kw("FOREIGN") ||
                check_kw("CHECK") || check_kw("CONSTRAINT")) {
                // Handle table-level PRIMARY KEY (col)
                if (check_kw("PRIMARY") && check_kw("KEY", 1)) {
                    advance();
                    advance();
                    if (match(TokKind::LParen)) {
                        if (check(TokKind::Ident)) {
                            std::string pk_col = ascii_lower(advance().text);
                            if (check(TokKind::RParen)) {
                                for (ColumnDef& c : out.create_cols) {
                                    if (c.name_lower == pk_col) {
                                        c.is_primary_key = true;
                                        if (c.type_affinity == "INTEGER") c.is_integer_pk = true;
                                    }
                                }
                            }
                        }
                        int depth = 1;
                        while (!at_end() && depth > 0) {
                            if (check(TokKind::LParen)) ++depth;
                            else if (check(TokKind::RParen)) --depth;
                            advance();
                        }
                    }
                } else {
                    int depth = 0;
                    while (!at_end()) {
                        if (depth == 0 && (check(TokKind::Comma) || check(TokKind::RParen))) break;
                        if (check(TokKind::LParen)) ++depth;
                        else if (check(TokKind::RParen)) --depth;
                        advance();
                    }
                }
                match(TokKind::Comma);
                continue;
            }

            ColumnDef col;
            if (!expect_ident(col.name, err, "column name")) return false;
            col.name_lower = ascii_lower(col.name);

            // Optional type name(s) like INTEGER, VARCHAR(255), DOUBLE PRECISION
            std::string raw_type;
            while (!at_end() && check(TokKind::Ident) &&
                   !check_kw("PRIMARY") && !check_kw("NOT") && !check_kw("NULL") &&
                   !check_kw("UNIQUE") && !check_kw("DEFAULT") && !check_kw("CHECK") &&
                   !check_kw("REFERENCES") && !check_kw("COLLATE") && !check_kw("CONSTRAINT") &&
                   !check_kw("AUTOINCREMENT")) {
                if (!raw_type.empty()) raw_type.push_back(' ');
                raw_type += ascii_upper(advance().text);
                if (match(TokKind::LParen)) {
                    int depth = 1;
                    while (!at_end() && depth > 0) {
                        if (check(TokKind::LParen)) ++depth;
                        else if (check(TokKind::RParen)) --depth;
                        advance();
                    }
                }
            }
            if (raw_type.find("INT") != std::string::npos) {
                col.type_affinity = "INTEGER";
            } else if (raw_type.find("CHAR") != std::string::npos ||
                       raw_type.find("CLOB") != std::string::npos ||
                       raw_type.find("TEXT") != std::string::npos) {
                col.type_affinity = "TEXT";
            } else if (raw_type.find("BLOB") != std::string::npos) {
                col.type_affinity = "BLOB";
            } else if (raw_type.find("REAL") != std::string::npos ||
                       raw_type.find("FLOA") != std::string::npos ||
                       raw_type.find("DOUB") != std::string::npos) {
                col.type_affinity = "REAL";
            } else {
                col.type_affinity = raw_type;
            }

            // Column constraints
            while (!at_end() && !check(TokKind::Comma) && !check(TokKind::RParen)) {
                if (match_kw("PRIMARY")) {
                    match_kw("KEY");
                    match_kw("ASC");
                    match_kw("DESC");
                    col.is_primary_key = true;
                    if (raw_type == "INTEGER" || raw_type == "INT") {
                        col.is_integer_pk = true;
                    }
                    match_kw("AUTOINCREMENT");
                } else if (match_kw("AUTOINCREMENT")) {
                    col.is_integer_pk = true;
                    col.is_primary_key = true;
                } else if (match_kw("NOT")) {
                    if (match_kw("NULL")) col.not_null = true;
                } else if (match_kw("DEFAULT")) {
                    bool wrapped = match(TokKind::LParen);
                    bool neg = match(TokKind::Minus);
                    if (check(TokKind::IntLit)) {
                        int64_t v = advance().int_val;
                        col.default_val = SqlValue::make_int(neg ? -v : v);
                        col.has_default = true;
                    } else if (check(TokKind::RealLit)) {
                        double v = advance().real_val;
                        col.default_val = SqlValue::make_real(neg ? -v : v);
                        col.has_default = true;
                    } else if (check(TokKind::StrLit)) {
                        col.default_val = SqlValue::make_text(advance().text);
                        col.has_default = true;
                    } else if (match_kw("NULL")) {
                        col.default_val = SqlValue::make_null();
                        col.has_default = true;
                    } else if (check(TokKind::Ident)) {
                        col.default_val = SqlValue::make_text(advance().text);
                        col.has_default = true;
                    }
                    if (wrapped) match(TokKind::RParen);
                } else if (check(TokKind::LParen)) {
                    int depth = 1;
                    advance();
                    while (!at_end() && depth > 0) {
                        if (check(TokKind::LParen)) ++depth;
                        else if (check(TokKind::RParen)) --depth;
                        advance();
                    }
                } else {
                    advance();
                }
            }

            out.create_cols.push_back(std::move(col));
            if (!match(TokKind::Comma)) break;
        }

        if (!match(TokKind::RParen)) {
            err = "expected ')' in CREATE TABLE";
            return false;
        }
        return true;
    }

    bool parse_drop(ParsedStmt& out, std::string& err) {
        if (match_kw("INDEX")) {
            out.kind = StmtKind::NoOp;
            return true;
        }
        if (!match_kw("TABLE")) {
            err = "expected TABLE after DROP";
            return false;
        }
        out.kind = StmtKind::DropTable;
        if (match_kw("IF")) {
            if (!match_kw("EXISTS")) {
                err = "expected EXISTS after IF";
                return false;
            }
            out.if_exists = true;
        }
        return expect_ident(out.table_name, err, "table name");
    }

    bool parse_insert(ParsedStmt& out, std::string& err) {
        if (match_kw("OR")) {
            if (match_kw("REPLACE")) out.conflict = ConflictPolicy::Replace;
            else if (match_kw("IGNORE")) out.conflict = ConflictPolicy::Ignore;
            else if (match_kw("ABORT") || match_kw("FAIL") || match_kw("ROLLBACK")) {
                out.conflict = ConflictPolicy::Abort;
            } else {
                err = "unexpected conflict policy after INSERT OR";
                return false;
            }
        }
        return parse_insert_after_verb(out, err);
    }

    bool parse_insert_after_verb(ParsedStmt& out, std::string& err) {
        out.kind = StmtKind::Insert;
        if (!match_kw("INTO")) {
            err = "expected INTO in INSERT statement";
            return false;
        }
        if (!expect_ident(out.table_name, err, "table name")) return false;

        if (match(TokKind::LParen)) {
            while (!at_end() && !check(TokKind::RParen)) {
                std::string col;
                if (!expect_ident(col, err, "column name")) return false;
                out.insert_cols.push_back(std::move(col));
                if (!match(TokKind::Comma)) break;
            }
            if (!match(TokKind::RParen)) {
                err = "expected ')' after INSERT column list";
                return false;
            }
        }

        if (!match_kw("VALUES")) {
            err = "expected VALUES in INSERT statement";
            return false;
        }

        do {
            if (!match(TokKind::LParen)) {
                err = "expected '(' in VALUES";
                return false;
            }
            std::vector<std::unique_ptr<Expr>> row_exprs;
            while (!at_end() && !check(TokKind::RParen)) {
                std::unique_ptr<Expr> e = parse_expr(err);
                if (!e) return false;
                row_exprs.push_back(std::move(e));
                if (!match(TokKind::Comma)) break;
            }
            if (!match(TokKind::RParen)) {
                err = "expected ')' in VALUES";
                return false;
            }
            out.insert_rows.push_back(std::move(row_exprs));
        } while (match(TokKind::Comma));

        return true;
    }

    bool parse_select(ParsedStmt& out, std::string& err) {
        out.kind = StmtKind::Select;
        if (match_kw("DISTINCT")) out.select_distinct = true;
        else match_kw("ALL");

        // Select list
        do {
            SelectItem item;
            if (match(TokKind::Star)) {
                item.is_star = true;
                item.raw_label = "*";
            } else if (check(TokKind::Ident) &&
                       peek(1).kind == TokKind::Dot &&
                       peek(2).kind == TokKind::Star) {
                advance();
                advance();
                advance();
                item.is_star = true;
                item.raw_label = "*";
            } else {
                size_t expr_start = pos_;
                item.expr = parse_expr(err);
                if (!item.expr) return false;
                if (item.expr->kind == ExprKind::Column) {
                    item.raw_label = item.expr->col_name;
                } else {
                    for (size_t k = expr_start; k < pos_; ++k) {
                        item.raw_label += toks_[k].text;
                    }
                }
                if (match_kw("AS")) {
                    if (!expect_ident(item.alias, err, "column alias")) return false;
                } else if (check(TokKind::Ident) &&
                           !check_kw("FROM") && !check_kw("WHERE") &&
                           !check_kw("ORDER") && !check_kw("LIMIT") &&
                           !check_kw("GROUP") && !check_kw("HAVING")) {
                    item.alias = advance().text;
                }
            }
            out.select_items.push_back(std::move(item));
        } while (match(TokKind::Comma));

        if (match_kw("FROM")) {
            if (!expect_ident(out.table_name, err, "table name")) return false;
            // Optional table alias
            if (match_kw("AS")) {
                std::string dummy;
                if (!expect_ident(dummy, err, "table alias")) return false;
            } else if (check(TokKind::Ident) &&
                       !check_kw("WHERE") && !check_kw("ORDER") &&
                       !check_kw("LIMIT") && !check_kw("GROUP") &&
                       !check_kw("HAVING")) {
                advance();
            }
        }

        if (match_kw("WHERE")) {
            out.where_expr = parse_expr(err);
            if (!out.where_expr) return false;
        }

        if (match_kw("ORDER")) {
            if (!match_kw("BY")) {
                err = "expected BY after ORDER";
                return false;
            }
            do {
                OrderByItem ob;
                ob.expr = parse_expr(err);
                if (!ob.expr) return false;
                if (match_kw("DESC")) ob.desc = true;
                else match_kw("ASC");
                out.order_by.push_back(std::move(ob));
            } while (match(TokKind::Comma));
        }

        if (match_kw("LIMIT")) {
            out.has_limit = true;
            out.limit_expr = parse_expr(err);
            if (!out.limit_expr) return false;
            if (match_kw("OFFSET")) {
                out.has_offset = true;
                out.offset_expr = parse_expr(err);
                if (!out.offset_expr) return false;
            } else if (match(TokKind::Comma)) {
                // MySQL/SQLite LIMIT offset, count
                out.offset_expr = std::move(out.limit_expr);
                out.has_offset = true;
                out.limit_expr = parse_expr(err);
                if (!out.limit_expr) return false;
            }
        }

        return true;
    }

    bool parse_update(ParsedStmt& out, std::string& err) {
        out.kind = StmtKind::Update;
        if (match_kw("OR")) {
            if (match_kw("REPLACE")) out.conflict = ConflictPolicy::Replace;
            else if (match_kw("IGNORE")) out.conflict = ConflictPolicy::Ignore;
            else advance();
        }
        if (!expect_ident(out.table_name, err, "table name")) return false;
        if (!match_kw("SET")) {
            err = "expected SET in UPDATE statement";
            return false;
        }
        do {
            std::string col;
            if (!expect_ident(col, err, "column name")) return false;
            if (!match(TokKind::Eq)) {
                err = "expected '=' in UPDATE SET";
                return false;
            }
            std::unique_ptr<Expr> val = parse_expr(err);
            if (!val) return false;
            out.update_sets.emplace_back(std::move(col), std::move(val));
        } while (match(TokKind::Comma));

        if (match_kw("WHERE")) {
            out.where_expr = parse_expr(err);
            if (!out.where_expr) return false;
        }
        return true;
    }

    bool parse_delete(ParsedStmt& out, std::string& err) {
        out.kind = StmtKind::Delete;
        if (!match_kw("FROM")) {
            err = "expected FROM in DELETE statement";
            return false;
        }
        if (!expect_ident(out.table_name, err, "table name")) return false;
        if (match_kw("WHERE")) {
            out.where_expr = parse_expr(err);
            if (!out.where_expr) return false;
        }
        return true;
    }

    // ---- Expression precedence climbing ----
    std::unique_ptr<Expr> parse_expr(std::string& err) { return parse_or(err); }

    std::unique_ptr<Expr> parse_or(std::string& err) {
        auto lhs = parse_and(err);
        if (!lhs) return nullptr;
        while (match_kw("OR")) {
            auto rhs = parse_and(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = BinOp::Or;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<Expr> parse_and(std::string& err) {
        auto lhs = parse_not(err);
        if (!lhs) return nullptr;
        while (match_kw("AND")) {
            auto rhs = parse_not(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = BinOp::And;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<Expr> parse_not(std::string& err) {
        if (match_kw("NOT")) {
            auto sub = parse_not(err);
            if (!sub) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Unary;
            node->unary_op = UnaryOp::Not;
            node->left = std::move(sub);
            return node;
        }
        return parse_comparison(err);
    }

    std::unique_ptr<Expr> parse_comparison(std::string& err) {
        auto lhs = parse_additive(err);
        if (!lhs) return nullptr;

        if (match_kw("IS")) {
            bool neg = match_kw("NOT");
            if (match_kw("NULL")) {
                auto node = std::make_unique<Expr>();
                node->kind = ExprKind::IsNull;
                node->negate_is_null = neg;
                node->left = std::move(lhs);
                return node;
            }
            // IS [NOT] <expr>
            auto rhs = parse_additive(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = neg ? BinOp::Neq : BinOp::Eq;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            return node;
        }

        if (check_kw("NOT") && check_kw("LIKE", 1)) {
            advance();
            advance();
            auto rhs = parse_additive(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = BinOp::NotLike;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            return node;
        }
        if (match_kw("LIKE")) {
            auto rhs = parse_additive(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = BinOp::Like;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            return node;
        }

        BinOp op{};
        bool matched = true;
        if (match(TokKind::Eq))       op = BinOp::Eq;
        else if (match(TokKind::Neq)) op = BinOp::Neq;
        else if (match(TokKind::Lt))  op = BinOp::Lt;
        else if (match(TokKind::Le))  op = BinOp::Le;
        else if (match(TokKind::Gt))  op = BinOp::Gt;
        else if (match(TokKind::Ge))  op = BinOp::Ge;
        else matched = false;

        if (matched) {
            auto rhs = parse_additive(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = op;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            return node;
        }
        return lhs;
    }

    std::unique_ptr<Expr> parse_additive(std::string& err) {
        auto lhs = parse_multiplicative(err);
        if (!lhs) return nullptr;
        while (true) {
            BinOp op{};
            if (match(TokKind::Plus))        op = BinOp::Add;
            else if (match(TokKind::Minus))  op = BinOp::Sub;
            else if (match(TokKind::Concat)) op = BinOp::Concat;
            else break;
            auto rhs = parse_multiplicative(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = op;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<Expr> parse_multiplicative(std::string& err) {
        auto lhs = parse_unary(err);
        if (!lhs) return nullptr;
        while (true) {
            BinOp op{};
            if (match(TokKind::Star))         op = BinOp::Mul;
            else if (match(TokKind::Slash))   op = BinOp::Div;
            else if (match(TokKind::Percent)) op = BinOp::Mod;
            else break;
            auto rhs = parse_unary(err);
            if (!rhs) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Binary;
            node->bin_op = op;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<Expr> parse_unary(std::string& err) {
        if (match(TokKind::Minus)) {
            auto sub = parse_unary(err);
            if (!sub) return nullptr;
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Unary;
            node->unary_op = UnaryOp::Neg;
            node->left = std::move(sub);
            return node;
        }
        if (match(TokKind::Plus)) {
            return parse_unary(err);
        }
        return parse_primary(err);
    }

    std::unique_ptr<Expr> parse_primary(std::string& err) {
        if (match(TokKind::LParen)) {
            auto inner = parse_expr(err);
            if (!inner) return nullptr;
            if (!match(TokKind::RParen)) {
                err = "expected ')'";
                return nullptr;
            }
            return inner;
        }
        if (check(TokKind::IntLit)) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Literal;
            node->literal = SqlValue::make_int(advance().int_val);
            return node;
        }
        if (check(TokKind::RealLit)) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Literal;
            node->literal = SqlValue::make_real(advance().real_val);
            return node;
        }
        if (check(TokKind::StrLit)) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Literal;
            node->literal = SqlValue::make_text(advance().text);
            return node;
        }
        if (check(TokKind::BlobLit)) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Literal;
            node->literal = SqlValue::make_blob(advance().blob_val);
            return node;
        }
        if (check(TokKind::Param)) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Param;
            node->param_index = advance().param_index;
            return node;
        }
        if (match_kw("NULL")) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Literal;
            node->literal = SqlValue::make_null();
            return node;
        }
        if (match_kw("TRUE")) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Literal;
            node->literal = SqlValue::make_int(1);
            return node;
        }
        if (match_kw("FALSE")) {
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Literal;
            node->literal = SqlValue::make_int(0);
            return node;
        }
        if (check(TokKind::Ident)) {
            std::string name = advance().text;
            std::string up = ascii_upper(name);
            // Aggregate function call: COUNT(*), COUNT(x), SUM(x), MIN(x), MAX(x), AVG(x)
            if (check(TokKind::LParen)) {
                advance();
                auto node = std::make_unique<Expr>();
                node->kind = ExprKind::Aggregate;
                if (up == "COUNT") {
                    if (match(TokKind::Star)) {
                        node->agg_op = AggOp::CountStar;
                    } else {
                        node->agg_op = AggOp::Count;
                        node->left = parse_expr(err);
                        if (!node->left) return nullptr;
                    }
                } else if (up == "SUM" || up == "MIN" || up == "MAX" || up == "AVG") {
                    if (up == "SUM") node->agg_op = AggOp::Sum;
                    else if (up == "MIN") node->agg_op = AggOp::Min;
                    else if (up == "MAX") node->agg_op = AggOp::Max;
                    else node->agg_op = AggOp::Avg;
                    node->left = parse_expr(err);
                    if (!node->left) return nullptr;
                } else {
                    err = "unsupported SQL function '" + name + "'";
                    return nullptr;
                }
                if (!match(TokKind::RParen)) {
                    err = "expected ')' after function arguments";
                    return nullptr;
                }
                return node;
            }
            // Optional table.column qualifier
            auto node = std::make_unique<Expr>();
            node->kind = ExprKind::Column;
            if (match(TokKind::Dot)) {
                node->table_qual = std::move(name);
                if (!expect_ident(node->col_name, err, "column name")) return nullptr;
            } else {
                node->col_name = std::move(name);
            }
            return node;
        }

        err = "unexpected token in expression: '" + peek().text + "'";
        return nullptr;
    }
};

// ---- Expression Evaluator ----
SqlValue eval_expr(
    const Expr& e,
    const SqlTable* tbl,
    const TableRow* row,
    const std::vector<SqlValue>& bindings,
    bool& ok,
    std::string& err) {
    if (!ok) return SqlValue::make_null();

    switch (e.kind) {
        case ExprKind::Literal:
            return e.literal;

        case ExprKind::Param: {
            if (e.param_index >= 1 &&
                static_cast<size_t>(e.param_index) <= bindings.size()) {
                return bindings[static_cast<size_t>(e.param_index - 1)];
            }
            return SqlValue::make_null();
        }

        case ExprKind::Column: {
            if (!tbl || !row) {
                ok = false;
                err = "no such column: " + e.col_name;
                return SqlValue::make_null();
            }
            int idx = tbl->find_column(e.col_name);
            if (idx >= 0 && static_cast<size_t>(idx) < row->values.size()) {
                return row->values[static_cast<size_t>(idx)];
            }
            std::string lo = ascii_lower(e.col_name);
            if (lo == "rowid" || lo == "_rowid_" || lo == "oid") {
                return SqlValue::make_int(row->rowid);
            }
            ok = false;
            err = "no such column: " + e.col_name;
            return SqlValue::make_null();
        }

        case ExprKind::Unary: {
            SqlValue v = eval_expr(*e.left, tbl, row, bindings, ok, err);
            if (!ok) return SqlValue::make_null();
            if (e.unary_op == UnaryOp::Not) {
                if (v.type == kSqliteTypeNull) return SqlValue::make_null();
                return SqlValue::make_int(v.is_truthy() ? 0 : 1);
            }
            if (v.type == kSqliteTypeNull) return SqlValue::make_null();
            if (e.unary_op == UnaryOp::Neg) {
                if (v.type == kSqliteTypeInteger) return SqlValue::make_int(-v.int_val);
                return SqlValue::make_real(-v.as_double());
            }
            return v;
        }

        case ExprKind::IsNull: {
            SqlValue v = eval_expr(*e.left, tbl, row, bindings, ok, err);
            if (!ok) return SqlValue::make_null();
            bool is_n = (v.type == kSqliteTypeNull);
            return SqlValue::make_int((e.negate_is_null ? !is_n : is_n) ? 1 : 0);
        }

        case ExprKind::Binary: {
            if (e.bin_op == BinOp::And) {
                SqlValue l = eval_expr(*e.left, tbl, row, bindings, ok, err);
                if (!ok) return SqlValue::make_null();
                if (l.type != kSqliteTypeNull && !l.is_truthy()) return SqlValue::make_int(0);
                SqlValue r = eval_expr(*e.right, tbl, row, bindings, ok, err);
                if (!ok) return SqlValue::make_null();
                if (r.type != kSqliteTypeNull && !r.is_truthy()) return SqlValue::make_int(0);
                if (l.type == kSqliteTypeNull || r.type == kSqliteTypeNull) return SqlValue::make_null();
                return SqlValue::make_int(1);
            }
            if (e.bin_op == BinOp::Or) {
                SqlValue l = eval_expr(*e.left, tbl, row, bindings, ok, err);
                if (!ok) return SqlValue::make_null();
                if (l.type != kSqliteTypeNull && l.is_truthy()) return SqlValue::make_int(1);
                SqlValue r = eval_expr(*e.right, tbl, row, bindings, ok, err);
                if (!ok) return SqlValue::make_null();
                if (r.type != kSqliteTypeNull && r.is_truthy()) return SqlValue::make_int(1);
                if (l.type == kSqliteTypeNull || r.type == kSqliteTypeNull) return SqlValue::make_null();
                return SqlValue::make_int(0);
            }

            SqlValue l = eval_expr(*e.left, tbl, row, bindings, ok, err);
            if (!ok) return SqlValue::make_null();
            SqlValue r = eval_expr(*e.right, tbl, row, bindings, ok, err);
            if (!ok) return SqlValue::make_null();

            if (l.type == kSqliteTypeNull || r.type == kSqliteTypeNull) {
                return SqlValue::make_null();
            }

            switch (e.bin_op) {
                case BinOp::Concat:
                    return SqlValue::make_text(l.as_text() + r.as_text());
                case BinOp::Add:
                    if (l.type == kSqliteTypeInteger && r.type == kSqliteTypeInteger) {
                        return SqlValue::make_int(l.int_val + r.int_val);
                    }
                    return SqlValue::make_real(l.as_double() + r.as_double());
                case BinOp::Sub:
                    if (l.type == kSqliteTypeInteger && r.type == kSqliteTypeInteger) {
                        return SqlValue::make_int(l.int_val - r.int_val);
                    }
                    return SqlValue::make_real(l.as_double() - r.as_double());
                case BinOp::Mul:
                    if (l.type == kSqliteTypeInteger && r.type == kSqliteTypeInteger) {
                        return SqlValue::make_int(l.int_val * r.int_val);
                    }
                    return SqlValue::make_real(l.as_double() * r.as_double());
                case BinOp::Div: {
                    double rv = r.as_double();
                    if (rv == 0.0) return SqlValue::make_null();
                    if (l.type == kSqliteTypeInteger && r.type == kSqliteTypeInteger) {
                        return SqlValue::make_int(l.int_val / r.int_val);
                    }
                    return SqlValue::make_real(l.as_double() / rv);
                }
                case BinOp::Mod: {
                    int64_t rv = r.as_int64();
                    if (rv == 0) return SqlValue::make_null();
                    return SqlValue::make_int(l.as_int64() % rv);
                }
                case BinOp::Eq:  return SqlValue::make_int(compare_sql_values(l, r) == 0 ? 1 : 0);
                case BinOp::Neq: return SqlValue::make_int(compare_sql_values(l, r) != 0 ? 1 : 0);
                case BinOp::Lt:  return SqlValue::make_int(compare_sql_values(l, r) < 0 ? 1 : 0);
                case BinOp::Le:  return SqlValue::make_int(compare_sql_values(l, r) <= 0 ? 1 : 0);
                case BinOp::Gt:  return SqlValue::make_int(compare_sql_values(l, r) > 0 ? 1 : 0);
                case BinOp::Ge:  return SqlValue::make_int(compare_sql_values(l, r) >= 0 ? 1 : 0);
                case BinOp::Like: {
                    std::string ls = l.as_text();
                    std::string ps = r.as_text();
                    return SqlValue::make_int(sql_like_match(ps.c_str(), ls.c_str()) ? 1 : 0);
                }
                case BinOp::NotLike: {
                    std::string ls = l.as_text();
                    std::string ps = r.as_text();
                    return SqlValue::make_int(sql_like_match(ps.c_str(), ls.c_str()) ? 0 : 1);
                }
                default:
                    return SqlValue::make_null();
            }
        }

        case ExprKind::Aggregate:
            ok = false;
            err = "misuse of aggregate function";
            return SqlValue::make_null();
    }
    return SqlValue::make_null();
}

// ---- Embedded Prepared Statement ----
struct EmbeddedStmt {
    EmbeddedDbHandle* owner_handle = nullptr;
    std::shared_ptr<EmbeddedDb> db;
    ParsedStmt parsed;
    int param_count = 0;
    std::unordered_map<std::string, int> named_params;
    std::vector<SqlValue> bindings;

    // Result set metadata & state
    std::vector<std::string> col_names;
    std::vector<std::vector<SqlValue>> result_rows;
    std::vector<std::string> active_text_cache;
    std::vector<bool> active_text_cached;

    bool executed = false;
    bool has_row  = false;
    bool done     = false;
    size_t cursor = 0;
    int last_step_rc = kSqliteOk;

    void clear_row_cache() {
        active_text_cache.assign(col_names.size(), std::string());
        active_text_cached.assign(col_names.size(), false);
    }

    const SqlValue* active_value(int iCol) const {
        if (!has_row || cursor >= result_rows.size()) return nullptr;
        const auto& row = result_rows[cursor];
        if (iCol < 0 || static_cast<size_t>(iCol) >= row.size()) return nullptr;
        return &row[static_cast<size_t>(iCol)];
    }

    const std::string& cached_text(int iCol, const SqlValue& v) {
        size_t ucol = static_cast<size_t>(iCol);
        if (ucol >= active_text_cache.size()) {
            active_text_cache.resize(ucol + 1);
            active_text_cached.resize(ucol + 1, false);
        }
        if (!active_text_cached[ucol]) {
            active_text_cache[ucol] = v.as_text();
            active_text_cached[ucol] = true;
        }
        return active_text_cache[ucol];
    }
};

void compute_select_column_names(const EmbeddedDb& db, const ParsedStmt& ps, std::vector<std::string>& out) {
    out.clear();
    if (ps.kind != StmtKind::Select) return;

    const SqlTable* tbl = nullptr;
    if (!ps.table_name.empty()) {
        auto it = db.tables.find(ascii_lower(ps.table_name));
        if (it != db.tables.end()) tbl = &it->second;
    }

    for (const SelectItem& item : ps.select_items) {
        if (item.is_star) {
            if (tbl) {
                for (const ColumnDef& c : tbl->columns) {
                    out.push_back(c.name);
                }
            }
        } else if (!item.alias.empty()) {
            out.push_back(item.alias);
        } else {
            out.push_back(item.raw_label);
        }
    }
}

bool expr_has_aggregate(const Expr* e) {
    if (!e) return false;
    if (e->kind == ExprKind::Aggregate) return true;
    return expr_has_aggregate(e->left.get()) || expr_has_aggregate(e->right.get());
}

SqlValue eval_aggregate_expr(
    const Expr& e,
    const SqlTable* tbl,
    const std::vector<const TableRow*>& matched_rows,
    const std::vector<SqlValue>& bindings,
    bool& ok,
    std::string& err) {
    if (e.kind == ExprKind::Aggregate) {
        switch (e.agg_op) {
            case AggOp::CountStar:
                return SqlValue::make_int(static_cast<int64_t>(matched_rows.size()));
            case AggOp::Count: {
                int64_t cnt = 0;
                for (const TableRow* r : matched_rows) {
                    SqlValue v = eval_expr(*e.left, tbl, r, bindings, ok, err);
                    if (!ok) return SqlValue::make_null();
                    if (v.type != kSqliteTypeNull) ++cnt;
                }
                return SqlValue::make_int(cnt);
            }
            case AggOp::Sum:
            case AggOp::Avg: {
                bool any = false;
                bool all_int = true;
                int64_t isum = 0;
                double fsum = 0.0;
                int64_t cnt = 0;
                for (const TableRow* r : matched_rows) {
                    SqlValue v = eval_expr(*e.left, tbl, r, bindings, ok, err);
                    if (!ok) return SqlValue::make_null();
                    if (v.type == kSqliteTypeNull) continue;
                    any = true;
                    ++cnt;
                    if (v.type == kSqliteTypeInteger) {
                        isum += v.int_val;
                        fsum += static_cast<double>(v.int_val);
                    } else {
                        all_int = false;
                        fsum += v.as_double();
                    }
                }
                if (!any) return SqlValue::make_null();
                if (e.agg_op == AggOp::Avg) return SqlValue::make_real(fsum / static_cast<double>(cnt));
                return all_int ? SqlValue::make_int(isum) : SqlValue::make_real(fsum);
            }
            case AggOp::Min:
            case AggOp::Max: {
                bool any = false;
                SqlValue best;
                for (const TableRow* r : matched_rows) {
                    SqlValue v = eval_expr(*e.left, tbl, r, bindings, ok, err);
                    if (!ok) return SqlValue::make_null();
                    if (v.type == kSqliteTypeNull) continue;
                    if (!any) {
                        best = std::move(v);
                        any = true;
                    } else {
                        int cmp = compare_sql_values(v, best);
                        if ((e.agg_op == AggOp::Min && cmp < 0) ||
                            (e.agg_op == AggOp::Max && cmp > 0)) {
                            best = std::move(v);
                        }
                    }
                }
                return any ? best : SqlValue::make_null();
            }
        }
    }
    const TableRow* first = matched_rows.empty() ? nullptr : matched_rows[0];
    return eval_expr(e, tbl, first, bindings, ok, err);
}

int execute_embedded_stmt(EmbeddedStmt* st) {
    EmbeddedDb& db = *st->db;
    const ParsedStmt& ps = st->parsed;
    db.set_ok();

    switch (ps.kind) {
        case StmtKind::NoOp:
            return kSqliteDone;

        case StmtKind::BeginTx:
            if (!db.in_transaction) {
                db.tx_snapshot = db.tables;
                db.in_transaction = true;
            }
            return kSqliteDone;

        case StmtKind::CommitTx:
            db.in_transaction = false;
            db.tx_snapshot.clear();
            db.persist_to_disk();
            return kSqliteDone;

        case StmtKind::RollbackTx:
            if (db.in_transaction) {
                db.tables = std::move(db.tx_snapshot);
                db.tx_snapshot.clear();
                db.in_transaction = false;
                db.dirty = true;
                db.persist_to_disk();
            }
            return kSqliteDone;

        case StmtKind::CreateTable: {
            if (db.read_only) return db.set_error(kSqliteReadOnly, "attempt to write a readonly database");
            std::string key = ascii_lower(ps.table_name);
            if (db.tables.find(key) != db.tables.end()) {
                if (ps.if_not_exists) return kSqliteDone;
                return db.set_error(kSqliteError, "table " + ps.table_name + " already exists");
            }
            SqlTable tbl;
            tbl.name = ps.table_name;
            tbl.name_lower = key;
            tbl.columns = ps.create_cols;
            db.tables.emplace(key, std::move(tbl));
            db.dirty = true;
            if (!db.in_transaction) db.persist_to_disk();
            return kSqliteDone;
        }

        case StmtKind::DropTable: {
            if (db.read_only) return db.set_error(kSqliteReadOnly, "attempt to write a readonly database");
            std::string key = ascii_lower(ps.table_name);
            auto it = db.tables.find(key);
            if (it == db.tables.end()) {
                if (ps.if_exists) return kSqliteDone;
                return db.set_error(kSqliteError, "no such table: " + ps.table_name);
            }
            db.tables.erase(it);
            db.dirty = true;
            if (!db.in_transaction) db.persist_to_disk();
            return kSqliteDone;
        }

        case StmtKind::Insert: {
            if (db.read_only) return db.set_error(kSqliteReadOnly, "attempt to write a readonly database");
            auto it = db.tables.find(ascii_lower(ps.table_name));
            if (it == db.tables.end()) {
                return db.set_error(kSqliteError, "no such table: " + ps.table_name);
            }
            SqlTable& tbl = it->second;

            // Map insert column names to table column indices
            std::vector<int> col_map;
            if (ps.insert_cols.empty()) {
                col_map.reserve(tbl.columns.size());
                for (size_t i = 0; i < tbl.columns.size(); ++i) {
                    col_map.push_back(static_cast<int>(i));
                }
            } else {
                col_map.reserve(ps.insert_cols.size());
                for (const std::string& cname : ps.insert_cols) {
                    int ci = tbl.find_column(cname);
                    if (ci < 0) {
                        return db.set_error(kSqliteError, "table " + tbl.name + " has no column named " + cname);
                    }
                    col_map.push_back(ci);
                }
            }

            int int_pk_col = tbl.integer_pk_column();
            int pk_col = tbl.primary_key_column();
            int inserted = 0;

            for (const auto& val_exprs : ps.insert_rows) {
                if (val_exprs.size() != col_map.size()) {
                    return db.set_error(kSqliteError, "column count mismatch in INSERT");
                }
                TableRow row;
                row.values.resize(tbl.columns.size(), SqlValue::make_null());
                for (size_t c = 0; c < tbl.columns.size(); ++c) {
                    if (tbl.columns[c].has_default) {
                        row.values[c] = tbl.columns[c].default_val;
                    }
                }

                bool ok = true;
                std::string err;
                for (size_t j = 0; j < val_exprs.size(); ++j) {
                    SqlValue v = eval_expr(*val_exprs[j], nullptr, nullptr, st->bindings, ok, err);
                    if (!ok) return db.set_error(kSqliteError, err);
                    row.values[static_cast<size_t>(col_map[j])] = std::move(v);
                }

                // Assign rowid (and sync INTEGER PRIMARY KEY column)
                if (int_pk_col >= 0 && row.values[static_cast<size_t>(int_pk_col)].type == kSqliteTypeInteger) {
                    row.rowid = row.values[static_cast<size_t>(int_pk_col)].int_val;
                    if (row.rowid >= tbl.next_rowid) tbl.next_rowid = row.rowid + 1;
                } else {
                    row.rowid = tbl.next_rowid++;
                    if (int_pk_col >= 0) {
                        row.values[static_cast<size_t>(int_pk_col)] = SqlValue::make_int(row.rowid);
                    }
                }

                // Check NOT NULL constraints
                for (size_t c = 0; c < tbl.columns.size(); ++c) {
                    if (tbl.columns[c].not_null && row.values[c].type == kSqliteTypeNull) {
                        if (ps.conflict == ConflictPolicy::Ignore) goto next_insert_row;
                        return db.set_error(kSqliteConstraint, "NOT NULL constraint failed: " + tbl.columns[c].name);
                    }
                }

                // Check PRIMARY KEY uniqueness
                if (pk_col >= 0) {
                    const SqlValue& new_pk = row.values[static_cast<size_t>(pk_col)];
                    if (new_pk.type != kSqliteTypeNull) {
                        bool replaced = false;
                        for (size_t ri = 0; ri < tbl.rows.size(); ++ri) {
                            if (compare_sql_values(tbl.rows[ri].values[static_cast<size_t>(pk_col)], new_pk) == 0) {
                                if (ps.conflict == ConflictPolicy::Replace) {
                                    tbl.rows[ri] = std::move(row);
                                    db.last_insert_rowid = tbl.rows[ri].rowid;
                                    ++inserted;
                                    replaced = true;
                                    break;
                                }
                                if (ps.conflict == ConflictPolicy::Ignore) {
                                    replaced = true;
                                    break;
                                }
                                return db.set_error(kSqliteConstraint, "UNIQUE constraint failed: " + tbl.columns[static_cast<size_t>(pk_col)].name);
                            }
                        }
                        if (replaced) continue;
                    }
                }

                db.last_insert_rowid = row.rowid;
                tbl.rows.push_back(std::move(row));
                ++inserted;
            next_insert_row:;
            }

            db.last_changes = inserted;
            db.total_changes += inserted;
            db.dirty = true;
            if (!db.in_transaction) db.persist_to_disk();
            return kSqliteDone;
        }

        case StmtKind::Select: {
            st->result_rows.clear();
            compute_select_column_names(db, ps, st->col_names);

            const SqlTable* tbl = nullptr;
            if (!ps.table_name.empty()) {
                auto it = db.tables.find(ascii_lower(ps.table_name));
                if (it == db.tables.end()) {
                    return db.set_error(kSqliteError, "no such table: " + ps.table_name);
                }
                tbl = &it->second;
            }

            // Collect matching rows
            std::vector<const TableRow*> matched;
            bool ok = true;
            std::string err;

            if (tbl) {
                for (const TableRow& r : tbl->rows) {
                    if (ps.where_expr) {
                        SqlValue cond = eval_expr(*ps.where_expr, tbl, &r, st->bindings, ok, err);
                        if (!ok) return db.set_error(kSqliteError, err);
                        if (!cond.is_truthy()) continue;
                    }
                    matched.push_back(&r);
                }
            }

            // Detect aggregate query
            bool is_agg = false;
            for (const SelectItem& item : ps.select_items) {
                if (!item.is_star && expr_has_aggregate(item.expr.get())) {
                    is_agg = true;
                    break;
                }
            }

            if (is_agg) {
                std::vector<SqlValue> out_row;
                for (const SelectItem& item : ps.select_items) {
                    if (item.is_star && tbl) {
                        const TableRow* first = matched.empty() ? nullptr : matched[0];
                        for (size_t c = 0; c < tbl->columns.size(); ++c) {
                            out_row.push_back(first ? first->values[c] : SqlValue::make_null());
                        }
                    } else if (item.expr) {
                        SqlValue v = eval_aggregate_expr(*item.expr, tbl, matched, st->bindings, ok, err);
                        if (!ok) return db.set_error(kSqliteError, err);
                        out_row.push_back(std::move(v));
                    }
                }
                st->result_rows.push_back(std::move(out_row));
            } else if (!tbl) {
                // SELECT without FROM (e.g., SELECT 1, SELECT ?1)
                bool keep = true;
                if (ps.where_expr) {
                    SqlValue cond = eval_expr(*ps.where_expr, nullptr, nullptr, st->bindings, ok, err);
                    if (!ok) return db.set_error(kSqliteError, err);
                    keep = cond.is_truthy();
                }
                if (keep) {
                    std::vector<SqlValue> out_row;
                    for (const SelectItem& item : ps.select_items) {
                        if (item.expr) {
                            SqlValue v = eval_expr(*item.expr, nullptr, nullptr, st->bindings, ok, err);
                            if (!ok) return db.set_error(kSqliteError, err);
                            out_row.push_back(std::move(v));
                        }
                    }
                    st->result_rows.push_back(std::move(out_row));
                }
            } else {
                // Sort matched rows if ORDER BY is specified
                if (!ps.order_by.empty()) {
                    struct SortEntry {
                        const TableRow* row;
                        std::vector<SqlValue> keys;
                    };
                    std::vector<SortEntry> entries;
                    entries.reserve(matched.size());
                    for (const TableRow* r : matched) {
                        SortEntry se;
                        se.row = r;
                        se.keys.reserve(ps.order_by.size());
                        for (const OrderByItem& ob : ps.order_by) {
                            SqlValue k = eval_expr(*ob.expr, tbl, r, st->bindings, ok, err);
                            if (!ok) return db.set_error(kSqliteError, err);
                            se.keys.push_back(std::move(k));
                        }
                        entries.push_back(std::move(se));
                    }
                    std::stable_sort(entries.begin(), entries.end(),
                        [&](const SortEntry& a, const SortEntry& b) {
                            for (size_t k = 0; k < ps.order_by.size(); ++k) {
                                int c = compare_sql_values(a.keys[k], b.keys[k]);
                                if (c != 0) return ps.order_by[k].desc ? (c > 0) : (c < 0);
                            }
                            return false;
                        });
                    matched.clear();
                    for (const SortEntry& se : entries) matched.push_back(se.row);
                }

                // Project rows
                for (const TableRow* r : matched) {
                    std::vector<SqlValue> out_row;
                    for (const SelectItem& item : ps.select_items) {
                        if (item.is_star) {
                            for (const SqlValue& v : r->values) out_row.push_back(v);
                        } else if (item.expr) {
                            SqlValue v = eval_expr(*item.expr, tbl, r, st->bindings, ok, err);
                            if (!ok) return db.set_error(kSqliteError, err);
                            out_row.push_back(std::move(v));
                        }
                    }
                    if (ps.select_distinct) {
                        bool dup = false;
                        for (const auto& prev : st->result_rows) {
                            if (prev.size() == out_row.size()) {
                                bool eq = true;
                                for (size_t c = 0; c < prev.size(); ++c) {
                                    if (compare_sql_values(prev[c], out_row[c]) != 0) {
                                        eq = false;
                                        break;
                                    }
                                }
                                if (eq) { dup = true; break; }
                            }
                        }
                        if (dup) continue;
                    }
                    st->result_rows.push_back(std::move(out_row));
                }
            }

            // Apply OFFSET / LIMIT
            int64_t offset_n = 0;
            if (ps.has_offset && ps.offset_expr) {
                SqlValue ov = eval_expr(*ps.offset_expr, nullptr, nullptr, st->bindings, ok, err);
                if (!ok) return db.set_error(kSqliteError, err);
                offset_n = std::max<int64_t>(0, ov.as_int64());
            }
            if (offset_n > 0) {
                if (static_cast<size_t>(offset_n) >= st->result_rows.size()) {
                    st->result_rows.clear();
                } else {
                    st->result_rows.erase(st->result_rows.begin(),
                                          st->result_rows.begin() + static_cast<ptrdiff_t>(offset_n));
                }
            }
            if (ps.has_limit && ps.limit_expr) {
                SqlValue lv = eval_expr(*ps.limit_expr, nullptr, nullptr, st->bindings, ok, err);
                if (!ok) return db.set_error(kSqliteError, err);
                int64_t lim = lv.as_int64();
                if (lim >= 0 && static_cast<size_t>(lim) < st->result_rows.size()) {
                    st->result_rows.resize(static_cast<size_t>(lim));
                }
            }

            if (st->result_rows.empty()) {
                return kSqliteDone;
            }
            st->cursor = 0;
            st->has_row = true;
            st->clear_row_cache();
            return kSqliteRow;
        }

        case StmtKind::Update: {
            if (db.read_only) return db.set_error(kSqliteReadOnly, "attempt to write a readonly database");
            auto it = db.tables.find(ascii_lower(ps.table_name));
            if (it == db.tables.end()) {
                return db.set_error(kSqliteError, "no such table: " + ps.table_name);
            }
            SqlTable& tbl = it->second;

            std::vector<int> set_indices;
            set_indices.reserve(ps.update_sets.size());
            for (const auto& kv : ps.update_sets) {
                int ci = tbl.find_column(kv.first);
                if (ci < 0) {
                    return db.set_error(kSqliteError, "no such column: " + kv.first);
                }
                set_indices.push_back(ci);
            }

            int int_pk_col = tbl.integer_pk_column();
            int changed = 0;
            bool ok = true;
            std::string err;

            for (TableRow& r : tbl.rows) {
                if (ps.where_expr) {
                    SqlValue cond = eval_expr(*ps.where_expr, &tbl, &r, st->bindings, ok, err);
                    if (!ok) return db.set_error(kSqliteError, err);
                    if (!cond.is_truthy()) continue;
                }
                std::vector<SqlValue> new_vals = r.values;
                for (size_t j = 0; j < ps.update_sets.size(); ++j) {
                    SqlValue v = eval_expr(*ps.update_sets[j].second, &tbl, &r, st->bindings, ok, err);
                    if (!ok) return db.set_error(kSqliteError, err);
                    new_vals[static_cast<size_t>(set_indices[j])] = std::move(v);
                }
                r.values = std::move(new_vals);
                if (int_pk_col >= 0 && r.values[static_cast<size_t>(int_pk_col)].type == kSqliteTypeInteger) {
                    r.rowid = r.values[static_cast<size_t>(int_pk_col)].int_val;
                }
                ++changed;
            }

            db.last_changes = changed;
            db.total_changes += changed;
            if (changed > 0) {
                db.dirty = true;
                if (!db.in_transaction) db.persist_to_disk();
            }
            return kSqliteDone;
        }

        case StmtKind::Delete: {
            if (db.read_only) return db.set_error(kSqliteReadOnly, "attempt to write a readonly database");
            auto it = db.tables.find(ascii_lower(ps.table_name));
            if (it == db.tables.end()) {
                return db.set_error(kSqliteError, "no such table: " + ps.table_name);
            }
            SqlTable& tbl = it->second;

            bool ok = true;
            std::string err;
            int deleted = 0;
            std::vector<TableRow> kept;
            kept.reserve(tbl.rows.size());

            for (TableRow& r : tbl.rows) {
                bool match_del = true;
                if (ps.where_expr) {
                    SqlValue cond = eval_expr(*ps.where_expr, &tbl, &r, st->bindings, ok, err);
                    if (!ok) return db.set_error(kSqliteError, err);
                    match_del = cond.is_truthy();
                }
                if (match_del) {
                    ++deleted;
                } else {
                    kept.push_back(std::move(r));
                }
            }

            tbl.rows = std::move(kept);
            db.last_changes = deleted;
            db.total_changes += deleted;
            if (deleted > 0) {
                db.dirty = true;
                if (!db.in_transaction) db.persist_to_disk();
            }
            return kSqliteDone;
        }
    }
    return kSqliteDone;
}

// ============================================================================
// Part 3: Hybrid C API Shims (Native Forward / Embedded Fallback)
// ============================================================================

int shim_sqlite3_open_v2(const char* filename, void** ppDb, int flags, const char* zVfs) {
    if (!ppDb) return kSqliteMisuse;
    *ppDb = nullptr;

    std::string host_path;
    if (!translate_sqlite_path(filename, host_path)) {
        bir_diag_log(BIR_DIAG_WARN, "sqlite", "open translate fail path=%s", filename ? filename : "(null)");
        return kSqliteCantOpen;
    }

    const NativeSqliteApi& nat = native_api();
    bir_diag_log(BIR_DIAG_INFO, "sqlite", "open path=%s native=%d flags=%d", filename ? filename : "(null)", nat.loaded ? 1 : 0, flags);
    if (nat.loaded) {
        int rc = nat.open_v2(host_path.c_str(), ppDb, flags, zVfs);
        bir_diag_log(BIR_DIAG_INFO, "sqlite", "open native rc=%d db=%p path=%s", rc, ppDb ? *ppDb : nullptr, filename ? filename : "(null)");
        return rc;
    }

    auto emb = std::make_shared<EmbeddedDb>();
    emb->file_path = host_path;
    emb->read_only = ((flags & kSqliteOpenReadOnly) != 0) && ((flags & kSqliteOpenReadWrite) == 0);

    auto* handle = new EmbeddedDbHandle{emb};
    *ppDb = handle;

    if (emb->is_file_backed()) {
        FILE* f = std::fopen(host_path.c_str(), "rb");
        if (f) {
            std::fclose(f);
            emb->load_from_disk();
        } else {
            if ((flags & kSqliteOpenCreate) == 0 || emb->read_only) {
                return emb->set_error(kSqliteCantOpen, "unable to open database file");
            }
            FILE* wf = std::fopen(host_path.c_str(), "wb");
            if (!wf) {
                return emb->set_error(kSqliteCantOpen, "unable to create database file");
            }
            std::fclose(wf);
        }
    }
    return kSqliteOk;
}

int shim_sqlite3_open(const char* filename, void** ppDb) {
    if (!ppDb) return kSqliteMisuse;
    *ppDb = nullptr;

    std::string host_path;
    if (!translate_sqlite_path(filename, host_path)) {
        return kSqliteCantOpen;
    }

    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) {
        return nat.open(host_path.c_str(), ppDb);
    }
    return shim_sqlite3_open_v2(filename, ppDb, kSqliteOpenReadWrite | kSqliteOpenCreate, nullptr);
}

int shim_sqlite3_close(void* db) {
    if (!db) return kSqliteOk;
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.close(db);

    auto* h = static_cast<EmbeddedDbHandle*>(db);
    if (h->db) {
        std::lock_guard<std::mutex> lk(h->db->mu);
        h->db->persist_to_disk();
    }
    delete h;
    return kSqliteOk;
}

int shim_sqlite3_close_v2(void* db) {
    if (!db) return kSqliteOk;
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.close_v2(db);
    return shim_sqlite3_close(db);
}

void shim_sqlite3_free(void* ptr) {
    if (!ptr) return;
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) {
        nat.free_fn(ptr);
        return;
    }
    std::free(ptr);
}

const char* shim_sqlite3_errmsg(void* db) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.errmsg(db);
    if (!db) return "out of memory";
    auto* h = static_cast<EmbeddedDbHandle*>(db);
    std::lock_guard<std::mutex> lk(h->db->mu);
    return h->db->last_errmsg.c_str();
}

int shim_sqlite3_errcode(void* db) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.errcode) return nat.errcode(db);
    if (!db) return kSqliteMisuse;
    auto* h = static_cast<EmbeddedDbHandle*>(db);
    std::lock_guard<std::mutex> lk(h->db->mu);
    return h->db->last_errcode;
}

int shim_sqlite3_extended_errcode(void* db) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.extended_errcode) return nat.extended_errcode(db);
    return shim_sqlite3_errcode(db);
}

int shim_sqlite3_changes(void* db) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.changes(db);
    if (!db) return 0;
    auto* h = static_cast<EmbeddedDbHandle*>(db);
    std::lock_guard<std::mutex> lk(h->db->mu);
    return h->db->last_changes;
}

int shim_sqlite3_total_changes(void* db) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.total_changes) return nat.total_changes(db);
    if (!db) return 0;
    auto* h = static_cast<EmbeddedDbHandle*>(db);
    std::lock_guard<std::mutex> lk(h->db->mu);
    return h->db->total_changes;
}

int64_t shim_sqlite3_last_insert_rowid(void* db) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.last_insert_rowid(db);
    if (!db) return 0;
    auto* h = static_cast<EmbeddedDbHandle*>(db);
    std::lock_guard<std::mutex> lk(h->db->mu);
    return h->db->last_insert_rowid;
}

int shim_sqlite3_busy_timeout(void* db, int ms) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.busy_timeout) return nat.busy_timeout(db, ms);
    (void)db;
    (void)ms;
    return kSqliteOk;
}

int shim_sqlite3_prepare_v2(
    void* db,
    const char* zSql,
    int nByte,
    void** ppStmt,
    const char** pzTail) {
    if (ppStmt) *ppStmt = nullptr;
    if (!db || !ppStmt) return kSqliteMisuse;
    if (zSql) {
        char sqbuf[160];
        size_t sqn = 0;
        while (sqn < sizeof(sqbuf) - 1 && zSql[sqn] && (nByte < 0 || (int)sqn < nByte)) {
            char c = zSql[sqn];
            sqbuf[sqn] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
            ++sqn;
        }
        sqbuf[sqn] = 0;
        bir_diag_log(BIR_DIAG_INFO, "sqlite", "prepare sql=[%s]", sqbuf);
    }

    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) {
        return nat.prepare_v2(db, zSql, nByte, ppStmt, pzTail);
    }

    auto* h = static_cast<EmbeddedDbHandle*>(db);
    std::lock_guard<std::mutex> lk(h->db->mu);

    if (!zSql) {
        if (pzTail) *pzTail = nullptr;
        h->db->set_ok();
        return kSqliteOk;
    }

    size_t sql_len = 0;
    if (nByte < 0) {
        sql_len = std::strlen(zSql);
    } else {
        sql_len = strnlen(zSql, static_cast<size_t>(nByte));
    }

    LexResult lex = lex_single_statement(zSql, sql_len);
    if (pzTail) *pzTail = zSql + lex.tail_offset;

    if (!lex.ok) {
        return h->db->set_error(kSqliteError, lex.err);
    }
    if (lex.tokens.empty()) {
        h->db->set_ok();
        return kSqliteOk;
    }

    auto* st = new EmbeddedStmt();
    st->owner_handle = h;
    st->db = h->db;
    st->param_count = lex.max_param_index;
    st->named_params = std::move(lex.named_params);
    st->bindings.assign(static_cast<size_t>(st->param_count), SqlValue::make_null());

    SqlParser parser(lex.tokens);
    std::string perr;
    if (!parser.parse(st->parsed, perr)) {
        delete st;
        return h->db->set_error(kSqliteError, perr);
    }

    compute_select_column_names(*h->db, st->parsed, st->col_names);
    st->clear_row_cache();
    h->db->set_ok();
    *ppStmt = st;
    return kSqliteOk;
}

int shim_sqlite3_prepare_v3(
    void* db,
    const char* zSql,
    int nByte,
    unsigned int prepFlags,
    void** ppStmt,
    const char** pzTail) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.prepare_v3) {
        return nat.prepare_v3(db, zSql, nByte, prepFlags, ppStmt, pzTail);
    }
    (void)prepFlags;
    return shim_sqlite3_prepare_v2(db, zSql, nByte, ppStmt, pzTail);
}

int shim_sqlite3_step(void* stmt) {
    if (!stmt) return kSqliteMisuse;
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.step(stmt);

    auto* st = static_cast<EmbeddedStmt*>(stmt);
    std::lock_guard<std::mutex> lk(st->db->mu);

    // Auto-reset after DONE (SQLite v2 prepared statement semantics)
    if (st->done) {
        st->executed = false;
        st->has_row = false;
        st->done = false;
        st->cursor = 0;
        st->result_rows.clear();
        st->clear_row_cache();
    }

    if (!st->executed) {
        st->executed = true;
        int rc = execute_embedded_stmt(st);
        st->last_step_rc = rc;
        if (rc == kSqliteDone) {
            st->done = true;
            st->has_row = false;
        } else if (rc != kSqliteRow) {
            st->done = true;
            st->has_row = false;
        }
        return rc;
    }

    if (st->has_row) {
        ++st->cursor;
        if (st->cursor < st->result_rows.size()) {
            st->clear_row_cache();
            st->last_step_rc = kSqliteRow;
            return kSqliteRow;
        }
        st->has_row = false;
        st->done = true;
        st->last_step_rc = kSqliteDone;
        return kSqliteDone;
    }

    st->done = true;
    st->last_step_rc = kSqliteDone;
    return kSqliteDone;
}

int shim_sqlite3_reset(void* stmt) {
    if (!stmt) return kSqliteOk;
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.reset(stmt);

    auto* st = static_cast<EmbeddedStmt*>(stmt);
    int rc = (st->last_step_rc == kSqliteRow || st->last_step_rc == kSqliteDone)
        ? kSqliteOk
        : st->last_step_rc;
    st->executed = false;
    st->has_row = false;
    st->done = false;
    st->cursor = 0;
    st->result_rows.clear();
    st->clear_row_cache();
    st->last_step_rc = kSqliteOk;
    return rc;
}

int shim_sqlite3_finalize(void* stmt) {
    if (!stmt) return kSqliteOk;
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.finalize(stmt);

    auto* st = static_cast<EmbeddedStmt*>(stmt);
    int rc = (st->last_step_rc == kSqliteRow || st->last_step_rc == kSqliteDone)
        ? kSqliteOk
        : st->last_step_rc;
    delete st;
    return rc;
}

void* shim_sqlite3_db_handle(void* stmt) {
    if (!stmt) return nullptr;
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.db_handle) return nat.db_handle(stmt);
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    return st->owner_handle;
}

// ---- Bind APIs ----
int shim_sqlite3_bind_text(
    void* stmt,
    int idx,
    const char* text,
    int nBytes,
    SqliteDestructor destructor) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.bind_text(stmt, idx, text, nBytes, destructor);

    if (!stmt) return kSqliteMisuse;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    if (idx < 1 || idx > st->param_count) {
        if (text && destructor && !is_transient_destructor(destructor)) {
            destructor(const_cast<char*>(text));
        }
        return kSqliteRange;
    }

    if (!text) {
        st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_null();
        return kSqliteOk;
    }

    size_t len = (nBytes < 0) ? std::strlen(text) : static_cast<size_t>(nBytes);
    st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_text(std::string(text, len));

    if (destructor && !is_transient_destructor(destructor)) {
        destructor(const_cast<char*>(text));
    }
    return kSqliteOk;
}

int shim_sqlite3_bind_int(void* stmt, int idx, int val) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.bind_int(stmt, idx, val);

    if (!stmt) return kSqliteMisuse;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    if (idx < 1 || idx > st->param_count) return kSqliteRange;
    st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_int(static_cast<int64_t>(val));
    return kSqliteOk;
}

int shim_sqlite3_bind_int64(void* stmt, int idx, int64_t val) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.bind_int64(stmt, idx, val);

    if (!stmt) return kSqliteMisuse;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    if (idx < 1 || idx > st->param_count) return kSqliteRange;
    st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_int(val);
    return kSqliteOk;
}

int shim_sqlite3_bind_double(void* stmt, int idx, double val) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.bind_double(stmt, idx, val);

    if (!stmt) return kSqliteMisuse;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    if (idx < 1 || idx > st->param_count) return kSqliteRange;
    st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_real(val);
    return kSqliteOk;
}

int shim_sqlite3_bind_blob(
    void* stmt,
    int idx,
    const void* data,
    int nBytes,
    SqliteDestructor destructor) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.bind_blob(stmt, idx, data, nBytes, destructor);

    if (!stmt) return kSqliteMisuse;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    if (idx < 1 || idx > st->param_count) {
        if (data && destructor && !is_transient_destructor(destructor)) {
            destructor(const_cast<void*>(data));
        }
        return kSqliteRange;
    }

    if (!data) {
        st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_null();
        return kSqliteOk;
    }
    if (nBytes < 0) return kSqliteMisuse;

    const auto* raw = static_cast<const uint8_t*>(data);
    std::vector<uint8_t> buf(raw, raw + static_cast<size_t>(nBytes));
    st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_blob(std::move(buf));

    if (destructor && !is_transient_destructor(destructor)) {
        destructor(const_cast<void*>(data));
    }
    return kSqliteOk;
}

int shim_sqlite3_bind_null(void* stmt, int idx) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.bind_null(stmt, idx);

    if (!stmt) return kSqliteMisuse;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    if (idx < 1 || idx > st->param_count) return kSqliteRange;
    st->bindings[static_cast<size_t>(idx - 1)] = SqlValue::make_null();
    return kSqliteOk;
}

int shim_sqlite3_clear_bindings(void* stmt) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.clear_bindings) return nat.clear_bindings(stmt);
    if (!stmt) return kSqliteMisuse;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    st->bindings.assign(static_cast<size_t>(st->param_count), SqlValue::make_null());
    return kSqliteOk;
}

int shim_sqlite3_bind_parameter_count(void* stmt) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.bind_parameter_count) return nat.bind_parameter_count(stmt);
    if (!stmt) return 0;
    return static_cast<EmbeddedStmt*>(stmt)->param_count;
}

int shim_sqlite3_bind_parameter_index(void* stmt, const char* zName) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.bind_parameter_index) return nat.bind_parameter_index(stmt, zName);
    if (!stmt || !zName) return 0;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    auto it = st->named_params.find(zName);
    return (it != st->named_params.end()) ? it->second : 0;
}

// ---- Column APIs ----
int shim_sqlite3_column_count(void* stmt) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_count(stmt);
    if (!stmt) return 0;
    return static_cast<int>(static_cast<EmbeddedStmt*>(stmt)->col_names.size());
}

int shim_sqlite3_column_type(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_type(stmt, iCol);
    if (!stmt) return kSqliteTypeNull;
    const SqlValue* v = static_cast<EmbeddedStmt*>(stmt)->active_value(iCol);
    return v ? v->type : kSqliteTypeNull;
}

const unsigned char* shim_sqlite3_column_text(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_text(stmt, iCol);
    if (!stmt) return nullptr;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    const SqlValue* v = st->active_value(iCol);
    if (!v || v->type == kSqliteTypeNull) return nullptr;
    const std::string& s = st->cached_text(iCol, *v);
    return reinterpret_cast<const unsigned char*>(s.c_str());
}

int shim_sqlite3_column_int(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_int(stmt, iCol);
    if (!stmt) return 0;
    const SqlValue* v = static_cast<EmbeddedStmt*>(stmt)->active_value(iCol);
    return v ? static_cast<int>(v->as_int64()) : 0;
}

int64_t shim_sqlite3_column_int64(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_int64(stmt, iCol);
    if (!stmt) return 0;
    const SqlValue* v = static_cast<EmbeddedStmt*>(stmt)->active_value(iCol);
    return v ? v->as_int64() : 0;
}

double shim_sqlite3_column_double(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_double(stmt, iCol);
    if (!stmt) return 0.0;
    const SqlValue* v = static_cast<EmbeddedStmt*>(stmt)->active_value(iCol);
    return v ? v->as_double() : 0.0;
}

const void* shim_sqlite3_column_blob(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_blob(stmt, iCol);
    if (!stmt) return nullptr;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    const SqlValue* v = st->active_value(iCol);
    if (!v || v->type == kSqliteTypeNull) return nullptr;
    if (v->type == kSqliteTypeBlob) {
        return v->blob_val.empty() ? nullptr : static_cast<const void*>(v->blob_val.data());
    }
    const std::string& s = st->cached_text(iCol, *v);
    return s.empty() ? nullptr : static_cast<const void*>(s.data());
}

int shim_sqlite3_column_bytes(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) return nat.column_bytes(stmt, iCol);
    if (!stmt) return 0;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    const SqlValue* v = st->active_value(iCol);
    if (!v || v->type == kSqliteTypeNull) return 0;
    if (v->type == kSqliteTypeBlob) {
        return static_cast<int>(v->blob_val.size());
    }
    return static_cast<int>(st->cached_text(iCol, *v).size());
}

const char* shim_sqlite3_column_name(void* stmt, int iCol) {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.column_name) return nat.column_name(stmt, iCol);
    if (!stmt) return nullptr;
    auto* st = static_cast<EmbeddedStmt*>(stmt);
    if (iCol < 0 || static_cast<size_t>(iCol) >= st->col_names.size()) return nullptr;
    return st->col_names[static_cast<size_t>(iCol)].c_str();
}

// ---- sqlite3_exec ----
int shim_sqlite3_exec(
    void* db,
    const char* sql,
    SqliteExecCallback callback,
    void* arg,
    char** errmsg) {
    if (errmsg) *errmsg = nullptr;
    if (!db) return kSqliteMisuse;

    const NativeSqliteApi& nat = native_api();
    if (nat.loaded) {
        return nat.exec(db, sql, callback, arg, errmsg);
    }

    if (!sql) return kSqliteOk;

    auto set_out_err = [&](void* db_ptr) {
        if (!errmsg) return;
        const char* msg = shim_sqlite3_errmsg(db_ptr);
        size_t len = std::strlen(msg);
        char* dup = static_cast<char*>(std::malloc(len + 1));
        if (dup) {
            std::memcpy(dup, msg, len + 1);
            *errmsg = dup;
        }
    };

    const char* cur = sql;
    while (*cur) {
        void* stmt = nullptr;
        const char* tail = nullptr;
        int rc = shim_sqlite3_prepare_v2(db, cur, -1, &stmt, &tail);
        if (rc != kSqliteOk) {
            set_out_err(db);
            return rc;
        }
        if (stmt) {
            int ncols = shim_sqlite3_column_count(stmt);
            while (true) {
                rc = shim_sqlite3_step(stmt);
                if (rc == kSqliteRow) {
                    if (callback && ncols > 0) {
                        std::vector<char*> vals(static_cast<size_t>(ncols), nullptr);
                        std::vector<char*> cols(static_cast<size_t>(ncols), nullptr);
                        std::vector<std::string> val_storage(static_cast<size_t>(ncols));
                        std::vector<std::string> col_storage(static_cast<size_t>(ncols));
                        for (int c = 0; c < ncols; ++c) {
                            const char* cn = shim_sqlite3_column_name(stmt, c);
                            col_storage[static_cast<size_t>(c)] = cn ? cn : "";
                            cols[static_cast<size_t>(c)] = col_storage[static_cast<size_t>(c)].data();
                            if (shim_sqlite3_column_type(stmt, c) != kSqliteTypeNull) {
                                const unsigned char* txt = shim_sqlite3_column_text(stmt, c);
                                val_storage[static_cast<size_t>(c)] =
                                    txt ? reinterpret_cast<const char*>(txt) : "";
                                vals[static_cast<size_t>(c)] = val_storage[static_cast<size_t>(c)].data();
                            }
                        }
                        if (callback(arg, ncols, vals.data(), cols.data()) != 0) {
                            shim_sqlite3_finalize(stmt);
                            auto* h = static_cast<EmbeddedDbHandle*>(db);
                            {
                                std::lock_guard<std::mutex> lk(h->db->mu);
                                h->db->set_error(kSqliteAbort, "query aborted");
                            }
                            set_out_err(db);
                            return kSqliteAbort;
                        }
                    }
                } else if (rc == kSqliteDone) {
                    break;
                } else {
                    shim_sqlite3_finalize(stmt);
                    set_out_err(db);
                    return rc;
                }
            }
            shim_sqlite3_finalize(stmt);
        }
        if (!tail || tail == cur) break;
        cur = tail;
    }
    return kSqliteOk;
}

const char* shim_sqlite3_libversion() {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.libversion) return nat.libversion();
    return "3.45.0-bir-embedded";
}

int shim_sqlite3_libversion_number() {
    const NativeSqliteApi& nat = native_api();
    if (nat.loaded && nat.libversion_number) return nat.libversion_number();
    return 3045000;
}

} // namespace
} // namespace bir

extern "C" void* bir_resolve_sqlite_symbol(const char* sym) {
    if (!sym) return nullptr;
    if (sym[0] == '_') ++sym;

    if (std::strcmp(sym, "sqlite3_open") == 0)               return bir::fn_to_voidp(&bir::shim_sqlite3_open);
    if (std::strcmp(sym, "sqlite3_open_v2") == 0)            return bir::fn_to_voidp(&bir::shim_sqlite3_open_v2);
    if (std::strcmp(sym, "sqlite3_close") == 0)              return bir::fn_to_voidp(&bir::shim_sqlite3_close);
    if (std::strcmp(sym, "sqlite3_close_v2") == 0)           return bir::fn_to_voidp(&bir::shim_sqlite3_close_v2);

    if (std::strcmp(sym, "sqlite3_exec") == 0)               return bir::fn_to_voidp(&bir::shim_sqlite3_exec);
    if (std::strcmp(sym, "sqlite3_free") == 0)               return bir::fn_to_voidp(&bir::shim_sqlite3_free);
    if (std::strcmp(sym, "sqlite3_errmsg") == 0)             return bir::fn_to_voidp(&bir::shim_sqlite3_errmsg);
    if (std::strcmp(sym, "sqlite3_errcode") == 0)            return bir::fn_to_voidp(&bir::shim_sqlite3_errcode);
    if (std::strcmp(sym, "sqlite3_extended_errcode") == 0)   return bir::fn_to_voidp(&bir::shim_sqlite3_extended_errcode);
    if (std::strcmp(sym, "sqlite3_changes") == 0)            return bir::fn_to_voidp(&bir::shim_sqlite3_changes);
    if (std::strcmp(sym, "sqlite3_total_changes") == 0)      return bir::fn_to_voidp(&bir::shim_sqlite3_total_changes);
    if (std::strcmp(sym, "sqlite3_last_insert_rowid") == 0)  return bir::fn_to_voidp(&bir::shim_sqlite3_last_insert_rowid);
    if (std::strcmp(sym, "sqlite3_busy_timeout") == 0)       return bir::fn_to_voidp(&bir::shim_sqlite3_busy_timeout);

    if (std::strcmp(sym, "sqlite3_prepare") == 0)            return bir::fn_to_voidp(&bir::shim_sqlite3_prepare_v2);
    if (std::strcmp(sym, "sqlite3_prepare_v2") == 0)         return bir::fn_to_voidp(&bir::shim_sqlite3_prepare_v2);
    if (std::strcmp(sym, "sqlite3_prepare_v3") == 0)         return bir::fn_to_voidp(&bir::shim_sqlite3_prepare_v3);
    if (std::strcmp(sym, "sqlite3_step") == 0)               return bir::fn_to_voidp(&bir::shim_sqlite3_step);
    if (std::strcmp(sym, "sqlite3_reset") == 0)              return bir::fn_to_voidp(&bir::shim_sqlite3_reset);
    if (std::strcmp(sym, "sqlite3_finalize") == 0)           return bir::fn_to_voidp(&bir::shim_sqlite3_finalize);
    if (std::strcmp(sym, "sqlite3_db_handle") == 0)          return bir::fn_to_voidp(&bir::shim_sqlite3_db_handle);

    if (std::strcmp(sym, "sqlite3_bind_text") == 0)          return bir::fn_to_voidp(&bir::shim_sqlite3_bind_text);
    if (std::strcmp(sym, "sqlite3_bind_int") == 0)           return bir::fn_to_voidp(&bir::shim_sqlite3_bind_int);
    if (std::strcmp(sym, "sqlite3_bind_int64") == 0)         return bir::fn_to_voidp(&bir::shim_sqlite3_bind_int64);
    if (std::strcmp(sym, "sqlite3_bind_double") == 0)        return bir::fn_to_voidp(&bir::shim_sqlite3_bind_double);
    if (std::strcmp(sym, "sqlite3_bind_blob") == 0)          return bir::fn_to_voidp(&bir::shim_sqlite3_bind_blob);
    if (std::strcmp(sym, "sqlite3_bind_null") == 0)          return bir::fn_to_voidp(&bir::shim_sqlite3_bind_null);
    if (std::strcmp(sym, "sqlite3_clear_bindings") == 0)     return bir::fn_to_voidp(&bir::shim_sqlite3_clear_bindings);
    if (std::strcmp(sym, "sqlite3_bind_parameter_count") == 0) return bir::fn_to_voidp(&bir::shim_sqlite3_bind_parameter_count);
    if (std::strcmp(sym, "sqlite3_bind_parameter_index") == 0) return bir::fn_to_voidp(&bir::shim_sqlite3_bind_parameter_index);

    if (std::strcmp(sym, "sqlite3_column_count") == 0)       return bir::fn_to_voidp(&bir::shim_sqlite3_column_count);
    if (std::strcmp(sym, "sqlite3_column_type") == 0)        return bir::fn_to_voidp(&bir::shim_sqlite3_column_type);
    if (std::strcmp(sym, "sqlite3_column_text") == 0)        return bir::fn_to_voidp(&bir::shim_sqlite3_column_text);
    if (std::strcmp(sym, "sqlite3_column_int") == 0)         return bir::fn_to_voidp(&bir::shim_sqlite3_column_int);
    if (std::strcmp(sym, "sqlite3_column_int64") == 0)       return bir::fn_to_voidp(&bir::shim_sqlite3_column_int64);
    if (std::strcmp(sym, "sqlite3_column_double") == 0)      return bir::fn_to_voidp(&bir::shim_sqlite3_column_double);
    if (std::strcmp(sym, "sqlite3_column_blob") == 0)        return bir::fn_to_voidp(&bir::shim_sqlite3_column_blob);
    if (std::strcmp(sym, "sqlite3_column_bytes") == 0)       return bir::fn_to_voidp(&bir::shim_sqlite3_column_bytes);
    if (std::strcmp(sym, "sqlite3_column_name") == 0)        return bir::fn_to_voidp(&bir::shim_sqlite3_column_name);

    if (std::strcmp(sym, "sqlite3_libversion") == 0)         return bir::fn_to_voidp(&bir::shim_sqlite3_libversion);
    if (std::strcmp(sym, "sqlite3_libversion_number") == 0)  return bir::fn_to_voidp(&bir::shim_sqlite3_libversion_number);

    return nullptr;
}
