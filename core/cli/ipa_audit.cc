// 纯 C++20 静态 Mach-O / .ipa 符号覆盖率审计器（用于 `bir audit`）：
// 解析 ARM64/ARM64e 切片中的 LC_DYLD_CHAINED_FIXUPS（格式 1/2/3）、
// LC_SYMTAB 未定义外部符号及 LC_DYLD_INFO_ONLY 绑定字节码；对 .ipa 自动扫描
// Payload/<App>.app/Frameworks/ 内嵌框架与 dylib 的 LC_SYMTAB / LC_DYLD_EXPORTS_TRIE 导出表，
// 在关闭 BIR_STUB_MISSING 的情况下逐一探测 bir_resolve_symbol 与内嵌导出符号，输出完整覆盖率报告。
#include "bir/ipa.h"
#include "bir/macho.h"
#include "bir/objc.h"
#include "bir/plist.h"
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

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

namespace bir {

double MachOAuditReport::coverage_percent() const {
    const size_t total = resolved_symbols.size() + missing_symbols.size();
    if (total == 0) {
        return ok ? 100.0 : 0.0;
    }
    return 100.0 * static_cast<double>(resolved_symbols.size()) / static_cast<double>(total);
}

namespace {

constexpr uint32_t kLcDyldInfo           = 0x00000022u;
constexpr uint32_t kLcDyldExportsTrie    = 0x80000033u;
constexpr uint32_t kLcVersionMinIphoneOS = 0x00000025u;
constexpr uint32_t kLcLazyLoadDylib      = 0x00000020u;
constexpr uint32_t kLcReexportDylib      = 0x8000001Fu;
constexpr uint32_t kLcLoadUpwardDylib    = 0x80000023u;

constexpr size_t kMaxExportTrieDepth     = 64u;
constexpr size_t kMaxExportTrieVisits    = 2000000u;
constexpr size_t kMaxExportSymLen        = 16384u;

struct AuditChainedFixupsHeader {
    uint32_t fixups_version;
    uint32_t starts_offset;
    uint32_t imports_offset;
    uint32_t symbols_offset;
    uint32_t imports_count;
    uint32_t imports_format; // 1=IMPORT, 2=ADDEND, 3=ADDEND64
    uint32_t symbols_format; // 0=uncompressed
};

struct AuditDyldInfoCommand {
    uint32_t cmd, cmdsize;
    uint32_t rebase_off, rebase_size;
    uint32_t bind_off, bind_size;
    uint32_t weak_bind_off, weak_bind_size;
    uint32_t lazy_bind_off, lazy_bind_size;
    uint32_t export_off, export_size;
};

struct AuditBreakdown {
    size_t runtime_resolved = 0;
    size_t bundled_resolved = 0;
    size_t bundled_frameworks_scanned = 0;
    size_t bundled_export_count = 0;
};

struct ScopedDisableStubMissing {
    bool had_prev = false;
    std::string prev_val;

    ScopedDisableStubMissing() {
        const char* cur = getenv("BIR_STUB_MISSING");
        if (cur != nullptr) {
            had_prev = true;
            prev_val = cur;
            unsetenv("BIR_STUB_MISSING");
        }
    }

    ~ScopedDisableStubMissing() {
        if (had_prev) {
            setenv("BIR_STUB_MISSING", prev_val.c_str(), 1);
        } else {
            unsetenv("BIR_STUB_MISSING");
        }
    }

