// 独立原生命令行入口 `bir`（零 Android / 零 Java 依赖，Linux ARM64 / Docker / Android / macOS 共用）
#include "bir/ipa.h"
#include "bir/macho.h"
#include "bir/plist.h"
#include "bir/runtime.h"
#include "bir/zip.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <vector>

namespace {

void print_usage(FILE* out) {
    fprintf(out,
            "Berry IPA Runtime (%s) — native iOS Wine CLI\n"
            "\n"
            "Usage:\n"
            "  bir info <path.ipa | path.macho>\n"
            "      Inspect an .ipa archive or ARM64/ARM64e Mach-O binary.\n"
            "  bir audit <path.ipa | path.macho>\n"
            "      Audit static dyld symbol resolution coverage of an .ipa or Mach-O binary.\n"
            "  bir install <path.ipa> [--space <id>] [--base <dir>]\n"
            "      Unpack and install an .ipa into a virtual space container.\n"
            "  bir run <path.ipa | path.macho> [--space <id>] [--data <dir>] [--base <dir>] [--] [args...]\n"
            "      Run an .ipa (installed to a temporary space) or a Mach-O executable.\n"
            "  bir <macho-executable> [--space <id>] [--data <dir>] [--base <dir>] [--] [args...]\n"
            "      Directly execute a Mach-O binary (backwards-compatible invocation).\n"
            "  bir --version | -v\n"
            "      Print runtime version.\n"
            "  bir --help | -h\n"
            "      Show this help message.\n",
            bir_runtime_version());
}

bool has_ipa_extension(const char* path) {
    if (!path) return false;
    const size_t len = strlen(path);
    if (len < 4) return false;
    const char* ext = path + (len - 4);
    return ext[0] == '.' &&
           (ext[1] == 'i' || ext[1] == 'I') &&
           (ext[2] == 'p' || ext[2] == 'P') &&
           (ext[3] == 'a' || ext[3] == 'A');
}

bool is_zip_magic(const uint8_t* data, size_t size) {
    if (!data || size < 4) return false;
    return data[0] == 0x50u && data[1] == 0x4Bu &&
           ((data[2] == 0x03u && data[3] == 0x04u) ||
            (data[2] == 0x05u && data[3] == 0x06u));
}

bool file_has_zip_magic(const char* path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t hdr[4]{};
    ssize_t n = read(fd, hdr, sizeof(hdr));
    close(fd);
    return n == 4 && is_zip_magic(hdr, 4);
}

bool read_file_all(const char* path, std::vector<uint8_t>& out) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 0) {
        close(fd);
        return false;
    }
    const size_t total = static_cast<size_t>(st.st_size);
    out.resize(total);
    size_t got = 0;
    while (got < total) {
        ssize_t n = read(fd, out.data() + got, total - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return false;
        }
        if (n == 0) {
            close(fd);
            return false;
        }
        got += static_cast<size_t>(n);
    }
    close(fd);
    return true;
}

bool extract_zip_entry(const std::vector<uint8_t>& zip_bytes,
                       const bir::ZipEntryInfo& entry,
                       std::vector<uint8_t>& out) {
    if (entry.data_offset > zip_bytes.size() ||
        entry.comp_size > zip_bytes.size() - entry.data_offset) {
        return false;
    }
    const uint8_t* src = zip_bytes.data() + entry.data_offset;
    if (entry.method == 0) {
        out.assign(src, src + static_cast<size_t>(entry.comp_size));
        return true;
    }
    if (entry.method == 8) {
        constexpr size_t kDefaultMaxOut = 128u << 20;
        constexpr size_t kHardMaxOut = 1u << 30;
        size_t max_out = kDefaultMaxOut;
        if (entry.uncomp_size > max_out) {
            if (entry.uncomp_size > kHardMaxOut) return false;
            max_out = static_cast<size_t>(entry.uncomp_size);
        }
        return bir::inflate_raw_deflate(src, static_cast<size_t>(entry.comp_size), out, max_out);
    }
    return false;
}

std::string default_space_id() {
    const char* env_space = getenv("BIR_SPACE_ID");
    return (env_space && env_space[0] != '\0') ? std::string(env_space) : std::string("default");
}

std::string default_base_dir() {
    const char* env_base = getenv("BIR_BASE_DIR");
    if (env_base && env_base[0] != '\0') return std::string(env_base);
    const char* home = getenv("HOME");
    if (home && home[0] != '\0') return std::string(home) + "/.bir";
    return "/tmp/bir";
}

