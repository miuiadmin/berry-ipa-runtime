// Clean-Room CoreData Framework Backed by libsqlite3 + NSPredicate
// Implements: NSPredicate, NSFetchRequest, NSManagedObjectID, NSManagedObject,
// NSEntityDescription, NSManagedObjectContext, NSPersistentStoreDescription,
// and NSPersistentContainer.
#include "bir/darwin.h"
#include "bir/objc.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bir {
namespace {

// ============================================================================
// ABI / ObjC / SQLite Helpers
// ============================================================================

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

ObjcClass* get_objc_class(const char* name) {
    auto fn = voidp_to_fn<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

void* make_nsstring(const std::string& s) {
    ObjcClass* cls = get_objc_class("NSString");
    if (!cls) return nullptr;
    auto* obj = static_cast<BirStringObj*>(objc_alloc_object(cls));
    if (obj) obj->text = s;
    return obj;
}

void* make_nsnumber_int(int32_t v) {
    ObjcClass* cls = get_objc_class("NSNumber");
    if (!cls) return nullptr;
    void* imp = bir_objc_lookup_imp(cls, "numberWithInt:");
    if (!imp) return nullptr;
    auto fn = voidp_to_fn<void* (*)(void*, const char*, int32_t)>(imp);
    return fn(cls, "numberWithInt:", v);
}

void* make_nsnumber_double(double v) {
    ObjcClass* cls = get_objc_class("NSNumber");
    if (!cls) return nullptr;
    void* imp = bir_objc_lookup_imp(cls, "numberWithDouble:");
    if (!imp) return nullptr;
    auto fn = voidp_to_fn<void* (*)(void*, const char*, double)>(imp);
    return fn(cls, "numberWithDouble:", v);
}

void* make_nsarray(const std::vector<void*>& items) {
    ObjcClass* arr_cls = get_objc_class("NSMutableArray");
    if (!arr_cls) arr_cls = get_objc_class("NSArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) arr_imp = bir_objc_lookup_imp(arr_cls, "alloc");
    if (!arr_imp) return nullptr;
    void* arr = voidp_to_fn<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!arr) return nullptr;
    void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
    if (add_imp) {
        auto add_fn = voidp_to_fn<void (*)(void*, const char*, void*)>(add_imp);
        for (void* elem : items) {
            if (elem) add_fn(arr, "addObject:", elem);
        }
    }
    return arr;
}

void* make_nserror(const std::string& domain, int64_t code) {
    ObjcClass* err_cls = get_objc_class("NSError");
    if (!err_cls) return nullptr;
    void* imp = bir_objc_lookup_imp(err_cls, "errorWithDomain:code:userInfo:");
    if (!imp) return nullptr;
    auto fn = voidp_to_fn<void* (*)(void*, const char*, void*, int64_t, void*)>(imp);
    return fn(err_cls, "errorWithDomain:code:userInfo:", make_nsstring(domain), code, nullptr);
}

void* make_file_url(const std::string& path) {
    std::string url_str = "file://" + path;
    ObjcClass* url_cls = get_objc_class("NSURL");
    if (url_cls) {
        void* imp = bir_objc_lookup_imp(url_cls, "URLWithString:");
        if (imp) {
            auto fn = voidp_to_fn<void* (*)(void*, const char*, void*)>(imp);
            return fn(url_cls, "URLWithString:", make_nsstring(url_str));
        }
    }
    return make_nsstring(url_str);
}

bool is_nsstring_obj(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    if (h->kind == 1) return true;
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSString" || c->name == "NSConstantString" || c->name == "NSMutableString") {
            return true;
        }
    }
    return false;
}

bool is_nsnumber_obj(const void* obj) {
    if (!obj) return false;
    const auto* h = static_cast<const ObjcObject*>(obj);
    for (const ObjcClass* c = h->isa; c; c = c->superclass) {
        if (c->name == "NSNumber") return true;
    }
    return false;
}

bool extract_number_value(void* obj, double& out_val) {
    if (!obj) return false;
    if (!is_nsnumber_obj(obj)) return false;
    void* dbl_imp = bir_objc_lookup_imp(obj, "doubleValue");
    if (dbl_imp) {
        out_val = voidp_to_fn<double (*)(void*, const char*)>(dbl_imp)(obj, "doubleValue");
        return true;
    }
    void* int_imp = bir_objc_lookup_imp(obj, "intValue");
    if (int_imp) {
        out_val = static_cast<double>(voidp_to_fn<int32_t (*)(void*, const char*)>(int_imp)(obj, "intValue"));
        return true;
    }
    return false;
}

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

bool parse_double_strict(const std::string& s, double& out_val) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    if (start >= end) return false;
    std::string trimmed = s.substr(start, end - start);
    char* endp = nullptr;
    double v = std::strtod(trimmed.c_str(), &endp);
    if (!endp || endp != trimmed.c_str() + trimmed.size()) return false;
    out_val = v;
    return true;
}

std::string format_number_string(double v) {
    char buf[64];
    if (std::isfinite(v) && std::trunc(v) == v &&
        v >= -9007199254740992.0 && v <= 9007199254740992.0) {
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
    } else {
        std::snprintf(buf, sizeof(buf), "%.15g", v);
    }
    return std::string(buf);
}

std::string sanitize_store_name(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char ch : raw) {
        if (ch == '/' || ch == '\\' || ch == '\0') {
            out.push_back('_');
        } else {
            out.push_back(ch);
        }
    }
    if (out.empty() || out == "." || out == "..") return "CoreData";
    return out;
}

void ensure_dir_recursive(const std::string& path) {
    if (path.empty()) return;
    std::string cur = path;
    for (size_t i = 1; i < cur.size(); ++i) {
        if (cur[i] == '/') {
            cur[i] = '\0';
            (void)::mkdir(cur.c_str(), 0755);
            cur[i] = '/';
        }
    }
    (void)::mkdir(cur.c_str(), 0755);
}

std::string sql_quote(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('\'');
    for (char ch : s) {
        if (ch == '\'') {
            out.push_back('\'');
            out.push_back('\'');
        } else if (ch != '\0') {
            out.push_back(ch);
        }
    }
    out.push_back('\'');
    return out;
}

struct SqliteFns {
    using OpenFn  = int (*)(const char*, void**);
    using ExecCallback = int (*)(void*, int, char**, char**);
    using ExecFn  = int (*)(void*, const char*, ExecCallback, void*, char**);
    using CloseFn = int (*)(void*);
    using FreeFn  = void (*)(void*);

    OpenFn  open_fn  = nullptr;
    ExecFn  exec_fn  = nullptr;
    CloseFn close_fn = nullptr;
    FreeFn  free_fn  = nullptr;

    bool resolve() {
        open_fn  = voidp_to_fn<OpenFn>(bir_resolve_sqlite_symbol("sqlite3_open"));
        exec_fn  = voidp_to_fn<ExecFn>(bir_resolve_sqlite_symbol("sqlite3_exec"));
        close_fn = voidp_to_fn<CloseFn>(bir_resolve_sqlite_symbol("sqlite3_close"));
        free_fn  = voidp_to_fn<FreeFn>(bir_resolve_sqlite_symbol("sqlite3_free"));
        return open_fn != nullptr && exec_fn != nullptr && close_fn != nullptr;
    }
};

void invoke_store_completion_block(void* blk, void* store_desc, void* err_obj) {
    if (!blk) return;
    struct RawBlock {
        void* isa;
        int32_t flags;
        int32_t reserved;
        void (*invoke)(void*, void*, void*);
    };
    auto* raw = static_cast<RawBlock*>(blk);
    if (raw->invoke) {
        raw->invoke(raw, store_desc, err_obj);
    }
}

// ============================================================================
// Class Pointers
// ============================================================================

ObjcClass* g_predicate_cls = nullptr;
ObjcClass* g_fetch_req_cls = nullptr;
ObjcClass* g_managed_id_cls = nullptr;
ObjcClass* g_managed_obj_cls = nullptr;
ObjcClass* g_entity_desc_cls = nullptr;
ObjcClass* g_context_cls = nullptr;
ObjcClass* g_store_desc_cls = nullptr;
ObjcClass* g_container_cls = nullptr;

std::atomic<uint64_t> g_next_oid_seq{1};

// ============================================================================
// Part 1: NSPredicate Parser & Evaluator
// ============================================================================

enum class PredNodeKind {
    BoolConst,
    Not,
    And,
    Or,
    Compare,
};

enum class PredCmpOp {
    Eq,
    Neq,
    Gt,
    Ge,
    Lt,
    Le,
    Contains,
    BeginsWith,
    EndsWith,
    Like,
};

enum class PredLitKind {
    Nil,
    String,
    Number,
    Bool,
};

struct PredNode {
    PredNodeKind kind = PredNodeKind::BoolConst;
    bool const_val = true;

    std::unique_ptr<PredNode> left;
    std::unique_ptr<PredNode> right;

    // For Compare:
    std::string key_path;
    PredCmpOp op = PredCmpOp::Eq;
    bool case_insensitive = false;
    PredLitKind lit_kind = PredLitKind::Nil;
    std::string lit_str;
    double lit_num = 0.0;
    bool lit_bool = false;
};

enum class PTokKind {
    Eof,
    Ident,
    String,
    Number,
    LParen,
    RParen,
    Eq,
    Neq,
    Gt,
    Ge,
    Lt,
    Le,
    AndAnd,
    OrOr,
    Bang,
    Invalid,
};

struct PToken {
    PTokKind kind = PTokKind::Eof;
    std::string text;
    double num_val = 0.0;
    bool case_insensitive = false;
};

