// 结构化 UI 树导出：把当前 key window 的 UIKit/SwiftUI 视图树序列化为 JSON，
// 供自动化测试通过本地控制通道直接定位节点并按 bounds 注入触摸。
#include "bir/automation.h"
#include "bir/objc.h"

#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace bir {

namespace {

std::mutex g_tree_snapshot_mu;
std::string g_tree_snapshot = "{\"ok\":true,\"guest_ui\":true,\"node_count\":0,\"nodes\":[]}";

void append_json_escaped(std::string& out, const std::string& in) {
    out.push_back('"');
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned)c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void append_json_number(std::string& out, double v) {
    if (!std::isfinite(v)) { out += "0"; return; }
    const double rounded = std::round(v);
    if (std::fabs(v - rounded) < 1e-6 && std::fabs(rounded) < 1e12) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.0f", rounded);
        out += buf;
    } else {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%.2f", v);
        out += buf;
    }
}

bool view_hidden(const BirViewObj* v) {
    if (!v) return true;
    if (void* imp = bir_objc_lookup_imp(const_cast<BirViewObj*>(v), "isHidden")) {
        return reinterpret_cast<int (*)(void*, const char*)>(imp)(
                   const_cast<BirViewObj*>(v), "isHidden") != 0;
    }
    return false;
}

std::string view_class_name(const BirViewObj* v) {
    if (!v || !v->hdr.isa) return "";
    ObjcClass* c = objc_class_from_pointer(const_cast<ObjcClass*>(v->hdr.isa));
    if (!c) c = objc_class_from_isa(v->hdr.isa);
    return c ? c->name : "";
}

bool class_clickable_name(const std::string& cls) {
    return cls.find("Button") != std::string::npos ||
           cls.find("Control") != std::string::npos ||
           cls.find("Switch") != std::string::npos ||
           cls.find("Slider") != std::string::npos ||
           cls.find("Segmented") != std::string::npos ||
           cls.find("TextField") != std::string::npos ||
           cls.find("TableViewCell") != std::string::npos ||
           cls.find("CollectionViewCell") != std::string::npos ||
           cls.find("NavigationBarButton") != std::string::npos;
}

struct TreeDumpCtx {
    std::string nodes;
    int next_id = 1;
    int count = 0;
};

void dump_node(TreeDumpCtx& ctx, const BirViewObj* v, int parent_id, int depth,
               double ox, double oy, bool ancestor_hidden) {
    if (!v) return;
    const int id = ctx.next_id++;
    const double ax = ox + v->frame.x;
    const double ay = oy + v->frame.y;
    const bool hidden = ancestor_hidden || view_hidden(v);
    const std::string cls = view_class_name(v);
    const bool has_actions = uikit_view_has_actions(v);
    const bool clickable = has_actions || class_clickable_name(cls);
    const bool visible = !hidden && v->frame.w > 0.0 && v->frame.h > 0.0;

    if (ctx.count > 0) ctx.nodes.push_back(',');
    ctx.count++;
    ctx.nodes += "{\"id\":";
    ctx.nodes += std::to_string(id);
    ctx.nodes += ",\"parent\":";
    ctx.nodes += std::to_string(parent_id);
    ctx.nodes += ",\"depth\":";
    ctx.nodes += std::to_string(depth);
    ctx.nodes += ",\"class\":";
    append_json_escaped(ctx.nodes, cls);
    ctx.nodes += ",\"text\":";
    append_json_escaped(ctx.nodes, v->text);
    ctx.nodes += ",\"x\":"; append_json_number(ctx.nodes, ax);
    ctx.nodes += ",\"y\":"; append_json_number(ctx.nodes, ay);
    ctx.nodes += ",\"w\":"; append_json_number(ctx.nodes, v->frame.w);
    ctx.nodes += ",\"h\":"; append_json_number(ctx.nodes, v->frame.h);
    ctx.nodes += ",\"local_x\":"; append_json_number(ctx.nodes, v->frame.x);
    ctx.nodes += ",\"local_y\":"; append_json_number(ctx.nodes, v->frame.y);
    ctx.nodes += ",\"cx\":"; append_json_number(ctx.nodes, ax + v->frame.w * 0.5);
    ctx.nodes += ",\"cy\":"; append_json_number(ctx.nodes, ay + v->frame.h * 0.5);
    ctx.nodes += ",\"clickable\":";
    ctx.nodes += clickable ? "true" : "false";
    ctx.nodes += ",\"has_actions\":";
    ctx.nodes += has_actions ? "true" : "false";
    ctx.nodes += ",\"hidden\":";
    ctx.nodes += hidden ? "true" : "false";
    ctx.nodes += ",\"visible\":";
    ctx.nodes += visible ? "true" : "false";
    ctx.nodes += ",\"corner_radius\":"; append_json_number(ctx.nodes, v->corner_radius);
    ctx.nodes += ",\"bg_rgba\":"; ctx.nodes += std::to_string((unsigned long long)v->bg_rgba);
    ctx.nodes += ",\"text_rgba\":"; ctx.nodes += std::to_string((unsigned long long)v->text_rgba);
    if (v->image) {
        ctx.nodes += ",\"image\":{\"w\":";
        ctx.nodes += std::to_string(v->image->width);
        ctx.nodes += ",\"h\":";
        ctx.nodes += std::to_string(v->image->height);
        ctx.nodes += "}";
    }
    ctx.nodes += ",\"child_count\":";
    ctx.nodes += std::to_string(v->subviews.size());
    ctx.nodes += "}";

    for (const BirViewObj* sub : v->subviews) {
        dump_node(ctx, sub, id, depth + 1, ax, ay, hidden);
    }
}

std::string build_tree_json() {
    TreeDumpCtx ctx;
    BirViewObj* root = uikit_get_key_window();
    if (root) dump_node(ctx, root, 0, 0, 0.0, 0.0, false);
    std::string out;
    out.reserve(ctx.nodes.size() + 160);
    out += "{\"ok\":true,\"guest_ui\":true,\"key_window\":";
    out += root ? "true" : "false";
    out += ",\"node_count\":";
    out += std::to_string(ctx.count);
    out += ",\"nodes\":[";
    out += ctx.nodes;
    out += "]}";
    return out;
}

} // namespace

std::string uikit_dump_tree_json() { return build_tree_json(); }

void uikit_cache_tree_snapshot() {
    std::string snapshot = build_tree_json();
    std::lock_guard<std::mutex> lk(g_tree_snapshot_mu);
    g_tree_snapshot = std::move(snapshot);
}

std::string uikit_cached_tree_json() {
    std::lock_guard<std::mutex> lk(g_tree_snapshot_mu);
    return g_tree_snapshot;
}

} // namespace bir

extern "C" const char* bir_uikit_tree_snapshot_cstr() {
    // 仅用于测试/调试：返回线程本地副本，避免跨线程持有锁
    static thread_local std::string tls_snapshot;
    tls_snapshot = bir::uikit_cached_tree_json();
    return tls_snapshot.c_str();
}
