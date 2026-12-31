// UIKit 列表引擎洁净室实现：
// UITableViewCell（内嵌 textLabel / detailTextLabel 双 UILabel 子视图，直接接入 CoreGraphics 光栅化）
// 与 UITableView（真实 DataSource / Delegate 驱动布局、Cell 复用池、reloadData 逐行排版与行点击选中路由）。
#include "bir/objc.h"

#include <stdint.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bir {

namespace {

constexpr uint32_t make_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 0xFFu) {
    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

constexpr double   kDefaultRowHeight = 56.0;
constexpr uint32_t kTableBgRgba      = make_rgba(0x0F, 0x17, 0x2A, 0xFF); // Slate-900
constexpr uint32_t kCellBgRgba       = make_rgba(0x1E, 0x29, 0x3B, 0xFF); // Slate-800
constexpr uint32_t kTitleTextRgba    = make_rgba(0xFF, 0xFF, 0xFF, 0xFF);
constexpr uint32_t kDetailTextRgba   = make_rgba(0x94, 0xA3, 0xB8, 0xFF); // Slate-400
constexpr uint32_t kTransparentRgba  = 0x00000000u;

struct CellState {
    int64_t style = 0;
    std::string reuse_identifier;
    BirViewObj* text_label = nullptr;
    BirViewObj* detail_text_label = nullptr;
    bool labels_initialized = false;
    bool selected = false;
};

struct RowEntry {
    int64_t section = 0;
    int64_t row = 0;
    double y = 0.0;
    double height = kDefaultRowHeight;
    BirViewObj* cell = nullptr;
};

struct CellRowBinding {
    BirViewObj* table = nullptr;
    int64_t section = 0;
    int64_t row = 0;
};

struct TableState {
    void* data_source = nullptr;
    void* delegate = nullptr;
    double row_height = kDefaultRowHeight;
    int64_t style = 0;
    std::unordered_map<std::string, ObjcClass*> registered_classes;
    std::unordered_map<std::string, std::vector<BirViewObj*>> reuse_pool;
    std::vector<int64_t> section_row_counts;
    std::vector<RowEntry> rows;
    int64_t selected_section = -1;
    int64_t selected_row = -1;
};

std::mutex g_table_mu;
std::unordered_map<const BirViewObj*, CellState> g_cell_states;
std::unordered_map<const BirViewObj*, TableState> g_table_states;
std::unordered_map<const BirViewObj*, CellRowBinding> g_cell_bindings;
std::unordered_set<const BirViewObj*> g_wired_cells;

ObjcClass* g_cell_cls = nullptr;
ObjcClass* g_table_cls = nullptr;
ObjcObject* g_tap_router = nullptr;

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

void* make_index_path(int64_t row, int64_t section) {
    ObjcClass* ip_cls = get_cls("NSIndexPath");
    if (!ip_cls) return nullptr;
    void* imp = bir_objc_lookup_imp(ip_cls, "indexPathForRow:inSection:");
    if (!imp) return nullptr;
    return reinterpret_cast<void* (*)(void*, const char*, int64_t, int64_t)>(imp)(
        ip_cls, "indexPathForRow:inSection:", row, section);
}

bool read_index_path(void* ip, int64_t& out_row, int64_t& out_section) {
    if (!ip) return false;
    void* row_imp = bir_objc_lookup_imp(ip, "row");
    void* sec_imp = bir_objc_lookup_imp(ip, "section");
    if (!row_imp || !sec_imp) return false;
    out_row = reinterpret_cast<int64_t (*)(void*, const char*)>(row_imp)(ip, "row");
    out_section = reinterpret_cast<int64_t (*)(void*, const char*)>(sec_imp)(ip, "section");
    return true;
}

void mark_uikit_dirty() {
    uikit_set_key_window(uikit_get_key_window());
}

void layout_cell_labels_locked(BirViewObj* cell, const CellState& st) {
    if (!cell) return;
    double cw = (cell->frame.w > 0.0) ? cell->frame.w : 320.0;
    double ch = (cell->frame.h > 0.0) ? cell->frame.h : kDefaultRowHeight;
    double inner_w = (cw > 16.0) ? (cw - 16.0) : cw;
    double usable_h = (ch > 8.0) ? (ch - 8.0) : ch;
    bool has_detail = (st.detail_text_label && !st.detail_text_label->text.empty());

    if (st.text_label && st.detail_text_label) {
        if (!has_detail) {
            st.text_label->frame = {8.0, 4.0, inner_w, usable_h};
            double det_h = (usable_h > 18.0) ? 16.0 : (usable_h * 0.4);
            st.detail_text_label->frame = {8.0, ch - det_h - 2.0, inner_w, det_h};
        } else if (st.style == 1) {
            // UITableViewCellStyleValue1: 左右并排
            double left_w = inner_w * 0.55;
            double right_w = inner_w - left_w;
            st.text_label->frame = {8.0, 4.0, left_w, usable_h};
            st.detail_text_label->frame = {8.0 + left_w, 4.0, right_w, usable_h};
        } else {
            // Default / Subtitle / Value2: 上下双行排布
            double top_h = usable_h * 0.55;
            double bot_h = usable_h - top_h;
            st.text_label->frame = {8.0, 4.0, inner_w, top_h};
            st.detail_text_label->frame = {8.0, 4.0 + top_h, inner_w, bot_h};
        }
    } else if (st.text_label) {
        st.text_label->frame = {8.0, 4.0, inner_w, usable_h};
    }
}

void ensure_cell_labels_locked(BirViewObj* cell, CellState& st) {
    if (!cell || st.labels_initialized) return;
    ObjcClass* lbl_cls = get_cls("UILabel");
    if (!lbl_cls) {
        auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
        auto* resp  = objc_register_builtin_class("UIResponder", nsObj);
        auto* view  = objc_register_builtin_class("UIView", resp);
        lbl_cls     = objc_register_builtin_class("UILabel", view);
    }

    auto* title_lbl = static_cast<BirViewObj*>(objc_alloc_object(lbl_cls));
    auto* detail_lbl = static_cast<BirViewObj*>(objc_alloc_object(lbl_cls));
    if (title_lbl) {
        title_lbl->bg_rgba = kTransparentRgba;
        title_lbl->text_rgba = kTitleTextRgba;
        cell->subviews.push_back(title_lbl);
    }
    if (detail_lbl) {
        detail_lbl->bg_rgba = kTransparentRgba;
        detail_lbl->text_rgba = kDetailTextRgba;
        cell->subviews.push_back(detail_lbl);
    }

    st.text_label = title_lbl;
    st.detail_text_label = detail_lbl;
    st.labels_initialized = true;
    layout_cell_labels_locked(cell, st);
}

void wire_cell_tap(BirViewObj* cell) {
    if (!cell || !g_tap_router) return;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        if (!g_wired_cells.insert(cell).second) return;
    }
    ObjcClass* ctrl_cls = get_cls("UIControl");
    if (!ctrl_cls) return;
    ObjcObject probe{};
    probe.isa = ctrl_cls;
    if (void* add_imp = bir_objc_lookup_imp(&probe, "addTarget:action:forControlEvents:")) {
        reinterpret_cast<void (*)(void*, const char*, void*, const char*, uint64_t)>(add_imp)(
            cell, "addTarget:action:forControlEvents:",
            g_tap_router, "_birTableCellTapped:", 64 /* UIControlEventTouchUpInside */);
    }
}