    ScopedDisableStubMissing(const ScopedDisableStubMissing&) = delete;
    ScopedDisableStubMissing& operator=(const ScopedDisableStubMissing&) = delete;
};

uint64_t read_uleb128(const uint8_t*& p, const uint8_t* end) {
    uint64_t r = 0;
    unsigned shift = 0;
    while (p < end) {
        const uint8_t b = *p++;
        if (shift < 64u) {
            r |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        }
        if ((b & 0x80u) == 0u) break;
        shift += 7u;
    }
    return r;
}

int64_t read_sleb128(const uint8_t*& p, const uint8_t* end) {
    uint64_t r = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (p < end) {
        b = *p++;
        if (shift < 64u) {
            r |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        }
        shift += 7u;
        if ((b & 0x80u) == 0u) break;
    }
    if (shift < 64u && (b & 0x40u) != 0u) {
        r |= (~uint64_t{0}) << shift;
    }
    return static_cast<int64_t>(r);
}

std::string format_packed_ios_version(uint32_t ver) {
    const uint32_t maj = (ver >> 16) & 0xFFFFu;
    const uint32_t min_v = (ver >> 8) & 0xFFu;
    const uint32_t pat = ver & 0xFFu;
    char buf[32];
    if (pat != 0u) {
        snprintf(buf, sizeof(buf), "%u.%u.%u", maj, min_v, pat);
    } else {
        snprintf(buf, sizeof(buf), "%u.%u", maj, min_v);
    }
    return std::string(buf);
}

void record_import(const std::string& sym,
                   std::unordered_set<std::string>& seen,
                   std::vector<std::string>& out) {
    if (sym.empty()) return;
    if (seen.insert(sym).second) {
        out.push_back(sym);
    }
}

void collect_chained_fixups_imports(const uint8_t* bin,
                                    size_t slice_sz,
                                    uint32_t dataoff,
                                    uint32_t datasize,
                                    std::unordered_set<std::string>& seen,
                                    std::vector<std::string>& out) {
    if (!bin || dataoff > slice_sz || datasize < sizeof(AuditChainedFixupsHeader)) {
        return;
    }
    const size_t avail = slice_sz - dataoff;
    const size_t fx_sz = (static_cast<size_t>(datasize) <= avail) ? static_cast<size_t>(datasize) : avail;
    if (fx_sz < sizeof(AuditChainedFixupsHeader)) {
        return;
    }

    const uint8_t* fx = bin + dataoff;
    AuditChainedFixupsHeader hdr{};
    memcpy(&hdr, fx, sizeof(hdr));
    if (hdr.fixups_version != 0u || hdr.symbols_format != 0u) {
        return;
    }
    if (hdr.imports_offset > fx_sz || hdr.symbols_offset > fx_sz) {
        return;
    }

    size_t entry_stride = 0;
    if (hdr.imports_format == 1u) {
        entry_stride = 4u;
    } else if (hdr.imports_format == 2u) {
        entry_stride = 8u;
    } else if (hdr.imports_format == 3u) {
        entry_stride = 16u;
    } else {
        return;
    }

    const size_t max_entries = (fx_sz - hdr.imports_offset) / entry_stride;
    const size_t count = (static_cast<size_t>(hdr.imports_count) < max_entries)
        ? static_cast<size_t>(hdr.imports_count)
        : max_entries;

    const char* syms = reinterpret_cast<const char*>(fx + hdr.symbols_offset);
    const size_t syms_max = fx_sz - hdr.symbols_offset;

    for (size_t i = 0; i < count; ++i) {
        const size_t off = static_cast<size_t>(hdr.imports_offset) + i * entry_stride;
        uint32_t name_off = 0;
        if (hdr.imports_format == 1u || hdr.imports_format == 2u) {
            uint32_t w = 0;
            memcpy(&w, fx + off, sizeof(w));
            name_off = (w >> 9) & 0x7FFFFFu;
        } else {
            uint64_t w = 0;
            memcpy(&w, fx + off, sizeof(w));
            name_off = static_cast<uint32_t>((w >> 32) & 0xFFFFFFFFu);
        }
        if (name_off < syms_max) {
            const size_t len = strnlen(syms + name_off, syms_max - name_off);
            if (len > 0) {
                record_import(std::string(syms + name_off, len), seen, out);
            }
        }
    }
}

void collect_symtab_symbols(const uint8_t* bin,
                            size_t slice_sz,
                            const SymtabCommand& symtab,
                            std::unordered_set<std::string>& local_exports,
                            std::unordered_set<std::string>& seen,
                            std::vector<std::string>& out) {
    if (!bin || symtab.nsyms == 0u || symtab.strsize == 0u) {
        return;
    }
    if (symtab.symoff > slice_sz || symtab.stroff > slice_sz) {
        return;
    }
    const size_t max_syms = (slice_sz - symtab.symoff) / sizeof(Nlist64);
    const size_t nsyms = (static_cast<size_t>(symtab.nsyms) < max_syms)
        ? static_cast<size_t>(symtab.nsyms)
        : max_syms;
    const size_t str_avail = (static_cast<size_t>(symtab.strsize) <= slice_sz - symtab.stroff)
        ? static_cast<size_t>(symtab.strsize)
        : (slice_sz - symtab.stroff);

    const uint8_t* sym_base = bin + symtab.symoff;
    const char* strtab = reinterpret_cast<const char*>(bin + symtab.stroff);

    for (size_t i = 0; i < nsyms; ++i) {
        Nlist64 nl{};
        memcpy(&nl, sym_base + i * sizeof(Nlist64), sizeof(nl));

        // 跳过 STAB 调试符号（N_STAB = 0xE0）
        if ((nl.n_type & 0xE0u) != 0u) {
            continue;
        }
        if (nl.n_strx >= str_avail) {
            continue;
        }
        const size_t len = strnlen(strtab + nl.n_strx, str_avail - nl.n_strx);
        if (len == 0u) {
            continue;
        }

        const bool is_ext = (nl.n_type & 0x01u) != 0u;
        const uint8_t sym_type = nl.n_type & 0x0Eu;
        if (is_ext && sym_type == 0x0Eu) {
            // 本镜像内部定义并导出的符号（N_SECT | N_EXT），记录以便后续过滤自导出
            local_exports.emplace(strtab + nl.n_strx, len);
        } else if (is_ext && sym_type == 0x00u && nl.n_sect == 0u && nl.n_value == 0u) {
            // 未定义外部导入符号（N_EXT && (n_type & 0x0E) == 0）
            record_import(std::string(strtab + nl.n_strx, len), seen, out);
        }
    }
}

void collect_symtab_exports(const uint8_t* bin,
                            size_t slice_sz,
                            const SymtabCommand& symtab,
                            std::unordered_set<std::string>& out_exports) {
    if (!bin || symtab.nsyms == 0u || symtab.strsize == 0u) {
        return;
    }
    if (symtab.symoff > slice_sz || symtab.stroff > slice_sz) {
        return;
    }
    const size_t max_syms = (slice_sz - symtab.symoff) / sizeof(Nlist64);
    const size_t nsyms = (static_cast<size_t>(symtab.nsyms) < max_syms)
        ? static_cast<size_t>(symtab.nsyms)
        : max_syms;
    const size_t str_avail = (static_cast<size_t>(symtab.strsize) <= slice_sz - symtab.stroff)
        ? static_cast<size_t>(symtab.strsize)
        : (slice_sz - symtab.stroff);

    const uint8_t* sym_base = bin + symtab.symoff;
    const char* strtab = reinterpret_cast<const char*>(bin + symtab.stroff);

    for (size_t i = 0; i < nsyms; ++i) {
        Nlist64 nl{};
        memcpy(&nl, sym_base + i * sizeof(Nlist64), sizeof(nl));

        // 仅提取已定义的外部导出符号：N_EXT (0x01) && (n_type & 0x0E) == N_SECT (0x0E) && !(n_type & N_STAB 0xE0)
        if ((nl.n_type & 0xE0u) != 0u) {
            continue;
        }
        if ((nl.n_type & 0x01u) == 0u || (nl.n_type & 0x0Eu) != 0x0Eu) {
            continue;
        }
        if (nl.n_strx >= str_avail) {
            continue;
        }
        const size_t len = strnlen(strtab + nl.n_strx, str_avail - nl.n_strx);
        if (len > 0u) {
            out_exports.emplace(strtab + nl.n_strx, len);
        }
    }
}

void walk_export_trie_node(const uint8_t* trie,
                           size_t trie_sz,
                           size_t node_off,
                           size_t depth,
                           size_t& visits,
                           std::string& prefix,
                           std::unordered_set<std::string>& out_exports) {
    if (node_off >= trie_sz || depth > kMaxExportTrieDepth || visits >= kMaxExportTrieVisits) {
        return;
    }
    ++visits;

    const uint8_t* p = trie + node_off;
    const uint8_t* const end = trie + trie_sz;

    const uint64_t terminal_sz = read_uleb128(p, end);
    if (terminal_sz > static_cast<uint64_t>(end - p)) {
        return;
    }
    if (terminal_sz != 0u && !prefix.empty()) {
        out_exports.insert(prefix);
    }
    p += static_cast<size_t>(terminal_sz);
    if (p >= end) {
        return;
    }

    const uint8_t child_count = *p++;
    if (depth >= kMaxExportTrieDepth) {
        return;
    }

    const size_t saved_len = prefix.size();
    for (uint8_t i = 0; i < child_count && p < end; ++i) {
        const uint8_t* edge_start = p;
        while (p < end && *p != 0u) {
            ++p;
        }
        if (p >= end) {
            break;
        }
        const size_t edge_len = static_cast<size_t>(p - edge_start);
        ++p; // 跳过边标签结尾的 '\0'
        if (p >= end) {
            break;
        }
        const uint64_t child_off = read_uleb128(p, end);
        if (edge_len == 0u || child_off >= trie_sz || child_off == node_off) {
            continue;
        }
        if (saved_len + edge_len > kMaxExportSymLen) {
            continue;
        }
        prefix.append(reinterpret_cast<const char*>(edge_start), edge_len);
        walk_export_trie_node(trie, trie_sz, static_cast<size_t>(child_off),
                              depth + 1u, visits, prefix, out_exports);
        prefix.resize(saved_len);
    }
}

void collect_export_trie_symbols(const uint8_t* bin,
                                 size_t slice_sz,
                                 uint32_t export_off,
                                 uint32_t export_size,
                                 std::unordered_set<std::string>& out_exports) {
    if (!bin || export_size == 0u || export_off >= slice_sz) {
        return;
    }
    const size_t avail = slice_sz - export_off;
    const size_t trie_sz = (static_cast<size_t>(export_size) <= avail)
        ? static_cast<size_t>(export_size)
        : avail;
    std::string prefix;
    prefix.reserve(256u);
    size_t visits = 0u;
    walk_export_trie_node(bin + export_off, trie_sz, 0u, 0u, visits, prefix, out_exports);
}

void collect_dyld_info_bind_stream(const uint8_t* bin,
                                   size_t slice_sz,
                                   uint32_t bind_off,
                                   uint32_t bind_size,
                                   bool is_lazy,
                                   std::unordered_set<std::string>& seen,
                                   std::vector<std::string>& out) {
    if (!bin || bind_size == 0u || bind_off > slice_sz) {
        return;
    }
    const size_t avail = slice_sz - bind_off;
    const size_t sz = (static_cast<size_t>(bind_size) <= avail) ? static_cast<size_t>(bind_size) : avail;
    const uint8_t* p = bin + bind_off;
    const uint8_t* end = p + sz;

    std::string cur_sym;
    bool self_bind = false;

    auto emit_current = [&]() {
        if (!self_bind && !cur_sym.empty()) {
            record_import(cur_sym, seen, out);
        }
    };

    while (p < end) {
        const uint8_t byte = *p++;
        const uint8_t op = byte & 0xF0u;
        const uint8_t imm = byte & 0x0Fu;

        switch (op) {
            case 0x00u: // BIND_OPCODE_DONE
                if (!is_lazy) {
                    return;
                }
                cur_sym.clear();
                self_bind = false;
                break;
            case 0x10u: // BIND_OPCODE_SET_DYLIB_ORDINAL_IMM
                self_bind = (imm == 0u);
                break;
            case 0x20u: { // BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB
                const uint64_t ord = read_uleb128(p, end);
                self_bind = (ord == 0u);
                break;
            }
            case 0x30u: // BIND_OPCODE_SET_DYLIB_SPECIAL_IMM
                self_bind = (imm == 0u);
                break;
            case 0x40u: { // BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM
                const uint8_t* start = p;
                while (p < end && *p != 0u) {
                    ++p;
                }
                cur_sym.assign(reinterpret_cast<const char*>(start), static_cast<size_t>(p - start));
                if (p < end) {
                    ++p; // 跳过 '\0'
                }
                emit_current();
                break;
            }
            case 0x50u: // BIND_OPCODE_SET_TYPE_IMM
                break;
            case 0x60u: // BIND_OPCODE_SET_ADDEND_SLEB
                (void)read_sleb128(p, end);
                break;
            case 0x70u: // BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB
                (void)read_uleb128(p, end);
                break;
            case 0x80u: // BIND_OPCODE_ADD_ADDR_ULEB
                (void)read_uleb128(p, end);
                break;
            case 0x90u: // BIND_OPCODE_DO_BIND
                emit_current();
                break;
            case 0xA0u: // BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB
                emit_current();
                (void)read_uleb128(p, end);
                break;
            case 0xB0u: // BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED
                emit_current();
                break;
            case 0xC0u: // BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB
                (void)read_uleb128(p, end);
                (void)read_uleb128(p, end);
                emit_current();
                break;
            case 0xD0u: // BIND_OPCODE_THREADED
                if (imm == 0u) {
                    (void)read_uleb128(p, end);
                }
                break;
            default:
                break;
        }
    }
}

bool has_ipa_extension(const std::string& path) {
    if (path.size() < 4u) return false;
    const size_t n = path.size();
    return path[n - 4] == '.' &&
           (path[n - 3] == 'i' || path[n - 3] == 'I') &&
           (path[n - 2] == 'p' || path[n - 2] == 'P') &&
           (path[n - 1] == 'a' || path[n - 1] == 'A');
}

bool is_zip_magic(const uint8_t* data, size_t size) {
    if (!data || size < 4u) return false;
    return data[0] == 0x50u && data[1] == 0x4Bu &&
           ((data[2] == 0x03u && data[3] == 0x04u) ||
            (data[2] == 0x05u && data[3] == 0x06u));
}

bool has_macho_or_fat_magic(const uint8_t* data, size_t size) {
    if (!data || size < sizeof(MachHeader64)) {
        return false;
    }
    uint32_t magic = 0;
    memcpy(&magic, data, sizeof(magic));
    const bool is_fat = (data[0] == 0xCAu && data[1] == 0xFEu &&
                         data[2] == 0xBAu && data[3] == 0xBEu);
    return magic == kMachMagic64 || is_fat;
}

char ascii_tolower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool has_suffix_ci(const std::string& s, const char* suffix) {
    const size_t slen = strlen(suffix);
    if (s.size() < slen) {
        return false;
    }
    const size_t base = s.size() - slen;
    for (size_t i = 0; i < slen; ++i) {
        if (ascii_tolower(s[base + i]) != ascii_tolower(suffix[i])) {
            return false;
        }
    }
    return true;
}

bool has_non_macho_resource_ext(const std::string& filename) {
    static const char* const kSkipExts[] = {
        ".plist", ".car", ".nib", ".storyboardc", ".strings", ".stringsdict",
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".svg", ".pdf", ".icns", ".ico",
        ".json", ".xml", ".txt", ".md", ".html", ".css", ".js", ".yaml", ".yml",
        ".ttf", ".otf", ".woff", ".woff2", ".xcprivacy", ".metallib",
        ".mom", ".omo", ".db", ".sqlite", ".sqlite3",
        ".cer", ".crt", ".der", ".pem", ".p12", ".mobileprovision", ".entitlements",
        ".h", ".hpp", ".modulemap", ".swiftmodule", ".swiftdoc", ".swiftinterface",
        ".swiftsourceinfo", ".tbd", ".zip", ".gz", ".bz2", ".xz", ".tar",
        ".mp3", ".mp4", ".wav", ".m4a", ".aac", ".caf",
        ".a", ".o", ".pb", ".proto", ".cfg", ".ini", ".conf", ".log", ".rtf", ".csv", ".dat"
    };
    for (const char* ext : kSkipExts) {
        if (has_suffix_ci(filename, ext)) {
            return true;
        }
    }
    return false;
}

bool is_framework_versions_dir(const std::string& parent) {
    const size_t last_slash = parent.rfind('/');
    if (last_slash == std::string::npos || last_slash + 1u >= parent.size()) {
        return false;
    }
    const std::string before_ver = parent.substr(0u, last_slash);
    return has_suffix_ci(before_ver, ".framework/Versions");
}

bool is_bundled_macho_candidate(const std::string& rel) {
    if (rel.empty() || rel.back() == '/') {
        return false;
    }
    const size_t slash = rel.rfind('/');
    const std::string basename = (slash == std::string::npos) ? rel : rel.substr(slash + 1u);
    const std::string parent = (slash == std::string::npos) ? std::string() : rel.substr(0u, slash);
    if (basename.empty() || basename[0] == '.') {
        return false;
    }
    if (has_suffix_ci(basename, ".dylib")) {
        return true;
    }
    if (basename == "PkgInfo" || basename == "CodeResources" ||
        basename == "LICENSE" || basename == "README" || basename == "NOTICE" ||
        has_non_macho_resource_ext(basename)) {
        return false;
    }
    if (has_suffix_ci(parent, ".framework") || is_framework_versions_dir(parent)) {
        return true;
    }
    return false;
}

bool read_file_all(const std::string& path, std::vector<uint8_t>& out, std::string& err) {
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        err = "failed to open '" + path + "': " + strerror(errno);
        return false;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0) {
        err = "fstat failed for '" + path + "': " + strerror(errno);
        close(fd);
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        err = "path is a directory: '" + path + "'";
        close(fd);
        return false;
    }
    if (st.st_size <= 0) {
        err = "file is empty: '" + path + "'";
        close(fd);
        return false;
    }

