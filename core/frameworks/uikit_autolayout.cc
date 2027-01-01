// UIKit Auto Layout 约束求解器、UIStackView 弹性流式排版与 UIStoryboard 洁净室实现：
// - NSLayoutAnchor (+ NSLayoutXAxisAnchor / NSLayoutYAxisAnchor / NSLayoutDimension)
// - NSLayoutConstraint（多轮迭代求解 width/height、leading/trailing/top/bottom 相对偏移、centerX/centerY 对齐，直接写入 BirViewObj::frame）
// - UIView Auto Layout 锚点访问器与 translatesAutoresizingMaskIntoConstraints
// - UIStackView（Horizontal/Vertical 轴顺序排版 + 精确 spacing + distribution/alignment）
// - UIStoryboard（storyboardWithName:bundle: + 按注册 UIViewController 子类或默认 UIViewController 实例化）
#include "bir/objc.h"

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bir {

namespace {

enum class LayoutAttr : int32_t {
    NotAnAttribute = 0,
    Leading,
    Trailing,
    Top,
    Bottom,
    Width,
    Height,
    CenterX,
    CenterY,
    Left,
    Right,
};

enum class LayoutRelation : int32_t {
    LessThanOrEqual = -1,
    Equal = 0,
    GreaterThanOrEqual = 1,
};

constexpr size_t kAnchorSlotCount = 10;

size_t anchor_slot_index(LayoutAttr attr) {
    switch (attr) {
        case LayoutAttr::Leading:  return 0;
        case LayoutAttr::Trailing: return 1;
        case LayoutAttr::Top:      return 2;
        case LayoutAttr::Bottom:   return 3;
        case LayoutAttr::Width:    return 4;
        case LayoutAttr::Height:   return 5;
        case LayoutAttr::CenterX:  return 6;
        case LayoutAttr::CenterY:  return 7;
        case LayoutAttr::Left:     return 8;
        case LayoutAttr::Right:    return 9;
        case LayoutAttr::NotAnAttribute:
        default:                   return kAnchorSlotCount;
    }
}

LayoutAttr darwin_layout_attr_to_enum(int64_t raw) {
    switch (raw) {
        case 1:  return LayoutAttr::Left;
        case 2:  return LayoutAttr::Right;
        case 3:  return LayoutAttr::Top;
        case 4:  return LayoutAttr::Bottom;
        case 5:  return LayoutAttr::Leading;
        case 6:  return LayoutAttr::Trailing;
        case 7:  return LayoutAttr::Width;
        case 8:  return LayoutAttr::Height;
        case 9:  return LayoutAttr::CenterX;
        case 10: return LayoutAttr::CenterY;
        default: return LayoutAttr::NotAnAttribute;
    }
}

LayoutRelation darwin_relation_to_enum(int64_t raw) {
    if (raw < 0) return LayoutRelation::LessThanOrEqual;
    if (raw > 0) return LayoutRelation::GreaterThanOrEqual;
    return LayoutRelation::Equal;
}

struct LayoutAnchorState {
    BirViewObj* view = nullptr;
    LayoutAttr  attr = LayoutAttr::NotAnAttribute;
};

struct LayoutConstraintState {
    BirViewObj*    first_item = nullptr;
    LayoutAttr     first_attr = LayoutAttr::NotAnAttribute;
    BirViewObj*    second_item = nullptr;
    LayoutAttr     second_attr = LayoutAttr::NotAnAttribute;
    LayoutRelation relation = LayoutRelation::Equal;
    double         multiplier = 1.0;
    double         constant = 0.0;
    float          priority = 1000.0f;
    bool           active = false;
};

struct ViewAutoLayoutState {
    bool  translates_autoresizing_mask = true;
    bool  needs_layout = false;
    void* anchors[kAnchorSlotCount] = {};
};

struct StackViewState {
    std::vector<BirViewObj*> arranged_subviews;
    std::unordered_map<const BirViewObj*, double> auto_sized_w;
    std::unordered_map<const BirViewObj*, double> auto_sized_h;
    int64_t axis = 0;         // 0 = Horizontal, 1 = Vertical
    double  spacing = 0.0;
    int64_t distribution = 0; // 0 = Fill, 1 = FillEqually, 2 = FillProportionally, 3 = EqualSpacing, 4 = EqualCentering
    int64_t alignment = 0;    // 0 = Fill, 1 = Leading/Top, 3 = Center, 4 = Trailing/Bottom
};

struct StoryboardState {
    std::string name;
    void*       bundle = nullptr;
};

std::mutex g_autolayout_mu;
std::unordered_map<const void*, LayoutAnchorState> g_anchor_states;
std::unordered_map<const void*, LayoutConstraintState> g_constraint_states;
std::vector<void*> g_active_constraints;
std::unordered_map<const BirViewObj*, ViewAutoLayoutState> g_view_al_states;
std::unordered_map<const BirViewObj*, StackViewState> g_stack_states;
std::unordered_map<const void*, StoryboardState> g_storyboard_states;

ObjcClass* g_anchor_cls = nullptr;
ObjcClass* g_x_anchor_cls = nullptr;
ObjcClass* g_y_anchor_cls = nullptr;
ObjcClass* g_dim_anchor_cls = nullptr;
ObjcClass* g_constraint_cls = nullptr;
ObjcClass* g_stack_view_cls = nullptr;
ObjcClass* g_storyboard_cls = nullptr;

ObjcClass* get_cls(const char* name) {
    auto fn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_objc_symbol("objc_getClass"));
    return fn ? static_cast<ObjcClass*>(fn(name)) : nullptr;
}

bool is_subclass_of(const ObjcClass* cls, const ObjcClass* base) {
    if (!cls || !base) return false;
    for (const ObjcClass* c = cls; c; c = c->superclass) {
        if (c == base) return true;
    }
    return false;
}

void mark_uikit_dirty() {
    uikit_set_key_window(uikit_get_key_window());
}

void* make_nsarray_from_vec(const std::vector<void*>& items) {
    ObjcClass* arr_cls = get_cls("NSMutableArray");
    if (!arr_cls) return nullptr;
    void* arr_imp = bir_objc_lookup_imp(arr_cls, "array");
    if (!arr_imp) return nullptr;
    void* arr = reinterpret_cast<void* (*)(void*, const char*)>(arr_imp)(arr_cls, "array");
    if (!arr) return nullptr;
    void* add_imp = bir_objc_lookup_imp(arr, "addObject:");
    if (!add_imp) return arr;
    auto add_fn = reinterpret_cast<void (*)(void*, const char*, void*)>(add_imp);
    for (void* elem : items) {
        if (elem) add_fn(arr, "addObject:", elem);
    }
    return arr;
}

std::vector<void*> read_nsarray_elements(void* ns_array) {
    std::vector<void*> out;
    if (!ns_array) return out;
    void* count_imp = bir_objc_lookup_imp(ns_array, "count");
    void* at_imp = bir_objc_lookup_imp(ns_array, "objectAtIndex:");
    if (!count_imp || !at_imp) return out;
    uint64_t n = reinterpret_cast<uint64_t (*)(void*, const char*)>(count_imp)(ns_array, "count");
    auto at_fn = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(at_imp);
    out.reserve(static_cast<size_t>(n));
    for (uint64_t i = 0; i < n; ++i) {
        out.push_back(at_fn(ns_array, "objectAtIndex:", i));
    }
    return out;
}

// ============================================================================
// UIStackView 弹性流式排版内核（内部持锁版本）
// ============================================================================
void layout_stack_view_locked(BirViewObj* stack, std::unordered_set<const BirViewObj*>& visited) {
    if (!stack) return;
    if (!visited.insert(stack).second) return;

    auto sit = g_stack_states.find(stack);
    if (sit == g_stack_states.end()) return;
    StackViewState& st = sit->second;

    const size_t n = st.arranged_subviews.size();
    if (n == 0) return;

    const double spacing = std::isfinite(st.spacing) ? st.spacing : 0.0;
    const double total_spacing = (n > 1) ? spacing * static_cast<double>(n - 1) : 0.0;
    const double stack_w = (stack->frame.w > 0.0) ? stack->frame.w : 0.0;
    const double stack_h = (stack->frame.h > 0.0) ? stack->frame.h : 0.0;
    const double equal_w = (stack_w > total_spacing) ? ((stack_w - total_spacing) / static_cast<double>(n)) : 0.0;
    const double equal_h = (stack_h > total_spacing) ? ((stack_h - total_spacing) / static_cast<double>(n)) : 0.0;

    if (st.axis == 0) {
        // Horizontal flex layout
        double cur_x = 0.0;
        for (BirViewObj* sv : st.arranged_subviews) {
            if (!sv) continue;

            bool is_auto_w = false;
            auto aw_it = st.auto_sized_w.find(sv);
            if (aw_it != st.auto_sized_w.end()) {
                if (std::fabs(sv->frame.w - aw_it->second) < 1e-6) {
                    is_auto_w = true;
                } else {
                    st.auto_sized_w.erase(aw_it);
                }
            } else if (sv->frame.w <= 0.0) {
                is_auto_w = true;
            }

            bool is_auto_h = false;
            auto ah_it = st.auto_sized_h.find(sv);
            if (ah_it != st.auto_sized_h.end()) {
                if (std::fabs(sv->frame.h - ah_it->second) < 1e-6) {
                    is_auto_h = true;
                } else {
                    st.auto_sized_h.erase(ah_it);
                }
            } else if (sv->frame.h <= 0.0) {
                is_auto_h = true;
            }

            double w = sv->frame.w;
            if (st.distribution == 1 /* FillEqually */) {
                w = equal_w;
            } else if (is_auto_w) {
                w = equal_w;
                st.auto_sized_w[sv] = w;
            }

            double h = sv->frame.h;
            if (is_auto_h) {
                h = stack_h;
                st.auto_sized_h[sv] = h;
            }

            double y = 0.0;
            if (st.alignment == 3 /* Center */ && stack_h > 0.0) {
                y = (stack_h - h) * 0.5;
            } else if (st.alignment == 4 /* Trailing / Bottom */ && stack_h > 0.0) {
                y = stack_h - h;
            }

            sv->frame = {cur_x, y, w, h};
            cur_x += w + spacing;

            if (g_stack_states.find(sv) != g_stack_states.end()) {
                layout_stack_view_locked(sv, visited);
            }
        }
    } else {
        // Vertical flex layout (axis == 1)
        double cur_y = 0.0;
        for (BirViewObj* sv : st.arranged_subviews) {
            if (!sv) continue;

            bool is_auto_w = false;
            auto aw_it = st.auto_sized_w.find(sv);
            if (aw_it != st.auto_sized_w.end()) {
                if (std::fabs(sv->frame.w - aw_it->second) < 1e-6) {
                    is_auto_w = true;
                } else {
                    st.auto_sized_w.erase(aw_it);
                }
            } else if (sv->frame.w <= 0.0) {
                is_auto_w = true;
            }

            bool is_auto_h = false;
            auto ah_it = st.auto_sized_h.find(sv);
            if (ah_it != st.auto_sized_h.end()) {
                if (std::fabs(sv->frame.h - ah_it->second) < 1e-6) {
                    is_auto_h = true;
                } else {
                    st.auto_sized_h.erase(ah_it);
                }
            } else if (sv->frame.h <= 0.0) {
                is_auto_h = true;
            }

            double h = sv->frame.h;
            if (st.distribution == 1 /* FillEqually */) {
                h = equal_h;
            } else if (is_auto_h) {
                h = equal_h;
                st.auto_sized_h[sv] = h;
            }

            double w = sv->frame.w;
            if (is_auto_w) {
                w = stack_w;
                st.auto_sized_w[sv] = w;
            }

            double x = 0.0;
            if (st.alignment == 3 /* Center */ && stack_w > 0.0) {
                x = (stack_w - w) * 0.5;
            } else if (st.alignment == 4 /* Trailing */ && stack_w > 0.0) {
                x = stack_w - w;
            }

            sv->frame = {x, cur_y, w, h};
            cur_y += h + spacing;

            if (g_stack_states.find(sv) != g_stack_states.end()) {
                layout_stack_view_locked(sv, visited);
            }
        }
    }
}

// ============================================================================
// Auto Layout 真实约束求解引擎（坐标空间自动对齐 + 多轮松弛收敛）
// ============================================================================
using ParentMap = std::unordered_map<const BirViewObj*, const BirViewObj*>;

void collect_parents_dfs(const BirViewObj* root,
                         ParentMap& parent_of,
                         std::unordered_set<const BirViewObj*>& visited) {
    if (!root) return;
    if (!visited.insert(root).second) return;
    for (const BirViewObj* sub : root->subviews) {
        if (!sub) continue;
        parent_of[sub] = root;
        collect_parents_dfs(sub, parent_of, visited);
    }
}

ParentMap build_parent_map_locked() {
    ParentMap parent_of;
    std::unordered_set<const BirViewObj*> visited;

    if (const BirViewObj* kw = uikit_get_key_window()) {
        collect_parents_dfs(kw, parent_of, visited);
    }
    for (void* cptr : g_active_constraints) {
        auto it = g_constraint_states.find(cptr);
        if (it == g_constraint_states.end() || !it->second.active) continue;
        if (it->second.first_item)  collect_parents_dfs(it->second.first_item, parent_of, visited);
        if (it->second.second_item) collect_parents_dfs(it->second.second_item, parent_of, visited);
    }
    return parent_of;
}

bool is_ancestor_of(const BirViewObj* anc, const BirViewObj* node, const ParentMap& parent_of) {
    if (!anc || !node || anc == node) return false;
    const BirViewObj* cur = node;
    for (int depth = 0; depth < 64; ++depth) {
        auto it = parent_of.find(cur);
        if (it == parent_of.end()) return false;
        cur = it->second;
        if (cur == anc) return true;
    }
    return false;
}

// 计算 ref_view 在 target_view 父视图坐标系下的矩形
BirRect rect_in_superview_space(const BirViewObj* target_view,
                                const BirViewObj* ref_view,
                                const ParentMap& parent_of) {
    if (!ref_view) return BirRect{0.0, 0.0, 0.0, 0.0};
    if (!target_view || target_view == ref_view) {
        return ref_view->frame;
    }

    // 收集 target_view 父链上每个节点相对于该父视图自身的偏移：
    // target_super 在自身坐标中位于 (0, 0)，其父级 P 位于 (-target_super.x, -target_super.y)，依此类推。
    auto sup_it = parent_of.find(target_view);
    if (sup_it == parent_of.end()) {
        // target_view 尚无已知父视图：直接按同坐标系处理
        return ref_view->frame;
    }

    const BirViewObj* target_sup = sup_it->second;
    std::unordered_map<const BirViewObj*, std::pair<double, double>> anc_origin_in_target_sup;
    {
        double ox = 0.0;
        double oy = 0.0;
        const BirViewObj* cur = target_sup;
        for (int depth = 0; depth < 64 && cur; ++depth) {
            anc_origin_in_target_sup[cur] = {ox, oy};
            if (cur == ref_view) {
                // ref_view 正是 target_view 的直接父视图或祖先视图
                return BirRect{ox, oy, ref_view->frame.w, ref_view->frame.h};
            }
            auto pit = parent_of.find(cur);
            if (pit == parent_of.end()) break;
            ox -= cur->frame.x;
            oy -= cur->frame.y;
            cur = pit->second;
        }
    }

    // 沿 ref_view 的父链向上查找共同祖先 LCA
    double rx = 0.0;
    double ry = 0.0;
    const BirViewObj* cur = ref_view;
    for (int depth = 0; depth < 64 && cur; ++depth) {
        auto ait = anc_origin_in_target_sup.find(cur);
        if (ait != anc_origin_in_target_sup.end()) {
            return BirRect{ait->second.first + rx, ait->second.second + ry, ref_view->frame.w, ref_view->frame.h};
        }
        auto pit = parent_of.find(cur);
        if (pit == parent_of.end()) break;
        rx += cur->frame.x;
        ry += cur->frame.y;
        cur = pit->second;
    }

    // 两者无已知共同祖先：按兄弟同坐标系回退
    return ref_view->frame;
}

double eval_attr(const BirRect& r, LayoutAttr attr) {
    switch (attr) {
        case LayoutAttr::Leading:
        case LayoutAttr::Left:     return r.x;
        case LayoutAttr::Trailing:
        case LayoutAttr::Right:    return r.x + r.w;
        case LayoutAttr::Top:      return r.y;
        case LayoutAttr::Bottom:   return r.y + r.h;
        case LayoutAttr::Width:    return r.w;
        case LayoutAttr::Height:   return r.h;
        case LayoutAttr::CenterX:  return r.x + r.w * 0.5;
        case LayoutAttr::CenterY:  return r.y + r.h * 0.5;
        case LayoutAttr::NotAnAttribute:
        default:                   return 0.0;
    }
}

struct AxisAccumulator {
    bool   has_size = false;
    double req_size = 0.0;
    bool   has_min_size = false;
    double min_size = 0.0;
    bool   has_max_size = false;
    double max_size = 0.0;

    bool   has_start = false;
    double req_start = 0.0;
    bool   has_min_start = false;
    double min_start = 0.0;
    bool   has_max_start = false;
    double max_start = 0.0;

    bool   has_end = false;
    double req_end = 0.0;
    bool   has_min_end = false;
    double min_end = 0.0;
    bool   has_max_end = false;
    double max_end = 0.0;

    bool   has_center = false;
    double req_center = 0.0;
};

void record_axis_bound(bool& has_eq, double& eq_val,
                       bool& has_min, double& min_val,
                       bool& has_max, double& max_val,
                       LayoutRelation rel, double val) {
    if (rel == LayoutRelation::Equal) {
        has_eq = true;
        eq_val = val;
    } else if (rel == LayoutRelation::GreaterThanOrEqual) {
        if (!has_min || val > min_val) {
            has_min = true;
            min_val = val;
        }
    } else {
        if (!has_max || val < max_val) {
            has_max = true;
            max_val = val;
        }
    }
}

void solve_axis(const AxisAccumulator& acc, double cur_pos, double cur_size,
                double& out_pos, double& out_size) {
    double pos = cur_pos;
    double size = cur_size;

    // 1) 等式约束主求解
    if (acc.has_start && acc.has_end) {
        pos = acc.req_start;
        size = std::max(0.0, acc.req_end - acc.req_start);
    } else if (acc.has_start && acc.has_center) {
        pos = acc.req_start;
        size = std::max(0.0, 2.0 * (acc.req_center - acc.req_start));
    } else if (acc.has_end && acc.has_center) {
        size = std::max(0.0, 2.0 * (acc.req_end - acc.req_center));
        pos = acc.req_end - size;
    } else if (acc.has_size) {
        size = std::max(0.0, acc.req_size);
        if (acc.has_start) {
            pos = acc.req_start;
        } else if (acc.has_end) {
            pos = acc.req_end - size;
        } else if (acc.has_center) {
            pos = acc.req_center - size * 0.5;
        }
    } else {
        if (acc.has_start) {
            pos = acc.req_start;
        } else if (acc.has_end) {
            pos = acc.req_end - size;
        } else if (acc.has_center) {
            pos = acc.req_center - size * 0.5;
        }
    }

    // 2) 不等式约束钳位（>= / <=）
    if (acc.has_min_size && size < acc.min_size) size = std::max(0.0, acc.min_size);
    if (acc.has_max_size && size > acc.max_size) size = std::max(0.0, acc.max_size);

    if (acc.has_min_start && pos < acc.min_start) {
        pos = acc.min_start;
    }
    if (acc.has_max_start && pos > acc.max_start) {
        pos = acc.max_start;
    }
    if (acc.has_min_end && (pos + size) < acc.min_end) {
        if (acc.has_start) {
            size = std::max(0.0, acc.min_end - pos);
        } else {
            pos = acc.min_end - size;
        }
    }
    if (acc.has_max_end && (pos + size) > acc.max_end) {
        if (acc.has_start) {
            size = std::max(0.0, acc.max_end - pos);
        } else {
            pos = acc.max_end - size;
        }
    }

    out_pos = pos;
    out_size = size;
}

struct DirectedConstraint {
    BirViewObj*    target = nullptr;
    LayoutAttr     target_attr = LayoutAttr::NotAnAttribute;
    BirViewObj*    ref = nullptr;
    LayoutAttr     ref_attr = LayoutAttr::NotAnAttribute;
    LayoutRelation relation = LayoutRelation::Equal;
    double         multiplier = 1.0;
    double         constant = 0.0;
    bool           inverted = false;
};

void solve_active_constraints_locked() {
    if (g_active_constraints.empty()) return;

    const ParentMap parent_of = build_parent_map_locked();

    // 将激活约束规范化为定向约束，保持确定性求解顺序
    std::vector<DirectedConstraint> directed;
    directed.reserve(g_active_constraints.size());

    std::vector<BirViewObj*> target_views;
    std::unordered_set<BirViewObj*> target_seen;

    for (void* cptr : g_active_constraints) {
        auto it = g_constraint_states.find(cptr);
        if (it == g_constraint_states.end() || !it->second.active) continue;
        const LayoutConstraintState& c = it->second;
        if (!c.first_item || c.first_attr == LayoutAttr::NotAnAttribute) continue;

        DirectedConstraint dc{};
        if (c.second_item && is_ancestor_of(c.first_item, c.second_item, parent_of)) {
            // first_item 是 second_item 的祖先：反解为约束子视图 second_item
            if (std::fabs(c.multiplier) < 1e-9) continue;
            dc.target = c.second_item;
            dc.target_attr = c.second_attr;
            dc.ref = c.first_item;
            dc.ref_attr = c.first_attr;
            dc.multiplier = c.multiplier;
            dc.constant = c.constant;
            dc.inverted = true;
            if (c.relation == LayoutRelation::Equal) {
                dc.relation = LayoutRelation::Equal;
            } else if ((c.relation == LayoutRelation::GreaterThanOrEqual) == (c.multiplier > 0.0)) {
                dc.relation = LayoutRelation::LessThanOrEqual;
            } else {
                dc.relation = LayoutRelation::GreaterThanOrEqual;
            }
        } else {
            dc.target = c.first_item;
            dc.target_attr = c.first_attr;
            dc.ref = c.second_item;
            dc.ref_attr = c.second_attr;
            dc.relation = c.relation;
            dc.multiplier = c.multiplier;
            dc.constant = c.constant;
            dc.inverted = false;
        }

        if (!dc.target || dc.target_attr == LayoutAttr::NotAnAttribute) continue;
        directed.push_back(dc);
        if (target_seen.insert(dc.target).second) {
            target_views.push_back(dc.target);
        }
    }

    if (target_views.empty()) return;

    // 按视图归组，避免每轮 O(V * C) 扫描
    std::unordered_map<BirViewObj*, std::vector<size_t>> by_view;
    for (size_t i = 0; i < directed.size(); ++i) {
        by_view[directed[i].target].push_back(i);
    }

    constexpr int kMaxSolverIterations = 16;
    for (int iter = 0; iter < kMaxSolverIterations; ++iter) {
        double max_delta = 0.0;

        for (BirViewObj* v : target_views) {
            const BirRect old_frame = v->frame;
            AxisAccumulator h_acc{};
            AxisAccumulator v_acc{};

            const auto& idxs = by_view[v];
            for (size_t idx : idxs) {
                const DirectedConstraint& dc = directed[idx];
                double val = 0.0;
                if (!dc.ref) {
                    val = dc.constant;
                } else {
                    BirRect ref_rect = rect_in_superview_space(v, dc.ref, parent_of);
                    double ref_val = eval_attr(ref_rect, dc.ref_attr);
                    if (dc.inverted) {
                        val = (ref_val - dc.constant) / dc.multiplier;
                    } else {
                        val = dc.multiplier * ref_val + dc.constant;
                    }
                }
                if (!std::isfinite(val)) continue;

                switch (dc.target_attr) {
                    case LayoutAttr::Width:
                        record_axis_bound(h_acc.has_size, h_acc.req_size,
                                          h_acc.has_min_size, h_acc.min_size,
                                          h_acc.has_max_size, h_acc.max_size,
                                          dc.relation, val);
                        break;
                    case LayoutAttr::Leading:
                    case LayoutAttr::Left:
                        record_axis_bound(h_acc.has_start, h_acc.req_start,
                                          h_acc.has_min_start, h_acc.min_start,
                                          h_acc.has_max_start, h_acc.max_start,
                                          dc.relation, val);
                        break;
                    case LayoutAttr::Trailing:
                    case LayoutAttr::Right:
                        record_axis_bound(h_acc.has_end, h_acc.req_end,
                                          h_acc.has_min_end, h_acc.min_end,
                                          h_acc.has_max_end, h_acc.max_end,
                                          dc.relation, val);
                        break;
                    case LayoutAttr::CenterX:
                        if (dc.relation == LayoutRelation::Equal) {
                            h_acc.has_center = true;
                            h_acc.req_center = val;
                        }
                        break;
                    case LayoutAttr::Height:
                        record_axis_bound(v_acc.has_size, v_acc.req_size,
                                          v_acc.has_min_size, v_acc.min_size,
                                          v_acc.has_max_size, v_acc.max_size,
                                          dc.relation, val);
                        break;
                    case LayoutAttr::Top:
                        record_axis_bound(v_acc.has_start, v_acc.req_start,
                                          v_acc.has_min_start, v_acc.min_start,
                                          v_acc.has_max_start, v_acc.max_start,
                                          dc.relation, val);
                        break;
                    case LayoutAttr::Bottom:
                        record_axis_bound(v_acc.has_end, v_acc.req_end,
                                          v_acc.has_min_end, v_acc.min_end,
                                          v_acc.has_max_end, v_acc.max_end,
                                          dc.relation, val);
                        break;
                    case LayoutAttr::CenterY:
                        if (dc.relation == LayoutRelation::Equal) {
                            v_acc.has_center = true;
                            v_acc.req_center = val;
                        }
                        break;
                    case LayoutAttr::NotAnAttribute:
                    default:
                        break;
                }
            }

            double new_x = old_frame.x;
            double new_w = old_frame.w;
            double new_y = old_frame.y;
            double new_h = old_frame.h;

            solve_axis(h_acc, old_frame.x, old_frame.w, new_x, new_w);
            solve_axis(v_acc, old_frame.y, old_frame.h, new_y, new_h);

            v->frame = {new_x, new_y, new_w, new_h};

            double delta = std::max({std::fabs(new_x - old_frame.x),
                                     std::fabs(new_y - old_frame.y),
                                     std::fabs(new_w - old_frame.w),
                                     std::fabs(new_h - old_frame.h)});
            if (delta > max_delta) max_delta = delta;
        }

        if (max_delta < 1e-6) break;
    }

    // 若求解改变了 UIStackView 或其安排子视图的尺寸，自动刷新对应 UIStackView 弹性排版
    std::unordered_set<const BirViewObj*> stack_visited;
    for (BirViewObj* v : target_views) {
        if (g_stack_states.find(v) != g_stack_states.end()) {
            layout_stack_view_locked(v, stack_visited);
        }
        auto pit = parent_of.find(v);
        if (pit != parent_of.end()) {
            auto* parent_v = const_cast<BirViewObj*>(pit->second);
            if (g_stack_states.find(parent_v) != g_stack_states.end()) {
                layout_stack_view_locked(parent_v, stack_visited);
            }
        }
    }
}

void add_active_constraint_locked(void* cptr) {
    if (!cptr) return;
    for (void* existing : g_active_constraints) {
        if (existing == cptr) return;
    }
    g_active_constraints.push_back(cptr);
}

void remove_active_constraint_locked(void* cptr) {
    if (!cptr) return;
    g_active_constraints.erase(
        std::remove(g_active_constraints.begin(), g_active_constraints.end(), cptr),
        g_active_constraints.end());
}

// ============================================================================
// NSLayoutAnchor 实现
// ============================================================================
void* make_constraint_obj(BirViewObj* item1, LayoutAttr attr1,
                          BirViewObj* item2, LayoutAttr attr2,
                          LayoutRelation rel, double multiplier, double constant) {
    if (!g_constraint_cls) return nullptr;
    void* obj = objc_alloc_object(g_constraint_cls);
    if (!obj) return nullptr;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    LayoutConstraintState& st = g_constraint_states[obj];
    st.first_item = item1;
    st.first_attr = attr1;
    st.second_item = item2;
    st.second_attr = attr2;
    st.relation = rel;
    st.multiplier = multiplier;
    st.constant = constant;
    st.priority = 1000.0f;
    st.active = false;
    return obj;
}

void* make_constraint_from_anchors(void* self_anchor, void* other_anchor,
                                   LayoutRelation rel, double multiplier, double constant) {
    if (!self_anchor) return nullptr;
    LayoutAnchorState a1{};
    LayoutAnchorState a2{};
    bool has_a1 = false;
    bool has_a2 = false;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto it1 = g_anchor_states.find(self_anchor);
        if (it1 != g_anchor_states.end()) {
            a1 = it1->second;
            has_a1 = true;
        }
        if (other_anchor) {
            auto it2 = g_anchor_states.find(other_anchor);
            if (it2 != g_anchor_states.end()) {
                a2 = it2->second;
                has_a2 = true;
            }
        }
    }
    if (!has_a1) return nullptr;
    return make_constraint_obj(a1.view, a1.attr,
                               has_a2 ? a2.view : nullptr,
                               has_a2 ? a2.attr : LayoutAttr::NotAnAttribute,
                               rel, multiplier, constant);
}