void dispatch_row_selection(BirViewObj* table, int64_t row, int64_t section) {
    if (!table) return;
    void* del = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_table_states[table];
        st.selected_section = section;
        st.selected_row = row;
        for (const auto& entry : st.rows) {
            if (!entry.cell) continue;
            auto cit = g_cell_states.find(entry.cell);
            if (cit != g_cell_states.end()) {
                cit->second.selected = (entry.section == section && entry.row == row);
            }
        }
        del = st.delegate;
    }

    if (del) {
        if (void* did_sel = bir_objc_lookup_imp(del, "tableView:didSelectRowAtIndexPath:")) {
            void* ip = make_index_path(row, section);
            reinterpret_cast<void (*)(void*, const char*, void*, void*)>(did_sel)(
                del, "tableView:didSelectRowAtIndexPath:", table, ip);
        }
    }
    mark_uikit_dirty();
}

void imp_TapRouter_cellTapped(void*, const char*, void* sender_cell) {
    if (!sender_cell) return;
    auto* cell = static_cast<BirViewObj*>(sender_cell);
    CellRowBinding binding{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto it = g_cell_bindings.find(cell);
        if (it != g_cell_bindings.end() && it->second.table != nullptr) {
            binding = it->second;
            found = true;
        }
    }
    if (found) {
        dispatch_row_selection(binding.table, binding.row, binding.section);
    }
}

