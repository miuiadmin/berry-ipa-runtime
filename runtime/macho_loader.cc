// ARM64 Mach-O 64-bit / Fat Universal 装载器与 dyld 间接符号表 (__got / __la_symbol_ptr) 绑定器
#include "macho.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

static uint32_t bswap32(uint32_t x) {
    return ((x & 0xffu) << 24) | ((x & 0xff00u) << 8) | ((x & 0xff0000u) >> 8) | ((x >> 24) & 0xffu);
}

static int darwin_prot_to_linux(uint32_t p) {
    int out = 0;
    if (p & 1u) out |= PROT_READ;
    if (p & 2u) out |= PROT_WRITE;
    if (p & 4u) out |= PROT_EXEC;
    return out;
}

int bir_run_macho(const char* path, int app_argc, char** app_argv) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "[bir] open(%s) failed: %s\n", path, strerror(errno)); return 10; }
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 32) { close(fd); return 11; }

    std::vector<uint8_t> raw((size_t)st.st_size);
    if (read(fd, raw.data(), raw.size()) != (ssize_t)raw.size()) { close(fd); return 12; }
    close(fd);

    size_t slice_off = 0, slice_sz = raw.size();
    uint32_t magic0 = *reinterpret_cast<const uint32_t*>(raw.data());
    if (bswap32(magic0) == BIR_FAT_MAGIC) {
        uint32_t nfat = bswap32(*reinterpret_cast<const uint32_t*>(raw.data() + 4));
        bool found = false;
        for (uint32_t i = 0; i < nfat && 8 + (i + 1) * 20 <= raw.size(); i++) {
            const uint32_t* f = reinterpret_cast<const uint32_t*>(raw.data() + 8 + i * 20);
            if (bswap32(f[0]) == BIR_CPU_ARM64) {
                slice_off = bswap32(f[2]);
                slice_sz = bswap32(f[3]);
                found = true;
                break;
            }
        }
        if (!found || slice_off + slice_sz > raw.size()) {
            fprintf(stderr, "[bir] no arm64 slice in fat binary\n");
            return 13;
        }
    }

    const uint8_t* bin = raw.data() + slice_off;
    auto* hdr = reinterpret_cast<const BirMachHeader64*>(bin);
    if (hdr->magic != BIR_MH_MAGIC_64 || hdr->cputype != BIR_CPU_ARM64) {
        fprintf(stderr, "[bir] not a valid ARM64 Mach-O 64-bit binary\n");
        return 14;
    }

    // 1. 扫描 Load Commands：收集段范围、LC_MAIN、加密标记、符号表与间接符号表
    uint64_t min_vm = UINT64_MAX, max_vm = 0;
    uint64_t text_vm = 0;
    uint64_t entry_off = 0;
    bool has_entry = false;
    BirSymtabCmd symtab{};
    BirDysymtabCmd dysymtab{};
    std::vector<const BirSegment64*> segs;
    std::vector<const BirSection64*> ptr_sects;

    size_t pos = sizeof(BirMachHeader64);
    for (uint32_t i = 0; i < hdr->ncmds && pos + sizeof(BirLoadCommand) <= slice_sz; i++) {
        auto* lc = reinterpret_cast<const BirLoadCommand*>(bin + pos);
        if (lc->cmdsize < 8 || pos + lc->cmdsize > slice_sz) break;
        if (lc->cmd == BIR_LC_ENCRYPTION_INFO_64) {
            auto* ei = reinterpret_cast<const BirEncInfo64*>(lc);
            if (ei->cryptid != 0) {
                fprintf(stderr, "[bir] FairPlay encrypted binary (cryptid=%u); decrypt .ipa first\n", ei->cryptid);
                return 15;
            }
        } else if (lc->cmd == BIR_LC_MAIN) {
            auto* ep = reinterpret_cast<const BirEntryPointCmd*>(lc);
            entry_off = ep->entryoff;
            has_entry = true;
        } else if (lc->cmd == BIR_LC_SYMTAB) {
            symtab = *reinterpret_cast<const BirSymtabCmd*>(lc);
        } else if (lc->cmd == BIR_LC_DYSYMTAB) {
            dysymtab = *reinterpret_cast<const BirDysymtabCmd*>(lc);
        } else if (lc->cmd == BIR_LC_SEGMENT_64) {
            auto* seg = reinterpret_cast<const BirSegment64*>(lc);
            if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0) {
                if (seg->vmaddr < min_vm) min_vm = seg->vmaddr;
                if (seg->vmaddr + seg->vmsize > max_vm) max_vm = seg->vmaddr + seg->vmsize;
                if (strcmp(seg->segname, "__TEXT") == 0) text_vm = seg->vmaddr;
                segs.push_back(seg);
                auto* sc = reinterpret_cast<const BirSection64*>(bin + pos + sizeof(BirSegment64));
                for (uint32_t s = 0; s < seg->nsects; s++) {
                    uint32_t stype = sc[s].flags & 0xffu;
                    if (stype == 0x6u /* NON_LAZY_SYMBOL_POINTERS */ || stype == 0x7u /* LAZY_SYMBOL_POINTERS */) {
                        ptr_sects.push_back(&sc[s]);
                    }
                }
            }
        }
        pos += lc->cmdsize;
    }

    if (!has_entry || min_vm >= max_vm) {
        fprintf(stderr, "[bir] missing LC_MAIN or loadable segments\n");
        return 16;
    }

    // 2. 一次性保留连续虚拟地址空间（动态适配 4 KB / 16 KB 宿主页大小）
    size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
    size_t map_len = ((size_t)(max_vm - min_vm) + page_sz - 1) & ~(page_sz - 1);
    void* base = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) { fprintf(stderr, "[bir] mmap failed\n"); return 17; }
    int64_t slide = reinterpret_cast<int64_t>(base) - static_cast<int64_t>(min_vm);

    for (const auto* seg : segs) {
        uint8_t* dst = reinterpret_cast<uint8_t*>(static_cast<int64_t>(seg->vmaddr) + slide);
        if (seg->filesize > 0 && seg->fileoff + seg->filesize <= slice_sz) {
            memcpy(dst, bin + seg->fileoff, (size_t)seg->filesize);
        }
    }

    // 3. 解析并绑定 __got / __la_symbol_ptr 间接符号指针表到洁净室 Darwin/ObjC/UIKit 运行时
    if (symtab.nsyms > 0 && dysymtab.nindirectsyms > 0 &&
        symtab.symoff + symtab.nsyms * sizeof(BirNlist64) <= slice_sz &&
        dysymtab.indirectsymoff + dysymtab.nindirectsyms * 4 <= slice_sz) {
        auto* syms = reinterpret_cast<const BirNlist64*>(bin + symtab.symoff);
        const char* strtab = reinterpret_cast<const char*>(bin + symtab.stroff);
        auto* indirects = reinterpret_cast<const uint32_t*>(bin + dysymtab.indirectsymoff);

        for (const auto* sc : ptr_sects) {
            uint32_t count = (uint32_t)(sc->size / 8u);
            auto* slots = reinterpret_cast<void**>(static_cast<int64_t>(sc->addr) + slide);
            for (uint32_t k = 0; k < count; k++) {
                uint32_t idx_pos = sc->reserved1 + k;
                if (idx_pos >= dysymtab.nindirectsyms) continue;
                uint32_t sym_idx = indirects[idx_pos];
                if (sym_idx >= symtab.nsyms) continue;
                uint32_t strx = syms[sym_idx].n_strx;
                if (strx >= symtab.strsize) continue;
                const char* sname = strtab + strx;
                void* target = bir_resolve_symbol(sname);
                if (!target) {
                    fprintf(stderr, "[bir] warning: unresolved Darwin symbol '%s'\n", sname);
                } else {
                    slots[k] = target;
                }
            }
        }
    }

    // 4. 按段权限执行 mprotect（同时对 __TEXT 刷 ARM64 指令缓存）
    for (const auto* seg : segs) {
        uintptr_t start = static_cast<uintptr_t>(static_cast<int64_t>(seg->vmaddr) + slide);
        uintptr_t aligned_start = start & ~(page_sz - 1);
        size_t len = ((start + (size_t)seg->vmsize - aligned_start) + page_sz - 1) & ~(page_sz - 1);
        int prot = darwin_prot_to_linux(seg->initprot);
        if (prot & PROT_EXEC) {
            __builtin___clear_cache(reinterpret_cast<char*>(aligned_start),
                                    reinterpret_cast<char*>(aligned_start + len));
        }
        mprotect(reinterpret_cast<void*>(aligned_start), len, prot);
    }

    // 5. 跳转执行真实 ARM64 Mach-O LC_MAIN 入口！
    using MainFn = int (*)(int, char**);
    auto entry = reinterpret_cast<MainFn>(static_cast<int64_t>(text_vm + entry_off) + slide);
    int rc = entry(app_argc, app_argv);
    munmap(base, map_len);
    return rc;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: bir <macho-executable> [--space <id>] [--data <dir>]\n");
        return 2;
    }
    const char* exe = argv[1];
    const char* space_id = getenv("BIR_SPACE_ID");
    const char* data_dir = getenv("BIR_DATA_DIR");
    for (int i = 2; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--space") == 0) space_id = argv[++i];
        else if (strcmp(argv[i], "--data") == 0) data_dir = argv[++i];
    }
    bir_init_frameworks(exe, data_dir, space_id);
    return bir_run_macho(exe, 1, argv + 1);
}
