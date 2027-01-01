// Mach-O 64-bit / Fat Universal / LC_DYLD_CHAINED_FIXUPS 与检查器接口
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace bir {

constexpr uint32_t kMachMagic64        = 0xFEEDFACFu;
constexpr uint32_t kFatMagic           = 0xCAFEBABEu;
constexpr uint32_t kCpuTypeArm64       = 0x0100000Cu;
constexpr uint32_t kCpuSubtypeArm64e   = 2u;

constexpr uint32_t kLcSymtab           = 0x02u;
constexpr uint32_t kLcDysymtab         = 0x0Bu;
constexpr uint32_t kLcLoadDylib        = 0x0Cu;
constexpr uint32_t kLcSegment64        = 0x19u;
constexpr uint32_t kLcEncryptionInfo64 = 0x2Cu;
constexpr uint32_t kLcBuildVersion     = 0x32u;
constexpr uint32_t kLcLoadWeakDylib    = 0x80000018u;
constexpr uint32_t kLcRpath            = 0x8000001Cu;
constexpr uint32_t kLcDyldInfoOnly     = 0x80000022u;
constexpr uint32_t kLcMain             = 0x80000028u;
constexpr uint32_t kLcDyldChainedFixup = 0x80000034u;

struct MachHeader64 {
    uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};
struct LoadCommand { uint32_t cmd, cmdsize; };
struct SegmentCommand64 {
    uint32_t cmd, cmdsize;
    char segname[16];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    uint32_t maxprot, initprot, nsects, flags;
};
struct Section64 {
    char sectname[16], segname[16];
    uint64_t addr, size;
    uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};
struct SymtabCommand { uint32_t cmd, cmdsize, symoff, nsyms, stroff, strsize; };
struct DysymtabCommand {
    uint32_t cmd, cmdsize;
    uint32_t ilocalsym, nlocalsym, iextdefsym, nextdefsym, iundefsym, nundefsym;
    uint32_t tocoff, ntoc, modtaboff, nmodtab, extrefsymoff, nextrefsyms;
    uint32_t indirectsymoff, nindirectsyms, extreloff, nextrel, locreloff, nlocrel;
};
struct Nlist64 { uint32_t n_strx; uint8_t n_type, n_sect; uint16_t n_desc; uint64_t n_value; };
struct EntryPointCommand { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; };
struct EncryptionInfo64 { uint32_t cmd, cmdsize, cryptoff, cryptsize, cryptid, pad; };

struct MachOInspection {
    bool ok = false;
    std::string error;
    uint64_t slice_offset = 0;
    uint64_t slice_size = 0;
    uint64_t entry_offset = 0;
    bool is_arm64e = false;
    bool is_encrypted = false;
    bool has_chained_fixups = false;
    std::string min_ios;
    std::vector<std::string> segments;
    std::vector<std::string> dylibs;
};

MachOInspection inspect_macho(const uint8_t* data, size_t size);
// 解析位于缓冲区起始处的单个 64-bit ARM64/ARM64e Mach-O（不含 Fat 头；用于流式截取片头）
MachOInspection inspect_macho_thin(const uint8_t* data, size_t size);
int run_macho_file(const char* path, int app_argc, char** app_argv);

bool apply_chained_fixups(
    const uint8_t* bin, size_t slice_sz,
    uint32_t dataoff, uint32_t datasize,
    uint8_t* image_base, uint64_t text_vm, int64_t slide,
    size_t* out_rebased = nullptr, size_t* out_bound = nullptr);

// 经典 LC_DYLD_INFO_ONLY 的 rebase 字节码（指针内部重定位 +slide，兼容 iOS 12–14 旧式 dylib/主程序）
void apply_dyld_info_rebases(
    const uint8_t* bin, size_t slice_sz,
    uint32_t rebase_off, uint32_t rebase_size,
    const std::vector<const SegmentCommand64*>& segs, int64_t slide);

// 经典 LC_DYLD_INFO_ONLY 的 bind / weak_bind / lazy_bind 字节码；lazy_stream=true 时遇 DONE 继续处理下一条目
void apply_dyld_info_binds(
    const uint8_t* bin, size_t slice_sz,
    uint32_t bind_off, uint32_t bind_size,
    const std::vector<const SegmentCommand64*>& segs, int64_t slide,
    bool lazy_stream = false);

void register_macho_objc_sections(
    const std::vector<const Section64*>& all_sections, int64_t slide);

struct DyldCacheMappingInfo {
    uint64_t address;
    uint64_t size;
    uint64_t file_offset;
    uint32_t max_prot;
    uint32_t init_prot;
};
struct DyldCacheImageEntry { uint64_t address; std::string path; };
struct DyldCacheIndex {
    bool ok = false;
    std::string arch;
    std::vector<DyldCacheMappingInfo> mappings;
    std::vector<DyldCacheImageEntry> images;
};
DyldCacheIndex parse_dyld_shared_cache_index(const uint8_t* data, size_t size);

std::vector<std::string> expand_rpath_candidates(
    const std::string& install_name,
    const std::string& exe_dir,
    const std::string& loader_dir,
    const std::vector<std::string>& rpaths);

bool load_bundled_dylib_recursive(
    const std::string& path, const std::string& exe_dir,
    const std::vector<std::string>& inherited_rpaths);

void run_macho_initializers(
    const std::vector<const Section64*>& all_sections, uint64_t text_vm, int64_t slide);

void init_macho_tlv_sections(
    const std::vector<const Section64*>& all_sections, int64_t slide);

uint64_t strip_arm64e_pac(uint64_t ptr);

struct MachOAuditReport {
    bool ok = false;
    std::string error;
    std::string arch;
    bool is_encrypted = false;
    std::string min_ios;
    std::vector<std::string> linked_dylibs;
    std::vector<std::string> resolved_symbols;
    std::vector<std::string> missing_symbols;
    double coverage_percent() const;
};

MachOAuditReport audit_macho_bytes(const uint8_t* data, size_t size);
MachOAuditReport audit_file_path(const std::string& path);
int print_audit_report(const std::string& path);

} // namespace bir

extern "C" {
struct DarwinTlvDescriptor {
    void* (*thunk)(struct DarwinTlvDescriptor*);
    uintptr_t key;
    uintptr_t offset;
};
void* bir_tlv_get_addr(struct DarwinTlvDescriptor* desc);
void  bir_tlv_atexit(void (*dtor)(void*), void* obj);
void* bir_resolve_tlv_symbol(const char* sym);
}