void* imp_Anchor_alloc(void* cls, const char*) {
    ObjcClass* c = cls ? static_cast<ObjcClass*>(cls) : g_anchor_cls;
    return objc_alloc_object(c);
}

void* imp_Anchor_init(void* self, const char*) {
    return self;
}

void* imp_Anchor_new(void* cls, const char*) {
    void* obj = imp_Anchor_alloc(cls, "alloc");
    return obj ? imp_Anchor_init(obj, "init") : nullptr;
}

void* imp_Anchor_equalToConstant(void* self, const char*, double constant) {
    return make_constraint_from_anchors(self, nullptr, LayoutRelation::Equal, 1.0, constant);
}

void* imp_Anchor_equalToAnchor(void* self, const char*, void* other_anchor) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::Equal, 1.0, 0.0);
}

void* imp_Anchor_equalToAnchorConstant(void* self, const char*, void* other_anchor, double constant) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::Equal, 1.0, constant);
}

void* imp_Anchor_equalToAnchorMult(void* self, const char*, void* other_anchor, double mult) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::Equal, mult, 0.0);
}

void* imp_Anchor_equalToAnchorMultConst(void* self, const char*, void* other_anchor, double mult, double constant) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::Equal, mult, constant);
}

void* imp_Anchor_gteConstant(void* self, const char*, double constant) {
    return make_constraint_from_anchors(self, nullptr, LayoutRelation::GreaterThanOrEqual, 1.0, constant);
}