void* imp_UILabel_text_fallback(void* self, const char*) {
    return make_nsstring(self ? static_cast<BirViewObj*>(self)->text : "");
}

// ---- UITableViewCell ----
void* imp_UITableViewCell_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_cell_cls;
    v->hdr.kind = 3;
    v->frame = {0.0, 0.0, 320.0, kDefaultRowHeight};
    v->bg_rgba = kCellBgRgba;
    return v;
}

void* imp_UITableViewCell_init(void* self, const char*) {
    if (!self) return nullptr;
    auto* cell = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_cell_states[cell];
        ensure_cell_labels_locked(cell, st);
    }
    return cell;
}

void* imp_UITableViewCell_new(void* cls, const char*) {
    void* obj = imp_UITableViewCell_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_UITableViewCell_init(obj, "init");
}

void* imp_UITableViewCell_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* cell = static_cast<BirViewObj*>(self);
    cell->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_cell_states[cell];
        ensure_cell_labels_locked(cell, st);
        layout_cell_labels_locked(cell, st);
    }
    return cell;
}

void* imp_UITableViewCell_initWithStyle(void* self, const char*, int64_t style, void* ns_reuse_id) {
    if (!self) return nullptr;
    auto* cell = static_cast<BirViewObj*>(self);
    std::string ident = ns_reuse_id ? nsstring_to_cstr(ns_reuse_id) : "";
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_cell_states[cell];
        st.style = style;
        st.reuse_identifier = ident;
        ensure_cell_labels_locked(cell, st);
        layout_cell_labels_locked(cell, st);
    }
    return cell;
}

void* imp_UITableViewCell_textLabel(void* self, const char*) {
    if (!self) return nullptr;
    auto* cell = static_cast<BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto& st = g_cell_states[cell];
    ensure_cell_labels_locked(cell, st);
    return st.text_label;
}

void* imp_UITableViewCell_detailTextLabel(void* self, const char*) {
    if (!self) return nullptr;
    auto* cell = static_cast<BirViewObj*>(self);
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto& st = g_cell_states[cell];
    ensure_cell_labels_locked(cell, st);
    return st.detail_text_label;
}

void* imp_UITableViewCell_reuseIdentifier(void* self, const char*) {
    if (!self) return make_nsstring("");
    std::string ident;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto it = g_cell_states.find(static_cast<BirViewObj*>(self));
        if (it != g_cell_states.end()) ident = it->second.reuse_identifier;
    }
    return make_nsstring(ident);
}

void* imp_UITableViewCell_contentView(void* self, const char*) {
    return self;
}

void imp_UITableViewCell_prepareForReuse(void*, const char*) {}

void imp_UITableViewCell_setSelected(void* self, const char*, int selected, int) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_table_mu);
    g_cell_states[static_cast<BirViewObj*>(self)].selected = (selected != 0);
}

int imp_UITableViewCell_isSelected(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto it = g_cell_states.find(static_cast<BirViewObj*>(self));
    return (it != g_cell_states.end() && it->second.selected) ? 1 : 0;
}

// ---- UITableView ----
void* imp_UITableView_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_table_cls;
    v->hdr.kind = 3;
    v->bg_rgba = kTableBgRgba;
    return v;
}

void* imp_UITableView_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_table_mu);
    (void)g_table_states[static_cast<BirViewObj*>(self)];
    return self;
}

void* imp_UITableView_new(void* cls, const char*) {
    void* obj = imp_UITableView_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_UITableView_init(obj, "init");
}

void* imp_UITableView_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        (void)g_table_states[v];
    }
    return v;
}

