// 纯 C++20 ARM64 / ARM64e Mach-O 64-bit & Fat Universal 检查器（识别 FairPlay cryptid 与依赖框架）
#include "bir/macho.h"
#include <stdio.h>
#include <string.h>

namespace bir {

static uint32_t bswap32(uint32_t x) {
    return ((x & 0xffu) << 24) | ((x & 0xff00u) << 8) | ((x & 0xff0000u) >> 8) | ((x >> 24) & 0xffu);
}

MachOInspection inspect_macho_thin(const uint8_t* data, size_t size) {
    MachOInspection r{};
    if (!data || size < sizeof(MachHeader64)) { r.error = "macho too small"; return r; }

    MachHeader64 hdr{};
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != kMachMagic64 || hdr.cputype != kCpuTypeArm64) {
        r.error = "not a 64-bit ARM64 Mach-O";
        return r;
    }
    if ((size_t)hdr.sizeofcmds > size - sizeof(MachHeader64)) {
        r.error = "truncated load commands";
        return r;
    }

    r.slice_offset = 0;
    r.slice_size = size;
    r.is_arm64e = (hdr.cpusubtype & 0x00ffffffu) == kCpuSubtypeArm64e;

    size_t pos = sizeof(MachHeader64);
    for (uint32_t i = 0; i < hdr.ncmds && pos + sizeof(LoadCommand) <= size; i++) {
        LoadCommand lc{};
        memcpy(&lc, data + pos, sizeof(lc));
        if (lc.cmdsize < 8 || pos + lc.cmdsize > size) break;
        if (lc.cmd == kLcSegment64 && lc.cmdsize >= sizeof(SegmentCommand64)) {
            SegmentCommand64 seg{}; memcpy(&seg, data + pos, sizeof(seg));
            size_t nl = strnlen(seg.segname, 16);
            r.segments.emplace_back(seg.segname, nl);
        } else if ((lc.cmd == kLcLoadDylib || lc.cmd == kLcLoadWeakDylib) && lc.cmdsize >= 24) {
            uint32_t so = 0; memcpy(&so, data + pos + 8, 4);
            if (so >= 12 && so < lc.cmdsize) {
                const char* s = reinterpret_cast<const char*>(data + pos + so);
                r.dylibs.emplace_back(s, strnlen(s, lc.cmdsize - so));
            }
        } else if (lc.cmd == kLcEncryptionInfo64 && lc.cmdsize >= sizeof(EncryptionInfo64)) {
            EncryptionInfo64 ei{}; memcpy(&ei, data + pos, sizeof(ei));
            if (ei.cryptid != 0) r.is_encrypted = true;
        } else if (lc.cmd == kLcMain && lc.cmdsize >= sizeof(EntryPointCommand)) {
            EntryPointCommand ep{}; memcpy(&ep, data + pos, sizeof(ep));
            r.entry_offset = ep.entryoff;
        } else if (lc.cmd == kLcBuildVersion && lc.cmdsize >= 16) {
            uint32_t minos = 0; memcpy(&minos, data + pos + 12, 4);
            char buf[32];
            uint32_t maj = (minos >> 16) & 0xffffu, min = (minos >> 8) & 0xffu, pat = minos & 0xffu;
            if (pat) snprintf(buf, sizeof(buf), "%u.%u.%u", maj, min, pat);
            else snprintf(buf, sizeof(buf), "%u.%u", maj, min);
            r.min_ios = buf;
        } else if (lc.cmd == kLcDyldChainedFixup) {
            r.has_chained_fixups = true;
        }
        pos += lc.cmdsize;
    }
    r.ok = true;
    return r;
}

MachOInspection inspect_macho(const uint8_t* data, size_t size) {
    MachOInspection r{};
    if (!data || size < sizeof(MachHeader64)) { r.error = "macho too small"; return r; }

    uint32_t m0 = 0;
    memcpy(&m0, data, 4);
    if (bswap32(m0) == kFatMagic) {
        uint32_t nfat = 0;
        memcpy(&nfat, data + 4, 4);
        nfat = bswap32(nfat);
        if (nfat == 0 || nfat > 16 || 8 + (size_t)nfat * 20 > size) { r.error = "corrupt fat header"; return r; }
        bool found = false;
        size_t off = 0, ssz = 0;
        for (uint32_t i = 0; i < nfat; i++) {
            const uint8_t* fp = data + 8 + i * 20;
            uint32_t cpu = 0, foff = 0, fsz = 0;
            memcpy(&cpu, fp, 4); memcpy(&foff, fp + 8, 4); memcpy(&fsz, fp + 12, 4);
            if (bswap32(cpu) == kCpuTypeArm64) {
                off = bswap32(foff); ssz = bswap32(fsz);
                found = true; break;
            }
        }
        if (!found || off + ssz > size) { r.error = "no arm64 slice in fat binary"; return r; }
        MachOInspection slice = inspect_macho_thin(data + off, ssz);
        if (!slice.ok) return slice;
        slice.slice_offset = off;
        slice.slice_size = ssz;
        return slice;
    }
    return inspect_macho_thin(data, size);
}

} // namespace bir