void* imp_Anchor_lteConstant(void* self, const char*, double constant) {
    return make_constraint_from_anchors(self, nullptr, LayoutRelation::LessThanOrEqual, 1.0, constant);
}

void* imp_Anchor_gteAnchor(void* self, const char*, void* other_anchor) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::GreaterThanOrEqual, 1.0, 0.0);
}

void* imp_Anchor_gteAnchorConstant(void* self, const char*, void* other_anchor, double constant) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::GreaterThanOrEqual, 1.0, constant);
}

void* imp_Anchor_lteAnchor(void* self, const char*, void* other_anchor) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::LessThanOrEqual, 1.0, 0.0);
}

void* imp_Anchor_lteAnchorConstant(void* self, const char*, void* other_anchor, double constant) {
    return make_constraint_from_anchors(self, other_anchor, LayoutRelation::LessThanOrEqual, 1.0, constant);
}

// ============================================================================
// NSLayoutConstraint 实现
// ============================================================================
void* imp_Constraint_alloc(void* cls, const char*) {
    ObjcClass* c = cls ? static_cast<ObjcClass*>(cls) : g_constraint_cls;
    return objc_alloc_object(c);
}

void* imp_Constraint_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    (void)g_constraint_states[self];
    return self;
}

void* imp_Constraint_new(void* cls, const char*) {
    void* obj = imp_Constraint_alloc(cls, "alloc");
    return obj ? imp_Constraint_init(obj, "init") : nullptr;
}