void* imp_UITableView_initWithFrameStyle(
    void* self, const char*, double x, double y, double w, double h, int64_t style) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        g_table_states[v].style = style;
    }
    return v;
}

void imp_UITableView_setDataSource(void* self, const char*, void* ds) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_table_mu);
    g_table_states[static_cast<BirViewObj*>(self)].data_source = ds;
}

void* imp_UITableView_dataSource(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto it = g_table_states.find(static_cast<BirViewObj*>(self));
    return (it != g_table_states.end()) ? it->second.data_source : nullptr;
}

void imp_UITableView_setDelegate(void* self, const char*, void* del) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_table_mu);
    g_table_states[static_cast<BirViewObj*>(self)].delegate = del;
}

void* imp_UITableView_delegate(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto it = g_table_states.find(static_cast<BirViewObj*>(self));
    return (it != g_table_states.end()) ? it->second.delegate : nullptr;
}

void imp_UITableView_setRowHeight(void* self, const char*, double h) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_table_mu);
    g_table_states[static_cast<BirViewObj*>(self)].row_height = (h > 0.0) ? h : kDefaultRowHeight;
}

double imp_UITableView_rowHeight(void* self, const char*) {
    if (!self) return kDefaultRowHeight;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto it = g_table_states.find(static_cast<BirViewObj*>(self));
    return (it != g_table_states.end()) ? it->second.row_height : kDefaultRowHeight;
}

void imp_UITableView_registerClass(void* self, const char*, void* cell_cls, void* ns_ident) {
    if (!self || !ns_ident) return;
    std::string ident = nsstring_to_cstr(ns_ident);
    if (ident.empty()) return;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto& reg = g_table_states[static_cast<BirViewObj*>(self)].registered_classes;
    if (cell_cls) {
        reg[ident] = static_cast<ObjcClass*>(cell_cls);
    } else {
        reg.erase(ident);
    }
}

void* instantiate_registered_cell(ObjcClass* reg_cls, const std::string& ident, void* ns_ident) {
    if (!reg_cls) return nullptr;
    void* obj = nullptr;
    if (void* alloc_imp = bir_objc_lookup_imp(reg_cls, "alloc")) {
        obj = reinterpret_cast<void* (*)(void*, const char*)>(alloc_imp)(reg_cls, "alloc");
    } else {
        obj = objc_alloc_object(reg_cls);
    }
    if (!obj) return nullptr;

    if (void* init_style = bir_objc_lookup_imp(obj, "initWithStyle:reuseIdentifier:")) {
        obj = reinterpret_cast<void* (*)(void*, const char*, int64_t, void*)>(init_style)(
            obj, "initWithStyle:reuseIdentifier:", 0, ns_ident);
    } else if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        obj = reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }

    if (obj) {
        auto* cell = static_cast<BirViewObj*>(obj);
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& cs = g_cell_states[cell];
        if (cs.reuse_identifier.empty()) cs.reuse_identifier = ident;
        ensure_cell_labels_locked(cell, cs);
    }
    return obj;
}

void* dequeue_cell_impl(void* self, void* ns_ident, bool fallback_default_cell) {
    if (!self || !ns_ident) return nullptr;
    auto* table = static_cast<BirViewObj*>(self);
    std::string ident = nsstring_to_cstr(ns_ident);

    BirViewObj* recycled = nullptr;
    ObjcClass* reg_cls = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_table_states[table];
        auto pit = st.reuse_pool.find(ident);
        if (pit != st.reuse_pool.end() && !pit->second.empty()) {
            recycled = pit->second.back();
            pit->second.pop_back();
        } else {
            auto rit = st.registered_classes.find(ident);
            if (rit != st.registered_classes.end()) {
                reg_cls = rit->second;
            }
        }
    }

    if (recycled) {
        if (void* prep = bir_objc_lookup_imp(recycled, "prepareForReuse")) {
            reinterpret_cast<void (*)(void*, const char*)>(prep)(recycled, "prepareForReuse");
        }
        {
            std::lock_guard<std::mutex> lk(g_table_mu);
            auto& cs = g_cell_states[recycled];
            ensure_cell_labels_locked(recycled, cs);
        }
        return recycled;
    }

    if (reg_cls) {
        return instantiate_registered_cell(reg_cls, ident, ns_ident);
    }
    if (fallback_default_cell && g_cell_cls) {
        return instantiate_registered_cell(g_cell_cls, ident, ns_ident);
    }
    return nullptr;
}