std::vector<PToken> lex_predicate(const std::string& src) {
    std::vector<PToken> toks;
    size_t i = 0;
    const size_t n = src.size();

    auto consume_cmp_modifier = [&](bool& ci) {
        if (i < n && src[i] == '[') {
            size_t j = i + 1;
            while (j < n && src[j] != ']') {
                char m = static_cast<char>(std::tolower(static_cast<unsigned char>(src[j])));
                if (m == 'c') ci = true;
                ++j;
            }
            if (j < n && src[j] == ']') {
                i = j + 1;
            }
        }
    };

    while (i < n) {
        while (i < n && std::isspace(static_cast<unsigned char>(src[i]))) ++i;
        if (i >= n) break;

        char c = src[i];

        // String literals: '...' or "..."
        if (c == '\'' || c == '"') {
            char quote = c;
            ++i;
            std::string val;
            while (i < n) {
                if (src[i] == '\\' && i + 1 < n) {
                    val.push_back(src[i + 1]);
                    i += 2;
                } else if (src[i] == quote) {
                    if (i + 1 < n && src[i + 1] == quote) {
                        val.push_back(quote);
                        i += 2;
                    } else {
                        ++i;
                        break;
                    }
                } else {
                    val.push_back(src[i++]);
                }
            }
            PToken t;
            t.kind = PTokKind::String;
            t.text = std::move(val);
            toks.push_back(std::move(t));
            continue;
        }

        // Numeric literal (including signed negative number after operator or '(')
        bool allow_neg = toks.empty() ||
            toks.back().kind == PTokKind::Eq || toks.back().kind == PTokKind::Neq ||
            toks.back().kind == PTokKind::Gt || toks.back().kind == PTokKind::Ge ||
            toks.back().kind == PTokKind::Lt || toks.back().kind == PTokKind::Le ||
            toks.back().kind == PTokKind::LParen;
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '-' && allow_neg && i + 1 < n && std::isdigit(static_cast<unsigned char>(src[i + 1])))) {
            size_t start = i;
            if (c == '-') ++i;
            while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
            if (i < n && src[i] == '.') {
                ++i;
                while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
            }
            if (i < n && (src[i] == 'e' || src[i] == 'E')) {
                ++i;
                if (i < n && (src[i] == '+' || src[i] == '-')) ++i;
                while (i < n && std::isdigit(static_cast<unsigned char>(src[i]))) ++i;
            }
            std::string raw = src.substr(start, i - start);
            char* endp = nullptr;
            PToken t;
            t.kind = PTokKind::Number;
            t.text = raw;
            t.num_val = std::strtod(raw.c_str(), &endp);
            toks.push_back(std::move(t));
            continue;
        }

        // Identifier / keypath / keyword (may contain dots and underscores)
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '$') {
            size_t start = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(src[i])) ||
                             src[i] == '_' || src[i] == '.' || src[i] == '$')) {
                ++i;
            }
            PToken t;
            t.kind = PTokKind::Ident;
            t.text = src.substr(start, i - start);
            consume_cmp_modifier(t.case_insensitive);
            toks.push_back(std::move(t));
            continue;
        }

        // Two-character and one-character operators
        if (c == '=' && i + 1 < n && src[i + 1] == '=') {
            i += 2;
            PToken t{PTokKind::Eq, "==", 0.0, false};
            consume_cmp_modifier(t.case_insensitive);
            toks.push_back(std::move(t));
            continue;
        }
        if (c == '!' && i + 1 < n && src[i + 1] == '=') {
            i += 2;
            PToken t{PTokKind::Neq, "!=", 0.0, false};
            consume_cmp_modifier(t.case_insensitive);
            toks.push_back(std::move(t));
            continue;
        }
        if (c == '<' && i + 1 < n && src[i + 1] == '>') {
            i += 2;
            PToken t{PTokKind::Neq, "<>", 0.0, false};
            consume_cmp_modifier(t.case_insensitive);
            toks.push_back(std::move(t));
            continue;
        }
        if ((c == '>' && i + 1 < n && src[i + 1] == '=') ||
            (c == '=' && i + 1 < n && src[i + 1] == '>')) {
            i += 2;
            PToken t{PTokKind::Ge, ">=", 0.0, false};
            consume_cmp_modifier(t.case_insensitive);
            toks.push_back(std::move(t));
            continue;
        }
        if ((c == '<' && i + 1 < n && src[i + 1] == '=') ||
            (c == '=' && i + 1 < n && src[i + 1] == '<')) {
            i += 2;
            PToken t{PTokKind::Le, "<=", 0.0, false};
            consume_cmp_modifier(t.case_insensitive);
            toks.push_back(std::move(t));
            continue;
        }
        if (c == '&' && i + 1 < n && src[i + 1] == '&') {
            i += 2;
            toks.push_back({PTokKind::AndAnd, "&&", 0.0, false});
            continue;
        }
        if (c == '|' && i + 1 < n && src[i + 1] == '|') {
            i += 2;
            toks.push_back({PTokKind::OrOr, "||", 0.0, false});
            continue;
        }

        ++i;
        switch (c) {
            case '(': toks.push_back({PTokKind::LParen, "(", 0.0, false}); break;
            case ')': toks.push_back({PTokKind::RParen, ")", 0.0, false}); break;
            case '=': {
                PToken t{PTokKind::Eq, "=", 0.0, false};
                consume_cmp_modifier(t.case_insensitive);
                toks.push_back(std::move(t));
                break;
            }
            case '>': {
                PToken t{PTokKind::Gt, ">", 0.0, false};
                consume_cmp_modifier(t.case_insensitive);
                toks.push_back(std::move(t));
                break;
            }
            case '<': {
                PToken t{PTokKind::Lt, "<", 0.0, false};
                consume_cmp_modifier(t.case_insensitive);
                toks.push_back(std::move(t));
                break;
            }
            case '!': toks.push_back({PTokKind::Bang, "!", 0.0, false}); break;
            default:  toks.push_back({PTokKind::Invalid, std::string(1, c), 0.0, false}); break;
        }
    }
    return toks;
}

class PredicateParser {
public:
    explicit PredicateParser(const std::vector<PToken>& toks) : toks_(toks) {}

    std::unique_ptr<PredNode> parse() {
        if (toks_.empty()) {
            auto n = std::make_unique<PredNode>();
            n->kind = PredNodeKind::BoolConst;
            n->const_val = true;
            return n;
        }
        return parse_or();
    }

private:
    const std::vector<PToken>& toks_;
    size_t pos_ = 0;

    bool at_end() const { return pos_ >= toks_.size(); }
    const PToken& peek() const {
        static const PToken kEof{};
        return at_end() ? kEof : toks_[pos_];
    }
    const PToken& advance() {
        const PToken& t = peek();
        if (pos_ < toks_.size()) ++pos_;
        return t;
    }
    bool match_kw(const char* kw) {
        if (!at_end() && peek().kind == PTokKind::Ident && ascii_upper(peek().text) == kw) {
            advance();
            return true;
        }
        return false;
    }

    std::unique_ptr<PredNode> parse_or() {
        auto lhs = parse_and();
        if (!lhs) return nullptr;
        while (!at_end()) {
            bool is_or = false;
            if (peek().kind == PTokKind::OrOr) {
                advance();
                is_or = true;
            } else if (match_kw("OR")) {
                is_or = true;
            }
            if (!is_or) break;
            auto rhs = parse_and();
            if (!rhs) return nullptr;
            auto node = std::make_unique<PredNode>();
            node->kind = PredNodeKind::Or;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<PredNode> parse_and() {
        auto lhs = parse_unary();
        if (!lhs) return nullptr;
        while (!at_end()) {
            bool is_and = false;
            if (peek().kind == PTokKind::AndAnd) {
                advance();
                is_and = true;
            } else if (match_kw("AND")) {
                is_and = true;
            }
            if (!is_and) break;
            auto rhs = parse_unary();
            if (!rhs) return nullptr;
            auto node = std::make_unique<PredNode>();
            node->kind = PredNodeKind::And;
            node->left = std::move(lhs);
            node->right = std::move(rhs);
            lhs = std::move(node);
        }
        return lhs;
    }

    std::unique_ptr<PredNode> parse_unary() {
        if (!at_end() && peek().kind == PTokKind::Bang) {
            advance();
            auto sub = parse_unary();
            if (!sub) return nullptr;
            auto node = std::make_unique<PredNode>();
            node->kind = PredNodeKind::Not;
            node->left = std::move(sub);
            return node;
        }
        if (match_kw("NOT")) {
            auto sub = parse_unary();
            if (!sub) return nullptr;
            auto node = std::make_unique<PredNode>();
            node->kind = PredNodeKind::Not;
            node->left = std::move(sub);
            return node;
        }
        return parse_primary();
    }

    std::unique_ptr<PredNode> parse_primary() {
        if (at_end()) return nullptr;
        if (peek().kind == PTokKind::LParen) {
            advance();
            auto inner = parse_or();
            if (!at_end() && peek().kind == PTokKind::RParen) advance();
            return inner;
        }
        if (match_kw("TRUEPREDICATE")) {
            auto n = std::make_unique<PredNode>();
            n->kind = PredNodeKind::BoolConst;
            n->const_val = true;
            return n;
        }
        if (match_kw("FALSEPREDICATE")) {
            auto n = std::make_unique<PredNode>();
            n->kind = PredNodeKind::BoolConst;
            n->const_val = false;
            return n;
        }
        if (peek().kind != PTokKind::Ident) return nullptr;

        std::string key = advance().text;
        if (at_end()) return nullptr;

        PredCmpOp op = PredCmpOp::Eq;
        bool ci = false;
        const PToken& op_tok = advance();
        if (op_tok.kind == PTokKind::Eq)       { op = PredCmpOp::Eq; ci = op_tok.case_insensitive; }
        else if (op_tok.kind == PTokKind::Neq) { op = PredCmpOp::Neq; ci = op_tok.case_insensitive; }
        else if (op_tok.kind == PTokKind::Gt)  { op = PredCmpOp::Gt; ci = op_tok.case_insensitive; }
        else if (op_tok.kind == PTokKind::Ge)  { op = PredCmpOp::Ge; ci = op_tok.case_insensitive; }
        else if (op_tok.kind == PTokKind::Lt)  { op = PredCmpOp::Lt; ci = op_tok.case_insensitive; }
        else if (op_tok.kind == PTokKind::Le)  { op = PredCmpOp::Le; ci = op_tok.case_insensitive; }
        else if (op_tok.kind == PTokKind::Ident) {
            std::string up = ascii_upper(op_tok.text);
            ci = op_tok.case_insensitive;
            if (up == "CONTAINS")        op = PredCmpOp::Contains;
            else if (up == "BEGINSWITH") op = PredCmpOp::BeginsWith;
            else if (up == "ENDSWITH")   op = PredCmpOp::EndsWith;
            else if (up == "LIKE")       op = PredCmpOp::Like;
            else return nullptr;
        } else {
            return nullptr;
        }

        if (at_end()) return nullptr;
        const PToken& rhs = advance();

        auto node = std::make_unique<PredNode>();
        node->kind = PredNodeKind::Compare;
        node->key_path = std::move(key);
        node->op = op;
        node->case_insensitive = ci;

        if (rhs.kind == PTokKind::String) {
            node->lit_kind = PredLitKind::String;
            node->lit_str = rhs.text;
        } else if (rhs.kind == PTokKind::Number) {
            node->lit_kind = PredLitKind::Number;
            node->lit_num = rhs.num_val;
        } else if (rhs.kind == PTokKind::Ident) {
            std::string up = ascii_upper(rhs.text);
            if (up == "NIL" || up == "NULL") {
                node->lit_kind = PredLitKind::Nil;
            } else if (up == "YES" || up == "TRUE") {
                node->lit_kind = PredLitKind::Bool;
                node->lit_bool = true;
                node->lit_num = 1.0;
            } else if (up == "NO" || up == "FALSE") {
                node->lit_kind = PredLitKind::Bool;
                node->lit_bool = false;
                node->lit_num = 0.0;
            } else {
                node->lit_kind = PredLitKind::String;
                node->lit_str = rhs.text;
            }
        } else {
            return nullptr;
        }
        return node;
    }
};

bool wildcard_like_match(const char* pat, const char* str, bool ci) {
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') ++pat;
            if (!*pat) return true;
            while (*str) {
                if (wildcard_like_match(pat, str, ci)) return true;
                ++str;
            }
            return false;
        }
        if (!*str) return false;
        unsigned char pc = static_cast<unsigned char>(*pat);
        unsigned char sc = static_cast<unsigned char>(*str);
        if (*pat == '?' || (ci ? (std::tolower(pc) == std::tolower(sc)) : (pc == sc))) {
            ++pat;
            ++str;
        } else {
            return false;
        }
    }
    return *str == '\0';
}