int cmd_info_ipa(const char* path, const std::vector<uint8_t>& zip_bytes) {
    std::vector<bir::ZipEntryInfo> entries;
    std::string err;
    if (!bir::parse_zip_directory(zip_bytes.data(), zip_bytes.size(), entries, err)) {
        fprintf(stderr, "bir info: failed to parse IPA '%s': %s\n", path, err.c_str());
        return 1;
    }

    const bir::ZipEntryInfo* plist_entry = nullptr;
    std::string app_prefix;
    std::string app_dir;
    for (const auto& entry : entries) {
        if (entry.name.rfind("Payload/", 0) == 0 && entry.name.size() > 19 &&
            entry.name.compare(entry.name.size() - 11, 11, "/Info.plist") == 0) {
            size_t mid = entry.name.find('/', 8);
            if (mid != std::string::npos && mid + 11 == entry.name.size()) {
                plist_entry = &entry;
                app_dir = entry.name.substr(8, mid - 8);
                app_prefix = "Payload/" + app_dir + "/";
                break;
            }
        }
    }
    if (!plist_entry) {
        fprintf(stderr, "bir info: '%s': Payload/*.app/Info.plist not found\n", path);
        return 1;
    }

    std::vector<uint8_t> plist_bytes;
    if (!extract_zip_entry(zip_bytes, *plist_entry, plist_bytes)) {
        fprintf(stderr, "bir info: '%s': failed to inflate Info.plist\n", path);
        return 1;
    }

    bir::PlistValue plist;
    if (!bir::parse_plist(plist_bytes.data(), plist_bytes.size(), plist, err)) {
        fprintf(stderr, "bir info: '%s': failed to parse Info.plist: %s\n", path, err.c_str());
        return 1;
    }

    std::string bundle_id = plist.get_string("CFBundleIdentifier", "(unknown)");
    std::string display_name = plist.get_string(
        "CFBundleDisplayName",
        plist.get_string("CFBundleName", app_dir));
    std::string version = plist.get_string(
        "CFBundleShortVersionString",
        plist.get_string("CFBundleVersion", "(unknown)"));
    std::string plist_min_ios = plist.get_string("MinimumOSVersion", "");
    size_t dot_pos = app_dir.rfind('.');
    std::string fallback_exe = (dot_pos != std::string::npos) ? app_dir.substr(0, dot_pos) : app_dir;
    std::string exe_name = plist.get_string("CFBundleExecutable", fallback_exe);

    const bir::ZipEntryInfo* exe_entry = nullptr;
    const std::string exe_zip_path = app_prefix + exe_name;
    for (const auto& entry : entries) {
        if (entry.name == exe_zip_path) {
            exe_entry = &entry;
            break;
        }
    }
    if (!exe_entry) {
        fprintf(stderr, "bir info: '%s': main executable '%s' not found\n", path, exe_name.c_str());
        return 1;
    }

    std::vector<uint8_t> exe_bytes;
    if (!extract_zip_entry(zip_bytes, *exe_entry, exe_bytes)) {
        fprintf(stderr, "bir info: '%s': failed to inflate executable '%s'\n", path, exe_name.c_str());
        return 1;
    }

    bir::MachOInspection mi = bir::inspect_macho(exe_bytes.data(), exe_bytes.size());
    if (!mi.ok) {
        fprintf(stderr, "bir info: '%s': invalid main Mach-O '%s': %s\n",
                path, exe_name.c_str(), mi.error.c_str());
        return 1;
    }

    const std::string min_ios = !mi.min_ios.empty()
        ? mi.min_ios
        : (!plist_min_ios.empty() ? plist_min_ios : std::string("(unknown)"));

    printf("Type:               IPA\n");
    printf("Bundle ID:          %s\n", bundle_id.c_str());
    printf("Display Name:       %s\n", display_name.c_str());
    printf("Version:            %s\n", version.c_str());
    printf("Min iOS:            %s\n", min_ios.c_str());
    printf("Executable:         %s\n", exe_name.c_str());
    printf("Architecture:       %s\n", mi.is_arm64e ? "arm64e" : "arm64");
    printf("FairPlay Encrypted: %s\n", mi.is_encrypted ? "yes" : "no");
    printf("Dylib Count:        %zu\n", mi.dylibs.size());
    return 0;
}

