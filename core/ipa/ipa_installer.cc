// 纯 C++20 .ipa 安装器与虚拟空间容器管理（零 Java 逻辑，直接被 CLI 与 Android JNI 调用）
#include "bir/cgbi.h"
#include "bir/ipa.h"
#include "bir/macho.h"
#include "bir/plist.h"
#include "bir/zip.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <fstream>
#include <sstream>

namespace bir {
namespace {

bool mkdir_p(const std::string& path) {
    if (path.empty()) return false;
    std::string cur = path;
    for (size_t i = 1; i < cur.size(); i++) {
        if (cur[i] == '/') {
            cur[i] = '\0';
            mkdir(cur.c_str(), 0755);
            cur[i] = '/';
        }
    }
    return mkdir(cur.c_str(), 0755) == 0 || access(cur.c_str(), F_OK) == 0;
}

void remove_rf(const std::string& path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR* d = opendir(path.c_str());
        if (d) {
            while (auto* e = readdir(d)) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                remove_rf(path + "/" + e->d_name);
            }
            closedir(d);
        }
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

bool read_file_all(const std::string& path, std::vector<uint8_t>& out) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 0) { close(fd); return false; }
    out.resize((size_t)st.st_size);
    size_t got = 0;
    while (got < out.size()) {
        ssize_t n = read(fd, out.data() + got, out.size() - got);
        if (n <= 0) { close(fd); return false; }
        got += (size_t)n;
    }
    close(fd);
    return true;
}

bool write_file_all(const std::string& path, const uint8_t* data, size_t len) {
    size_t slash = path.find_last_of('/');
    if (slash != std::string::npos) mkdir_p(path.substr(0, slash));
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t put = 0;
    while (put < len) {
        ssize_t n = write(fd, data + put, len - put);
        if (n <= 0) { close(fd); return false; }
        put += (size_t)n;
    }
    close(fd);
    return true;
}

bool extract_entry(const std::vector<uint8_t>& zip, const ZipEntryInfo& e, std::vector<uint8_t>& out) {
    if (e.data_offset + e.comp_size > zip.size()) return false;
    const uint8_t* src = zip.data() + e.data_offset;
    if (e.method == 0) {
        out.assign(src, src + e.comp_size);
        return true;
    }
    if (e.method == 8) {
        return inflate_raw_deflate(src, (size_t)e.comp_size, out);
    }
    return false;
}

std::string gen_uuid() {
    uint64_t t = (uint64_t)time(nullptr) ^ ((uint64_t)getpid() << 32);
    char buf[40];
    snprintf(buf, sizeof(buf), "%08X-%04X-4%03X-8%03X-%012llX",
             (uint32_t)(t & 0xffffffffu), (uint32_t)((t >> 32) & 0xffffu),
             (uint32_t)((t >> 16) & 0xfffu), (uint32_t)((t >> 4) & 0xfffu),
             (unsigned long long)(t * 2654435761ull) & 0xffffffffffffull);
    return buf;
}

} // namespace

bool install_ipa_into_space(
    const std::string& base_dir,
    const std::string& space_id,
    const std::string& ipa_path,
    InstalledIpaMeta& out_meta,
    std::string& err) {
    std::string ec;
    return install_ipa_into_space_ex(base_dir, space_id, ipa_path, out_meta, err, ec, nullptr, nullptr);
}

