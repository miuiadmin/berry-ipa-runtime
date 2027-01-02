// 真实 ARM64 Mach-O 64-bit / Fat 内存装载器与 dyld __got / __la_symbol_ptr 绑定器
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
#include <dlfcn.h>
#include <stdint.h>

#include <string>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/loader.h>
#else
#include <link.h>
#endif

extern "C" void bir_register_static_metadata_section(uintptr_t start, size_t size);

namespace bir {

// 登记宿主运行时自身的镜像范围，崩溃报告的模块映射才不会把运行时帧算到相邻映射里。
static void register_self_module() {
#if defined(__APPLE__)
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(&register_self_module), &info) || !info.dli_fbase) return;
    const uint8_t* base = static_cast<const uint8_t*>(info.dli_fbase);
    uint32_t magic = 0;
    memcpy(&magic, base, sizeof(magic));
    if (magic != MH_MAGIC_64) return;
    uint32_t ncmds = 0;
    memcpy(&ncmds, base + 16, sizeof(ncmds));
    uint64_t min_vm = UINT64_MAX, max_end = 0;
    const uint8_t* p = base + 32;
    for (uint32_t i = 0; i < ncmds; ++i) {
        uint32_t cmd = 0, cmdsize = 0;
        memcpy(&cmd, p, sizeof(cmd));
        memcpy(&cmdsize, p + 4, sizeof(cmdsize));
        if (cmdsize < 8) break;
        if (cmd == LC_SEGMENT_64) {
            const struct segment_command_64* seg = reinterpret_cast<const struct segment_command_64*>(p);
            if (seg->vmsize > 0 && strncmp(seg->segname, "__PAGEZERO", sizeof(seg->segname)) != 0) {
                if (seg->vmaddr < min_vm) min_vm = seg->vmaddr;
                const uint64_t end = seg->vmaddr + seg->vmsize;
                if (end > max_end) max_end = end;
            }
        }
        p += cmdsize;
    }
    if (max_end > min_vm) {
        bir_diag_register_module(info.dli_fbase, static_cast<size_t>(max_end - min_vm), "bir-runtime");
    }
#else
    struct SearchCtx {
        const void* probe;
        uintptr_t base;
        size_t size;
    } ctx{reinterpret_cast<const void*>(&register_self_module), 0, 0};
    dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* data) -> int {
        auto* c = static_cast<SearchCtx*>(data);
        const uintptr_t probe = reinterpret_cast<uintptr_t>(c->probe);
        uint64_t min_v = UINT64_MAX, max_e = 0;
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
            const ElfW(Phdr)& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD) continue;
            if (ph.p_vaddr < min_v) min_v = ph.p_vaddr;
            const uint64_t e = ph.p_vaddr + ph.p_memsz;
            if (e > max_e) max_e = e;
        }
        if (max_e > min_v) {
            const uintptr_t start = info->dlpi_addr + min_v;
            const uintptr_t end = info->dlpi_addr + max_e;
            if (probe >= start && probe < end) {
                c->base = start;
                c->size = static_cast<size_t>(end - start);
                return 1;
            }
        }
        return 0;
    }, &ctx);
    if (ctx.size > 0) {
        bir_diag_register_module(reinterpret_cast<const void*>(ctx.base), ctx.size, "bir-runtime");
    }
#endif
}

static int darwin_prot_to_linux(uint32_t p) {
    int out = 0;
    if (p & 1u) out |= PROT_READ;
    if (p & 2u) out |= PROT_WRITE;
    if (p & 4u) out |= PROT_EXEC;
    return out;
}

