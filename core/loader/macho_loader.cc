// 真实 ARM64 Mach-O 64-bit / Fat 内存装载器与 dyld __got / __la_symbol_ptr 绑定器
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

#include <vector>

namespace bir {

static int darwin_prot_to_linux(uint32_t p) {
    int out = 0;
    if (p & 1u) out |= PROT_READ;
    if (p & 2u) out |= PROT_WRITE;
    if (p & 4u) out |= PROT_EXEC;
    return out;
}

int run_macho_file(const char* path, int app_argc, char** app_argv) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "[bir] open(%s) failed: %s\n", path, strerror(errno)); return 10; }
    struct stat st{};
    if (fstat(fd, &st) != 0 || st.st_size < 32) { close(fd); return 11; }
    std::vector<uint8_t> raw((size_t)st.st_size);
    if (read(fd, raw.data(), raw.size()) != (ssize_t)raw.size()) { close(fd); return 12; }
    close(fd);

    MachOInspection info = inspect_macho(raw.data(), raw.size());
    if (!info.ok) { fprintf(stderr, "[bir] %s\n", info.error.c_str()); return 14; }
    if (info.is_encrypted) {
        fprintf(stderr, "[bir] FairPlay encrypted Mach-O (cryptid != 0); supply decrypted .ipa\n");
        return 15;
    }

    const uint8_t* bin = raw.data() + info.slice_offset;
    size_t ssz = (size_t)info.slice_size;
    MachHeader64 hdr{}; memcpy(&hdr, bin, sizeof(hdr));

    uint64_t min_vm = UINT64_MAX, max_vm = 0, text_vm = 0;
    SymtabCommand symtab{};
    DysymtabCommand dysymtab{};
    std::vector<const SegmentCommand64*> segs;
    std::vector<const Section64*> ptr_sects;

    size_t pos = sizeof(MachHeader64);
    for (uint32_t i = 0; i < hdr.ncmds && pos + sizeof(LoadCommand) <= ssz; i++) {
        auto* lc = reinterpret_cast<const LoadCommand*>(bin + pos);
        if (lc->cmdsize < 8 || pos + lc->cmdsize > ssz) break;
        if (lc->cmd == kLcSymtab) memcpy(&symtab, lc, sizeof(symtab));
        else if (lc->cmd == kLcDysymtab) memcpy(&dysymtab, lc, sizeof(dysymtab));
        else if (lc->cmd == kLcSegment64) {
            auto* seg = reinterpret_cast<const SegmentCommand64*>(lc);
            if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0) {
                if (seg->vmaddr < min_vm) min_vm = seg->vmaddr;
                if (seg->vmaddr + seg->vmsize > max_vm) max_vm = seg->vmaddr + seg->vmsize;
                if (strcmp(seg->segname, "__TEXT") == 0) text_vm = seg->vmaddr;
                segs.push_back(seg);
                auto* sc = reinterpret_cast<const Section64*>(bin + pos + sizeof(SegmentCommand64));
                for (uint32_t s = 0; s < seg->nsects; s++) {
                    uint32_t stype = sc[s].flags & 0xffu;
                    if (stype == 0x6u || stype == 0x7u) ptr_sects.push_back(&sc[s]);
                }
            }
        }
        pos += lc->cmdsize;
    }

    if (info.entry_offset == 0 || min_vm >= max_vm) { fprintf(stderr, "[bir] missing LC_MAIN\n"); return 16; }

    size_t page_sz = (size_t)sysconf(_SC_PAGESIZE);
    size_t map_len = ((size_t)(max_vm - min_vm) + page_sz - 1) & ~(page_sz - 1);
    void* base = mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return 17;
    int64_t slide = reinterpret_cast<int64_t>(base) - static_cast<int64_t>(min_vm);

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
                else fprintf(stderr, "[bir] unresolved symbol: %s\n", nm);
            }
        }
    }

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

    using MainFn = int (*)(int, char**);
    auto entry = reinterpret_cast<MainFn>(static_cast<int64_t>(text_vm + info.entry_offset) + slide);
    int rc = entry(app_argc, app_argv);
    munmap(base, map_len);
    return rc;
}

} // namespace bir

extern "C" int bir_runtime_exec_macho(const char* macho_path, int argc, char** argv) {
    return bir::run_macho_file(macho_path, argc, argv);
}