bool install_ipa_into_space_ex(
    const std::string& base_dir,
    const std::string& space_id,
    const std::string& ipa_path,
    InstalledIpaMeta& out_meta,
    std::string& err,
    std::string& err_code,
    IpaInstallProgressCallback cb,
    void* user) {
    constexpr int kStageCount = 6;
    err.clear();
    err_code.clear();

    auto emit = [&](int st, int pct, const std::string& detail, const std::string& code = std::string()) {
        if (!cb) return;
        IpaInstallProgress pr{};
        pr.percent = pct;
        pr.stage = st;
        pr.stage_count = kStageCount;
        pr.detail = detail;
        pr.error_code = code;
        cb(pr, user);
    };
    auto fail = [&](int st, int pct, const char* code, const std::string& msg) -> bool {
        err_code = code;
        err = msg.empty() ? std::string(code) : msg;
        emit(st, pct, err, err_code);
        return false;
    };

    // stage 0: 读取安装包 (0..15)
    emit(0, 0, "读取安装包");
    std::string ipa_name = ipa_path;
    size_t slash = ipa_name.find_last_of('/');
    if (slash != std::string::npos) ipa_name = ipa_name.substr(slash + 1);
    if (ipa_name.empty()) ipa_name = ipa_path;
    std::vector<uint8_t> zip;
    if (!read_file_all(ipa_path, zip))
        return fail(0, 15, "READ_FAILED", "failed to read ipa file: " + ipa_path);
    emit(0, 15, ipa_name);

    // stage 1: 解析 ZIP 目录 (15..35)
    emit(1, 15, "解析 ZIP 目录");
    std::vector<ZipEntryInfo> entries;
    std::string zip_err;
    if (!parse_zip_directory(zip.data(), zip.size(), entries, zip_err))
        return fail(1, 35, "ZIP_INVALID",
                    zip_err.empty() ? std::string("invalid zip/ipa archive") : zip_err);
    emit(1, 35, "ZIP entries=" + std::to_string(entries.size()));

    // stage 2: 解析 Info.plist (35..55)
    emit(2, 35, "解析 Info.plist");
    const ZipEntryInfo* plist_entry = nullptr;
    std::string app_prefix, app_dir;
    for (const auto& e : entries) {
        if (e.name.rfind("Payload/", 0) == 0 && e.name.size() > 20 &&
            e.name.compare(e.name.size() - 11, 11, "/Info.plist") == 0) {
            size_t mid = e.name.find('/', 8);
            if (mid != std::string::npos && mid + 11 == e.name.size()) {
                plist_entry = &e;
                app_dir = e.name.substr(8, mid - 8);
                app_prefix = "Payload/" + app_dir + "/";
                break;
            }
        }
    }
    if (!plist_entry)
        return fail(2, 55, "PAYLOAD_MISSING", "Payload/*.app/Info.plist not found");

    std::vector<uint8_t> plist_bytes;
    if (!extract_entry(zip, *plist_entry, plist_bytes))
        return fail(2, 55, "PLIST_INVALID", "failed to inflate Info.plist");
    PlistValue plist;
    std::string plist_err;
    if (!parse_plist(plist_bytes.data(), plist_bytes.size(), plist, plist_err))
        return fail(2, 55, "PLIST_INVALID",
                    plist_err.empty() ? std::string("failed to parse Info.plist") : plist_err);

    std::string bundle_id = plist.get_string("CFBundleIdentifier");
    if (bundle_id.empty())
        return fail(2, 55, "BUNDLE_ID_MISSING", "Info.plist missing CFBundleIdentifier");
    std::string label = plist.get_string("CFBundleDisplayName", plist.get_string("CFBundleName", app_dir));
    std::string exe = plist.get_string("CFBundleExecutable", app_dir.substr(0, app_dir.rfind('.')));
    std::string ver = plist.get_string("CFBundleShortVersionString", "1.0");
    std::string min_ios = plist.get_string("MinimumOSVersion", "14.0");
    emit(2, 55, "bundleId=" + bundle_id + " exe=" + exe);

    // stage 3: 校验 Mach-O 与 FairPlay 壳状态 (55..75)
    emit(3, 55, "校验 Mach-O 与 FairPlay 壳状态");
    const ZipEntryInfo* exe_entry = nullptr;
    for (const auto& e : entries) if (e.name == app_prefix + exe) { exe_entry = &e; break; }
    if (!exe_entry)
        return fail(3, 75, "EXECUTABLE_MISSING", "executable missing: " + exe);
    std::vector<uint8_t> exe_bytes;
    if (!extract_entry(zip, *exe_entry, exe_bytes))
        return fail(3, 75, "MACHO_INVALID", "failed to inflate executable: " + exe);
    MachOInspection mi = inspect_macho(exe_bytes.data(), exe_bytes.size());
    if (!mi.ok)
        return fail(3, 75, "MACHO_INVALID", mi.error.empty() ? std::string("invalid Mach-O executable") : mi.error);
    const char* arch_str = mi.is_arm64e ? "arm64e" : "arm64";
    if (mi.is_encrypted)
        return fail(3, 75, "FAIRPLAY_ENCRYPTED",
                    std::string("FairPlay encrypted IPA (cryptid != 0, arch=") + arch_str +
                        "); please provide decrypted .ipa");
    emit(3, 75, std::string("arch=") + arch_str + " cryptid=0 (not encrypted)");

    // stage 4: 解包到虚拟空间 (75..92)
    emit(4, 75, "解包到虚拟空间");
    std::string sp_dir = base_dir + "/spaces/" + space_id;
    std::string bdl_root = sp_dir + "/root/var/mobile/Containers/Bundle/Application/" + bundle_id;
    remove_rf(bdl_root);
    if (!mkdir_p(bdl_root))
        return fail(4, 92, "IO_FAILED", "failed to create app bundle directory: " + bdl_root);

    size_t extracted = 0;
    for (const auto& e : entries) {
        if (e.name.rfind("Payload/", 0) != 0 || e.name.empty() || e.name.back() == '/') continue;
        std::string rel = e.name.substr(8);
        if (rel.empty()) continue;
        std::vector<uint8_t> content;
        if (!extract_entry(zip, e, content))
            return fail(4, 92, "EXTRACT_FAILED", "failed to extract entry: " + e.name);
        std::string dst = bdl_root + "/" + rel;
        if (!write_file_all(dst, content.data(), content.size()))
            return fail(4, 92, "EXTRACT_FAILED", "failed to write file: " + rel);
        if (rel == app_dir + "/" + exe) chmod(dst.c_str(), 0755);
        extracted++;
    }
    if (extracted == 0)
        return fail(4, 92, "EXTRACT_FAILED", "no payload files extracted");

    std::string uuid = gen_uuid();
    std::string data_root = sp_dir + "/root/var/mobile/Containers/Data/Application/" + uuid;
    if (!mkdir_p(data_root + "/Documents") || !mkdir_p(data_root + "/Library/Caches") ||
        !mkdir_p(data_root + "/Library/Preferences") || !mkdir_p(data_root + "/tmp"))
        return fail(4, 92, "IO_FAILED", "failed to create app data container: " + data_root);
    emit(4, 92, "extracted files=" + std::to_string(extracted));

    // stage 5: 提取应用图标 (92..100)
    emit(5, 92, "提取应用图标");
    std::string icon_host_path;
    const ZipEntryInfo* best_icon = nullptr;
    uint64_t best_score = 0;
    for (const auto& e : entries) {
        if (e.name.rfind(app_prefix, 0) != 0) continue;
        std::string fn = e.name.substr(app_prefix.size());
        if (fn.find('/') != std::string::npos || fn.size() < 5) continue;
        if (fn.compare(fn.size() - 4, 4, ".png") != 0 && fn.compare(fn.size() - 4, 4, ".PNG") != 0) continue;
        if (fn.find("Icon") == std::string::npos && fn.find("icon") == std::string::npos) continue;
        uint64_t score = e.uncomp_size;
        if (fn.find("@3x") != std::string::npos) score += 300000u;
        else if (fn.find("@2x") != std::string::npos) score += 200000u;
        if (score >= best_score) { best_score = score; best_icon = &e; }
    }
    if (best_icon) {
        std::vector<uint8_t> raw_icon, norm_icon;
        if (!extract_entry(zip, *best_icon, raw_icon))
            return fail(5, 100, "ICON_FAILED", "failed to extract icon: " + best_icon->name);
        if (!normalize_cgbi_header(raw_icon.data(), raw_icon.size(), norm_icon))
            return fail(5, 100, "ICON_FAILED", "failed to normalize icon: " + best_icon->name);
        icon_host_path = sp_dir + "/apps/" + bundle_id + "/icon.png";
        if (!write_file_all(icon_host_path, norm_icon.data(), norm_icon.size()))
            return fail(5, 100, "ICON_FAILED", "failed to write icon: " + icon_host_path);
    }

    out_meta = {
        bundle_id, label, exe, app_dir, ver,
        mi.min_ios.empty() ? min_ios : mi.min_ios,
        uuid, bdl_root + "/" + app_dir + "/" + exe, icon_host_path, mi.is_arm64e
    };

    std::ostringstream kv;
    kv << "bundleId=" << out_meta.bundle_id << "\n"
       << "label=" << out_meta.label << "\n"
       << "executable=" << out_meta.executable << "\n"
       << "appDir=" << out_meta.app_dir << "\n"
       << "version=" << out_meta.version << "\n"
       << "minIos=" << out_meta.min_ios << "\n"
       << "dataUuid=" << out_meta.data_uuid << "\n"
       << "machoPath=" << out_meta.macho_host_path << "\n"
       << "iconPath=" << out_meta.icon_host_path << "\n"
       << "isArm64e=" << (out_meta.is_arm64e ? "1" : "0") << "\n";
    std::string kv_str = kv.str();
    if (!write_file_all(sp_dir + "/apps/" + bundle_id + "/meta.kv",
                        reinterpret_cast<const uint8_t*>(kv_str.data()), kv_str.size()))
        return fail(5, 100, "IO_FAILED", "failed to write meta.kv for " + bundle_id);

    emit(5, 100, best_icon ? std::string("icon.png") : std::string("no icon"));
    emit(5, 100, "完成");
    return true;
}