    const size_t total = static_cast<size_t>(st.st_size);
    out.resize(total);
    size_t got = 0;
    while (got < total) {
        const ssize_t n = read(fd, out.data() + got, total - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            err = "read failed for '" + path + "': " + strerror(errno);
            close(fd);
            return false;
        }
        if (n == 0) {
            err = "unexpected EOF while reading '" + path + "'";
            close(fd);
            return false;
        }
        got += static_cast<size_t>(n);
    }
    close(fd);
    return true;
}

bool extract_zip_entry(const std::vector<uint8_t>& zip_bytes,
                       const ZipEntryInfo& entry,
                       std::vector<uint8_t>& out) {
    if (entry.data_offset > zip_bytes.size() ||
        entry.comp_size > zip_bytes.size() - entry.data_offset) {
        return false;
    }
    const uint8_t* src = zip_bytes.data() + entry.data_offset;
    if (entry.method == 0u) {
        out.assign(src, src + static_cast<size_t>(entry.comp_size));
        return true;
    }
    if (entry.method == 8u) {
        constexpr size_t kDefaultMaxOut = 128u << 20;
        constexpr size_t kHardMaxOut = 512u << 20;
        size_t max_out = kDefaultMaxOut;
        if (entry.uncomp_size > max_out) {
            max_out = (entry.uncomp_size <= kHardMaxOut)
                ? static_cast<size_t>(entry.uncomp_size)
                : kHardMaxOut;
        }
        return inflate_raw_deflate(src, static_cast<size_t>(entry.comp_size), out, max_out);
    }
    return false;
}

MachOAuditReport audit_macho_bytes_impl(const uint8_t* data,
                                        size_t size,
                                        const std::unordered_set<std::string>* bundled_exports,
                                        AuditBreakdown* breakdown) {
    MachOAuditReport report{};
    if (!data || size == 0u) {
        report.error = "empty Mach-O buffer";
        return report;
    }

    const MachOInspection mi = inspect_macho(data, size);
    if (!mi.ok) {
        report.error = mi.error.empty() ? "invalid Mach-O" : mi.error;
        return report;
    }
    if (mi.slice_offset > size ||
        mi.slice_size > size - mi.slice_offset ||
        mi.slice_size < sizeof(MachHeader64)) {
        report.error = "corrupt ARM64 Mach-O slice bounds";
        return report;
    }

    report.arch = mi.is_arm64e ? "arm64e" : "arm64";
    report.is_encrypted = mi.is_encrypted;
    report.min_ios = mi.min_ios;
    report.linked_dylibs = mi.dylibs;

    const uint8_t* bin = data + mi.slice_offset;
    const size_t slice_sz = static_cast<size_t>(mi.slice_size);

    MachHeader64 hdr{};
    memcpy(&hdr, bin, sizeof(hdr));

    bool has_chained = false;
    uint32_t chained_off = 0;
    uint32_t chained_sz = 0;

    bool has_exports_trie = false;
    uint32_t exports_trie_off = 0;
    uint32_t exports_trie_sz = 0;

    bool has_symtab = false;
    SymtabCommand symtab{};

    bool has_dyld_info = false;
    AuditDyldInfoCommand dyld_info{};

    std::unordered_set<std::string> dylib_seen(report.linked_dylibs.begin(), report.linked_dylibs.end());

    size_t pos = sizeof(MachHeader64);
    for (uint32_t i = 0; i < hdr.ncmds && pos + sizeof(LoadCommand) <= slice_sz; ++i) {
        LoadCommand lc{};
        memcpy(&lc, bin + pos, sizeof(lc));
        if (lc.cmdsize < sizeof(LoadCommand) || lc.cmdsize > slice_sz - pos) {
            break;
        }

        if (lc.cmd == kLcDyldChainedFixup && lc.cmdsize >= 16u) {
            memcpy(&chained_off, bin + pos + 8u, sizeof(chained_off));
            memcpy(&chained_sz, bin + pos + 12u, sizeof(chained_sz));
            has_chained = true;
        } else if (lc.cmd == kLcDyldExportsTrie && lc.cmdsize >= 16u) {
            memcpy(&exports_trie_off, bin + pos + 8u, sizeof(exports_trie_off));
            memcpy(&exports_trie_sz, bin + pos + 12u, sizeof(exports_trie_sz));
            has_exports_trie = true;
        } else if (lc.cmd == kLcSymtab && lc.cmdsize >= sizeof(SymtabCommand)) {
            memcpy(&symtab, bin + pos, sizeof(symtab));
            has_symtab = true;
        } else if ((lc.cmd == kLcDyldInfoOnly || lc.cmd == kLcDyldInfo) &&
                   lc.cmdsize >= sizeof(AuditDyldInfoCommand)) {
            memcpy(&dyld_info, bin + pos, sizeof(dyld_info));
            has_dyld_info = true;
        } else if (lc.cmd == kLcVersionMinIphoneOS && lc.cmdsize >= 16u && report.min_ios.empty()) {
            uint32_t minos = 0;
            memcpy(&minos, bin + pos + 8u, sizeof(minos));
            report.min_ios = format_packed_ios_version(minos);
        } else if ((lc.cmd == kLcReexportDylib || lc.cmd == kLcLazyLoadDylib || lc.cmd == kLcLoadUpwardDylib) &&
                   lc.cmdsize >= 24u) {
            uint32_t str_off = 0;
            memcpy(&str_off, bin + pos + 8u, sizeof(str_off));
            if (str_off >= 12u && str_off < lc.cmdsize) {
                const char* s = reinterpret_cast<const char*>(bin + pos + str_off);
                std::string dylib(s, strnlen(s, lc.cmdsize - str_off));
                if (!dylib.empty() && dylib_seen.insert(dylib).second) {
                    report.linked_dylibs.push_back(std::move(dylib));
                }
            }
        }

        pos += lc.cmdsize;
    }

    std::unordered_set<std::string> local_exports;
    std::unordered_set<std::string> seen_imports;
    std::vector<std::string> all_imports;

    // 1. 提取 LC_DYLD_CHAINED_FIXUPS 导入符号（支持格式 1 / 2 / 3）
    if (has_chained && chained_sz > 0u) {
        collect_chained_fixups_imports(bin, slice_sz, chained_off, chained_sz, seen_imports, all_imports);
    }

    // 2. 提取 LC_SYMTAB 未定义外部符号（N_EXT && (n_type & 0x0E) == 0），并记录本镜像局部导出
    if (has_symtab) {
        collect_symtab_symbols(bin, slice_sz, symtab, local_exports, seen_imports, all_imports);
    }
    if (has_exports_trie && exports_trie_sz > 0u) {
        collect_export_trie_symbols(bin, slice_sz, exports_trie_off, exports_trie_sz, local_exports);
    }
    if (has_dyld_info && dyld_info.export_size > 0u) {
        collect_export_trie_symbols(bin, slice_sz, dyld_info.export_off, dyld_info.export_size, local_exports);
    }

    // 3. 提取 LC_DYLD_INFO_ONLY / LC_DYLD_INFO 常规 / 弱 / 延迟绑定字节码中的导入符号
    if (has_dyld_info) {
        if (dyld_info.bind_size > 0u) {
            collect_dyld_info_bind_stream(bin, slice_sz, dyld_info.bind_off, dyld_info.bind_size,
                                          false, seen_imports, all_imports);
        }
        if (dyld_info.weak_bind_size > 0u) {
            collect_dyld_info_bind_stream(bin, slice_sz, dyld_info.weak_bind_off, dyld_info.weak_bind_size,
                                          false, seen_imports, all_imports);
        }
        if (dyld_info.lazy_bind_size > 0u) {
            collect_dyld_info_bind_stream(bin, slice_sz, dyld_info.lazy_bind_off, dyld_info.lazy_bind_size,
                                          true, seen_imports, all_imports);
        }
    }

    // 4. 在显式禁用 BIR_STUB_MISSING 的保护下探测真实符号覆盖率（含内嵌框架导出符号）
    {
        ScopedDisableStubMissing guard;
        for (const auto& sym : all_imports) {
            if (local_exports.find(sym) != local_exports.end()) {
                continue;
            }
            if (bir_resolve_symbol(sym.c_str()) != nullptr) {
                report.resolved_symbols.push_back(sym);
                if (breakdown) {
                    ++breakdown->runtime_resolved;
                }
            } else if (bundled_exports != nullptr &&
                       bundled_exports->find(sym) != bundled_exports->end()) {
                report.resolved_symbols.push_back(sym);
                if (breakdown) {
                    ++breakdown->bundled_resolved;
                }
            } else {
                report.missing_symbols.push_back(sym);
            }
        }
    }

    std::sort(report.resolved_symbols.begin(), report.resolved_symbols.end());
    std::sort(report.missing_symbols.begin(), report.missing_symbols.end());
    report.ok = true;
    return report;
}

} // namespace