void* imp_Constraint_withItem(void*, const char*,
                              void* item1, int64_t attr1, int64_t rel,
                              void* item2, int64_t attr2,
                              double multiplier, double constant) {
    return make_constraint_obj(static_cast<BirViewObj*>(item1),
                               darwin_layout_attr_to_enum(attr1),
                               static_cast<BirViewObj*>(item2),
                               darwin_layout_attr_to_enum(attr2),
                               darwin_relation_to_enum(rel),
                               multiplier,
                               constant);
}

void imp_Constraint_activateConstraints(void*, const char*, void* ns_array) {
    std::vector<void*> list = read_nsarray_elements(ns_array);
    if (list.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        for (void* cptr : list) {
            if (!cptr) continue;
            auto it = g_constraint_states.find(cptr);
            if (it == g_constraint_states.end()) continue;
            it->second.active = true;
            add_active_constraint_locked(cptr);
        }
        solve_active_constraints_locked();
    }
    mark_uikit_dirty();
}

void imp_Constraint_deactivateConstraints(void*, const char*, void* ns_array) {
    std::vector<void*> list = read_nsarray_elements(ns_array);
    if (list.empty()) return;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        for (void* cptr : list) {
            if (!cptr) continue;
            auto it = g_constraint_states.find(cptr);
            if (it != g_constraint_states.end()) {
                it->second.active = false;
            }
            remove_active_constraint_locked(cptr);
        }
        solve_active_constraints_locked();
    }
    mark_uikit_dirty();
}