int cmd_info_macho(const char* path, const std::vector<uint8_t>& bytes) {
    bir::MachOInspection mi = bir::inspect_macho(bytes.data(), bytes.size());
    if (!mi.ok) {
        fprintf(stderr, "bir info: '%s': %s\n", path, mi.error.c_str());
        return 1;
    }

    printf("Type:               Mach-O\n");
    printf("Architecture:       %s\n", mi.is_arm64e ? "arm64e" : "arm64");
    printf("Min iOS:            %s\n", mi.min_ios.empty() ? "(unknown)" : mi.min_ios.c_str());
    printf("FairPlay Encrypted: %s\n", mi.is_encrypted ? "yes" : "no");
    printf("Entry Offset:       0x%llx\n", static_cast<unsigned long long>(mi.entry_offset));
    printf("Linked Dylibs (%zu):\n", mi.dylibs.size());
    if (mi.dylibs.empty()) {
        printf("  (none)\n");
    } else {
        for (const auto& dylib : mi.dylibs) {
            printf("  %s\n", dylib.c_str());
        }
    }
    return 0;
}

int cmd_info(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: bir info <path.ipa | path.macho>\n");
        return 2;
    }
    if (strcmp(argv[2], "--help") == 0 || strcmp(argv[2], "-h") == 0) {
        print_usage(stdout);
        return 0;
    }
    const char* path = argv[2];
    std::vector<uint8_t> bytes;
    if (!read_file_all(path, bytes)) {
        fprintf(stderr, "bir info: failed to read '%s'\n", path);
        return 1;
    }
    if (has_ipa_extension(path) || is_zip_magic(bytes.data(), bytes.size())) {
        return cmd_info_ipa(path, bytes);
    }
    return cmd_info_macho(path, bytes);
}

int cmd_audit(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: bir audit <path.ipa | path.macho>\n");
        return 2;
    }
    if (strcmp(argv[2], "--help") == 0 || strcmp(argv[2], "-h") == 0) {
        print_usage(stdout);
        return 0;
    }
    BirRuntimeConfig cfg{};
    bir_runtime_init(&cfg);
    return bir::print_audit_report(argv[2]);
}