std::vector<InstalledIpaMeta> list_space_apps(const std::string& base_dir, const std::string& space_id) {
    std::vector<InstalledIpaMeta> out;
    std::string apps_dir = base_dir + "/spaces/" + space_id + "/apps";
    DIR* d = opendir(apps_dir.c_str());
    if (!d) return out;
    while (auto* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        std::ifstream f(apps_dir + "/" + e->d_name + "/meta.kv");
        if (!f) continue;
        InstalledIpaMeta m{};
        std::string line;
        while (std::getline(f, line)) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (k == "bundleId") m.bundle_id = v;
            else if (k == "label") m.label = v;
            else if (k == "executable") m.executable = v;
            else if (k == "appDir") m.app_dir = v;
            else if (k == "version") m.version = v;
            else if (k == "minIos") m.min_ios = v;
            else if (k == "dataUuid") m.data_uuid = v;
            else if (k == "machoPath") m.macho_host_path = v;
            else if (k == "iconPath") m.icon_host_path = v;
            else if (k == "isArm64e") m.is_arm64e = (v == "1");
        }
        if (!m.bundle_id.empty()) out.push_back(std::move(m));
    }
    closedir(d);
    return out;
}

bool clear_space_app_data(const std::string& base_dir, const std::string& space_id, const std::string& bundle_id) {
    for (const auto& a : list_space_apps(base_dir, space_id)) {
        if (a.bundle_id == bundle_id && !a.data_uuid.empty()) {
            std::string dr = base_dir + "/spaces/" + space_id + "/root/var/mobile/Containers/Data/Application/" + a.data_uuid;
            remove_rf(dr);
            mkdir_p(dr + "/Documents"); mkdir_p(dr + "/Library/Caches");
            mkdir_p(dr + "/Library/Preferences"); mkdir_p(dr + "/tmp");
            return true;
        }
    }
    return false;
}

bool uninstall_space_app(const std::string& base_dir, const std::string& space_id, const std::string& bundle_id) {
    clear_space_app_data(base_dir, space_id, bundle_id);
    std::string sp = base_dir + "/spaces/" + space_id;
    remove_rf(sp + "/root/var/mobile/Containers/Bundle/Application/" + bundle_id);
    remove_rf(sp + "/apps/" + bundle_id);
    return true;
}

} // namespace bir