void* imp_UITableView_dequeue(void* self, const char*, void* ns_ident) {
    return dequeue_cell_impl(self, ns_ident, false);
}

void* imp_UITableView_dequeueForIndexPath(void* self, const char*, void* ns_ident, void*) {
    return dequeue_cell_impl(self, ns_ident, true);
}

void imp_UITableView_reloadData(void* self, const char*) {
    if (!self) return;
    auto* table = static_cast<BirViewObj*>(self);

    void* ds = nullptr;
    void* del = nullptr;
    double default_row_h = kDefaultRowHeight;

    // 1) 回收已有可复用 cell 并清空表元数据与旧绑定
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_table_states[table];
        ds = st.data_source;
        del = st.delegate;
        default_row_h = (st.row_height > 0.0) ? st.row_height : kDefaultRowHeight;

        // 逆序入池以便再次 reloadData 时按原顺序复用
        for (auto it = st.rows.rbegin(); it != st.rows.rend(); ++it) {
            BirViewObj* old_cell = it->cell;
            if (!old_cell) continue;
            auto bit = g_cell_bindings.find(old_cell);
            if (bit != g_cell_bindings.end() && bit->second.table == table) {
                g_cell_bindings.erase(bit);
            }
            auto cit = g_cell_states.find(old_cell);
            if (cit != g_cell_states.end() && !cit->second.reuse_identifier.empty()) {
                auto& bucket = st.reuse_pool[cit->second.reuse_identifier];
                bool already_pooled = false;
                for (const auto* c : bucket) {
                    if (c == old_cell) {
                        already_pooled = true;
                        break;
                    }
                }
                if (!already_pooled) bucket.push_back(old_cell);
            }
        }
        st.rows.clear();
        st.section_row_counts.clear();
        st.selected_section = -1;
        st.selected_row = -1;
    }

    table->subviews.clear();

    if (!ds) {
        mark_uikit_dirty();
        return;
    }

    // 2) 查询分区数（未实现 numberOfSectionsInTableView: 时默认 1）
    int64_t num_sections = 1;
    if (void* sec_imp = bir_objc_lookup_imp(ds, "numberOfSectionsInTableView:")) {
        num_sections = reinterpret_cast<int64_t (*)(void*, const char*, void*)>(sec_imp)(
            ds, "numberOfSectionsInTableView:", table);
    }
    if (num_sections <= 0) {
        mark_uikit_dirty();
        return;
    }

    void* rows_imp = bir_objc_lookup_imp(ds, "tableView:numberOfRowsInSection:");
    void* cell_imp = bir_objc_lookup_imp(ds, "tableView:cellForRowAtIndexPath:");
    if (!rows_imp || !cell_imp) {
        mark_uikit_dirty();
        return;
    }

    void* height_imp = del ? bir_objc_lookup_imp(del, "tableView:heightForRowAtIndexPath:") : nullptr;

    auto rows_fn = reinterpret_cast<int64_t (*)(void*, const char*, void*, int64_t)>(rows_imp);
    auto cell_fn = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(cell_imp);
    auto height_fn = reinterpret_cast<double (*)(void*, const char*, void*, void*)>(height_imp);

    double table_w = (table->frame.w > 0.0) ? table->frame.w : 1080.0;
    double cur_y = 0.0;
    std::vector<int64_t> sec_counts;
    sec_counts.reserve(static_cast<size_t>(num_sections));
    std::vector<RowEntry> built_rows;

    // 3) 逐分区、逐行请求 cell 并完成纵向排布与点击路由绑定
    for (int64_t sec = 0; sec < num_sections; ++sec) {
        int64_t num_rows = rows_fn(ds, "tableView:numberOfRowsInSection:", table, sec);
        if (num_rows < 0) num_rows = 0;
        sec_counts.push_back(num_rows);

        for (int64_t row = 0; row < num_rows; ++row) {
            void* ip = make_index_path(row, sec);
            void* cell_ptr = cell_fn(ds, "tableView:cellForRowAtIndexPath:", table, ip);
            if (!cell_ptr) continue;

            double row_h = default_row_h;
            if (height_fn) {
                double custom_h = height_fn(del, "tableView:heightForRowAtIndexPath:", table, ip);
                if (custom_h > 0.0) row_h = custom_h;
            }

            auto* cell = static_cast<BirViewObj*>(cell_ptr);
            cell->frame = {0.0, cur_y, table_w, row_h};

            {
                std::lock_guard<std::mutex> lk(g_table_mu);
                auto cit = g_cell_states.find(cell);
                if (cit != g_cell_states.end()) {
                    layout_cell_labels_locked(cell, cit->second);
                }
                g_cell_bindings[cell] = CellRowBinding{table, sec, row};
            }

            table->subviews.push_back(cell);
            wire_cell_tap(cell);

            built_rows.push_back(RowEntry{sec, row, cur_y, row_h, cell});
            cur_y += row_h;
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_table_states[table];
        st.section_row_counts = std::move(sec_counts);
        st.rows = std::move(built_rows);
    }

    mark_uikit_dirty();
}

