// Berry IPA Runtime 自动化调试桥（结构化 UI 树快照）
#pragma once
#include <string>

namespace bir {

struct BirViewObj;

// 直接遍历当前 key window 生成结构化 JSON（调用方需确保无并发 UI 变更；单测/刷新线程使用）
std::string uikit_dump_tree_json();

// 由运行时主循环在 UI 变更后调用：在 UI 线程内生成并缓存 JSON 快照（线程安全读取）
void uikit_cache_tree_snapshot();

// 自动化控制线程读取最近缓存快照；无缓存时返回空树 JSON
std::string uikit_cached_tree_json();

// 视图是否绑定了点击目标动作（实现位于 uikit.cc）
bool uikit_view_has_actions(const BirViewObj* v);

} // namespace bir