void imp_Constraint_setActive(void* self, const char*, int active) {
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto& st = g_constraint_states[self];
        st.active = (active != 0);
        if (st.active) {
            add_active_constraint_locked(self);
        } else {
            remove_active_constraint_locked(self);
        }
        solve_active_constraints_locked();
    }
    mark_uikit_dirty();
}

int imp_Constraint_isActive(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_constraint_states.find(self);
    return (it != g_constraint_states.end() && it->second.active) ? 1 : 0;
}

double imp_Constraint_constant(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_constraint_states.find(self);
    return (it != g_constraint_states.end()) ? it->second.constant : 0.0;
}

void imp_Constraint_setConstant(void* self, const char*, double constant) {
    if (!self) return;
    bool need_dirty = false;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto& st = g_constraint_states[self];
        st.constant = constant;
        if (st.active) {
            solve_active_constraints_locked();
            need_dirty = true;
        }
    }
    if (need_dirty) mark_uikit_dirty();
}

double imp_Constraint_multiplier(void* self, const char*) {
    if (!self) return 1.0;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_constraint_states.find(self);
    return (it != g_constraint_states.end()) ? it->second.multiplier : 1.0;
}

void* imp_Constraint_firstItem(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_constraint_states.find(self);
    return (it != g_constraint_states.end()) ? it->second.first_item : nullptr;
}

void* imp_Constraint_secondItem(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_constraint_states.find(self);
    return (it != g_constraint_states.end()) ? it->second.second_item : nullptr;
}

float imp_Constraint_priority(void* self, const char*) {
    if (!self) return 1000.0f;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_constraint_states.find(self);
    return (it != g_constraint_states.end()) ? it->second.priority : 1000.0f;
}

void imp_Constraint_setPriority(void* self, const char*, float priority) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    g_constraint_states[self].priority = priority;
}

// ============================================================================
// UIView Auto Layout 锚点与布局辅助方法
// ============================================================================
ObjcClass* anchor_class_for_attr(LayoutAttr attr) {
    switch (attr) {
        case LayoutAttr::Leading:
        case LayoutAttr::Trailing:
        case LayoutAttr::Left:
        case LayoutAttr::Right:
        case LayoutAttr::CenterX:
            return g_x_anchor_cls ? g_x_anchor_cls : g_anchor_cls;
        case LayoutAttr::Top:
        case LayoutAttr::Bottom:
        case LayoutAttr::CenterY:
            return g_y_anchor_cls ? g_y_anchor_cls : g_anchor_cls;
        case LayoutAttr::Width:
        case LayoutAttr::Height:
            return g_dim_anchor_cls ? g_dim_anchor_cls : g_anchor_cls;
        case LayoutAttr::NotAnAttribute:
        default:
            return g_anchor_cls;
    }
}

void* get_or_create_view_anchor(void* self, LayoutAttr attr) {
    if (!self) return nullptr;
    const size_t slot = anchor_slot_index(attr);
    if (slot >= kAnchorSlotCount) return nullptr;

    auto* view = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto it = g_view_al_states.find(view);
        if (it != g_view_al_states.end() && it->second.anchors[slot]) {
            return it->second.anchors[slot];
        }
    }

    ObjcClass* acls = anchor_class_for_attr(attr);
    if (!acls) return nullptr;
    void* anchor = objc_alloc_object(acls);
    if (!anchor) return nullptr;

    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto& vst = g_view_al_states[view];
    if (vst.anchors[slot]) {
        return vst.anchors[slot];
    }
    vst.anchors[slot] = anchor;
    g_anchor_states[anchor] = LayoutAnchorState{view, attr};
    return anchor;
}

void imp_UIView_setTranslatesAutoresizing(void* self, const char*, int flag) {
    if (!self) return;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    g_view_al_states[static_cast<BirViewObj*>(self)].translates_autoresizing_mask = (flag != 0);
}

int imp_UIView_translatesAutoresizing(void* self, const char*) {
    if (!self) return 1;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_view_al_states.find(static_cast<BirViewObj*>(self));
    return (it == g_view_al_states.end() || it->second.translates_autoresizing_mask) ? 1 : 0;
}

void* imp_UIView_leadingAnchor(void* self, const char*)  { return get_or_create_view_anchor(self, LayoutAttr::Leading); }
void* imp_UIView_trailingAnchor(void* self, const char*) { return get_or_create_view_anchor(self, LayoutAttr::Trailing); }
void* imp_UIView_leftAnchor(void* self, const char*)     { return get_or_create_view_anchor(self, LayoutAttr::Left); }
void* imp_UIView_rightAnchor(void* self, const char*)    { return get_or_create_view_anchor(self, LayoutAttr::Right); }
void* imp_UIView_topAnchor(void* self, const char*)      { return get_or_create_view_anchor(self, LayoutAttr::Top); }
void* imp_UIView_bottomAnchor(void* self, const char*)   { return get_or_create_view_anchor(self, LayoutAttr::Bottom); }
void* imp_UIView_widthAnchor(void* self, const char*)    { return get_or_create_view_anchor(self, LayoutAttr::Width); }
void* imp_UIView_heightAnchor(void* self, const char*)   { return get_or_create_view_anchor(self, LayoutAttr::Height); }
void* imp_UIView_centerXAnchor(void* self, const char*)  { return get_or_create_view_anchor(self, LayoutAttr::CenterX); }
void* imp_UIView_centerYAnchor(void* self, const char*)  { return get_or_create_view_anchor(self, LayoutAttr::CenterY); }