void* resolve_kvc_value(void* obj, const std::string& key_path) {
    if (!obj || key_path.empty()) return nullptr;
    if (ascii_upper(key_path) == "SELF") return obj;

    if (key_path.find('.') != std::string::npos) {
        if (void* imp = bir_objc_lookup_imp(obj, "valueForKeyPath:")) {
            auto fn = voidp_to_fn<void* (*)(void*, const char*, void*)>(imp);
            void* val = fn(obj, "valueForKeyPath:", make_nsstring(key_path));
            if (val) return val;
        }
    }
    if (void* imp = bir_objc_lookup_imp(obj, "valueForKey:")) {
        auto fn = voidp_to_fn<void* (*)(void*, const char*, void*)>(imp);
        void* val = fn(obj, "valueForKey:", make_nsstring(key_path));
        if (val) return val;
    }
    if (void* imp = bir_objc_lookup_imp(obj, "objectForKey:")) {
        auto fn = voidp_to_fn<void* (*)(void*, const char*, void*)>(imp);
        return fn(obj, "objectForKey:", make_nsstring(key_path));
    }
    return nullptr;
}

bool eval_compare_node(const PredNode& node, void* obj) {
    void* val = resolve_kvc_value(obj, node.key_path);

    if (node.lit_kind == PredLitKind::Nil) {
        if (node.op == PredCmpOp::Eq)  return val == nullptr;
        if (node.op == PredCmpOp::Neq) return val != nullptr;
        return false;
    }

    if (!val) {
        return node.op == PredCmpOp::Neq;
    }

    bool lhs_is_str = is_nsstring_obj(val);
    double lhs_num = 0.0;
    bool lhs_is_num = extract_number_value(val, lhs_num);
    std::string lhs_str;
    if (lhs_is_str) {
        const char* cs = nsstring_to_cstr(val);
        lhs_str = cs ? cs : "";
    } else if (lhs_is_num) {
        lhs_str = format_number_string(lhs_num);
    } else if (void* desc_imp = bir_objc_lookup_imp(val, "description")) {
        void* desc = voidp_to_fn<void* (*)(void*, const char*)>(desc_imp)(val, "description");
        const char* cs = desc ? nsstring_to_cstr(desc) : nullptr;
        lhs_str = cs ? cs : "";
    }

    // String-specific operators (CONTAINS, BEGINSWITH, ENDSWITH, LIKE)
    if (node.op == PredCmpOp::Contains || node.op == PredCmpOp::BeginsWith ||
        node.op == PredCmpOp::EndsWith || node.op == PredCmpOp::Like) {
        std::string rhs_s = (node.lit_kind == PredLitKind::String)
            ? node.lit_str
            : format_number_string(node.lit_num);
        std::string a = node.case_insensitive ? ascii_lower(lhs_str) : lhs_str;
        std::string b = node.case_insensitive ? ascii_lower(rhs_s) : rhs_s;

        if (node.op == PredCmpOp::Contains) {
            return a.find(b) != std::string::npos;
        }
        if (node.op == PredCmpOp::BeginsWith) {
            return a.size() >= b.size() && a.compare(0, b.size(), b) == 0;
        }
        if (node.op == PredCmpOp::EndsWith) {
            return a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0;
        }
        return wildcard_like_match(rhs_s.c_str(), lhs_str.c_str(), node.case_insensitive);
    }

    // Numeric / Boolean comparison
    if (node.lit_kind == PredLitKind::Number || node.lit_kind == PredLitKind::Bool) {
        double rhs_num = node.lit_num;
        bool have_lhs_num = lhs_is_num;
        if (!have_lhs_num && lhs_is_str) {
            have_lhs_num = parse_double_strict(lhs_str, lhs_num);
        }
        if (!have_lhs_num) {
            return node.op == PredCmpOp::Neq;
        }
        switch (node.op) {
            case PredCmpOp::Eq:  return lhs_num == rhs_num;
            case PredCmpOp::Neq: return lhs_num != rhs_num;
            case PredCmpOp::Gt:  return lhs_num >  rhs_num;
            case PredCmpOp::Ge:  return lhs_num >= rhs_num;
            case PredCmpOp::Lt:  return lhs_num <  rhs_num;
            case PredCmpOp::Le:  return lhs_num <= rhs_num;
            default:             return false;
        }
    }

    // String comparison
    std::string a = node.case_insensitive ? ascii_lower(lhs_str) : lhs_str;
    std::string b = node.case_insensitive ? ascii_lower(node.lit_str) : node.lit_str;
    int cmp = a.compare(b);
    switch (node.op) {
        case PredCmpOp::Eq:  return cmp == 0;
        case PredCmpOp::Neq: return cmp != 0;
        case PredCmpOp::Gt:  return cmp > 0;
        case PredCmpOp::Ge:  return cmp >= 0;
        case PredCmpOp::Lt:  return cmp < 0;
        case PredCmpOp::Le:  return cmp <= 0;
        default:             return false;
    }
}

bool eval_pred_node(const PredNode* node, void* obj) {
    if (!node) return true;
    switch (node->kind) {
        case PredNodeKind::BoolConst:
            return node->const_val;
        case PredNodeKind::Not:
            return !eval_pred_node(node->left.get(), obj);
        case PredNodeKind::And:
            return eval_pred_node(node->left.get(), obj) && eval_pred_node(node->right.get(), obj);
        case PredNodeKind::Or:
            return eval_pred_node(node->left.get(), obj) || eval_pred_node(node->right.get(), obj);
        case PredNodeKind::Compare:
            return eval_compare_node(*node, obj);
    }
    return false;
}

bool format_has_specifiers(const std::string& fmt) {
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] == '%' && i + 1 < fmt.size()) {
            char next = fmt[i + 1];
            if (next == '@' || next == 'K' || next == 's' || next == 'd' ||
                next == 'i' || next == 'u' || next == 'l' || next == 'f' ||
                next == 'g' || next == '%') {
                return true;
            }
        }
    }
    return false;
}

std::string quote_predicate_string(const std::string& s) {
    std::string out = "'";
    for (char ch : s) {
        if (ch == '\'' || ch == '\\') out.push_back('\\');
        out.push_back(ch);
    }
    out.push_back('\'');
    return out;
}

std::string expand_predicate_format(const std::string& fmt, va_list ap) {
    std::string out;
    out.reserve(fmt.size() + 32);
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%' || i + 1 >= fmt.size()) {
            out.push_back(fmt[i]);
            continue;
        }
        ++i;
        char c = fmt[i];
        if (c == '%') {
            out.push_back('%');
        } else if (c == 'K') {
            void* key_obj = va_arg(ap, void*);
            const char* cs = key_obj ? nsstring_to_cstr(key_obj) : "";
            out += cs ? cs : "";
        } else if (c == '@') {
            void* arg = va_arg(ap, void*);
            if (!arg) {
                out += "nil";
            } else if (is_nsstring_obj(arg)) {
                const char* cs = nsstring_to_cstr(arg);
                out += quote_predicate_string(cs ? cs : "");
            } else {
                double nv = 0.0;
                if (extract_number_value(arg, nv)) {
                    out += format_number_string(nv);
                } else {
                    out += "nil";
                }
            }
        } else if (c == 's') {
            const char* cs = va_arg(ap, const char*);
            out += quote_predicate_string(cs ? cs : "");
        } else if (c == 'd' || c == 'i') {
            int v = va_arg(ap, int);
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%d", v);
            out += buf;
        } else if (c == 'u') {
            unsigned int v = va_arg(ap, unsigned int);
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%u", v);
            out += buf;
        } else if (c == 'l' && i + 1 < fmt.size()) {
            ++i;
            char c2 = fmt[i];
            if (c2 == 'l' && i + 1 < fmt.size()) {
                ++i;
                char c3 = fmt[i];
                char buf[32];
                if (c3 == 'u') {
                    unsigned long long v = va_arg(ap, unsigned long long);
                    std::snprintf(buf, sizeof(buf), "%llu", v);
                } else {
                    long long v = va_arg(ap, long long);
                    std::snprintf(buf, sizeof(buf), "%lld", v);
                }
                out += buf;
            } else if (c2 == 'u') {
                unsigned long v = va_arg(ap, unsigned long);
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%lu", v);
                out += buf;
            } else {
                long v = va_arg(ap, long);
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%ld", v);
                out += buf;
            }
        } else if (c == 'f' || c == 'g') {
            double v = va_arg(ap, double);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.15g", v);
            out += buf;
        } else {
            out.push_back('%');
            out.push_back(c);
        }
    }
    return out;
}