int64_t imp_UITableView_numberOfSections(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto it = g_table_states.find(static_cast<BirViewObj*>(self));
    if (it == g_table_states.end()) return 0;
    return static_cast<int64_t>(it->second.section_row_counts.size());
}

int64_t imp_UITableView_numberOfRowsInSection(void* self, const char*, int64_t section) {
    if (!self || section < 0) return 0;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto it = g_table_states.find(static_cast<BirViewObj*>(self));
    if (it == g_table_states.end()) return 0;
    size_t idx = static_cast<size_t>(section);
    return (idx < it->second.section_row_counts.size()) ? it->second.section_row_counts[idx] : 0;
}

void* imp_UITableView_cellForRow(void* self, const char*, void* index_path) {
    if (!self || !index_path) return nullptr;
    int64_t row = 0, sec = 0;
    if (!read_index_path(index_path, row, sec)) return nullptr;
    std::lock_guard<std::mutex> lk(g_table_mu);
    auto it = g_table_states.find(static_cast<BirViewObj*>(self));
    if (it == g_table_states.end()) return nullptr;
    for (const auto& entry : it->second.rows) {
        if (entry.section == sec && entry.row == row) return entry.cell;
    }
    return nullptr;
}

void* imp_UITableView_indexPathForSelectedRow(void* self, const char*) {
    if (!self) return nullptr;
    int64_t row = -1, sec = -1;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto it = g_table_states.find(static_cast<BirViewObj*>(self));
        if (it == g_table_states.end() || it->second.selected_row < 0) return nullptr;
        row = it->second.selected_row;
        sec = it->second.selected_section;
    }
    return make_index_path(row, sec);
}

void imp_UITableView_selectRow(void* self, const char*, void* index_path, int, int64_t) {
    if (!self || !index_path) return;
    int64_t row = 0, sec = 0;
    if (!read_index_path(index_path, row, sec)) return;
    auto* table = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto& st = g_table_states[table];
        st.selected_section = sec;
        st.selected_row = row;
        for (const auto& entry : st.rows) {
            if (!entry.cell) continue;
            auto cit = g_cell_states.find(entry.cell);
            if (cit != g_cell_states.end()) {
                cit->second.selected = (entry.section == sec && entry.row == row);
            }
        }
    }
    mark_uikit_dirty();
}

void imp_UITableView_deselectRow(void* self, const char*, void* index_path, int) {
    if (!self || !index_path) return;
    int64_t row = 0, sec = 0;
    if (!read_index_path(index_path, row, sec)) return;
    auto* table = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto it = g_table_states.find(table);
        if (it == g_table_states.end()) return;
        if (it->second.selected_section == sec && it->second.selected_row == row) {
            it->second.selected_section = -1;
            it->second.selected_row = -1;
        }
        for (const auto& entry : it->second.rows) {
            if (entry.section == sec && entry.row == row && entry.cell) {
                auto cit = g_cell_states.find(entry.cell);
                if (cit != g_cell_states.end()) cit->second.selected = false;
            }
        }
    }
    mark_uikit_dirty();
}