void imp_UIView_layoutSubviews(void* self, const char*) {
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        g_view_al_states[static_cast<BirViewObj*>(self)].needs_layout = false;
        solve_active_constraints_locked();
    }
    mark_uikit_dirty();
}

void imp_UIView_setNeedsLayout(void* self, const char*) {
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        g_view_al_states[static_cast<BirViewObj*>(self)].needs_layout = true;
    }
    mark_uikit_dirty();
}

void imp_UIView_layoutIfNeeded(void* self, const char*) {
    if (!self) return;
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        solve_active_constraints_locked();
    }
    if (void* ls_imp = bir_objc_lookup_imp(self, "layoutSubviews")) {
        reinterpret_cast<void (*)(void*, const char*)>(ls_imp)(self, "layoutSubviews");
    }
}

// ============================================================================
// UIStackView（UIView 子类）实现
// ============================================================================
void ensure_in_subviews(BirViewObj* parent, BirViewObj* child) {
    if (!parent || !child) return;
    for (const BirViewObj* existing : parent->subviews) {
        if (existing == child) return;
    }
    parent->subviews.push_back(child);
}

void* imp_StackView_alloc(void* cls, const char*) {
    auto* v = new BirViewObj();
    v->hdr.isa = cls ? static_cast<ObjcClass*>(cls) : g_stack_view_cls;
    v->hdr.refcount = 1;
    v->hdr.kind = 3;
    v->bg_rgba = 0x00000000u;
    return v;
}

void* imp_StackView_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    (void)g_stack_states[static_cast<BirViewObj*>(self)];
    return self;
}

void* imp_StackView_new(void* cls, const char*) {
    void* obj = imp_StackView_alloc(cls, "alloc");
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        return reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return imp_StackView_init(obj, "init");
}

void* imp_StackView_initWithFrame(void* self, const char*, double x, double y, double w, double h) {
    if (!self) return nullptr;
    auto* v = static_cast<BirViewObj*>(self);
    v->frame = {x, y, w, h};
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        (void)g_stack_states[v];
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(v, visited);
    }
    mark_uikit_dirty();
    return v;
}

void imp_StackView_setFrame(void* self, const char*, double x, double y, double w, double h) {
    (void)imp_StackView_initWithFrame(self, "setFrame:", x, y, w, h);
}

void* imp_StackView_initWithArrangedSubviews(void* self, const char*, void* ns_array) {
    if (!self) return nullptr;
    auto* stack = static_cast<BirViewObj*>(self);
    std::vector<void*> raw = read_nsarray_elements(ns_array);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        StackViewState& st = g_stack_states[stack];
        st.arranged_subviews.clear();
        st.auto_sized_w.clear();
        st.auto_sized_h.clear();
        for (void* elem : raw) {
            auto* sv = static_cast<BirViewObj*>(elem);
            if (!sv) continue;
            bool dup = false;
            for (const BirViewObj* ex : st.arranged_subviews) {
                if (ex == sv) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                st.arranged_subviews.push_back(sv);
                ensure_in_subviews(stack, sv);
            }
        }
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
    return stack;
}

void imp_StackView_addArrangedSubview(void* self, const char*, void* subview) {
    if (!self || !subview) return;
    auto* stack = static_cast<BirViewObj*>(self);
    auto* sv = static_cast<BirViewObj*>(subview);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        StackViewState& st = g_stack_states[stack];
        bool dup = false;
        for (const BirViewObj* ex : st.arranged_subviews) {
            if (ex == sv) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            st.arranged_subviews.push_back(sv);
        }
        ensure_in_subviews(stack, sv);
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
}

void imp_StackView_removeArrangedSubview(void* self, const char*, void* subview) {
    if (!self || !subview) return;
    auto* stack = static_cast<BirViewObj*>(self);
    auto* sv = static_cast<BirViewObj*>(subview);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto it = g_stack_states.find(stack);
        if (it != g_stack_states.end()) {
            auto& arr = it->second.arranged_subviews;
            arr.erase(std::remove(arr.begin(), arr.end(), sv), arr.end());
            it->second.auto_sized_w.erase(sv);
            it->second.auto_sized_h.erase(sv);
            std::unordered_set<const BirViewObj*> visited;
            layout_stack_view_locked(stack, visited);
        }
    }
    mark_uikit_dirty();
}

void imp_StackView_insertArrangedSubviewAtIndex(void* self, const char*, void* subview, uint64_t idx) {
    if (!self || !subview) return;
    auto* stack = static_cast<BirViewObj*>(self);
    auto* sv = static_cast<BirViewObj*>(subview);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        StackViewState& st = g_stack_states[stack];
        st.arranged_subviews.erase(
            std::remove(st.arranged_subviews.begin(), st.arranged_subviews.end(), sv),
            st.arranged_subviews.end());
        size_t pos = (idx > st.arranged_subviews.size()) ? st.arranged_subviews.size() : static_cast<size_t>(idx);
        st.arranged_subviews.insert(st.arranged_subviews.begin() + static_cast<ptrdiff_t>(pos), sv);
        ensure_in_subviews(stack, sv);
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
}

void* imp_StackView_arrangedSubviews(void* self, const char*) {
    std::vector<void*> snapshot;
    if (self) {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto it = g_stack_states.find(static_cast<BirViewObj*>(self));
        if (it != g_stack_states.end()) {
            snapshot.reserve(it->second.arranged_subviews.size());
            for (BirViewObj* sv : it->second.arranged_subviews) {
                snapshot.push_back(sv);
            }
        }
    }
    return make_nsarray_from_vec(snapshot);
}

void imp_StackView_setAxis(void* self, const char*, int64_t axis) {
    if (!self) return;
    auto* stack = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto& st = g_stack_states[stack];
        st.axis = (axis != 0) ? 1 : 0;
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
}

int64_t imp_StackView_axis(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_stack_states.find(static_cast<BirViewObj*>(self));
    return (it != g_stack_states.end()) ? it->second.axis : 0;
}

void imp_StackView_setSpacing(void* self, const char*, double spacing) {
    if (!self) return;
    auto* stack = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto& st = g_stack_states[stack];
        st.spacing = std::isfinite(spacing) ? spacing : 0.0;
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
}

double imp_StackView_spacing(void* self, const char*) {
    if (!self) return 0.0;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_stack_states.find(static_cast<BirViewObj*>(self));
    return (it != g_stack_states.end()) ? it->second.spacing : 0.0;
}

void imp_StackView_setDistribution(void* self, const char*, int64_t dist) {
    if (!self) return;
    auto* stack = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto& st = g_stack_states[stack];
        st.distribution = dist;
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
}

int64_t imp_StackView_distribution(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_stack_states.find(static_cast<BirViewObj*>(self));
    return (it != g_stack_states.end()) ? it->second.distribution : 0;
}

void imp_StackView_setAlignment(void* self, const char*, int64_t align) {
    if (!self) return;
    auto* stack = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto& st = g_stack_states[stack];
        st.alignment = align;
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
}

int64_t imp_StackView_alignment(void* self, const char*) {
    if (!self) return 0;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    auto it = g_stack_states.find(static_cast<BirViewObj*>(self));
    return (it != g_stack_states.end()) ? it->second.alignment : 0;
}

void imp_StackView_layoutSubviews(void* self, const char*) {
    if (!self) return;
    auto* stack = static_cast<BirViewObj*>(self);
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        g_view_al_states[stack].needs_layout = false;
        solve_active_constraints_locked();
        std::unordered_set<const BirViewObj*> visited;
        layout_stack_view_locked(stack, visited);
    }
    mark_uikit_dirty();
}

// ============================================================================
// UIStoryboard 实现
// ============================================================================
bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

ObjcClass* find_registered_vc_subclass(const std::string& candidate, ObjcClass* vc_base) {
    if (candidate.empty() || !vc_base) return nullptr;
    ObjcClass* cls = get_cls(candidate.c_str());
    if (cls && is_subclass_of(cls, vc_base)) return cls;
    return nullptr;
}