bool collect_macho_exported_symbols(const uint8_t* data,
                                    size_t size,
                                    std::unordered_set<std::string>& out_exports) {
    if (!data || size < sizeof(MachHeader64)) {
        return false;
    }
    const MachOInspection mi = inspect_macho(data, size);
    if (!mi.ok ||
        mi.slice_offset > size ||
        mi.slice_size > size - mi.slice_offset ||
        mi.slice_size < sizeof(MachHeader64)) {
        return false;
    }

    const uint8_t* bin = data + mi.slice_offset;
    const size_t slice_sz = static_cast<size_t>(mi.slice_size);

    MachHeader64 hdr{};
    memcpy(&hdr, bin, sizeof(hdr));

    size_t pos = sizeof(MachHeader64);
    for (uint32_t i = 0; i < hdr.ncmds && pos + sizeof(LoadCommand) <= slice_sz; ++i) {
        LoadCommand lc{};
        memcpy(&lc, bin + pos, sizeof(lc));
        if (lc.cmdsize < sizeof(LoadCommand) || lc.cmdsize > slice_sz - pos) {
            break;
        }

        if (lc.cmd == kLcSymtab && lc.cmdsize >= sizeof(SymtabCommand)) {
            SymtabCommand symtab{};
            memcpy(&symtab, bin + pos, sizeof(symtab));
            collect_symtab_exports(bin, slice_sz, symtab, out_exports);
        } else if (lc.cmd == kLcDyldExportsTrie && lc.cmdsize >= 16u) {
            uint32_t dataoff = 0;
            uint32_t datasize = 0;
            memcpy(&dataoff, bin + pos + 8u, sizeof(dataoff));
            memcpy(&datasize, bin + pos + 12u, sizeof(datasize));
            if (datasize > 0u) {
                collect_export_trie_symbols(bin, slice_sz, dataoff, datasize, out_exports);
            }
        } else if ((lc.cmd == kLcDyldInfoOnly || lc.cmd == kLcDyldInfo) &&
                   lc.cmdsize >= sizeof(AuditDyldInfoCommand)) {
            AuditDyldInfoCommand dyld_info{};
            memcpy(&dyld_info, bin + pos, sizeof(dyld_info));
            if (dyld_info.export_size > 0u) {
                collect_export_trie_symbols(bin, slice_sz, dyld_info.export_off, dyld_info.export_size, out_exports);
            }
        }

        pos += lc.cmdsize;
    }
    return true;
}

