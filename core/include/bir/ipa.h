// 纯 C++20 .ipa 解包、安装与虚拟空间容器管理接口（零 Java 依赖）
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace bir {

// 纯 C++20 RFC 1951 裸 Deflate 解压（用于 ZIP/IPA DEFLATED 条目与 Apple CgBI IDAT）
bool inflate_raw_deflate(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out, size_t max_out = 128u << 20);

struct InstalledIpaMeta {
    std::string bundle_id;
    std::string label;
    std::string executable;
    std::string app_dir;
    std::string version;
    std::string min_ios;
    std::string data_uuid;
    std::string macho_host_path;
    std::string icon_host_path;
    bool is_arm64e = false;
};

bool install_ipa_into_space(
    const std::string& base_dir,
    const std::string& space_id,
    const std::string& ipa_path,
    InstalledIpaMeta& out_meta,
    std::string& err);

// 分阶段安装进度（Android JNI / CLI 可用）
struct IpaInstallProgress {
    int percent = 0;
    int stage = 0;
    int stage_count = 6;
    std::string detail;
    std::string error_code;
};
using IpaInstallProgressCallback = void (*)(const IpaInstallProgress& progress, void* user);

bool install_ipa_into_space_ex(
    const std::string& base_dir,
    const std::string& space_id,
    const std::string& ipa_path,
    InstalledIpaMeta& out_meta,
    std::string& err,
    std::string& err_code,
    IpaInstallProgressCallback cb = nullptr,
    void* user = nullptr);

std::vector<InstalledIpaMeta> list_space_apps(const std::string& base_dir, const std::string& space_id);
bool clear_space_app_data(const std::string& base_dir, const std::string& space_id, const std::string& bundle_id);
bool uninstall_space_app(const std::string& base_dir, const std::string& space_id, const std::string& bundle_id);

} // namespace bir