// ============================================================================
// CoreData Object Layouts (all start with ObjcObject hdr)
// ============================================================================

struct BirPredicateObj {
    ObjcObject hdr;
    std::string format;
    std::unique_ptr<PredNode> ast;
};

struct BirFetchRequestObj {
    ObjcObject hdr;
    std::string entity_name;
    void* predicate = nullptr;
    uint64_t fetch_limit = 0;
    uint64_t fetch_offset = 0;
    void* sort_descriptors = nullptr;
    int returns_objects_as_faults = 0;
};

struct BirManagedObjectIDObj {
    ObjcObject hdr;
    std::string entity_name;
    std::string uri_str;
    uint64_t seq = 0;
    bool temporary = true;
};

struct BirManagedObjectObj {
    ObjcObject hdr;
    std::string entity_name;
    BirManagedObjectIDObj* object_id = nullptr;
    void* context = nullptr;
    std::unordered_map<std::string, void*> values;
    bool deleted = false;
};

struct BirEntityDescriptionObj {
    ObjcObject hdr;
    std::string name;
};

struct BirManagedObjectContextObj {
    ObjcObject hdr;
    std::mutex mu;
    std::string store_name = "CoreData";
    std::vector<BirManagedObjectObj*> objects;
    std::vector<BirManagedObjectObj*> pending_deletes;
    bool has_changes = false;
};

struct BirPersistentStoreDescObj {
    ObjcObject hdr;
    std::string store_type = "SQLite";
    std::string store_path;
};

struct BirPersistentContainerObj {
    ObjcObject hdr;
    std::string name = "CoreData";
    BirManagedObjectContextObj* view_context = nullptr;
    BirPersistentStoreDescObj* store_desc = nullptr;
};

static_assert(sizeof(BirPredicateObj) >= sizeof(ObjcObject), "hdr required");
static_assert(sizeof(BirFetchRequestObj) >= sizeof(ObjcObject), "hdr required");
static_assert(sizeof(BirManagedObjectIDObj) >= sizeof(ObjcObject), "hdr required");
static_assert(sizeof(BirManagedObjectObj) >= sizeof(ObjcObject), "hdr required");
static_assert(sizeof(BirEntityDescriptionObj) >= sizeof(ObjcObject), "hdr required");
static_assert(sizeof(BirManagedObjectContextObj) >= sizeof(ObjcObject), "hdr required");
static_assert(sizeof(BirPersistentStoreDescObj) >= sizeof(ObjcObject), "hdr required");
static_assert(sizeof(BirPersistentContainerObj) >= sizeof(ObjcObject), "hdr required");

// ============================================================================
// Internal Constructors & SQLite Store Operations
// ============================================================================

BirManagedObjectIDObj* create_object_id(const std::string& store_name,
                                        const std::string& entity_name,
                                        const std::string& explicit_uri = std::string(),
                                        bool temporary = true) {
    auto* oid = new BirManagedObjectIDObj();
    oid->hdr.isa = g_managed_id_cls;
    oid->hdr.refcount = 1;
    oid->entity_name = entity_name;
    oid->seq = g_next_oid_seq.fetch_add(1, std::memory_order_relaxed);
    oid->temporary = temporary;
    if (!explicit_uri.empty()) {
        oid->uri_str = explicit_uri;
    } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(oid->seq));
        oid->uri_str = "x-coredata://" + sanitize_store_name(store_name) + "/" +
                       (entity_name.empty() ? "Entity" : entity_name) + "/p" + buf;
    }
    return oid;
}

BirManagedObjectObj* create_managed_object(const std::string& entity_name,
                                           BirManagedObjectContextObj* ctx,
                                           const std::string& explicit_uri = std::string(),
                                           bool temporary = true) {
    auto* mo = new BirManagedObjectObj();
    mo->hdr.isa = g_managed_obj_cls;
    mo->hdr.refcount = 1;
    mo->entity_name = entity_name;
    mo->context = ctx;
    std::string store = ctx ? ctx->store_name : "CoreData";
    mo->object_id = create_object_id(store, entity_name, explicit_uri, temporary);
    return mo;
}

BirManagedObjectContextObj* create_context(const std::string& store_name) {
    auto* ctx = new BirManagedObjectContextObj();
    ctx->hdr.isa = g_context_cls;
    ctx->hdr.refcount = 1;
    ctx->store_name = store_name.empty() ? "CoreData" : store_name;
    return ctx;
}

BirPersistentStoreDescObj* create_store_desc(const std::string& store_name) {
    auto* desc = new BirPersistentStoreDescObj();
    desc->hdr.isa = g_store_desc_cls;
    desc->hdr.refcount = 1;
    desc->store_type = "SQLite";
    const std::string& dd = runtime_data_dir();
    std::string safe = sanitize_store_name(store_name);
    if (!dd.empty()) {
        desc->store_path = dd + "/Library/Application Support/" + safe + ".sqlite";
    } else {
        desc->store_path = ":memory:";
    }
    return desc;
}

bool compute_store_paths(const std::string& store_name,
                         std::string& out_host_dir,
                         std::string& out_host_file,
                         std::string& out_guest_file) {
    const std::string& dd = runtime_data_dir();
    if (dd.empty()) return false;
    std::string safe = sanitize_store_name(store_name);
    out_host_dir = dd + "/Library/Application Support";
    out_host_file = out_host_dir + "/" + safe + ".sqlite";
    out_guest_file = "/Library/Application Support/" + safe + ".sqlite";
    return true;
}

constexpr const char* kCreateSchemaSql =
    "CREATE TABLE IF NOT EXISTS bir_cd_objects ("
    "oid TEXT PRIMARY KEY, "
    "entity TEXT NOT NULL"
    ");"
    "CREATE TABLE IF NOT EXISTS bir_cd_attributes ("
    "oid TEXT NOT NULL, "
    "entity TEXT NOT NULL, "
    "attr_key TEXT NOT NULL, "
    "val_type TEXT NOT NULL, "
    "attr_val TEXT"
    ");";

struct LoadedRowObject {
    std::string oid;
    std::string entity;
    std::vector<std::pair<std::string, void*>> attrs;
};

struct LoadObjectsState {
    std::vector<LoadedRowObject> list;
    std::unordered_map<std::string, size_t> by_oid;
};

int cb_load_objects(void* user, int ncols, char** vals, char**) {
    if (!user || ncols < 2 || !vals || !vals[0] || !vals[1]) return 0;
    auto* st = static_cast<LoadObjectsState*>(user);
    std::string oid = vals[0];
    std::string entity = vals[1];
    if (st->by_oid.find(oid) == st->by_oid.end()) {
        size_t idx = st->list.size();
        st->list.push_back(LoadedRowObject{oid, entity, {}});
        st->by_oid[oid] = idx;
    }
    return 0;
}

int cb_load_attributes(void* user, int ncols, char** vals, char**) {
    if (!user || ncols < 4 || !vals || !vals[0] || !vals[1] || !vals[2]) return 0;
    auto* st = static_cast<LoadObjectsState*>(user);
    std::string oid = vals[0];
    std::string key = vals[1];
    std::string vtype = vals[2];
    const char* raw_val = vals[3];

    auto it = st->by_oid.find(oid);
    if (it == st->by_oid.end()) return 0;

    void* objc_val = nullptr;
    if (vtype == "str") {
        objc_val = make_nsstring(raw_val ? raw_val : "");
    } else if (vtype == "int") {
        long long iv = raw_val ? std::strtoll(raw_val, nullptr, 10) : 0;
        if (iv >= -2147483647LL - 1LL && iv <= 2147483647LL) {
            objc_val = make_nsnumber_int(static_cast<int32_t>(iv));
        } else {
            objc_val = make_nsnumber_double(static_cast<double>(iv));
        }
    } else if (vtype == "dbl") {
        double dv = raw_val ? std::strtod(raw_val, nullptr) : 0.0;
        objc_val = make_nsnumber_double(dv);
    }

    if (objc_val) {
        st->list[it->second].attrs.emplace_back(std::move(key), objc_val);
    }
    return 0;
}

bool open_and_load_store_into_context(BirManagedObjectContextObj* ctx, std::string& err_msg) {
    if (!ctx) return true;

    std::string store_name;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        store_name = ctx->store_name;
    }

    std::string host_dir, host_file, guest_file;
    if (!compute_store_paths(store_name, host_dir, host_file, guest_file)) {
        // data_dir is empty: operate purely in memory.
        return true;
    }

    SqliteFns sq;
    if (!sq.resolve()) {
        err_msg = "sqlite3 symbols unavailable";
        return false;
    }

    ensure_dir_recursive(host_dir);

    void* db = nullptr;
    int rc = sq.open_fn(guest_file.c_str(), &db);
    if (rc != 0 || !db) {
        if (db) sq.close_fn(db);
        err_msg = "sqlite3_open failed";
        return false;
    }

    char* errmsg = nullptr;
    rc = sq.exec_fn(db, kCreateSchemaSql, nullptr, nullptr, &errmsg);
    if (errmsg) {
        if (sq.free_fn) sq.free_fn(errmsg);
        errmsg = nullptr;
    }
    if (rc != 0) {
        sq.close_fn(db);
        err_msg = "failed to initialize CoreData SQLite schema";
        return false;
    }

    LoadObjectsState loaded;
    rc = sq.exec_fn(db, "SELECT oid, entity FROM bir_cd_objects;", cb_load_objects, &loaded, &errmsg);
    if (errmsg) {
        if (sq.free_fn) sq.free_fn(errmsg);
        errmsg = nullptr;
    }
    if (rc == 0 && !loaded.list.empty()) {
        (void)sq.exec_fn(
            db,
            "SELECT oid, attr_key, val_type, attr_val FROM bir_cd_attributes;",
            cb_load_attributes,
            &loaded,
            &errmsg);
        if (errmsg) {
            if (sq.free_fn) sq.free_fn(errmsg);
            errmsg = nullptr;
        }
    }

    sq.close_fn(db);

    if (!loaded.list.empty()) {
        std::lock_guard<std::mutex> lk(ctx->mu);
        for (auto& row : loaded.list) {
            bool already_present = false;
            for (const auto* existing : ctx->objects) {
                if (existing && existing->object_id && existing->object_id->uri_str == row.oid) {
                    already_present = true;
                    break;
                }
            }
            if (already_present) continue;
            auto* mo = create_managed_object(row.entity, ctx, row.oid, false);
            for (auto& kv : row.attrs) {
                mo->values[kv.first] = kv.second;
            }
            ctx->objects.push_back(mo);
        }
    }

    return true;
}