namespace {

void scan_ipa_bundled_frameworks(const std::vector<uint8_t>& raw,
                                 const std::vector<ZipEntryInfo>& entries,
                                 const std::string& app_prefix,
                                 std::unordered_set<std::string>& out_exports,
                                 size_t& out_frameworks_scanned) {
    const std::string fw_prefix = app_prefix + "Frameworks/";
    std::vector<uint8_t> fw_buf;

    for (const auto& entry : entries) {
        if (entry.name.size() <= fw_prefix.size() ||
            entry.name.rfind(fw_prefix, 0) != 0) {
            continue;
        }
        if (entry.name.back() == '/') {
            continue;
        }
        if (entry.comp_size == 0u ||
            (entry.uncomp_size > 0u && entry.uncomp_size < sizeof(MachHeader64))) {
            continue;
        }
        const std::string rel = entry.name.substr(fw_prefix.size());
        if (!is_bundled_macho_candidate(rel)) {
            continue;
        }

        if (entry.method == 0u) {
            if (entry.data_offset > raw.size() ||
                entry.comp_size > raw.size() - entry.data_offset) {
                continue;
            }
            const uint8_t* ptr = raw.data() + entry.data_offset;
            const size_t len = static_cast<size_t>(entry.comp_size);
            if (has_macho_or_fat_magic(ptr, len) &&
                collect_macho_exported_symbols(ptr, len, out_exports)) {
                ++out_frameworks_scanned;
            }
        } else if (entry.method == 8u) {
            fw_buf.clear();
            if (extract_zip_entry(raw, entry, fw_buf) &&
                has_macho_or_fat_magic(fw_buf.data(), fw_buf.size()) &&
                collect_macho_exported_symbols(fw_buf.data(), fw_buf.size(), out_exports)) {
                ++out_frameworks_scanned;
            }
        }
    }
}

MachOAuditReport audit_file_path_impl(const std::string& path, AuditBreakdown* breakdown) {
    MachOAuditReport report{};
    if (path.empty()) {
        report.error = "empty file path";
        return report;
    }

    std::vector<uint8_t> raw;
    std::string err;
    if (!read_file_all(path, raw, err)) {
        report.error = err;
        return report;
    }

    if (has_ipa_extension(path) || is_zip_magic(raw.data(), raw.size())) {
        std::vector<ZipEntryInfo> entries;
        if (!parse_zip_directory(raw.data(), raw.size(), entries, err)) {
            report.error = "failed to parse IPA archive: " + err;
            return report;
        }

        const ZipEntryInfo* plist_entry = nullptr;
        std::string app_dir;
        std::string app_prefix;

        // 优先匹配 Payload/*.app/Info.plist，再回退匹配任意 Payload/<dir>/Info.plist
        for (int pass = 0; pass < 2 && !plist_entry; ++pass) {
            for (const auto& entry : entries) {
                if (entry.name.rfind("Payload/", 0) != 0 || entry.name.size() <= 19u) {
                    continue;
                }
                if (entry.name.compare(entry.name.size() - 11u, 11u, "/Info.plist") != 0) {
                    continue;
                }
                const size_t mid = entry.name.find('/', 8u);
                if (mid == std::string::npos || mid + 11u != entry.name.size()) {
                    continue;
                }
                const std::string cand_dir = entry.name.substr(8u, mid - 8u);
                const bool is_dot_app = (cand_dir.size() >= 4u &&
                                         cand_dir.compare(cand_dir.size() - 4u, 4u, ".app") == 0);
                if (pass == 0 && !is_dot_app) {
                    continue;
                }
                plist_entry = &entry;
                app_dir = cand_dir;
                app_prefix = "Payload/" + app_dir + "/";
                break;
            }
        }

        if (!plist_entry) {
            report.error = "Payload/*.app/Info.plist not found in IPA";
            return report;
        }

        std::vector<uint8_t> plist_bytes;
        if (!extract_zip_entry(raw, *plist_entry, plist_bytes)) {
            report.error = "failed to extract Payload/" + app_dir + "/Info.plist";
            return report;
        }

        PlistValue plist;
        if (!parse_plist(plist_bytes.data(), plist_bytes.size(), plist, err)) {
            report.error = "failed to parse Info.plist: " + err;
            return report;
        }

        const size_t dot_pos = app_dir.rfind('.');
        const std::string fallback_exe = (dot_pos != std::string::npos && dot_pos > 0u)
            ? app_dir.substr(0u, dot_pos)
            : app_dir;
        std::string exe_name = plist.get_string("CFBundleExecutable", fallback_exe);
        if (exe_name.empty()) {
            exe_name = fallback_exe;
        }

        const std::string exe_zip_path = app_prefix + exe_name;
        const ZipEntryInfo* exe_entry = nullptr;
        for (const auto& entry : entries) {
            if (entry.name == exe_zip_path) {
                exe_entry = &entry;
                break;
            }
        }
        if (!exe_entry) {
            report.error = "main executable '" + exe_zip_path + "' not found in IPA";
            return report;
        }

        std::vector<uint8_t> exe_bytes;
        if (!extract_zip_entry(raw, *exe_entry, exe_bytes)) {
            report.error = "failed to extract main executable '" + exe_name + "'";
            return report;
        }

        std::unordered_set<std::string> bundled_exports;
        size_t scanned_frameworks = 0;
        scan_ipa_bundled_frameworks(raw, entries, app_prefix, bundled_exports, scanned_frameworks);
        if (breakdown) {
            breakdown->bundled_frameworks_scanned = scanned_frameworks;
            breakdown->bundled_export_count = bundled_exports.size();
        }

        report = audit_macho_bytes_impl(exe_bytes.data(), exe_bytes.size(),
                                        &bundled_exports, breakdown);
        if (report.ok && report.min_ios.empty()) {
            const std::string plist_min_ios = plist.get_string("MinimumOSVersion", "");
            if (!plist_min_ios.empty()) {
                report.min_ios = plist_min_ios;
            }
        }
        return report;
    }

    return audit_macho_bytes_impl(raw.data(), raw.size(), nullptr, breakdown);
}

} // namespace