ObjcClass* resolve_vc_class_for_identifier(const std::string& ident, ObjcClass* vc_base) {
    if (!vc_base) return nullptr;
    if (!ident.empty()) {
        if (ObjcClass* exact = find_registered_vc_subclass(ident, vc_base)) return exact;

        // 兼容带模块前缀的 Swift 类名（如 AppModule.DetailViewController）
        size_t dot = ident.find_last_of('.');
        std::string bare = (dot != std::string::npos && dot + 1 < ident.size()) ? ident.substr(dot + 1) : ident;
        if (bare != ident) {
            if (ObjcClass* bare_exact = find_registered_vc_subclass(bare, vc_base)) return bare_exact;
        }

        if (!ends_with(bare, "ViewController")) {
            if (ObjcClass* with_vc = find_registered_vc_subclass(bare + "ViewController", vc_base)) return with_vc;
        }
        if (!ends_with(bare, "VC")) {
            if (ObjcClass* with_short = find_registered_vc_subclass(bare + "VC", vc_base)) return with_short;
        }
    }
    return vc_base;
}

void* instantiate_vc_class(ObjcClass* target_cls) {
    if (!target_cls) return nullptr;
    void* obj = nullptr;
    if (void* alloc_imp = bir_objc_lookup_imp(target_cls, "alloc")) {
        obj = reinterpret_cast<void* (*)(void*, const char*)>(alloc_imp)(target_cls, "alloc");
    } else {
        obj = objc_alloc_object(target_cls);
    }
    if (!obj) return nullptr;
    if (void* init_imp = bir_objc_lookup_imp(obj, "init")) {
        obj = reinterpret_cast<void* (*)(void*, const char*)>(init_imp)(obj, "init");
    }
    return obj;
}

void* imp_Storyboard_alloc(void* cls, const char*) {
    ObjcClass* c = cls ? static_cast<ObjcClass*>(cls) : g_storyboard_cls;
    return objc_alloc_object(c);
}

void* imp_Storyboard_init(void* self, const char*) {
    if (!self) return nullptr;
    std::lock_guard<std::mutex> lk(g_autolayout_mu);
    (void)g_storyboard_states[self];
    return self;
}

void* imp_Storyboard_new(void* cls, const char*) {
    void* obj = imp_Storyboard_alloc(cls, "alloc");
    return obj ? imp_Storyboard_init(obj, "init") : nullptr;
}

void* imp_Storyboard_withNameBundle(void* cls, const char*, void* ns_name, void* bundle) {
    ObjcClass* c = cls ? static_cast<ObjcClass*>(cls) : g_storyboard_cls;
    void* sb = objc_alloc_object(c);
    if (!sb) return nullptr;
    std::string nm = ns_name ? nsstring_to_cstr(ns_name) : "";
    {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto& st = g_storyboard_states[sb];
        st.name = std::move(nm);
        st.bundle = bundle;
    }
    return sb;
}

void* imp_Storyboard_instantiateInitialVC(void* self, const char*) {
    ObjcClass* vc_base = get_cls("UIViewController");
    if (!vc_base) return nullptr;

    std::string sb_name;
    if (self) {
        std::lock_guard<std::mutex> lk(g_autolayout_mu);
        auto it = g_storyboard_states.find(self);
        if (it != g_storyboard_states.end()) sb_name = it->second.name;
    }

    ObjcClass* target = nullptr;
    if (!sb_name.empty()) {
        ObjcClass* by_name = resolve_vc_class_for_identifier(sb_name, vc_base);
        if (by_name && by_name != vc_base) target = by_name;
    }
    if (!target) {
        if (ObjcClass* default_app_vc = find_registered_vc_subclass("ViewController", vc_base)) {
            target = default_app_vc;
        }
    }
    if (!target) target = vc_base;
    return instantiate_vc_class(target);
}

void* imp_Storyboard_instantiateVCWithIdent(void* self, const char*, void* ns_ident) {
    (void)self;
    ObjcClass* vc_base = get_cls("UIViewController");
    if (!vc_base) return nullptr;

    std::string ident = ns_ident ? nsstring_to_cstr(ns_ident) : "";
    ObjcClass* target = resolve_vc_class_for_identifier(ident, vc_base);
    return instantiate_vc_class(target ? target : vc_base);
}

} // namespace