bool serialize_objc_value(void* val, std::string& out_type, std::string& out_text) {
    if (!val) return false;
    if (is_nsstring_obj(val)) {
        out_type = "str";
        const char* cs = nsstring_to_cstr(val);
        out_text = cs ? cs : "";
        return true;
    }
    double dv = 0.0;
    if (extract_number_value(val, dv)) {
        if (std::isfinite(dv) && std::trunc(dv) == dv &&
            dv >= -9007199254740992.0 && dv <= 9007199254740992.0) {
            out_type = "int";
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(dv));
            out_text = buf;
        } else {
            out_type = "dbl";
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.17g", dv);
            out_text = buf;
        }
        return true;
    }
    if (void* desc_imp = bir_objc_lookup_imp(val, "description")) {
        void* desc = voidp_to_fn<void* (*)(void*, const char*)>(desc_imp)(val, "description");
        if (desc && is_nsstring_obj(desc)) {
            out_type = "str";
            const char* cs = nsstring_to_cstr(desc);
            out_text = cs ? cs : "";
            return true;
        }
    }
    return false;
}

struct SnapshotAttr {
    std::string key;
    std::string vtype;
    std::string vtext;
};

struct SnapshotObject {
    std::string oid;
    std::string entity;
    std::vector<SnapshotAttr> attrs;
};

bool save_context_to_sqlite(BirManagedObjectContextObj* ctx, std::string& err_msg) {
    if (!ctx) return false;

    std::string store_name;
    std::vector<std::string> deleted_oids;
    std::vector<SnapshotObject> active_snaps;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        store_name = ctx->store_name;
        for (auto* d : ctx->pending_deletes) {
            if (d && d->object_id && !d->object_id->uri_str.empty()) {
                deleted_oids.push_back(d->object_id->uri_str);
            }
        }
        for (auto* mo : ctx->objects) {
            if (!mo || mo->deleted) continue;
            if (!mo->object_id) {
                mo->object_id = create_object_id(store_name, mo->entity_name);
            }
            SnapshotObject snap;
            snap.oid = mo->object_id->uri_str;
            snap.entity = mo->entity_name;
            for (const auto& kv : mo->values) {
                SnapshotAttr a;
                a.key = kv.first;
                if (serialize_objc_value(kv.second, a.vtype, a.vtext)) {
                    snap.attrs.push_back(std::move(a));
                }
            }
            active_snaps.push_back(std::move(snap));
        }
    }

    std::string host_dir, host_file, guest_file;
    if (!compute_store_paths(store_name, host_dir, host_file, guest_file)) {
        // data_dir is empty: complete in-memory save cleanly.
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->pending_deletes.clear();
        for (auto* mo : ctx->objects) {
            if (mo && mo->object_id) mo->object_id->temporary = false;
        }
        ctx->has_changes = false;
        return true;
    }

    SqliteFns sq;
    if (!sq.resolve()) {
        err_msg = "sqlite3 symbols unavailable";
        return false;
    }

    ensure_dir_recursive(host_dir);

    void* db = nullptr;
    int rc = sq.open_fn(guest_file.c_str(), &db);
    if (rc != 0 || !db) {
        if (db) sq.close_fn(db);
        err_msg = "sqlite3_open failed";
        return false;
    }

    auto run_sql = [&](const std::string& sql) -> bool {
        char* errmsg = nullptr;
        int r = sq.exec_fn(db, sql.c_str(), nullptr, nullptr, &errmsg);
        if (errmsg) {
            if (r != 0) err_msg = errmsg;
            if (sq.free_fn) sq.free_fn(errmsg);
        }
        return r == 0;
    };

    bool ok = run_sql("BEGIN;");
    if (ok) ok = run_sql(kCreateSchemaSql);

    if (ok) {
        for (const std::string& oid : deleted_oids) {
            std::string qoid = sql_quote(oid);
            if (!run_sql("DELETE FROM bir_cd_attributes WHERE oid = " + qoid + ";") ||
                !run_sql("DELETE FROM bir_cd_objects WHERE oid = " + qoid + ";")) {
                ok = false;
                break;
            }
        }
    }

    if (ok) {
        for (const SnapshotObject& snap : active_snaps) {
            std::string qoid = sql_quote(snap.oid);
            std::string qent = sql_quote(snap.entity);
            if (!run_sql("INSERT OR REPLACE INTO bir_cd_objects (oid, entity) VALUES (" +
                         qoid + ", " + qent + ");") ||
                !run_sql("DELETE FROM bir_cd_attributes WHERE oid = " + qoid + ";")) {
                ok = false;
                break;
            }
            for (const SnapshotAttr& a : snap.attrs) {
                std::string sql =
                    "INSERT INTO bir_cd_attributes (oid, entity, attr_key, val_type, attr_val) VALUES (" +
                    qoid + ", " + qent + ", " + sql_quote(a.key) + ", " +
                    sql_quote(a.vtype) + ", " + sql_quote(a.vtext) + ");";
                if (!run_sql(sql)) {
                    ok = false;
                    break;
                }
            }
            if (!ok) break;
        }
    }

    if (ok) {
        ok = run_sql("COMMIT;");
    } else {
        (void)run_sql("ROLLBACK;");
    }

    sq.close_fn(db);

    if (ok) {
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->pending_deletes.clear();
        for (auto* mo : ctx->objects) {
            if (mo && mo->object_id) mo->object_id->temporary = false;
        }
        ctx->has_changes = false;
    }
    return ok;
}

// ============================================================================
// Objective-C Method Implementations
// ============================================================================

// ---- NSPredicate ----
void* imp_NSPredicate_alloc(void* cls, const char*) {
    auto* p = new BirPredicateObj();
    p->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_predicate_cls;
    p->hdr.refcount = 1;
    return p;
}

void* imp_NSPredicate_withFormat(void* cls, const char*, void* ns_fmt, ...) {
    const char* raw_fmt = ns_fmt ? nsstring_to_cstr(ns_fmt) : "";
    std::string fmt = raw_fmt ? raw_fmt : "";

    std::string expanded = fmt;
    if (format_has_specifiers(fmt)) {
        va_list ap;
        va_start(ap, ns_fmt);
        expanded = expand_predicate_format(fmt, ap);
        va_end(ap);
    }

    auto* p = new BirPredicateObj();
    p->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_predicate_cls;
    p->hdr.refcount = 1;
    p->format = expanded;
    std::vector<PToken> toks = lex_predicate(expanded);
    PredicateParser parser(toks);
    p->ast = parser.parse();
    return p;
}

void* imp_NSPredicate_withValue(void* cls, const char*, int bool_val) {
    auto* p = new BirPredicateObj();
    p->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_predicate_cls;
    p->hdr.refcount = 1;
    p->format = bool_val ? "TRUEPREDICATE" : "FALSEPREDICATE";
    auto node = std::make_unique<PredNode>();
    node->kind = PredNodeKind::BoolConst;
    node->const_val = (bool_val != 0);
    p->ast = std::move(node);
    return p;
}

int imp_NSPredicate_evaluate(void* self, const char*, void* obj) {
    if (!self) return 0;
    const auto* p = static_cast<const BirPredicateObj*>(self);
    return eval_pred_node(p->ast.get(), obj) ? 1 : 0;
}

void* imp_NSPredicate_format(void* self, const char*) {
    if (!self) return make_nsstring("");
    return make_nsstring(static_cast<const BirPredicateObj*>(self)->format);
}

// ---- NSFetchRequest ----
void* imp_NSFetchRequest_alloc(void* cls, const char*) {
    auto* r = new BirFetchRequestObj();
    r->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_fetch_req_cls;
    r->hdr.refcount = 1;
    return r;
}

void* imp_NSFetchRequest_withEntityName(void* cls, const char*, void* ns_entity) {
    auto* r = new BirFetchRequestObj();
    r->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_fetch_req_cls;
    r->hdr.refcount = 1;
    const char* cs = ns_entity ? nsstring_to_cstr(ns_entity) : "";
    r->entity_name = cs ? cs : "";
    return r;
}

void* imp_NSFetchRequest_initWithEntityName(void* self, const char*, void* ns_entity) {
    if (!self) return nullptr;
    auto* r = static_cast<BirFetchRequestObj*>(self);
    const char* cs = ns_entity ? nsstring_to_cstr(ns_entity) : "";
    r->entity_name = cs ? cs : "";
    return r;
}

void* imp_NSFetchRequest_entityName(void* self, const char*) {
    if (!self) return make_nsstring("");
    return make_nsstring(static_cast<const BirFetchRequestObj*>(self)->entity_name);
}

void imp_NSFetchRequest_setEntityName(void* self, const char*, void* ns_entity) {
    if (!self) return;
    const char* cs = ns_entity ? nsstring_to_cstr(ns_entity) : "";
    static_cast<BirFetchRequestObj*>(self)->entity_name = cs ? cs : "";
}

void imp_NSFetchRequest_setPredicate(void* self, const char*, void* pred) {
    if (!self) return;
    static_cast<BirFetchRequestObj*>(self)->predicate = pred;
}

void* imp_NSFetchRequest_predicate(void* self, const char*) {
    if (!self) return nullptr;
    return static_cast<const BirFetchRequestObj*>(self)->predicate;
}

void imp_NSFetchRequest_setFetchLimit(void* self, const char*, uint64_t limit) {
    if (!self) return;
    static_cast<BirFetchRequestObj*>(self)->fetch_limit = limit;
}

uint64_t imp_NSFetchRequest_fetchLimit(void* self, const char*) {
    if (!self) return 0;
    return static_cast<const BirFetchRequestObj*>(self)->fetch_limit;
}

void imp_NSFetchRequest_setFetchOffset(void* self, const char*, uint64_t offset) {
    if (!self) return;
    static_cast<BirFetchRequestObj*>(self)->fetch_offset = offset;
}

uint64_t imp_NSFetchRequest_fetchOffset(void* self, const char*) {
    if (!self) return 0;
    return static_cast<const BirFetchRequestObj*>(self)->fetch_offset;
}