MachOAuditReport audit_macho_bytes(const uint8_t* data, size_t size) {
    return audit_macho_bytes_impl(data, size, nullptr, nullptr);
}

MachOAuditReport audit_file_path(const std::string& path) {
    return audit_file_path_impl(path, nullptr);
}

int print_audit_report(const std::string& path) {
    AuditBreakdown breakdown{};
    const MachOAuditReport report = audit_file_path_impl(path, &breakdown);
    if (!report.ok) {
        fprintf(stderr, "bir audit: '%s': %s\n", path.c_str(), report.error.c_str());
        return 1;
    }

    const size_t resolved_cnt = report.resolved_symbols.size();
    const size_t missing_cnt = report.missing_symbols.size();
    const size_t total_cnt = resolved_cnt + missing_cnt;
    const double pct = report.coverage_percent();

    printf("Target:             %s\n", path.c_str());
    printf("Architecture:       %s\n", report.arch.empty() ? "(unknown)" : report.arch.c_str());
    printf("Min iOS:            %s\n", report.min_ios.empty() ? "(unknown)" : report.min_ios.c_str());
    printf("FairPlay Encrypted: %s\n", report.is_encrypted ? "yes" : "no");
    if (breakdown.bundled_frameworks_scanned > 0u) {
        printf("Bundled Frameworks: %zu (%zu exported symbols)\n",
               breakdown.bundled_frameworks_scanned,
               breakdown.bundled_export_count);
    }
    printf("Linked Dylibs (%zu):\n", report.linked_dylibs.size());
    if (report.linked_dylibs.empty()) {
        printf("  (none)\n");
    } else {
        for (const auto& dylib : report.linked_dylibs) {
            printf("  %s\n", dylib.c_str());
        }
    }
    printf("Coverage: %.1f%% (%zu/%zu symbols resolved: %zu Berry runtime, %zu bundled frameworks)\n",
           pct, resolved_cnt, total_cnt, breakdown.runtime_resolved, breakdown.bundled_resolved);
    printf("Missing Symbols (%zu):\n", missing_cnt);
    if (report.missing_symbols.empty()) {
        printf("  (none)\n");
    } else {
        for (const auto& sym : report.missing_symbols) {
            printf("  %s\n", sym.c_str());
        }
    }
    return 0;
}

} // namespace bir