int imp_UITableView_simulateTap(void* self, const char*, int64_t row, int64_t section) {
    if (!self || row < 0 || section < 0) return 0;
    auto* table = static_cast<BirViewObj*>(self);
    bool exists = false;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto it = g_table_states.find(table);
        if (it != g_table_states.end()) {
            for (const auto& entry : it->second.rows) {
                if (entry.section == section && entry.row == row) {
                    exists = true;
                    break;
                }
            }
        }
    }
    if (!exists) return 0;
    dispatch_row_selection(table, row, section);
    return 1;
}

} // namespace

bool uikit_table_select_row_at(BirViewObj* table, int local_y) {
    if (!table || local_y < 0) return false;
    int64_t hit_row = -1;
    int64_t hit_sec = -1;
    {
        std::lock_guard<std::mutex> lk(g_table_mu);
        auto it = g_table_states.find(table);
        if (it == g_table_states.end()) return false;
        double ly = static_cast<double>(local_y);
        for (const auto& entry : it->second.rows) {
            if (ly >= entry.y && ly < entry.y + entry.height) {
                hit_row = entry.row;
                hit_sec = entry.section;
                break;
            }
        }
    }
    if (hit_row < 0) return false;
    dispatch_row_selection(table, hit_row, hit_sec);
    return true;
}