void imp_NSFetchRequest_setSortDescriptors(void* self, const char*, void* sds) {
    if (!self) return;
    static_cast<BirFetchRequestObj*>(self)->sort_descriptors = sds;
}

void* imp_NSFetchRequest_sortDescriptors(void* self, const char*) {
    if (!self) return nullptr;
    return static_cast<const BirFetchRequestObj*>(self)->sort_descriptors;
}

void imp_NSFetchRequest_setReturnsFaults(void* self, const char*, int flag) {
    if (!self) return;
    static_cast<BirFetchRequestObj*>(self)->returns_objects_as_faults = flag ? 1 : 0;
}

int imp_NSFetchRequest_returnsFaults(void* self, const char*) {
    if (!self) return 0;
    return static_cast<const BirFetchRequestObj*>(self)->returns_objects_as_faults;
}

// ---- NSManagedObjectID ----
void* imp_NSManagedObjectID_alloc(void* cls, const char*) {
    auto* oid = new BirManagedObjectIDObj();
    oid->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_managed_id_cls;
    oid->hdr.refcount = 1;
    oid->seq = g_next_oid_seq.fetch_add(1, std::memory_order_relaxed);
    return oid;
}

void* imp_NSManagedObjectID_description(void* self, const char*) {
    if (!self) return make_nsstring("(null)");
    return make_nsstring(static_cast<const BirManagedObjectIDObj*>(self)->uri_str);
}

void* imp_NSManagedObjectID_URIRepresentation(void* self, const char*) {
    if (!self) return nullptr;
    const auto* oid = static_cast<const BirManagedObjectIDObj*>(self);
    ObjcClass* url_cls = get_objc_class("NSURL");
    if (url_cls) {
        if (void* imp = bir_objc_lookup_imp(url_cls, "URLWithString:")) {
            auto fn = voidp_to_fn<void* (*)(void*, const char*, void*)>(imp);
            return fn(url_cls, "URLWithString:", make_nsstring(oid->uri_str));
        }
    }
    return make_nsstring(oid->uri_str);
}

int imp_NSManagedObjectID_isTemporaryID(void* self, const char*) {
    if (!self) return 0;
    return static_cast<const BirManagedObjectIDObj*>(self)->temporary ? 1 : 0;
}

int imp_NSManagedObjectID_isEqual(void* self, const char*, void* other) {
    if (self == other) return 1;
    if (!self || !other) return 0;
    const auto* oh = static_cast<const ObjcObject*>(other);
    if (!oh->isa || oh->isa->name != "NSManagedObjectID") return 0;
    const auto* a = static_cast<const BirManagedObjectIDObj*>(self);
    const auto* b = static_cast<const BirManagedObjectIDObj*>(other);
    return (a->uri_str == b->uri_str) ? 1 : 0;
}

uint64_t imp_NSManagedObjectID_hash(void* self, const char*) {
    if (!self) return 0;
    return static_cast<uint64_t>(std::hash<std::string>{}(
        static_cast<const BirManagedObjectIDObj*>(self)->uri_str));
}

// ---- NSManagedObject ----
void* imp_NSManagedObject_alloc(void* cls, const char*) {
    auto* mo = new BirManagedObjectObj();
    mo->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_managed_obj_cls;
    mo->hdr.refcount = 1;
    mo->object_id = create_object_id("CoreData", "");
    return mo;
}

void* imp_NSManagedObject_initWithEntityContext(void* self, const char*, void* entity_desc, void* ctx_ptr) {
    if (!self) return nullptr;
    auto* mo = static_cast<BirManagedObjectObj*>(self);
    if (entity_desc) {
        if (void* imp = bir_objc_lookup_imp(entity_desc, "name")) {
            void* ns_name = voidp_to_fn<void* (*)(void*, const char*)>(imp)(entity_desc, "name");
            const char* cs = ns_name ? nsstring_to_cstr(ns_name) : "";
            mo->entity_name = cs ? cs : "";
        }
    }
    mo->context = ctx_ptr;
    auto* ctx = static_cast<BirManagedObjectContextObj*>(ctx_ptr);
    mo->object_id = create_object_id(ctx ? ctx->store_name : "CoreData", mo->entity_name);
    if (ctx) {
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->objects.push_back(mo);
        ctx->has_changes = true;
    }
    return mo;
}

void* imp_NSManagedObject_entityName(void* self, const char*) {
    if (!self) return make_nsstring("");
    return make_nsstring(static_cast<const BirManagedObjectObj*>(self)->entity_name);
}

void imp_NSManagedObject_setValueForKey(void* self, const char*, void* value, void* ns_key) {
    if (!self || !ns_key) return;
    auto* mo = static_cast<BirManagedObjectObj*>(self);
    const char* raw_key = nsstring_to_cstr(ns_key);
    if (!raw_key || !raw_key[0]) return;
    std::string key(raw_key);

    if (value) {
        mo->values[key] = value;
    } else {
        mo->values.erase(key);
    }
    if (mo->context) {
        auto* ctx = static_cast<BirManagedObjectContextObj*>(mo->context);
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->has_changes = true;
    }
}

void* imp_NSManagedObject_valueForKey(void* self, const char*, void* ns_key) {
    if (!self || !ns_key) return nullptr;
    auto* mo = static_cast<BirManagedObjectObj*>(self);
    const char* raw_key = nsstring_to_cstr(ns_key);
    if (!raw_key || !raw_key[0]) return nullptr;
    std::string key(raw_key);

    auto it = mo->values.find(key);
    if (it != mo->values.end()) return it->second;
    if (key == "entityName") return make_nsstring(mo->entity_name);
    if (key == "objectID") return mo->object_id;
    return nullptr;
}

void* imp_NSManagedObject_objectID(void* self, const char*) {
    if (!self) return nullptr;
    auto* mo = static_cast<BirManagedObjectObj*>(self);
    if (!mo->object_id) {
        auto* ctx = static_cast<BirManagedObjectContextObj*>(mo->context);
        mo->object_id = create_object_id(ctx ? ctx->store_name : "CoreData", mo->entity_name);
    }
    return mo->object_id;
}

void* imp_NSManagedObject_context(void* self, const char*) {
    if (!self) return nullptr;
    return static_cast<const BirManagedObjectObj*>(self)->context;
}

int imp_NSManagedObject_isDeleted(void* self, const char*) {
    if (!self) return 0;
    return static_cast<const BirManagedObjectObj*>(self)->deleted ? 1 : 0;
}

void* imp_NSManagedObject_description(void* self, const char*) {
    if (!self) return make_nsstring("(null)");
    const auto* mo = static_cast<const BirManagedObjectObj*>(self);
    std::string oid = mo->object_id ? mo->object_id->uri_str : "(none)";
    return make_nsstring("<NSManagedObject: entity=" + mo->entity_name + " oid=" + oid + ">");
}

// ---- NSEntityDescription ----
void* imp_NSEntityDescription_alloc(void* cls, const char*) {
    auto* ed = new BirEntityDescriptionObj();
    ed->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_entity_desc_cls;
    ed->hdr.refcount = 1;
    return ed;
}

void* imp_NSEntityDescription_entityForName(void* cls, const char*, void* ns_name, void*) {
    auto* ed = new BirEntityDescriptionObj();
    ed->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_entity_desc_cls;
    ed->hdr.refcount = 1;
    const char* cs = ns_name ? nsstring_to_cstr(ns_name) : "";
    ed->name = cs ? cs : "";
    return ed;
}

void* imp_NSEntityDescription_name(void* self, const char*) {
    if (!self) return make_nsstring("");
    return make_nsstring(static_cast<const BirEntityDescriptionObj*>(self)->name);
}

void* imp_NSEntityDescription_insertNewObject(void*, const char*, void* ns_entity_name, void* ctx_ptr) {
    if (ctx_ptr) {
        if (void* imp = bir_objc_lookup_imp(ctx_ptr, "insertNewObjectForEntityForName:")) {
            auto fn = voidp_to_fn<void* (*)(void*, const char*, void*)>(imp);
            return fn(ctx_ptr, "insertNewObjectForEntityForName:", ns_entity_name);
        }
    }
    const char* cs = ns_entity_name ? nsstring_to_cstr(ns_entity_name) : "";
    return create_managed_object(cs ? cs : "", nullptr);
}

// ---- NSManagedObjectContext ----
void* imp_NSManagedObjectContext_alloc(void* cls, const char*) {
    auto* ctx = new BirManagedObjectContextObj();
    ctx->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_context_cls;
    ctx->hdr.refcount = 1;
    return ctx;
}

void* imp_NSManagedObjectContext_initWithConcurrencyType(void* self, const char*, uint64_t) {
    return self;
}

void* imp_NSManagedObjectContext_insertNewObject(void* self, const char*, void* ns_entity_name) {
    if (!self) return nullptr;
    auto* ctx = static_cast<BirManagedObjectContextObj*>(self);
    const char* cs = ns_entity_name ? nsstring_to_cstr(ns_entity_name) : "";
    std::string ename = cs ? cs : "";

    auto* mo = create_managed_object(ename, ctx);
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        ctx->objects.push_back(mo);
        ctx->has_changes = true;
    }
    return mo;
}

void imp_NSManagedObjectContext_insertObject(void* self, const char*, void* obj_ptr) {
    if (!self || !obj_ptr) return;
    auto* ctx = static_cast<BirManagedObjectContextObj*>(self);
    auto* mo = static_cast<BirManagedObjectObj*>(obj_ptr);
    std::lock_guard<std::mutex> lk(ctx->mu);
    mo->context = ctx;
    mo->deleted = false;
    if (std::find(ctx->objects.begin(), ctx->objects.end(), mo) == ctx->objects.end()) {
        ctx->objects.push_back(mo);
    }
    ctx->has_changes = true;
}

void imp_NSManagedObjectContext_deleteObject(void* self, const char*, void* obj_ptr) {
    if (!self || !obj_ptr) return;
    auto* ctx = static_cast<BirManagedObjectContextObj*>(self);
    auto* mo = static_cast<BirManagedObjectObj*>(obj_ptr);
    std::lock_guard<std::mutex> lk(ctx->mu);
    mo->deleted = true;
    ctx->objects.erase(std::remove(ctx->objects.begin(), ctx->objects.end(), mo), ctx->objects.end());
    if (std::find(ctx->pending_deletes.begin(), ctx->pending_deletes.end(), mo) ==
        ctx->pending_deletes.end()) {
        ctx->pending_deletes.push_back(mo);
    }
    ctx->has_changes = true;
}

