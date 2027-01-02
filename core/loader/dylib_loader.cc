// 多 Dylib 递归加载器（支持 LC_RPATH、@executable_path / @loader_path / @rpath 展开、
// MH_DYLIB 导出符号索引与 __mod_init_func / __init_offsets C++ 静态构造器执行）
#include "bir/diag.h"
#include "bir/macho.h"
#include "bir/objc.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" void bir_register_static_metadata_section(uintptr_t start, size_t size);

namespace bir {

namespace {

std::unordered_set<std::string> g_loaded_dylibs;
std::unordered_map<std::string, void*> g_exported_syms;

std::string dirname_of(const std::string& p) {
    size_t pos = p.find_last_of('/');
    return (pos == std::string::npos) ? "." : p.substr(0, pos);
}

bool starts_with(const std::string& s, const char* pre) {
    size_t n = strlen(pre);
    return s.size() >= n && s.compare(0, n, pre) == 0;
}

} // namespace

// 展开 Apple dyld 三大路径变量（@executable_path / @loader_path / @rpath）为宿主候选文件路径列表
std::vector<std::string> expand_rpath_candidates(
    const std::string& install_name,
    const std::string& exe_dir,
    const std::string& loader_dir,
    const std::vector<std::string>& rpaths) {
    std::vector<std::string> out;
    if (starts_with(install_name, "@executable_path/")) {
        out.push_back(exe_dir + install_name.substr(16));
    } else if (starts_with(install_name, "@loader_path/")) {
        out.push_back(loader_dir + install_name.substr(12));
    } else if (starts_with(install_name, "@rpath/")) {
        std::string tail = install_name.substr(6); // 以 '/' 开头
        for (const auto& rp : rpaths) {
            std::string base = rp;
            if (starts_with(base, "@executable_path")) base = exe_dir + base.substr(16);
            else if (starts_with(base, "@loader_path")) base = loader_dir + base.substr(12);
            while (!base.empty() && base.back() == '/') base.pop_back();
            out.push_back(base + tail);
        }
        // 默认兜底 Frameworks 目录
        out.push_back(exe_dir + "/Frameworks" + tail);
    } else {
        out.push_back(install_name);
    }
    return out;
}

void register_exported_symbols(
    const uint8_t* bin, size_t ssz, const SymtabCommand& symtab, int64_t slide) {
    if (symtab.nsyms == 0 || symtab.symoff + symtab.nsyms * sizeof(Nlist64) > ssz) return;
    auto* syms = reinterpret_cast<const Nlist64*>(bin + symtab.symoff);
    const char* strtab = reinterpret_cast<const char*>(bin + symtab.stroff);
    for (uint32_t i = 0; i < symtab.nsyms; i++) {
        // N_EXT(0x01) 且已定义在某个段内 (N_TYPE == 0x0E)
        if ((syms[i].n_type & 0x01u) && ((syms[i].n_type & 0x0Eu) == 0x0Eu) && syms[i].n_strx < symtab.strsize) {
            const char* raw = strtab + syms[i].n_strx;
            const char* clean = (raw[0] == '_') ? raw + 1 : raw;
            void* addr = reinterpret_cast<void*>(static_cast<int64_t>(syms[i].n_value) + slide);
            g_exported_syms[clean] = addr;
        }
    }
}

void run_macho_initializers(const std::vector<const Section64*>& all_sections, uint64_t text_vm, int64_t slide) {
    using InitFn = void (*)();
    size_t init_idx = 0;
    for (const auto* s : all_sections) {
        uint32_t stype = s->flags & 0xffu;
        if (stype == 0x9u /* S_MOD_INIT_FUNC_POINTERS */ && s->size >= 8) {
            auto* fns = reinterpret_cast<InitFn*>(static_cast<int64_t>(s->addr) + slide);
            size_t n = (size_t)(s->size / 8u);
            for (size_t i = 0; i < n; i++) {
                if (fns[i]) {
                    bir_diag_log(BIR_DIAG_INFO, "init", "call mod_init idx=%zu addr=0x%llx",
                                 init_idx++, (unsigned long long)(uintptr_t)fns[i]);
                    fns[i]();
                }
            }
        } else if (stype == 0x16u /* S_INIT_FUNC_OFFSETS (iOS 15+ 32位偏移) */ && s->size >= 4) {
            auto* offs = reinterpret_cast<const uint32_t*>(static_cast<int64_t>(s->addr) + slide);
            size_t n = (size_t)(s->size / 4u);
            for (size_t i = 0; i < n; i++) {
                auto fn = reinterpret_cast<InitFn>(static_cast<int64_t>(text_vm + offs[i]) + slide);
                bir_diag_log(BIR_DIAG_INFO, "init", "call init_offsets idx=%zu off=0x%x addr=0x%llx",
                             init_idx++, (unsigned)offs[i], (unsigned long long)(uintptr_t)fn);
                fn();
            }
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "init", "initializers finished count=%zu", init_idx);
}

uint64_t read_uleb_local(const uint8_t*& p, const uint8_t* end) {
    uint64_t r = 0;
    int shift = 0;
    while (p < end) {
        uint8_t b = *p++;
        r |= uint64_t(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) break;
        shift += 7;
        if (shift >= 64) break;
    }
    return r;
}

// 解析 LC_DYLD_INFO_ONLY.export / LC_DYLD_EXPORTS_TRIE 导出树（Swift/发布版框架的 Swift 符号常只在导出树里）
void register_export_trie_symbols(
    const uint8_t* bin, size_t ssz, uint32_t export_off, uint32_t export_size,
    uint64_t image_base_vm, int64_t slide) {
    if (!bin || export_size == 0 || export_off >= ssz || export_off + export_size > ssz) return;
    const uint8_t* trie = bin + export_off;
    const uint8_t* trie_end = trie + export_size;
    struct Frame { uint32_t node_off; std::string prefix; };
    std::vector<Frame> stack;
    stack.push_back({0u, std::string()});
    size_t added = 0;
    while (!stack.empty()) {
        Frame f = std::move(stack.back());
        stack.pop_back();
        if (f.node_off >= export_size) continue;
        const uint8_t* p = trie + f.node_off;
        uint64_t term_size = read_uleb_local(p, trie_end);
        if (term_size > (uint64_t)(trie_end - p)) continue;
        const uint8_t* term_end = p + (size_t)term_size;
        if (term_size > 0 && !f.prefix.empty()) {
            const uint8_t* tp = p;
            uint64_t flags = read_uleb_local(tp, term_end);
            if ((flags & 0x08u) == 0) { // 非 re-export
                uint64_t val = read_uleb_local(tp, term_end);
                std::string clean = f.prefix;
                if (!clean.empty() && clean[0] == '_') clean.erase(0, 1);
                void* addr = reinterpret_cast<void*>(static_cast<int64_t>(image_base_vm + val) + slide);
                g_exported_syms[clean] = addr;
                added++;
            }
        }
        p = term_end;
        if (p >= trie_end) continue;
        uint8_t child_count = *p++;
        for (uint8_t i = 0; i < child_count && p < trie_end; ++i) {
            const char* edge = reinterpret_cast<const char*>(p);
            while (p < trie_end && *p) p++;
            if (p >= trie_end) break;
            std::string label(edge, (size_t)(p - reinterpret_cast<const uint8_t*>(edge)));
            p++;
            uint64_t child_off = read_uleb_local(p, trie_end);
            if (child_off < export_size) stack.push_back({(uint32_t)child_off, f.prefix + label});
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "dylib", "export trie registered=%zu", added);
}

bool load_bundled_dylib_recursive(
    const std::string& path, const std::string& exe_dir, const std::vector<std::string>& inherited_rpaths) {
    if (g_loaded_dylibs.count(path)) return true;
    bir_diag_log(BIR_DIAG_INFO, "dylib", "load start path=%s", path.c_str());
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        bir_diag_log(BIR_DIAG_WARN, "dylib", "open failed path=%s errno=%d", path.c_str(), errno);
        return false;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 32) {
        bir_diag_log(BIR_DIAG_WARN, "dylib", "fstat failed or too small path=%s", path.c_str());
        close(fd);
        return false;
    }
    std::vector<uint8_t> raw((size_t)st.st_size);
    if (read(fd, raw.data(), raw.size()) != (ssize_t)raw.size()) {
        bir_diag_log(BIR_DIAG_WARN, "dylib", "read failed path=%s", path.c_str());
        close(fd);
        return false;
    }
    close(fd);

    MachOInspection info = inspect_macho(raw.data(), raw.size());
    if (!info.ok || info.is_encrypted) {
        bir_diag_log(BIR_DIAG_WARN, "dylib", "inspect failed path=%s err=%s encrypted=%d",
                     path.c_str(), info.error.empty() ? "?" : info.error.c_str(), info.is_encrypted ? 1 : 0);
        return false;
    }
    bir_diag_log(BIR_DIAG_INFO, "dylib", "inspected path=%s slice_offset=%llu slice_size=%llu",
                 path.c_str(), (unsigned long long)info.slice_offset, (unsigned long long)info.slice_size);
    g_loaded_dylibs.insert(path);

    const uint8_t* bin = raw.data() + info.slice_offset;
    size_t ssz = (size_t)info.slice_size;
    MachHeader64 hdr{}; memcpy(&hdr, bin, sizeof(hdr));

    std::vector<std::string> rpaths = inherited_rpaths;
    std::vector<std::string> deps;
    std::vector<const SegmentCommand64*> segs;
    std::vector<const SegmentCommand64*> dyld_segs;
    std::vector<const Section64*> all_sects;
    SymtabCommand symtab{};
    uint32_t chained_off = 0, chained_sz = 0;
    uint32_t rebase_off = 0, rebase_sz = 0, bind_off = 0, bind_sz = 0;
    uint32_t weak_bind_off = 0, weak_bind_sz = 0, lazy_bind_off = 0, lazy_bind_sz = 0;
    uint32_t export_off = 0, export_sz = 0;
    uint64_t min_vm = UINT64_MAX, max_vm = 0, text_vm = 0;

    size_t pos = sizeof(MachHeader64);
    for (uint32_t i = 0; i < hdr.ncmds && pos + 8 <= ssz; i++) {
        auto* lc = reinterpret_cast<const LoadCommand*>(bin + pos);
        if (lc->cmdsize < 8 || pos + lc->cmdsize > ssz) break;
        if (lc->cmd == kLcRpath && lc->cmdsize >= 12) {
            uint32_t so = 0; memcpy(&so, bin + pos + 8, 4);
            if (so < lc->cmdsize) rpaths.emplace_back(reinterpret_cast<const char*>(bin + pos + so));
        } else if ((lc->cmd == kLcLoadDylib || lc->cmd == kLcLoadWeakDylib) && lc->cmdsize >= 24) {
            uint32_t so = 0; memcpy(&so, bin + pos + 8, 4);
            if (so < lc->cmdsize) deps.emplace_back(reinterpret_cast<const char*>(bin + pos + so));
        } else if (lc->cmd == kLcSymtab) memcpy(&symtab, lc, sizeof(symtab));
        else if (lc->cmd == kLcDyldChainedFixup && lc->cmdsize >= 16) {
            memcpy(&chained_off, bin + pos + 8, 4); memcpy(&chained_sz, bin + pos + 12, 4);
        } else if ((lc->cmd == kLcDyldInfoOnly || lc->cmd == 0x22u) && lc->cmdsize >= 48) {
            memcpy(&rebase_off, bin + pos + 8, 4); memcpy(&rebase_sz, bin + pos + 12, 4);
            memcpy(&bind_off, bin + pos + 16, 4); memcpy(&bind_sz, bin + pos + 20, 4);
            memcpy(&weak_bind_off, bin + pos + 24, 4); memcpy(&weak_bind_sz, bin + pos + 28, 4);
            memcpy(&lazy_bind_off, bin + pos + 32, 4); memcpy(&lazy_bind_sz, bin + pos + 36, 4);
            memcpy(&export_off, bin + pos + 40, 4); memcpy(&export_sz, bin + pos + 44, 4);
        } else if (lc->cmd == 0x80000033u /* LC_DYLD_EXPORTS_TRIE */ && lc->cmdsize >= 16) {
            memcpy(&export_off, bin + pos + 8, 4); memcpy(&export_sz, bin + pos + 12, 4);
        } else if (lc->cmd == kLcSegment64) {
            auto* seg = reinterpret_cast<const SegmentCommand64*>(lc);
            dyld_segs.push_back(seg);
            if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0) {
                if (seg->vmaddr < min_vm) min_vm = seg->vmaddr;
                if (seg->vmaddr + seg->vmsize > max_vm) max_vm = seg->vmaddr + seg->vmsize;
                if (strcmp(seg->segname, "__TEXT") == 0) text_vm = seg->vmaddr;
                segs.push_back(seg);
                auto* sc = reinterpret_cast<const Section64*>(bin + pos + sizeof(SegmentCommand64));
                for (uint32_t s = 0; s < seg->nsects; s++) all_sects.push_back(&sc[s]);
            }
        }
        pos += lc->cmdsize;
    }

    bir_diag_log(BIR_DIAG_INFO, "dylib",
                 "parsed path=%s segs=%zu deps=%zu rpaths=%zu syms=%u chained_sz=%u rebase_sz=%u bind_sz=%u weak_sz=%u lazy_sz=%u",
                 path.c_str(), segs.size(), deps.size(), rpaths.size(), (unsigned)symtab.nsyms,
                 chained_sz, rebase_sz, bind_sz, weak_bind_sz, lazy_bind_sz);

    // 先递归加载同包内嵌依赖 dylib
    std::string ldir = dirname_of(path);
    for (const auto& d : deps) {
        if (starts_with(d, "/System/") || starts_with(d, "/usr/lib/")) continue;
        bool found = false;
        for (const auto& cand : expand_rpath_candidates(d, exe_dir, ldir, rpaths)) {
            if (access(cand.c_str(), R_OK) == 0) {
                bir_diag_log(BIR_DIAG_INFO, "dylib", "dep path=%s -> %s", path.c_str(), cand.c_str());
                load_bundled_dylib_recursive(cand, exe_dir, rpaths);
                found = true;
                break;
            }
        }
        if (!found) bir_diag_log(BIR_DIAG_WARN, "dylib", "dep unresolved path=%s dep=%s", path.c_str(), d.c_str());
    }

    if (min_vm >= max_vm) {
        bir_diag_log(BIR_DIAG_WARN, "dylib", "empty vm range path=%s", path.c_str());
        return false;
    }
    size_t psz = (size_t)sysconf(_SC_PAGESIZE);
    size_t mlen = ((size_t)(max_vm - min_vm) + psz - 1) & ~(psz - 1);
    void* base = mmap(nullptr, mlen, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        bir_diag_log(BIR_DIAG_ERROR, "dylib", "mmap failed path=%s len=%zu errno=%d", path.c_str(), mlen, errno);
        return false;
    }
    int64_t slide = reinterpret_cast<int64_t>(base) - static_cast<int64_t>(min_vm);
    bir_diag_log(BIR_DIAG_INFO, "dylib", "mapped path=%s base=0x%llx size=%zu slide=0x%llx",
                 path.c_str(), (unsigned long long)(uintptr_t)base, mlen, (unsigned long long)slide);
    bir_diag_register_module(base, mlen, path.c_str());

    for (const auto* seg : segs) {
        auto* dst = reinterpret_cast<uint8_t*>(static_cast<int64_t>(seg->vmaddr) + slide);
        if (seg->filesize > 0 && seg->fileoff + seg->filesize <= ssz) {
            memcpy(dst, bin + seg->fileoff, (size_t)seg->filesize);
        }
    }

    register_exported_symbols(bin, ssz, symtab, slide);
    if (export_sz > 0) {
        register_export_trie_symbols(bin, ssz, export_off, export_sz, min_vm, slide);
    }
    bir_diag_log(BIR_DIAG_INFO, "dylib", "exports registered path=%s", path.c_str());
    if (rebase_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "dylib", "rebases start path=%s size=%u", path.c_str(), rebase_sz);
        apply_dyld_info_rebases(bin, ssz, rebase_off, rebase_sz, dyld_segs, slide);
        bir_diag_log(BIR_DIAG_INFO, "dylib", "rebases done path=%s", path.c_str());
    }
    if (chained_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "dylib", "fixups start path=%s chained_sz=%u", path.c_str(), chained_sz);
        apply_chained_fixups(bin, ssz, chained_off, chained_sz, static_cast<uint8_t*>(base), text_vm, slide);
        bir_diag_log(BIR_DIAG_INFO, "dylib", "fixups done path=%s", path.c_str());
    }
    if (bind_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "dylib", "binds start path=%s size=%u", path.c_str(), bind_sz);
        apply_dyld_info_binds(bin, ssz, bind_off, bind_sz, dyld_segs, slide, false);
        bir_diag_log(BIR_DIAG_INFO, "dylib", "binds done path=%s", path.c_str());
    }
    if (weak_bind_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "dylib", "weak binds start path=%s size=%u", path.c_str(), weak_bind_sz);
        apply_dyld_info_binds(bin, ssz, weak_bind_off, weak_bind_sz, dyld_segs, slide, false);
        bir_diag_log(BIR_DIAG_INFO, "dylib", "weak binds done path=%s", path.c_str());
    }
    if (lazy_bind_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "dylib", "lazy binds start path=%s size=%u", path.c_str(), lazy_bind_sz);
        apply_dyld_info_binds(bin, ssz, lazy_bind_off, lazy_bind_sz, dyld_segs, slide, true);
        bir_diag_log(BIR_DIAG_INFO, "dylib", "lazy binds done path=%s", path.c_str());
    }
    for (const auto* s : all_sects) {
        if (s && s->size >= 16u && strncmp(s->segname, "__DATA", 6) == 0 &&
            strcmp(s->sectname, "__const") == 0) {
            uintptr_t sec_start = static_cast<uintptr_t>(static_cast<int64_t>(s->addr) + slide);
            bir_register_static_metadata_section(sec_start, static_cast<size_t>(s->size));
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "dylib", "objc sections start path=%s", path.c_str());
    register_macho_objc_sections(all_sects, slide);
    bir_diag_log(BIR_DIAG_INFO, "dylib", "objc sections done path=%s", path.c_str());
    bir_diag_log(BIR_DIAG_INFO, "dylib", "tlv init start path=%s", path.c_str());
    init_macho_tlv_sections(all_sects, slide);
    bir_diag_log(BIR_DIAG_INFO, "dylib", "tlv init done path=%s", path.c_str());

    for (const auto* seg : segs) {
        uintptr_t st_a = static_cast<uintptr_t>(static_cast<int64_t>(seg->vmaddr) + slide);
        uintptr_t al = st_a & ~(psz - 1);
        size_t l = ((st_a + (size_t)seg->vmsize - al) + psz - 1) & ~(psz - 1);
        int pr = ((seg->initprot & 1u) ? PROT_READ : 0) | ((seg->initprot & 2u) ? PROT_WRITE : 0) |
                 ((seg->initprot & 4u) ? PROT_EXEC : 0);
        if (pr & PROT_EXEC) __builtin___clear_cache(reinterpret_cast<char*>(al), reinterpret_cast<char*>(al + l));
        mprotect(reinterpret_cast<void*>(al), l, pr);
    }
    bir_diag_log(BIR_DIAG_INFO, "dylib", "mprotect done path=%s", path.c_str());

    bir_diag_log(BIR_DIAG_INFO, "dylib", "initializers start path=%s", path.c_str());
    run_macho_initializers(all_sects, text_vm, slide);
    bir_diag_log(BIR_DIAG_INFO, "dylib", "initializers done path=%s", path.c_str());
    return true;
}

} // namespace bir

extern "C" void* bir_resolve_loaded_dylib_symbol(const char* sym) {
    if (!sym) return nullptr;
    auto it = bir::g_exported_syms.find(sym);
    return (it != bir::g_exported_syms.end()) ? it->second : nullptr;
}