int run_macho_file(const char* path, int app_argc, char** app_argv) {
    register_self_module();
    bir_diag_log(BIR_DIAG_INFO, "launch", "run_macho_file path=%s", path ? path : "(null)");
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "[bir] open(%s) failed: %s\n", path, strerror(errno));
        bir_diag_log(BIR_DIAG_ERROR, "loader", "open failed path=%s errno=%d (%s) rc=10",
                     path ? path : "(null)", errno, strerror(errno));
        return 10;
    }
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 32) {
        bir_diag_log(BIR_DIAG_ERROR, "loader", "fstat failed or image too small path=%s errno=%d rc=11",
                     path ? path : "(null)", errno);
        close(fd);
        return 11;
    }
    std::vector<uint8_t> raw((size_t)st.st_size);
    if (read(fd, raw.data(), raw.size()) != (ssize_t)raw.size()) {
        bir_diag_log(BIR_DIAG_ERROR, "loader", "read failed path=%s size=%lld errno=%d rc=12",
                     path ? path : "(null)", (long long)st.st_size, errno);
        close(fd);
        return 12;
    }
    close(fd);

    MachOInspection info = inspect_macho(raw.data(), raw.size());
    if (!info.ok) {
        fprintf(stderr, "[bir] %s\n", info.error.c_str());
        bir_diag_log(BIR_DIAG_ERROR, "loader", "macho parse failed path=%s reason=%s rc=14",
                     path ? path : "(null)", info.error.empty() ? "unknown" : info.error.c_str());
        return 14;
    }
    bir_diag_log(BIR_DIAG_INFO, "loader",
                 "arch=%s slice_offset=%llu slice_size=%llu entry=0x%llx min_ios=%s encrypted=%d",
                 info.is_arm64e ? "arm64e" : "arm64",
                 (unsigned long long)info.slice_offset,
                 (unsigned long long)info.slice_size,
                 (unsigned long long)info.entry_offset,
                 info.min_ios.empty() ? "?" : info.min_ios.c_str(),
                 info.is_encrypted ? 1 : 0);
    if (info.is_encrypted) {
        fprintf(stderr, "[bir] FairPlay encrypted Mach-O (cryptid != 0); supply decrypted .ipa\n");
        bir_diag_log(BIR_DIAG_ERROR, "loader", "fairplay encrypted mach-o (cryptid != 0) path=%s rc=15",
                     path ? path : "(null)");
        return 15;
    }

    const uint8_t* bin = raw.data() + info.slice_offset;
    size_t ssz = (size_t)info.slice_size;
    MachHeader64 hdr{}; memcpy(&hdr, bin, sizeof(hdr));

    uint64_t min_vm = UINT64_MAX, max_vm = 0, text_vm = 0;
    SymtabCommand symtab{};
    DysymtabCommand dysymtab{};
    uint32_t chained_off = 0, chained_sz = 0;
    uint32_t dyld_rebase_off = 0, dyld_rebase_sz = 0;
    uint32_t dyld_bind_off = 0, dyld_bind_sz = 0, dyld_lazy_off = 0, dyld_lazy_sz = 0;
    uint32_t dyld_weak_off = 0, dyld_weak_sz = 0;
    std::vector<const SegmentCommand64*> segs;
    std::vector<const SegmentCommand64*> dyld_segs;
    std::vector<const Section64*> ptr_sects;
    std::vector<const Section64*> all_sects;
    std::vector<std::string> rpaths;
    std::vector<std::string> dylib_deps;

    size_t pos = sizeof(MachHeader64);
    for (uint32_t i = 0; i < hdr.ncmds && pos + sizeof(LoadCommand) <= ssz; i++) {
        auto* lc = reinterpret_cast<const LoadCommand*>(bin + pos);
        if (lc->cmdsize < 8 || pos + lc->cmdsize > ssz) break;
        if (lc->cmd == kLcSymtab) memcpy(&symtab, lc, sizeof(symtab));
        else if (lc->cmd == kLcDysymtab) memcpy(&dysymtab, lc, sizeof(dysymtab));
        else if (lc->cmd == kLcRpath && lc->cmdsize >= 12) {
            uint32_t so = 0;
            memcpy(&so, bin + pos + 8, 4);
            if (so < lc->cmdsize) {
                const char* s = reinterpret_cast<const char*>(bin + pos + so);
                rpaths.emplace_back(s, strnlen(s, lc->cmdsize - so));
            }
        } else if ((lc->cmd == kLcLoadDylib || lc->cmd == kLcLoadWeakDylib) && lc->cmdsize >= 24) {
            uint32_t so = 0;
            memcpy(&so, bin + pos + 8, 4);
            if (so < lc->cmdsize) {
                const char* s = reinterpret_cast<const char*>(bin + pos + so);
                dylib_deps.emplace_back(s, strnlen(s, lc->cmdsize - so));
            }
        }
        else if (lc->cmd == kLcDyldChainedFixup && lc->cmdsize >= 16) {
            memcpy(&chained_off, bin + pos + 8, 4);
            memcpy(&chained_sz, bin + pos + 12, 4);
        } else if ((lc->cmd == kLcDyldInfoOnly || lc->cmd == 0x22u) && lc->cmdsize >= 48) {
            memcpy(&dyld_rebase_off, bin + pos + 8, 4);
            memcpy(&dyld_rebase_sz, bin + pos + 12, 4);
            memcpy(&dyld_bind_off, bin + pos + 16, 4);
            memcpy(&dyld_bind_sz, bin + pos + 20, 4);
            memcpy(&dyld_weak_off, bin + pos + 24, 4);
            memcpy(&dyld_weak_sz, bin + pos + 28, 4);
            memcpy(&dyld_lazy_off, bin + pos + 32, 4);
            memcpy(&dyld_lazy_sz, bin + pos + 36, 4);
        } else if (lc->cmd == kLcSegment64) {
            auto* seg = reinterpret_cast<const SegmentCommand64*>(lc);
            dyld_segs.push_back(seg);
            if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0) {
                if (seg->vmaddr < min_vm) min_vm = seg->vmaddr;
                if (seg->vmaddr + seg->vmsize > max_vm) max_vm = seg->vmaddr + seg->vmsize;
                if (strcmp(seg->segname, "__TEXT") == 0) text_vm = seg->vmaddr;
                segs.push_back(seg);
                auto* sc = reinterpret_cast<const Section64*>(bin + pos + sizeof(SegmentCommand64));
                for (uint32_t s = 0; s < seg->nsects; s++) {
                    all_sects.push_back(&sc[s]);
                    uint32_t stype = sc[s].flags & 0xffu;
                    if (stype == 0x6u || stype == 0x7u) ptr_sects.push_back(&sc[s]);
                }
            }
        }
        pos += lc->cmdsize;
    }

    bir_diag_log(BIR_DIAG_INFO, "loader",
                 "parsed segs=%zu ptr_sects=%zu deps=%zu rpaths=%zu syms=%u chained_off=%u chained_sz=%u rebase_sz=%u bind_sz=%u weak_sz=%u lazy_sz=%u",
                 segs.size(), ptr_sects.size(), dylib_deps.size(), rpaths.size(), (unsigned)symtab.nsyms,
                 chained_off, chained_sz, dyld_rebase_sz, dyld_bind_sz, dyld_weak_sz, dyld_lazy_sz);

    if (info.entry_offset == 0 || min_vm >= max_vm) {
        fprintf(stderr, "[bir] missing LC_MAIN\n");
        bir_diag_log(BIR_DIAG_ERROR, "loader", "missing LC_MAIN or empty vm range entry_offset=%llu rc=16",
                     (unsigned long long)info.entry_offset);
        return 16;
    }

    // 2b. 在主二进制 GOT / Chained Fixups 绑定前，递归装载随包内嵌的非系统 @rpath/@executable_path dylib
    size_t bundled_deps_loaded = 0;
    {
        std::string exe_path_str(path);
        size_t slash = exe_path_str.find_last_of('/');
        std::string exe_dir = (slash == std::string::npos) ? "." : exe_path_str.substr(0, slash);
        for (const auto& dep : dylib_deps) {
            if (dep.compare(0, 8, "/System/") == 0 || dep.compare(0, 9, "/usr/lib/") == 0) continue;
            bool found = false;
            for (const auto& cand : expand_rpath_candidates(dep, exe_dir, exe_dir, rpaths)) {
                if (access(cand.c_str(), R_OK) == 0) {
                    bir_diag_log(BIR_DIAG_INFO, "loader", "bundled dep=%s -> %s", dep.c_str(), cand.c_str());
                    if (load_bundled_dylib_recursive(cand, exe_dir, rpaths)) ++bundled_deps_loaded;
                    found = true;
                    break;
                }
            }
            if (!found) bir_diag_log(BIR_DIAG_WARN, "loader", "bundled dep not found: %s", dep.c_str());
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "loader", "bundled dylib preload scan done deps=%zu",
                 bundled_deps_loaded);

    size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
    size_t map_len = ((size_t)(max_vm - min_vm) + page_sz - 1) & ~(page_sz - 1);
    void* base = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        bir_diag_log(BIR_DIAG_ERROR, "loader", "mmap failed len=%zu errno=%d rc=17", map_len, errno);
        return 17;
    }
    int64_t slide = reinterpret_cast<int64_t>(base) - static_cast<int64_t>(min_vm);
    bir_diag_log(BIR_DIAG_INFO, "loader", "mapped main base=0x%llx len=%zu slide=0x%llx",
                 (unsigned long long)(uintptr_t)base, map_len, (unsigned long long)slide);
    bir_diag_register_module(base, map_len, path ? path : "(main)");

    for (const auto* seg : segs) {
        auto* dst = reinterpret_cast<uint8_t*>(static_cast<int64_t>(seg->vmaddr) + slide);
        if (seg->filesize > 0 && seg->fileoff + seg->filesize <= ssz) {
            memcpy(dst, bin + seg->fileoff, (size_t)seg->filesize);
        }
    }

    if (symtab.nsyms > 0 && dysymtab.nindirectsyms > 0 &&
        symtab.symoff + symtab.nsyms * sizeof(Nlist64) <= ssz &&
        dysymtab.indirectsymoff + dysymtab.nindirectsyms * 4 <= ssz) {
        auto* syms = reinterpret_cast<const Nlist64*>(bin + symtab.symoff);
        const char* strtab = reinterpret_cast<const char*>(bin + symtab.stroff);
        auto* indirects = reinterpret_cast<const uint32_t*>(bin + dysymtab.indirectsymoff);
        for (const auto* sc : ptr_sects) {
            uint32_t cnt = (uint32_t)(sc->size / 8u);
            auto* slots = reinterpret_cast<void**>(static_cast<int64_t>(sc->addr) + slide);
            for (uint32_t k = 0; k < cnt; k++) {
                uint32_t ip = sc->reserved1 + k;
                if (ip >= dysymtab.nindirectsyms) continue;
                uint32_t si = indirects[ip];
                if (si >= symtab.nsyms) continue;
                uint32_t sx = syms[si].n_strx;
                if (sx >= symtab.strsize) continue;
                const char* nm = strtab + sx;
                void* target = bir_resolve_symbol(nm);
                if (target) slots[k] = target;
                else {
                    fprintf(stderr, "[bir] unresolved symbol: %s\n", nm);
                    bir_diag_log(BIR_DIAG_WARN, "loader", "unresolved symbol: %s", nm);
                }
            }
        }
    }

    // 3b. 现代 Xcode LC_DYLD_CHAINED_FIXUPS（含 arm64e 去 PAC）与经典 LC_DYLD_INFO_ONLY 绑定
    size_t chained_rebased = 0, chained_bound = 0;
    if (dyld_rebase_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "loader", "main rebases start size=%u", dyld_rebase_sz);
        apply_dyld_info_rebases(bin, ssz, dyld_rebase_off, dyld_rebase_sz, dyld_segs, slide);
        bir_diag_log(BIR_DIAG_INFO, "loader", "main rebases done");
    }
    if (chained_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "loader", "main fixups start chained_sz=%u", chained_sz);
        apply_chained_fixups(bin, ssz, chained_off, chained_sz, static_cast<uint8_t*>(base), text_vm, slide,
                             &chained_rebased, &chained_bound);
        bir_diag_log(BIR_DIAG_INFO, "loader", "main fixups done");
    }
    if (dyld_bind_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "loader", "main dyld bind start size=%u", dyld_bind_sz);
        apply_dyld_info_binds(bin, ssz, dyld_bind_off, dyld_bind_sz, dyld_segs, slide, false);
        bir_diag_log(BIR_DIAG_INFO, "loader", "main dyld bind done");
    }
    if (dyld_weak_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "loader", "main weak bind start size=%u", dyld_weak_sz);
        apply_dyld_info_binds(bin, ssz, dyld_weak_off, dyld_weak_sz, dyld_segs, slide, false);
        bir_diag_log(BIR_DIAG_INFO, "loader", "main weak bind done");
    }
    if (dyld_lazy_sz > 0) {
        bir_diag_log(BIR_DIAG_INFO, "loader", "main lazy bind start size=%u", dyld_lazy_sz);
        apply_dyld_info_binds(bin, ssz, dyld_lazy_off, dyld_lazy_sz, dyld_segs, slide, true);
        bir_diag_log(BIR_DIAG_INFO, "loader", "main lazy bind done");
    }
    bir_diag_log(BIR_DIAG_INFO, "loader", "fixups chained=%zu binds=%u lazy=%u",
                 chained_rebased + chained_bound, dyld_bind_sz, dyld_lazy_sz);

    // 3c. 自动注册 Mach-O 内的 Objective-C 2.0 元数据节（__objc_selrefs / __objc_classlist / __objc_catlist / __cfstring）
    for (const auto* s : all_sects) {
        if (s && s->size >= 16u && strncmp(s->segname, "__DATA", 6) == 0 &&
            strcmp(s->sectname, "__const") == 0) {
            uintptr_t sec_start = static_cast<uintptr_t>(static_cast<int64_t>(s->addr) + slide);
            bir_register_static_metadata_section(sec_start, static_cast<size_t>(s->size));
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "loader", "main objc sections start sections=%zu", all_sects.size());
    register_macho_objc_sections(all_sects, slide);
    bir_diag_log(BIR_DIAG_INFO, "loader", "main objc sections done");

    // 3d. 初始化 Mach-O Darwin TLV 节（S_THREAD_LOCAL_VARIABLES / __thread_data / __thread_bss）
    bir_diag_log(BIR_DIAG_INFO, "loader", "main tlv init start");
    init_macho_tlv_sections(all_sects, slide);
    bir_diag_log(BIR_DIAG_INFO, "loader", "main tlv init done");

    for (const auto* seg : segs) {
        uintptr_t st_addr = static_cast<uintptr_t>(static_cast<int64_t>(seg->vmaddr) + slide);
        uintptr_t aligned = st_addr & ~(page_sz - 1);
        size_t len = ((st_addr + (size_t)seg->vmsize - aligned) + page_sz - 1) & ~(page_sz - 1);
        int prot = darwin_prot_to_linux(seg->initprot);
        if (prot & PROT_EXEC) {
            __builtin___clear_cache(reinterpret_cast<char*>(aligned), reinterpret_cast<char*>(aligned + len));
        }
        mprotect(reinterpret_cast<void*>(aligned), len, prot);
    }
    bir_diag_log(BIR_DIAG_INFO, "loader", "main mprotect done");

    // 4b. 执行主二进制 __mod_init_func / __init_offsets 静态构造器，再进入 LC_MAIN
    bir_diag_log(BIR_DIAG_INFO, "loader", "running mod initializers sections=%zu", all_sects.size());
    bir_diag_log(BIR_DIAG_INFO, "loader", "initializers start module=%s", path ? path : "(main)");
    run_macho_initializers(all_sects, text_vm, slide);
    bir_diag_log(BIR_DIAG_INFO, "loader", "initializers done");

    using MainFn = int (*)(int, char**);
    bir_diag_log(BIR_DIAG_INFO, "loader", "entering LC_MAIN entry=0x%llx",
                 (unsigned long long)(text_vm + info.entry_offset));
    auto entry = reinterpret_cast<MainFn>(static_cast<int64_t>(text_vm + info.entry_offset) + slide);
    int rc = entry(app_argc, app_argv);
    bir_diag_log(BIR_DIAG_INFO, "loader", "LC_MAIN returned rc=%d", rc);
    munmap(base, map_len);
    return rc;
}

} // namespace bir

extern "C" int bir_runtime_exec_macho(const char* macho_path, int argc, char** argv) {
    return bir::run_macho_file(macho_path, argc, argv);
}