void* imp_NSManagedObjectContext_executeFetchRequest(void* self, const char*,
                                                     void* req_ptr, void** out_error) {
    if (out_error) *out_error = nullptr;
    if (!self) return make_nsarray({});

    std::string target_entity;
    void* predicate = nullptr;
    uint64_t fetch_limit = 0;
    uint64_t fetch_offset = 0;

    if (req_ptr) {
        const auto* hdr = static_cast<const ObjcObject*>(req_ptr);
        if (hdr->isa && hdr->isa->name == "NSFetchRequest") {
            const auto* r = static_cast<const BirFetchRequestObj*>(req_ptr);
            target_entity = r->entity_name;
            predicate = r->predicate;
            fetch_limit = r->fetch_limit;
            fetch_offset = r->fetch_offset;
        } else {
            if (void* imp = bir_objc_lookup_imp(req_ptr, "entityName")) {
                void* ns = voidp_to_fn<void* (*)(void*, const char*)>(imp)(req_ptr, "entityName");
                const char* cs = ns ? nsstring_to_cstr(ns) : "";
                target_entity = cs ? cs : "";
            }
            if (void* imp = bir_objc_lookup_imp(req_ptr, "predicate")) {
                predicate = voidp_to_fn<void* (*)(void*, const char*)>(imp)(req_ptr, "predicate");
            }
            if (void* imp = bir_objc_lookup_imp(req_ptr, "fetchLimit")) {
                fetch_limit = voidp_to_fn<uint64_t (*)(void*, const char*)>(imp)(req_ptr, "fetchLimit");
            }
            if (void* imp = bir_objc_lookup_imp(req_ptr, "fetchOffset")) {
                fetch_offset = voidp_to_fn<uint64_t (*)(void*, const char*)>(imp)(req_ptr, "fetchOffset");
            }
        }
    }

    auto* ctx = static_cast<BirManagedObjectContextObj*>(self);
    std::vector<BirManagedObjectObj*> candidates;
    {
        std::lock_guard<std::mutex> lk(ctx->mu);
        candidates = ctx->objects;
    }

    void* eval_imp = predicate ? bir_objc_lookup_imp(predicate, "evaluateWithObject:") : nullptr;
    auto eval_fn = voidp_to_fn<int (*)(void*, const char*, void*)>(eval_imp);

    std::vector<void*> results;
    uint64_t skipped = 0;
    for (BirManagedObjectObj* mo : candidates) {
        if (!mo || mo->deleted) continue;
        if (!target_entity.empty() && mo->entity_name != target_entity) continue;
        if (predicate && eval_fn) {
            if (eval_fn(predicate, "evaluateWithObject:", mo) == 0) continue;
        }
        if (skipped < fetch_offset) {
            ++skipped;
            continue;
        }
        results.push_back(mo);
        if (fetch_limit > 0 && results.size() >= static_cast<size_t>(fetch_limit)) {
            break;
        }
    }

    return make_nsarray(results);
}

uint64_t imp_NSManagedObjectContext_countForFetchRequest(void* self, const char*,
                                                         void* req_ptr, void** out_error) {
    void* arr = imp_NSManagedObjectContext_executeFetchRequest(
        self, "executeFetchRequest:error:", req_ptr, out_error);
    if (!arr) return 0;
    if (void* imp = bir_objc_lookup_imp(arr, "count")) {
        return voidp_to_fn<uint64_t (*)(void*, const char*)>(imp)(arr, "count");
    }
    return 0;
}

int imp_NSManagedObjectContext_save(void* self, const char*, void** out_error) {
    if (out_error) *out_error = nullptr;
    if (!self) return 0;
    auto* ctx = static_cast<BirManagedObjectContextObj*>(self);
    std::string err_msg;
    if (!save_context_to_sqlite(ctx, err_msg)) {
        if (out_error) {
            *out_error = make_nserror("NSCocoaErrorDomain", 134030);
        }
        return 0;
    }
    return 1;
}

int imp_NSManagedObjectContext_hasChanges(void* self, const char*) {
    if (!self) return 0;
    auto* ctx = static_cast<BirManagedObjectContextObj*>(self);
    std::lock_guard<std::mutex> lk(ctx->mu);
    return ctx->has_changes ? 1 : 0;
}

void imp_NSManagedObjectContext_reset(void* self, const char*) {
    if (!self) return;
    auto* ctx = static_cast<BirManagedObjectContextObj*>(self);
    std::lock_guard<std::mutex> lk(ctx->mu);
    ctx->objects.clear();
    ctx->pending_deletes.clear();
    ctx->has_changes = false;
}

// ---- NSPersistentStoreDescription ----
void* imp_NSPersistentStoreDesc_alloc(void* cls, const char*) {
    auto* d = new BirPersistentStoreDescObj();
    d->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_store_desc_cls;
    d->hdr.refcount = 1;
    return d;
}

void* imp_NSPersistentStoreDesc_type(void* self, const char*) {
    if (!self) return make_nsstring("SQLite");
    return make_nsstring(static_cast<const BirPersistentStoreDescObj*>(self)->store_type);
}

void* imp_NSPersistentStoreDesc_URL(void* self, const char*) {
    if (!self) return nullptr;
    return make_file_url(static_cast<const BirPersistentStoreDescObj*>(self)->store_path);
}

// ---- NSPersistentContainer ----
void* imp_NSPersistentContainer_alloc(void* cls, const char*) {
    auto* c = new BirPersistentContainerObj();
    c->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_container_cls;
    c->hdr.refcount = 1;
    return c;
}

void init_container_fields(BirPersistentContainerObj* c, void* ns_name) {
    const char* cs = ns_name ? nsstring_to_cstr(ns_name) : "";
    c->name = (cs && cs[0]) ? std::string(cs) : std::string("CoreData");
    c->view_context = create_context(c->name);
    c->store_desc = create_store_desc(c->name);
}

void* imp_NSPersistentContainer_withName(void* cls, const char*, void* ns_name) {
    auto* c = new BirPersistentContainerObj();
    c->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_container_cls;
    c->hdr.refcount = 1;
    init_container_fields(c, ns_name);
    return c;
}

void* imp_NSPersistentContainer_withNameModel(void* cls, const char*, void* ns_name, void*) {
    return imp_NSPersistentContainer_withName(cls, "persistentContainerWithName:", ns_name);
}

void* imp_NSPersistentContainer_initWithName(void* self, const char*, void* ns_name) {
    if (!self) return nullptr;
    init_container_fields(static_cast<BirPersistentContainerObj*>(self), ns_name);
    return self;
}

void* imp_NSPersistentContainer_initWithNameModel(void* self, const char*, void* ns_name, void*) {
    return imp_NSPersistentContainer_initWithName(self, "initWithName:", ns_name);
}

void* imp_NSPersistentContainer_name(void* self, const char*) {
    if (!self) return make_nsstring("");
    return make_nsstring(static_cast<const BirPersistentContainerObj*>(self)->name);
}

void* imp_NSPersistentContainer_viewContext(void* self, const char*) {
    if (!self) return nullptr;
    auto* c = static_cast<BirPersistentContainerObj*>(self);
    if (!c->view_context) {
        c->view_context = create_context(c->name);
    }
    return c->view_context;
}

void* imp_NSPersistentContainer_newBackgroundContext(void* self, const char*) {
    if (!self) return create_context("CoreData");
    const auto* c = static_cast<const BirPersistentContainerObj*>(self);
    return create_context(c->name);
}

void* imp_NSPersistentContainer_storeDescriptions(void* self, const char*) {
    if (!self) return make_nsarray({});
    auto* c = static_cast<BirPersistentContainerObj*>(self);
    if (!c->store_desc) c->store_desc = create_store_desc(c->name);
    return make_nsarray({c->store_desc});
}

void imp_NSPersistentContainer_loadPersistentStores(void* self, const char*, void* completion_blk) {
    if (!self) {
        invoke_store_completion_block(completion_blk, nullptr, make_nserror("NSCocoaErrorDomain", 134080));
        return;
    }
    auto* c = static_cast<BirPersistentContainerObj*>(self);
    if (!c->view_context) c->view_context = create_context(c->name);
    if (!c->store_desc) {
        c->store_desc = create_store_desc(c->name);
    } else {
        std::string host_dir, host_file, guest_file;
        if (compute_store_paths(c->name, host_dir, host_file, guest_file)) {
            c->store_desc->store_path = host_file;
        }
    }

    std::string err_msg;
    bool ok = open_and_load_store_into_context(c->view_context, err_msg);
    void* err_obj = ok ? nullptr : make_nserror("NSCocoaErrorDomain", 134080);
    invoke_store_completion_block(completion_blk, c->store_desc, err_obj);
}

} // namespace