void register_uikit_autolayout_classes() {
    auto* nsObj = objc_register_builtin_class("NSObject", nullptr);
    auto* resp  = objc_register_builtin_class("UIResponder", nsObj);
    auto* view  = objc_register_builtin_class("UIView", resp);
    (void)objc_register_builtin_class("UIViewController", resp);

    // 1. NSLayoutAnchor 及其 X/Y/Dimension 子类
    g_anchor_cls = objc_register_builtin_class("NSLayoutAnchor", nsObj);
    objc_add_class_method(g_anchor_cls, "alloc", reinterpret_cast<void*>(imp_Anchor_alloc));
    objc_add_class_method(g_anchor_cls, "new", reinterpret_cast<void*>(imp_Anchor_new));
    objc_add_instance_method(g_anchor_cls, "init", reinterpret_cast<void*>(imp_Anchor_init));
    objc_add_instance_method(g_anchor_cls, "constraintEqualToConstant:",
                             reinterpret_cast<void*>(imp_Anchor_equalToConstant));
    objc_add_instance_method(g_anchor_cls, "constraintEqualToAnchor:",
                             reinterpret_cast<void*>(imp_Anchor_equalToAnchor));
    objc_add_instance_method(g_anchor_cls, "constraintEqualToAnchor:constant:",
                             reinterpret_cast<void*>(imp_Anchor_equalToAnchorConstant));
    objc_add_instance_method(g_anchor_cls, "constraintEqualToAnchor:multiplier:",
                             reinterpret_cast<void*>(imp_Anchor_equalToAnchorMult));
    objc_add_instance_method(g_anchor_cls, "constraintEqualToAnchor:multiplier:constant:",
                             reinterpret_cast<void*>(imp_Anchor_equalToAnchorMultConst));
    objc_add_instance_method(g_anchor_cls, "constraintGreaterThanOrEqualToConstant:",
                             reinterpret_cast<void*>(imp_Anchor_gteConstant));
    objc_add_instance_method(g_anchor_cls, "constraintLessThanOrEqualToConstant:",
                             reinterpret_cast<void*>(imp_Anchor_lteConstant));
    objc_add_instance_method(g_anchor_cls, "constraintGreaterThanOrEqualToAnchor:",
                             reinterpret_cast<void*>(imp_Anchor_gteAnchor));
    objc_add_instance_method(g_anchor_cls, "constraintGreaterThanOrEqualToAnchor:constant:",
                             reinterpret_cast<void*>(imp_Anchor_gteAnchorConstant));
    objc_add_instance_method(g_anchor_cls, "constraintLessThanOrEqualToAnchor:",
                             reinterpret_cast<void*>(imp_Anchor_lteAnchor));
    objc_add_instance_method(g_anchor_cls, "constraintLessThanOrEqualToAnchor:constant:",
                             reinterpret_cast<void*>(imp_Anchor_lteAnchorConstant));

    g_x_anchor_cls   = objc_register_builtin_class("NSLayoutXAxisAnchor", g_anchor_cls);
    g_y_anchor_cls   = objc_register_builtin_class("NSLayoutYAxisAnchor", g_anchor_cls);
    g_dim_anchor_cls = objc_register_builtin_class("NSLayoutDimension", g_anchor_cls);

    // 2. NSLayoutConstraint
    g_constraint_cls = objc_register_builtin_class("NSLayoutConstraint", nsObj);
    objc_add_class_method(g_constraint_cls, "alloc", reinterpret_cast<void*>(imp_Constraint_alloc));
    objc_add_class_method(g_constraint_cls, "new", reinterpret_cast<void*>(imp_Constraint_new));
    objc_add_class_method(g_constraint_cls, "activateConstraints:",
                          reinterpret_cast<void*>(imp_Constraint_activateConstraints));
    objc_add_class_method(g_constraint_cls, "deactivateConstraints:",
                          reinterpret_cast<void*>(imp_Constraint_deactivateConstraints));
    objc_add_class_method(g_constraint_cls, "constraintWithItem:attribute:relatedBy:toItem:attribute:multiplier:constant:",
                          reinterpret_cast<void*>(imp_Constraint_withItem));
    objc_add_instance_method(g_constraint_cls, "init", reinterpret_cast<void*>(imp_Constraint_init));
    objc_add_instance_method(g_constraint_cls, "setActive:", reinterpret_cast<void*>(imp_Constraint_setActive));
    objc_add_instance_method(g_constraint_cls, "isActive", reinterpret_cast<void*>(imp_Constraint_isActive));
    objc_add_instance_method(g_constraint_cls, "active", reinterpret_cast<void*>(imp_Constraint_isActive));
    objc_add_instance_method(g_constraint_cls, "constant", reinterpret_cast<void*>(imp_Constraint_constant));
    objc_add_instance_method(g_constraint_cls, "setConstant:", reinterpret_cast<void*>(imp_Constraint_setConstant));
    objc_add_instance_method(g_constraint_cls, "multiplier", reinterpret_cast<void*>(imp_Constraint_multiplier));
    objc_add_instance_method(g_constraint_cls, "firstItem", reinterpret_cast<void*>(imp_Constraint_firstItem));
    objc_add_instance_method(g_constraint_cls, "secondItem", reinterpret_cast<void*>(imp_Constraint_secondItem));
    objc_add_instance_method(g_constraint_cls, "priority", reinterpret_cast<void*>(imp_Constraint_priority));
    objc_add_instance_method(g_constraint_cls, "setPriority:", reinterpret_cast<void*>(imp_Constraint_setPriority));

    // 3. UIView Auto Layout 锚点与布局辅助方法挂载
    objc_add_instance_method(view, "setTranslatesAutoresizingMaskIntoConstraints:",
                             reinterpret_cast<void*>(imp_UIView_setTranslatesAutoresizing));
    objc_add_instance_method(view, "translatesAutoresizingMaskIntoConstraints",
                             reinterpret_cast<void*>(imp_UIView_translatesAutoresizing));
    objc_add_instance_method(view, "leadingAnchor",  reinterpret_cast<void*>(imp_UIView_leadingAnchor));
    objc_add_instance_method(view, "trailingAnchor", reinterpret_cast<void*>(imp_UIView_trailingAnchor));
    objc_add_instance_method(view, "leftAnchor",     reinterpret_cast<void*>(imp_UIView_leftAnchor));
    objc_add_instance_method(view, "rightAnchor",    reinterpret_cast<void*>(imp_UIView_rightAnchor));
    objc_add_instance_method(view, "topAnchor",      reinterpret_cast<void*>(imp_UIView_topAnchor));
    objc_add_instance_method(view, "bottomAnchor",   reinterpret_cast<void*>(imp_UIView_bottomAnchor));
    objc_add_instance_method(view, "widthAnchor",    reinterpret_cast<void*>(imp_UIView_widthAnchor));
    objc_add_instance_method(view, "heightAnchor",   reinterpret_cast<void*>(imp_UIView_heightAnchor));
    objc_add_instance_method(view, "centerXAnchor",  reinterpret_cast<void*>(imp_UIView_centerXAnchor));
    objc_add_instance_method(view, "centerYAnchor",  reinterpret_cast<void*>(imp_UIView_centerYAnchor));
    objc_add_instance_method(view, "layoutSubviews", reinterpret_cast<void*>(imp_UIView_layoutSubviews));
    objc_add_instance_method(view, "setNeedsLayout", reinterpret_cast<void*>(imp_UIView_setNeedsLayout));
    objc_add_instance_method(view, "layoutIfNeeded", reinterpret_cast<void*>(imp_UIView_layoutIfNeeded));

    // 4. UIStackView（UIView 子类）
    g_stack_view_cls = objc_register_builtin_class("UIStackView", view);
    objc_add_class_method(g_stack_view_cls, "alloc", reinterpret_cast<void*>(imp_StackView_alloc));
    objc_add_class_method(g_stack_view_cls, "new", reinterpret_cast<void*>(imp_StackView_new));
    objc_add_instance_method(g_stack_view_cls, "init", reinterpret_cast<void*>(imp_StackView_init));
    objc_add_instance_method(g_stack_view_cls, "initWithFrame:",
                             reinterpret_cast<void*>(imp_StackView_initWithFrame));
    objc_add_instance_method(g_stack_view_cls, "setFrame:",
                             reinterpret_cast<void*>(imp_StackView_setFrame));
    objc_add_instance_method(g_stack_view_cls, "initWithArrangedSubviews:",
                             reinterpret_cast<void*>(imp_StackView_initWithArrangedSubviews));
    objc_add_instance_method(g_stack_view_cls, "addArrangedSubview:",
                             reinterpret_cast<void*>(imp_StackView_addArrangedSubview));
    objc_add_instance_method(g_stack_view_cls, "removeArrangedSubview:",
                             reinterpret_cast<void*>(imp_StackView_removeArrangedSubview));
    objc_add_instance_method(g_stack_view_cls, "insertArrangedSubview:atIndex:",
                             reinterpret_cast<void*>(imp_StackView_insertArrangedSubviewAtIndex));
    objc_add_instance_method(g_stack_view_cls, "arrangedSubviews",
                             reinterpret_cast<void*>(imp_StackView_arrangedSubviews));
    objc_add_instance_method(g_stack_view_cls, "setAxis:", reinterpret_cast<void*>(imp_StackView_setAxis));
    objc_add_instance_method(g_stack_view_cls, "axis", reinterpret_cast<void*>(imp_StackView_axis));
    objc_add_instance_method(g_stack_view_cls, "setSpacing:", reinterpret_cast<void*>(imp_StackView_setSpacing));
    objc_add_instance_method(g_stack_view_cls, "spacing", reinterpret_cast<void*>(imp_StackView_spacing));
    objc_add_instance_method(g_stack_view_cls, "setDistribution:",
                             reinterpret_cast<void*>(imp_StackView_setDistribution));
    objc_add_instance_method(g_stack_view_cls, "distribution",
                             reinterpret_cast<void*>(imp_StackView_distribution));
    objc_add_instance_method(g_stack_view_cls, "setAlignment:",
                             reinterpret_cast<void*>(imp_StackView_setAlignment));
    objc_add_instance_method(g_stack_view_cls, "alignment",
                             reinterpret_cast<void*>(imp_StackView_alignment));
    objc_add_instance_method(g_stack_view_cls, "layoutSubviews",
                             reinterpret_cast<void*>(imp_StackView_layoutSubviews));

    // 5. UIStoryboard
    g_storyboard_cls = objc_register_builtin_class("UIStoryboard", nsObj);
    objc_add_class_method(g_storyboard_cls, "alloc", reinterpret_cast<void*>(imp_Storyboard_alloc));
    objc_add_class_method(g_storyboard_cls, "new", reinterpret_cast<void*>(imp_Storyboard_new));
    objc_add_class_method(g_storyboard_cls, "storyboardWithName:bundle:",
                          reinterpret_cast<void*>(imp_Storyboard_withNameBundle));
    objc_add_instance_method(g_storyboard_cls, "init", reinterpret_cast<void*>(imp_Storyboard_init));
    objc_add_instance_method(g_storyboard_cls, "instantiateInitialViewController",
                             reinterpret_cast<void*>(imp_Storyboard_instantiateInitialVC));
    objc_add_instance_method(g_storyboard_cls, "instantiateViewControllerWithIdentifier:",
                             reinterpret_cast<void*>(imp_Storyboard_instantiateVCWithIdent));
}

} // namespace bir