int cmd_install(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: bir install <path.ipa> [--space <id>] [--base <dir>]\n");
        return 2;
    }
    std::string ipa_path;
    std::string space_id = default_space_id();
    std::string base_dir = default_base_dir();

    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(stdout);
            return 0;
        }
        if (strcmp(argv[i], "--space") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "bir install: --space requires an argument\n");
                return 2;
            }
            space_id = argv[++i];
        } else if (strcmp(argv[i], "--base") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "bir install: --base requires an argument\n");
                return 2;
            }
            base_dir = argv[++i];
        } else if (ipa_path.empty()) {
            ipa_path = argv[i];
        } else {
            fprintf(stderr, "bir install: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }

    if (ipa_path.empty()) {
        fprintf(stderr, "usage: bir install <path.ipa> [--space <id>] [--base <dir>]\n");
        return 2;
    }

    bir::InstalledIpaMeta meta{};
    std::string err;
    if (!bir::install_ipa_into_space(base_dir, space_id, ipa_path, meta, err)) {
        fprintf(stderr, "bir install: %s\n", err.c_str());
        return 1;
    }

    printf("Bundle ID:          %s\n", meta.bundle_id.c_str());
    printf("Display Name:       %s\n", meta.label.c_str());
    printf("Version:            %s\n", meta.version.c_str());
    printf("Min iOS:            %s\n", meta.min_ios.c_str());
    printf("Architecture:       %s\n", meta.is_arm64e ? "arm64e" : "arm64");
    printf("Space:              %s\n", space_id.c_str());
    printf("Mach-O Path:        %s\n", meta.macho_host_path.c_str());
    printf("Icon Path:          %s\n", meta.icon_host_path.empty() ? "(none)" : meta.icon_host_path.c_str());
    return 0;
}

int run_target(int start_idx, int argc, char** argv) {
    if (start_idx >= argc) {
        fprintf(stderr, "usage: bir run <path.ipa | path.macho> [--space <id>] [--data <dir>] [--base <dir>] [args...]\n");
        return 2;
    }
    if (strcmp(argv[start_idx], "--help") == 0 || strcmp(argv[start_idx], "-h") == 0) {
        print_usage(stdout);
        return 0;
    }

    const char* env_space = getenv("BIR_SPACE_ID");
    const char* env_data = getenv("BIR_DATA_DIR");
    const char* env_opt_base = getenv("BIR_OPTIONAL_BASE_DIR");

    std::string target;
    std::string space_id = (env_space && env_space[0] != '\0') ? std::string(env_space) : std::string();
    std::string data_dir = (env_data && env_data[0] != '\0') ? std::string(env_data) : std::string();
    std::string opt_base_dir = (env_opt_base && env_opt_base[0] != '\0') ? std::string(env_opt_base) : std::string();
    bool explicit_data_dir = false;
    bool passthrough = false;
    std::vector<char*> guest_args;

    for (int i = start_idx; i < argc; ++i) {
        if (!passthrough && strcmp(argv[i], "--") == 0) {
            passthrough = true;
            continue;
        }
        if (!passthrough && strcmp(argv[i], "--space") == 0 && i + 1 < argc) {
            space_id = argv[++i];
            continue;
        }
        if (!passthrough && strcmp(argv[i], "--data") == 0 && i + 1 < argc) {
            data_dir = argv[++i];
            explicit_data_dir = true;
            continue;
        }
        if (!passthrough && strcmp(argv[i], "--base") == 0 && i + 1 < argc) {
            opt_base_dir = argv[++i];
            continue;
        }
        if (target.empty()) {
            target = argv[i];
        } else {
            guest_args.push_back(argv[i]);
        }
    }

    if (target.empty()) {
        fprintf(stderr, "usage: bir run <path.ipa | path.macho> [--space <id>] [--data <dir>] [--base <dir>] [args...]\n");
        return 2;
    }

    if (has_ipa_extension(target.c_str()) || file_has_zip_magic(target.c_str())) {
        char tmp_base_buf[64];
        snprintf(tmp_base_buf, sizeof(tmp_base_buf), "/tmp/bir_cli_run_%llu",
                 static_cast<unsigned long long>(getpid()));
        std::string tmp_base(tmp_base_buf);
        std::string run_space = space_id.empty() ? std::string("default") : space_id;

        bir::InstalledIpaMeta meta{};
        std::string err;
        if (!bir::install_ipa_into_space(tmp_base, run_space, target, meta, err)) {
            fprintf(stderr, "bir run: failed to install IPA '%s': %s\n", target.c_str(), err.c_str());
            return 1;
        }

        std::string sp_dir = tmp_base + "/spaces/" + run_space;
        std::string bundle_dir = sp_dir + "/root/var/mobile/Containers/Bundle/Application/" +
                                 meta.bundle_id + "/" + meta.app_dir;
        std::string effective_data_dir = explicit_data_dir
            ? data_dir
            : (sp_dir + "/root/var/mobile/Containers/Data/Application/" + meta.data_uuid);

        BirRuntimeConfig cfg{};
        cfg.space_id = run_space.c_str();
        cfg.bundle_dir = bundle_dir.c_str();
        cfg.data_dir = effective_data_dir.c_str();
        cfg.optional_base_dir = opt_base_dir.empty() ? nullptr : opt_base_dir.c_str();
        bir_runtime_init(&cfg);

        std::vector<char*> app_argv;
        app_argv.reserve(guest_args.size() + 2);
        app_argv.push_back(const_cast<char*>(meta.macho_host_path.c_str()));
        for (char* a : guest_args) app_argv.push_back(a);
        app_argv.push_back(nullptr);

        return bir_runtime_exec_macho(meta.macho_host_path.c_str(),
                                      static_cast<int>(app_argv.size() - 1),
                                      app_argv.data());
    }

    BirRuntimeConfig cfg{};
    cfg.space_id = space_id.empty() ? nullptr : space_id.c_str();
    cfg.bundle_dir = target.c_str();
    cfg.data_dir = data_dir.empty() ? nullptr : data_dir.c_str();
    cfg.optional_base_dir = opt_base_dir.empty() ? nullptr : opt_base_dir.c_str();
    bir_runtime_init(&cfg);

    std::vector<char*> app_argv;
    app_argv.reserve(guest_args.size() + 2);
    app_argv.push_back(const_cast<char*>(target.c_str()));
    for (char* a : guest_args) app_argv.push_back(a);
    app_argv.push_back(nullptr);

    return bir_runtime_exec_macho(target.c_str(),
                                  static_cast<int>(app_argv.size() - 1),
                                  app_argv.data());
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(stderr);
        return 2;
    }

    const char* cmd = argv[1];
    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-v") == 0) {
        printf("%s\n", bir_runtime_version());
        return 0;
    }
    if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0) {
        print_usage(stdout);
        return 0;
    }
    if (strcmp(cmd, "info") == 0) {
        return cmd_info(argc, argv);
    }
    if (strcmp(cmd, "audit") == 0) {
        return cmd_audit(argc, argv);
    }
    if (strcmp(cmd, "install") == 0) {
        return cmd_install(argc, argv);
    }
    if (strcmp(cmd, "run") == 0) {
        return run_target(2, argc, argv);
    }
    return run_target(1, argc, argv);
}