void register_uikit_table_classes() {
    auto* nsObj  = objc_register_builtin_class("NSObject", nullptr);
    auto* resp   = objc_register_builtin_class("UIResponder", nsObj);
    auto* view   = objc_register_builtin_class("UIView", resp);
    auto* scroll = objc_register_builtin_class("UIScrollView", view);

    // 若 UILabel 尚未注册 -text getter，则补齐以方便 cell.textLabel.text 双向读取
    if (ObjcClass* lbl_cls = get_cls("UILabel")) {
        ObjcObject probe{};
        probe.isa = lbl_cls;
        if (!bir_objc_lookup_imp(&probe, "text")) {
            objc_add_instance_method(lbl_cls, "text", reinterpret_cast<void*>(imp_UILabel_text_fallback));
        }
    }

    // 单例触摸路由器：配合 uikit.cc 的 hit_test_and_fire，将 Cell 点击统一派发给对应 UITableView 的 delegate
    ObjcClass* router_cls = objc_register_builtin_class("_BirTableTapRouter", nsObj);
    objc_add_instance_method(router_cls, "_birTableCellTapped:",
                             reinterpret_cast<void*>(imp_TapRouter_cellTapped));
    if (!g_tap_router) {
        g_tap_router = static_cast<ObjcObject*>(objc_alloc_object(router_cls));
        if (g_tap_router) g_tap_router->refcount = 1000000;
    }

    // UITableViewCell（继承自 UIView）
    g_cell_cls = objc_register_builtin_class("UITableViewCell", view);
    objc_add_class_method(g_cell_cls, "alloc", reinterpret_cast<void*>(imp_UITableViewCell_alloc));
    objc_add_class_method(g_cell_cls, "new", reinterpret_cast<void*>(imp_UITableViewCell_new));
    objc_add_instance_method(g_cell_cls, "init", reinterpret_cast<void*>(imp_UITableViewCell_init));
    objc_add_instance_method(g_cell_cls, "initWithFrame:",
                             reinterpret_cast<void*>(imp_UITableViewCell_initWithFrame));
    objc_add_instance_method(g_cell_cls, "initWithStyle:reuseIdentifier:",
                             reinterpret_cast<void*>(imp_UITableViewCell_initWithStyle));
    objc_add_instance_method(g_cell_cls, "textLabel",
                             reinterpret_cast<void*>(imp_UITableViewCell_textLabel));
    objc_add_instance_method(g_cell_cls, "detailTextLabel",
                             reinterpret_cast<void*>(imp_UITableViewCell_detailTextLabel));
    objc_add_instance_method(g_cell_cls, "reuseIdentifier",
                             reinterpret_cast<void*>(imp_UITableViewCell_reuseIdentifier));
    objc_add_instance_method(g_cell_cls, "contentView",
                             reinterpret_cast<void*>(imp_UITableViewCell_contentView));
    objc_add_instance_method(g_cell_cls, "prepareForReuse",
                             reinterpret_cast<void*>(imp_UITableViewCell_prepareForReuse));
    objc_add_instance_method(g_cell_cls, "setSelected:animated:",
                             reinterpret_cast<void*>(imp_UITableViewCell_setSelected));
    objc_add_instance_method(g_cell_cls, "isSelected",
                             reinterpret_cast<void*>(imp_UITableViewCell_isSelected));

    // 增强已注册（或新建）的 UITableView 类
    g_table_cls = get_cls("UITableView");
    if (!g_table_cls) {
        g_table_cls = objc_register_builtin_class("UITableView", scroll);
    }
    objc_add_class_method(g_table_cls, "alloc", reinterpret_cast<void*>(imp_UITableView_alloc));
    objc_add_class_method(g_table_cls, "new", reinterpret_cast<void*>(imp_UITableView_new));
    objc_add_instance_method(g_table_cls, "init", reinterpret_cast<void*>(imp_UITableView_init));
    objc_add_instance_method(g_table_cls, "initWithFrame:",
                             reinterpret_cast<void*>(imp_UITableView_initWithFrame));
    objc_add_instance_method(g_table_cls, "initWithFrame:style:",
                             reinterpret_cast<void*>(imp_UITableView_initWithFrameStyle));
    objc_add_instance_method(g_table_cls, "setDataSource:",
                             reinterpret_cast<void*>(imp_UITableView_setDataSource));
    objc_add_instance_method(g_table_cls, "dataSource",
                             reinterpret_cast<void*>(imp_UITableView_dataSource));
    objc_add_instance_method(g_table_cls, "setDelegate:",
                             reinterpret_cast<void*>(imp_UITableView_setDelegate));
    objc_add_instance_method(g_table_cls, "delegate",
                             reinterpret_cast<void*>(imp_UITableView_delegate));
    objc_add_instance_method(g_table_cls, "setRowHeight:",
                             reinterpret_cast<void*>(imp_UITableView_setRowHeight));
    objc_add_instance_method(g_table_cls, "rowHeight",
                             reinterpret_cast<void*>(imp_UITableView_rowHeight));
    objc_add_instance_method(g_table_cls, "registerClass:forCellReuseIdentifier:",
                             reinterpret_cast<void*>(imp_UITableView_registerClass));
    objc_add_instance_method(g_table_cls, "dequeueReusableCellWithIdentifier:",
                             reinterpret_cast<void*>(imp_UITableView_dequeue));
    objc_add_instance_method(g_table_cls, "dequeueReusableCellWithIdentifier:forIndexPath:",
                             reinterpret_cast<void*>(imp_UITableView_dequeueForIndexPath));
    objc_add_instance_method(g_table_cls, "reloadData",
                             reinterpret_cast<void*>(imp_UITableView_reloadData));
    objc_add_instance_method(g_table_cls, "numberOfSections",
                             reinterpret_cast<void*>(imp_UITableView_numberOfSections));
    objc_add_instance_method(g_table_cls, "numberOfRowsInSection:",
                             reinterpret_cast<void*>(imp_UITableView_numberOfRowsInSection));
    objc_add_instance_method(g_table_cls, "cellForRowAtIndexPath:",
                             reinterpret_cast<void*>(imp_UITableView_cellForRow));
    objc_add_instance_method(g_table_cls, "indexPathForSelectedRow",
                             reinterpret_cast<void*>(imp_UITableView_indexPathForSelectedRow));
    objc_add_instance_method(g_table_cls, "selectRowAtIndexPath:animated:scrollPosition:",
                             reinterpret_cast<void*>(imp_UITableView_selectRow));
    objc_add_instance_method(g_table_cls, "deselectRowAtIndexPath:animated:",
                             reinterpret_cast<void*>(imp_UITableView_deselectRow));
    objc_add_instance_method(g_table_cls, "simulateTapAtRow:inSection:",
                             reinterpret_cast<void*>(imp_UITableView_simulateTap));
}

} // namespace bir