void register_coredata_classes() {
    ObjcClass* nsObj = objc_register_builtin_class("NSObject", nullptr);

    // NSPredicate
    g_predicate_cls = objc_register_builtin_class("NSPredicate", nsObj);
    objc_add_class_method(g_predicate_cls, "alloc", fn_to_voidp(&imp_NSPredicate_alloc));
    objc_add_class_method(g_predicate_cls, "new", fn_to_voidp(&imp_NSPredicate_alloc));
    objc_add_class_method(g_predicate_cls, "predicateWithFormat:", fn_to_voidp(&imp_NSPredicate_withFormat));
    objc_add_class_method(g_predicate_cls, "predicateWithValue:", fn_to_voidp(&imp_NSPredicate_withValue));
    objc_add_instance_method(g_predicate_cls, "evaluateWithObject:", fn_to_voidp(&imp_NSPredicate_evaluate));
    objc_add_instance_method(g_predicate_cls, "predicateFormat", fn_to_voidp(&imp_NSPredicate_format));

    // NSFetchRequest
    g_fetch_req_cls = objc_register_builtin_class("NSFetchRequest", nsObj);
    objc_add_class_method(g_fetch_req_cls, "alloc", fn_to_voidp(&imp_NSFetchRequest_alloc));
    objc_add_class_method(g_fetch_req_cls, "new", fn_to_voidp(&imp_NSFetchRequest_alloc));
    objc_add_class_method(g_fetch_req_cls, "fetchRequestWithEntityName:",
                          fn_to_voidp(&imp_NSFetchRequest_withEntityName));
    objc_add_instance_method(g_fetch_req_cls, "initWithEntityName:",
                             fn_to_voidp(&imp_NSFetchRequest_initWithEntityName));
    objc_add_instance_method(g_fetch_req_cls, "entityName", fn_to_voidp(&imp_NSFetchRequest_entityName));
    objc_add_instance_method(g_fetch_req_cls, "setEntityName:", fn_to_voidp(&imp_NSFetchRequest_setEntityName));
    objc_add_instance_method(g_fetch_req_cls, "setPredicate:", fn_to_voidp(&imp_NSFetchRequest_setPredicate));
    objc_add_instance_method(g_fetch_req_cls, "predicate", fn_to_voidp(&imp_NSFetchRequest_predicate));
    objc_add_instance_method(g_fetch_req_cls, "setFetchLimit:", fn_to_voidp(&imp_NSFetchRequest_setFetchLimit));
    objc_add_instance_method(g_fetch_req_cls, "fetchLimit", fn_to_voidp(&imp_NSFetchRequest_fetchLimit));
    objc_add_instance_method(g_fetch_req_cls, "setFetchOffset:", fn_to_voidp(&imp_NSFetchRequest_setFetchOffset));
    objc_add_instance_method(g_fetch_req_cls, "fetchOffset", fn_to_voidp(&imp_NSFetchRequest_fetchOffset));
    objc_add_instance_method(g_fetch_req_cls, "setSortDescriptors:",
                             fn_to_voidp(&imp_NSFetchRequest_setSortDescriptors));
    objc_add_instance_method(g_fetch_req_cls, "sortDescriptors",
                             fn_to_voidp(&imp_NSFetchRequest_sortDescriptors));
    objc_add_instance_method(g_fetch_req_cls, "setReturnsObjectsAsFaults:",
                             fn_to_voidp(&imp_NSFetchRequest_setReturnsFaults));
    objc_add_instance_method(g_fetch_req_cls, "returnsObjectsAsFaults",
                             fn_to_voidp(&imp_NSFetchRequest_returnsFaults));

    // NSManagedObjectID
    g_managed_id_cls = objc_register_builtin_class("NSManagedObjectID", nsObj);
    objc_add_class_method(g_managed_id_cls, "alloc", fn_to_voidp(&imp_NSManagedObjectID_alloc));
    objc_add_class_method(g_managed_id_cls, "new", fn_to_voidp(&imp_NSManagedObjectID_alloc));
    objc_add_instance_method(g_managed_id_cls, "description", fn_to_voidp(&imp_NSManagedObjectID_description));
    objc_add_instance_method(g_managed_id_cls, "URIRepresentation",
                             fn_to_voidp(&imp_NSManagedObjectID_URIRepresentation));
    objc_add_instance_method(g_managed_id_cls, "isTemporaryID",
                             fn_to_voidp(&imp_NSManagedObjectID_isTemporaryID));
    objc_add_instance_method(g_managed_id_cls, "isEqual:", fn_to_voidp(&imp_NSManagedObjectID_isEqual));
    objc_add_instance_method(g_managed_id_cls, "hash", fn_to_voidp(&imp_NSManagedObjectID_hash));

    // NSManagedObject
    g_managed_obj_cls = objc_register_builtin_class("NSManagedObject", nsObj);
    objc_add_class_method(g_managed_obj_cls, "alloc", fn_to_voidp(&imp_NSManagedObject_alloc));
    objc_add_class_method(g_managed_obj_cls, "new", fn_to_voidp(&imp_NSManagedObject_alloc));
    objc_add_instance_method(g_managed_obj_cls, "initWithEntity:insertIntoManagedObjectContext:",
                             fn_to_voidp(&imp_NSManagedObject_initWithEntityContext));
    objc_add_instance_method(g_managed_obj_cls, "entityName", fn_to_voidp(&imp_NSManagedObject_entityName));
    objc_add_instance_method(g_managed_obj_cls, "setValue:forKey:",
                             fn_to_voidp(&imp_NSManagedObject_setValueForKey));
    objc_add_instance_method(g_managed_obj_cls, "valueForKey:",
                             fn_to_voidp(&imp_NSManagedObject_valueForKey));
    objc_add_instance_method(g_managed_obj_cls, "setPrimitiveValue:forKey:",
                             fn_to_voidp(&imp_NSManagedObject_setValueForKey));
    objc_add_instance_method(g_managed_obj_cls, "primitiveValueForKey:",
                             fn_to_voidp(&imp_NSManagedObject_valueForKey));
    objc_add_instance_method(g_managed_obj_cls, "objectID", fn_to_voidp(&imp_NSManagedObject_objectID));
    objc_add_instance_method(g_managed_obj_cls, "managedObjectContext",
                             fn_to_voidp(&imp_NSManagedObject_context));
    objc_add_instance_method(g_managed_obj_cls, "isDeleted", fn_to_voidp(&imp_NSManagedObject_isDeleted));
    objc_add_instance_method(g_managed_obj_cls, "description", fn_to_voidp(&imp_NSManagedObject_description));

    // NSEntityDescription
    g_entity_desc_cls = objc_register_builtin_class("NSEntityDescription", nsObj);
    objc_add_class_method(g_entity_desc_cls, "alloc", fn_to_voidp(&imp_NSEntityDescription_alloc));
    objc_add_class_method(g_entity_desc_cls, "new", fn_to_voidp(&imp_NSEntityDescription_alloc));
    objc_add_class_method(g_entity_desc_cls, "entityForName:inManagedObjectContext:",
                          fn_to_voidp(&imp_NSEntityDescription_entityForName));
    objc_add_class_method(g_entity_desc_cls, "insertNewObjectForEntityForName:inManagedObjectContext:",
                          fn_to_voidp(&imp_NSEntityDescription_insertNewObject));
    objc_add_instance_method(g_entity_desc_cls, "name", fn_to_voidp(&imp_NSEntityDescription_name));

    // NSManagedObjectContext
    g_context_cls = objc_register_builtin_class("NSManagedObjectContext", nsObj);
    objc_add_class_method(g_context_cls, "alloc", fn_to_voidp(&imp_NSManagedObjectContext_alloc));
    objc_add_class_method(g_context_cls, "new", fn_to_voidp(&imp_NSManagedObjectContext_alloc));
    objc_add_instance_method(g_context_cls, "initWithConcurrencyType:",
                             fn_to_voidp(&imp_NSManagedObjectContext_initWithConcurrencyType));
    objc_add_instance_method(g_context_cls, "insertNewObjectForEntityForName:",
                             fn_to_voidp(&imp_NSManagedObjectContext_insertNewObject));
    objc_add_instance_method(g_context_cls, "insertObject:",
                             fn_to_voidp(&imp_NSManagedObjectContext_insertObject));
    objc_add_instance_method(g_context_cls, "deleteObject:",
                             fn_to_voidp(&imp_NSManagedObjectContext_deleteObject));
    objc_add_instance_method(g_context_cls, "executeFetchRequest:error:",
                             fn_to_voidp(&imp_NSManagedObjectContext_executeFetchRequest));
    objc_add_instance_method(g_context_cls, "countForFetchRequest:error:",
                             fn_to_voidp(&imp_NSManagedObjectContext_countForFetchRequest));
    objc_add_instance_method(g_context_cls, "save:", fn_to_voidp(&imp_NSManagedObjectContext_save));
    objc_add_instance_method(g_context_cls, "hasChanges", fn_to_voidp(&imp_NSManagedObjectContext_hasChanges));
    objc_add_instance_method(g_context_cls, "reset", fn_to_voidp(&imp_NSManagedObjectContext_reset));

    // NSPersistentStoreDescription
    g_store_desc_cls = objc_register_builtin_class("NSPersistentStoreDescription", nsObj);
    objc_add_class_method(g_store_desc_cls, "alloc", fn_to_voidp(&imp_NSPersistentStoreDesc_alloc));
    objc_add_class_method(g_store_desc_cls, "new", fn_to_voidp(&imp_NSPersistentStoreDesc_alloc));
    objc_add_instance_method(g_store_desc_cls, "type", fn_to_voidp(&imp_NSPersistentStoreDesc_type));
    objc_add_instance_method(g_store_desc_cls, "URL", fn_to_voidp(&imp_NSPersistentStoreDesc_URL));

    // NSPersistentContainer
    g_container_cls = objc_register_builtin_class("NSPersistentContainer", nsObj);
    objc_add_class_method(g_container_cls, "alloc", fn_to_voidp(&imp_NSPersistentContainer_alloc));
    objc_add_class_method(g_container_cls, "new", fn_to_voidp(&imp_NSPersistentContainer_alloc));
    objc_add_class_method(g_container_cls, "persistentContainerWithName:",
                          fn_to_voidp(&imp_NSPersistentContainer_withName));
    objc_add_class_method(g_container_cls, "persistentContainerWithName:managedObjectModel:",
                          fn_to_voidp(&imp_NSPersistentContainer_withNameModel));
    objc_add_instance_method(g_container_cls, "initWithName:",
                             fn_to_voidp(&imp_NSPersistentContainer_initWithName));
    objc_add_instance_method(g_container_cls, "initWithName:managedObjectModel:",
                             fn_to_voidp(&imp_NSPersistentContainer_initWithNameModel));
    objc_add_instance_method(g_container_cls, "name", fn_to_voidp(&imp_NSPersistentContainer_name));
    objc_add_instance_method(g_container_cls, "viewContext",
                             fn_to_voidp(&imp_NSPersistentContainer_viewContext));
    objc_add_instance_method(g_container_cls, "newBackgroundContext",
                             fn_to_voidp(&imp_NSPersistentContainer_newBackgroundContext));
    objc_add_instance_method(g_container_cls, "persistentStoreDescriptions",
                             fn_to_voidp(&imp_NSPersistentContainer_storeDescriptions));
    objc_add_instance_method(g_container_cls, "loadPersistentStoresWithCompletionHandler:",
                             fn_to_voidp(&imp_NSPersistentContainer_loadPersistentStores));
}

} // namespace bir
