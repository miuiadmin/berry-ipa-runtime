// ARM64 Mach-O 64-bit / Fat Binary 常量与核心结构体定义
#pragma once
#include <stdint.h>

constexpr uint32_t BIR_MH_MAGIC_64 = 0xFEEDFACFu;
constexpr uint32_t BIR_FAT_MAGIC   = 0xCAFEBABEu;
constexpr uint32_t BIR_CPU_ARM64   = 0x0100000Cu;

constexpr uint32_t BIR_LC_SYMTAB               = 0x02u;
constexpr uint32_t BIR_LC_DYSYMTAB             = 0x0Bu;
constexpr uint32_t BIR_LC_LOAD_DYLIB           = 0x0Cu;
constexpr uint32_t BIR_LC_SEGMENT_64           = 0x19u;
constexpr uint32_t BIR_LC_ENCRYPTION_INFO_64   = 0x2Cu;
constexpr uint32_t BIR_LC_MAIN                 = 0x80000028u;
constexpr uint32_t BIR_LC_DYLD_INFO_ONLY       = 0x80000022u;
constexpr uint32_t BIR_LC_DYLD_CHAINED_FIXUPS  = 0x80000034u;

struct BirMachHeader64 {
    uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};

struct BirLoadCommand { uint32_t cmd, cmdsize; };

struct BirSegment64 {
    uint32_t cmd, cmdsize;
    char     segname[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    uint32_t maxprot, initprot, nsects, flags;
};

struct BirSection64 {
    char     sectname[16];
    char     segname[16];
    uint64_t addr, size;
    uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};

struct BirSymtabCmd { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };

struct BirDysymtabCmd {
    uint32_t cmd, cmdsize;
    uint32_t ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym, nundefsym;
    uint32_t tocoff, ntoc, modtaboff, nmodtab, extrefsymoff, nextrefsyms;
    uint32_t indirectsymoff, nindirectsyms, extreloff, nextrel, locreloff, nlocrel;
};

struct BirNlist64 {
    uint32_t n_strx;
    uint8_t  n_type, n_sect;
    uint16_t n_desc;
    uint64_t n_value;
};

struct BirEntryPointCmd { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; };
struct BirEncInfo64 { uint32_t cmd, cmdsize, cryptoff, cryptsize, cryptid, pad; };

// 运行时内部符号与 ObjC 接口
extern "C" void* bir_resolve_symbol(const char* darwin_sym);
extern "C" void  bir_init_frameworks(const char* bundle_dir, const char* data_dir, const char* space_id);
extern "C" void* bir_objc_lookup_imp(void* obj, const char* sel);
