// Apple LC_DYLD_CHAINED_FIXUPS (iOS 13.4+ / Xcode 12+ 默认格式) 与 LC_DYLD_INFO_ONLY 解析器：
// 支持 arm64 (DYLD_CHAINED_PTR_64 / 64_OFFSET) 与 arm64e (去 PAC 指针认证位) 的 rebase + bind！
#include "bir/diag.h"
#include "bir/macho.h"
#include "bir/objc.h"

#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

namespace bir {

struct DyldChainedFixupsHeader {
    uint32_t fixups_version;
    uint32_t starts_offset;
    uint32_t imports_offset;
    uint32_t symbols_offset;
    uint32_t imports_count;
    uint32_t imports_format;  // 1=IMPORT, 2=ADDEND, 3=ADDEND64
    uint32_t symbols_format;  // 0=uncompressed
};

struct DyldChainedStartsInImage {
    uint32_t seg_count;
    // uint32_t seg_info_offset[seg_count];
};

struct __attribute__((packed)) DyldChainedStartsInSegment {
    uint32_t size;
    uint16_t page_size;
    uint16_t pointer_format;
    uint64_t segment_offset;
    uint32_t max_valid_pointer;
    uint16_t page_count;
    // uint16_t page_start[page_count] 紧随其后（精确偏移 +22，符合 Apple <mach-o/fixup-chains.h>）
};

struct LinkeditDataCommand {
    uint32_t cmd, cmdsize, dataoff, datasize;
};

struct DyldInfoCommand {
    uint32_t cmd, cmdsize;
    uint32_t rebase_off, rebase_size;
    uint32_t bind_off, bind_size;
    uint32_t weak_bind_off, weak_bind_size;
    uint32_t lazy_bind_off, lazy_bind_size;
    uint32_t export_off, export_size;
};

namespace {

constexpr uint16_t kPtrArm64e            = 1;
constexpr uint16_t kPtr64                = 2;
constexpr uint16_t kPtr64Offset          = 6;
constexpr uint16_t kPtrArm64eKernel      = 7;
constexpr uint16_t kPtrArm64eUserland    = 9;
constexpr uint16_t kPtrArm64eUserland24  = 12;
constexpr uint16_t kPageStartNone        = 0xFFFFu;

struct ImportEntry {
    std::string name;
    int64_t addend = 0;
};

uint64_t read_uleb128(const uint8_t*& p, const uint8_t* end) {
    uint64_t r = 0;
    int shift = 0;
    while (p < end) {
        uint8_t b = *p++;
        r |= uint64_t(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) break;
        shift += 7;
    }
    return r;
}

int64_t read_sleb128(const uint8_t*& p, const uint8_t* end) {
    int64_t r = 0;
    int shift = 0;
    uint8_t b = 0;
    while (p < end) {
        b = *p++;
        r |= int64_t(b & 0x7fu) << shift;
        shift += 7;
        if ((b & 0x80u) == 0) break;
    }
    if ((shift < 64) && (b & 0x40u)) r |= -(int64_t(1) << shift);
    return r;
}

} // namespace

// 解析并应用 LC_DYLD_CHAINED_FIXUPS（覆盖所有现代 Xcode arm64/arm64e iOS 14-18 二进制）
bool apply_chained_fixups(
    const uint8_t* bin, size_t slice_sz,
    uint32_t dataoff, uint32_t datasize,
    uint8_t* image_base, uint64_t text_vm, int64_t slide,
    size_t* out_rebased, size_t* out_bound) {
    if (out_rebased) *out_rebased = 0;
    if (out_bound) *out_bound = 0;
    if (!bin || dataoff + sizeof(DyldChainedFixupsHeader) > slice_sz || datasize < sizeof(DyldChainedFixupsHeader)) {
        return false;
    }

    const uint8_t* fx = bin + dataoff;
    size_t fx_sz = (dataoff + datasize <= slice_sz) ? datasize : (slice_sz - dataoff);
    DyldChainedFixupsHeader hdr{};
    memcpy(&hdr, fx, sizeof(hdr));
    if (hdr.fixups_version != 0 || hdr.symbols_format != 0) return false;
    if (hdr.imports_offset > fx_sz || hdr.symbols_offset > fx_sz || hdr.starts_offset + 4 > fx_sz) return false;

    // 1. 解析导入符号表
    std::vector<ImportEntry> imports;
    imports.reserve(hdr.imports_count);
    const char* syms = reinterpret_cast<const char*>(fx + hdr.symbols_offset);
    size_t syms_max = fx_sz - hdr.symbols_offset;

    for (uint32_t i = 0; i < hdr.imports_count; i++) {
        uint32_t name_off = 0;
        int64_t addend = 0;
        if (hdr.imports_format == 1 /* DYLD_CHAINED_IMPORT */) {
            size_t off = hdr.imports_offset + i * 4u;
            if (off + 4 > fx_sz) break;
            uint32_t w = 0; memcpy(&w, fx + off, 4);
            name_off = (w >> 9) & 0x7fffffu;
        } else if (hdr.imports_format == 2 /* DYLD_CHAINED_IMPORT_ADDEND */) {
            size_t off = hdr.imports_offset + i * 8u;
            if (off + 8 > fx_sz) break;
            uint32_t w = 0; int32_t a = 0;
            memcpy(&w, fx + off, 4); memcpy(&a, fx + off + 4, 4);
            name_off = (w >> 9) & 0x7fffffu;
            addend = a;
        } else if (hdr.imports_format == 3 /* DYLD_CHAINED_IMPORT_ADDEND64 */) {
            size_t off = hdr.imports_offset + i * 16u;
            if (off + 16 > fx_sz) break;
            uint64_t w = 0; int64_t a = 0;
            memcpy(&w, fx + off, 8); memcpy(&a, fx + off + 8, 8);
            name_off = (uint32_t)((w >> 32) & 0xffffffffu);
            addend = a;
        }
        ImportEntry ie{};
        ie.addend = addend;
        if (name_off < syms_max) {
            ie.name.assign(syms + name_off, strnlen(syms + name_off, syms_max - name_off));
        }
        imports.push_back(std::move(ie));
    }

    // 2. 遍历每个段的每个页链，原地执行 Rebase 与 Bind（对 arm64e 自动剥离 PAC 高位）
    uint32_t seg_count = 0;
    memcpy(&seg_count, fx + hdr.starts_offset, 4);
    size_t rebased = 0, bound = 0;

    for (uint32_t s = 0; s < seg_count; s++) {
        size_t off_pos = hdr.starts_offset + 4 + s * 4u;
        if (off_pos + 4 > fx_sz) break;
        uint32_t seg_info_off = 0;
        memcpy(&seg_info_off, fx + off_pos, 4);
        if (seg_info_off == 0) continue;

        size_t seg_abs = hdr.starts_offset + seg_info_off;
        if (seg_abs + sizeof(DyldChainedStartsInSegment) > fx_sz) continue;
        DyldChainedStartsInSegment si{};
        memcpy(&si, fx + seg_abs, sizeof(si));

        const uint16_t* page_starts = reinterpret_cast<const uint16_t*>(fx + seg_abs + sizeof(DyldChainedStartsInSegment));
        if (seg_abs + sizeof(DyldChainedStartsInSegment) + si.page_count * 2u > fx_sz) continue;

        for (uint16_t p = 0; p < si.page_count; p++) {
            uint16_t start = page_starts[p];
            if (start == kPageStartNone) continue;

            uint8_t* page_ptr = image_base + si.segment_offset + (uint64_t)p * si.page_size;
            uint8_t* cur = page_ptr + start;

            for (int guard = 0; guard < 16384; guard++) {
                uint64_t raw = 0;
                memcpy(&raw, cur, 8);
                uint32_t next_stride = 0;
                bool is_bind = false;
                uint32_t ordinal = 0;
                int64_t addend = 0;
                uint64_t target_vm = 0;

                if (si.pointer_format == kPtr64 || si.pointer_format == kPtr64Offset) {
                    is_bind = ((raw >> 63) & 1u) != 0;
                    next_stride = (uint32_t)((raw >> 51) & 0xFFFu) * 4u;
                    if (is_bind) {
                        ordinal = (uint32_t)(raw & 0xFFFFFFu);
                        addend = (int64_t)((raw >> 24) & 0xFFu);
                    } else {
                        uint64_t target = raw & 0xFFFFFFFFFull;
                        uint64_t high8 = (raw >> 36) & 0xFFu;
                        target_vm = (si.pointer_format == kPtr64Offset)
                            ? (text_vm + target)
                            : ((high8 << 56) | target);
                    }
                } else if (si.pointer_format == kPtrArm64e || si.pointer_format == kPtrArm64eKernel ||
                           si.pointer_format == kPtrArm64eUserland || si.pointer_format == kPtrArm64eUserland24) {
                    // arm64e：bit63=auth, bit62=bind, bits[61..51]=next (stride 8 or 4)
                    bool is_auth = ((raw >> 63) & 1u) != 0;
                    is_bind = ((raw >> 62) & 1u) != 0;
                    uint32_t step = (si.pointer_format == kPtrArm64e) ? 8u : 4u;
                    next_stride = (uint32_t)((raw >> 51) & 0x7FFu) * step;
                    if (is_bind) {
                        ordinal = (si.pointer_format == kPtrArm64eUserland24)
                            ? (uint32_t)(raw & 0xFFFFFFu)
                            : (uint32_t)(raw & 0xFFFFu);
                    } else {
                        // 自动剥离 arm64e PAC 认证高位，还原纯 64 位目标地址
                        uint64_t target = is_auth ? (raw & 0xFFFFFFFFu) : (raw & 0x7FFFFFFFFFFull);
                        target_vm = (si.pointer_format == kPtrArm64eUserland || si.pointer_format == kPtrArm64eUserland24)
                            ? (text_vm + target)
                            : (is_auth ? (text_vm + target) : target);
                    }
                } else {
                    break;
                }

                uint64_t resolved = 0;
                if (is_bind) {
                    if (ordinal < imports.size()) {
                        void* sym_addr = bir_resolve_symbol(imports[ordinal].name.c_str());
                        if (sym_addr) {
                            resolved = reinterpret_cast<uint64_t>(sym_addr) + (uint64_t)(addend + imports[ordinal].addend);
                        } else {
                            fprintf(stderr, "[bir:chained] unresolved import: %s\n", imports[ordinal].name.c_str());
                        }
                    }
                    bound++;
                } else {
                    resolved = static_cast<uint64_t>(static_cast<int64_t>(target_vm) + slide);
                    rebased++;
                }
                memcpy(cur, &resolved, 8);
                if (next_stride == 0) break;
                cur += next_stride;
            }
        }
    }

    if (out_rebased) *out_rebased = rebased;
    if (out_bound) *out_bound = bound;
    return true;
}

// 经典 LC_DYLD_INFO_ONLY REBASE 字节码（iOS 12–14 旧式二进制内部指针重定位）
void apply_dyld_info_rebases(
    const uint8_t* bin, size_t slice_sz,
    uint32_t rebase_off, uint32_t rebase_size,
    const std::vector<const SegmentCommand64*>& segs, int64_t slide) {
    if (!bin || rebase_size == 0 || rebase_off + rebase_size > slice_sz) return;
    const uint8_t* p = bin + rebase_off;
    const uint8_t* end = p + rebase_size;

    uint32_t seg_idx = 0;
    uint64_t seg_off = 0;
    uint32_t rebase_type = 1; // 1 = pointer
    size_t done = 0;

    auto do_rebase = [&]() {
        if (seg_idx < segs.size() && rebase_type == 1) {
            auto* slot = reinterpret_cast<uint64_t*>(static_cast<int64_t>(segs[seg_idx]->vmaddr + seg_off) + slide);
            uint64_t v = *slot;
            if (v != 0) *slot = v + (uint64_t)slide;
        }
        done++;
    };

    while (p < end) {
        uint8_t byte = *p++;
        uint8_t op = byte & 0xF0u;
        uint8_t imm = byte & 0x0Fu;
        switch (op) {
            case 0x00 /* REBASE_OPCODE_DONE */:
                bir_diag_log(BIR_DIAG_INFO, "dyld_info", "rebases applied count=%zu", done);
                return;
            case 0x10 /* SET_TYPE_IMM */:
                rebase_type = imm;
                break;
            case 0x20 /* SET_SEGMENT_AND_OFFSET_ULEB */:
                seg_idx = imm;
                seg_off = read_uleb128(p, end);
                break;
            case 0x30 /* ADD_ADDR_ULEB */:
                seg_off += read_uleb128(p, end);
                break;
            case 0x40 /* ADD_ADDR_IMM_SCALED */:
                seg_off += (uint64_t)imm * 8u;
                break;
            case 0x50 /* DO_REBASE_IMM_TIMES */:
                for (uint32_t i = 0; i < imm; i++) { do_rebase(); seg_off += 8u; }
                break;
            case 0x60 /* DO_REBASE_ULEB_TIMES */: {
                uint64_t cnt = read_uleb128(p, end);
                for (uint64_t i = 0; i < cnt; i++) { do_rebase(); seg_off += 8u; }
                break;
            }
            case 0x70 /* DO_REBASE_ADD_ADDR_ULEB */:
                do_rebase();
                seg_off += 8u + read_uleb128(p, end);
                break;
            case 0x80 /* DO_REBASE_ULEB_TIMES_SKIPPING_ULEB */: {
                uint64_t cnt = read_uleb128(p, end);
                uint64_t skip = read_uleb128(p, end);
                for (uint64_t i = 0; i < cnt; i++) { do_rebase(); seg_off += 8u + skip; }
                break;
            }
            default:
                break;
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "dyld_info", "rebases applied count=%zu", done);
}

// 兼容 iOS 12–14 经典 LC_DYLD_INFO_ONLY 字节码（BIND / WEAK_BIND / LAZY_BIND）
void apply_dyld_info_binds(
    const uint8_t* bin, size_t slice_sz,
    uint32_t bind_off, uint32_t bind_size,
    const std::vector<const SegmentCommand64*>& segs, int64_t slide,
    bool lazy_stream) {
    if (!bin || bind_size == 0 || bind_off + bind_size > slice_sz) return;
    const uint8_t* p = bin + bind_off;
    const uint8_t* end = p + bind_size;

    uint32_t seg_idx = 0;
    uint64_t seg_off = 0;
    int64_t addend = 0;
    const char* sym_name = nullptr;
    size_t bound = 0, unresolved = 0;

    auto do_bind = [&]() {
        if (seg_idx < segs.size() && sym_name) {
            void* target = bir_resolve_symbol(sym_name);
            auto* slot = reinterpret_cast<uint64_t*>(static_cast<int64_t>(segs[seg_idx]->vmaddr + seg_off) + slide);
            if (target) { *slot = reinterpret_cast<uint64_t>(target) + (uint64_t)addend; bound++; }
            else {
                unresolved++;
                fprintf(stderr, "[bir:dyld_info] unresolved: %s\n", sym_name);
                bir_diag_log(BIR_DIAG_WARN, "dyld_info", "unresolved: %s", sym_name);
            }
        }
    };

    while (p < end) {
        uint8_t op = *p & 0xF0u;
        uint8_t imm = *p & 0x0Fu;
        p++;
        switch (op) {
            case 0x00 /* DONE */:
                if (lazy_stream) {
                    sym_name = nullptr;
                    addend = 0;
                    break;
                }
                bir_diag_log(BIR_DIAG_INFO, "dyld_info", "binds applied bound=%zu unresolved=%zu lazy=%d",
                             bound, unresolved, lazy_stream ? 1 : 0);
                return;
            case 0x10 /* SET_DYLIB_ORDINAL_IMM */: break;
            case 0x20 /* SET_DYLIB_ORDINAL_ULEB */: (void)read_uleb128(p, end); break;
            case 0x30 /* SET_DYLIB_SPECIAL_IMM */: break;
            case 0x40 /* SET_SYMBOL_TRAILING_FLAGS_IMM */:
                sym_name = reinterpret_cast<const char*>(p);
                while (p < end && *p) p++;
                if (p < end) p++;
                break;
            case 0x50 /* SET_TYPE_IMM */: break;
            case 0x60 /* SET_ADDEND_SLEB */: addend = read_sleb128(p, end); break;
            case 0x70 /* SET_SEGMENT_AND_OFFSET_ULEB */:
                seg_idx = imm;
                seg_off = read_uleb128(p, end);
                break;
            case 0x80 /* ADD_ADDR_ULEB */: seg_off += read_uleb128(p, end); break;
            case 0x90 /* DO_BIND */: do_bind(); seg_off += 8; break;
            case 0xA0 /* DO_BIND_ADD_ADDR_ULEB */: do_bind(); seg_off += 8 + read_uleb128(p, end); break;
            case 0xB0 /* DO_BIND_ADD_ADDR_IMM_SCALED */: do_bind(); seg_off += 8 + (uint64_t)imm * 8u; break;
            case 0xC0 /* DO_BIND_ULEB_TIMES_SKIPPING_ULEB */: {
                uint64_t cnt = read_uleb128(p, end);
                uint64_t skip = read_uleb128(p, end);
                for (uint64_t i = 0; i < cnt; i++) { do_bind(); seg_off += 8 + skip; }
                break;
            }
            default: break;
        }
    }
    bir_diag_log(BIR_DIAG_INFO, "dyld_info", "binds applied bound=%zu unresolved=%zu lazy=%d",
                 bound, unresolved, lazy_stream ? 1 : 0);
}

} // namespace bir
