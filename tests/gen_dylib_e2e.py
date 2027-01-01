#!/usr/bin/env python3
"""Synthesize a realistic 2-binary ARM64 iOS app bundle tree inside <out_dir>
for Berry IPA Runtime CI Gate #5 (Multi-Dylib @rpath + LC_DYLD_CHAINED_FIXUPS):

  a) <out_dir>/Frameworks/libBerryMath.dylib — real ARM64 MH_DYLIB (filetype = 6):
     - LC_ID_DYLIB = "@rpath/libBerryMath.dylib"
     - Exports C function _berry_add_mul(int64_t a, int64_t b, int64_t c) in LC_SYMTAB
       (n_type = N_EXT | N_SECT = 0x0F, n_sect = 1) implemented in real ARM64 machine code:
         mul x0, x0, x1
         add x0, x0, x2
         ret
     - Includes __DATA,__mod_init_func (S_MOD_INIT_FUNC_POINTERS = 0x9) static constructor
       rebased via LC_DYLD_CHAINED_FIXUPS (DYLD_CHAINED_PTR_64_OFFSET = 6) that writes
       magic 0x1337BEEF into __DATA,__data to prove dylib initializers execute cleanly.

  b) <out_dir>/DylibClient — real ARM64 MH_EXECUTE PIE (filetype = 2):
     - Declares LC_RPATH = "@executable_path/Frameworks"
     - Declares LC_LOAD_DYLIB = "@rpath/libBerryMath.dylib" (+ libobjc + Foundation)
     - Uses LC_DYLD_CHAINED_FIXUPS (DYLD_CHAINED_PTR_64_OFFSET = 6) to bind:
         _berry_add_mul, _objc_getClass, _sel_registerName, _objc_msgSend, _NSLog
     - LC_MAIN ARM64 code calls _berry_add_mul(6, 7, 1), verifies result == 43
       (else returns exit code 3), constructs NSString
       "Multi-Dylib @rpath ARM64 Mach-O OK: 43" via [NSString stringWithUTF8String:],
       calls _NSLog, and returns 0.
"""
import os
import struct
import sys
from typing import Dict, List, Tuple

PAGE = 0x4000  # 16 KB alignment (compatible with both 4 KB and 16 KB ARM64 kernels)

# Mach-O header constants
MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
MH_EXECUTE = 2
MH_DYLIB = 6
MH_FLAGS_EXE_PIE = 0x00200085    # MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_PIE
MH_FLAGS_DYLIB = 0x00100085      # MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_NO_REEXPORTED_DYLIBS

# Load command constants
LC_SYMTAB = 0x02
LC_DYSYMTAB = 0x0B
LC_LOAD_DYLIB = 0x0C
LC_ID_DYLIB = 0x0D
LC_SEGMENT_64 = 0x19
LC_UUID = 0x1B
LC_BUILD_VERSION = 0x32
LC_RPATH = 0x8000001C
LC_MAIN = 0x80000028
LC_DYLD_CHAINED_FIXUPS = 0x80000034

# Section flags
S_REGULAR = 0x0
S_CSTRING_LITERALS = 0x2
S_NON_LAZY_SYMBOL_POINTERS = 0x6
S_MOD_INIT_FUNC_POINTERS = 0x9
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

# Symbol table flags
N_EXT = 0x01
N_SECT = 0x0E

# Chained fixups constants
DYLD_CHAINED_IMPORT = 1
DYLD_CHAINED_PTR_64_OFFSET = 6


# ---------- ARM64 instruction encoders ----------

def adrp(rd: int, pc: int, target: int) -> int:
    imm = ((target & ~0xFFF) - (pc & ~0xFFF)) >> 12
    assert -(1 << 20) <= imm < (1 << 20), f"adrp out of range: {imm}"
    immlo = imm & 0x3
    immhi = (imm >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | (rd & 0x1F)


def add_imm(rd: int, rn: int, imm12: int) -> int:
    assert 0 <= imm12 < 0x1000, f"add_imm out of range: {imm12}"
    return 0x91000000 | ((imm12 & 0xFFF) << 10) | ((rn & 0x1F) << 5) | (rd & 0x1F)


def add_reg(rd: int, rn: int, rm: int) -> int:
    # ADD Xd, Xn, Xm (64-bit, shifted register LSL #0)
    return 0x8B000000 | ((rm & 0x1F) << 16) | ((rn & 0x1F) << 5) | (rd & 0x1F)


def mul_reg(rd: int, rn: int, rm: int) -> int:
    # MUL Xd, Xn, Xm == MADD Xd, Xn, Xm, XZR (64-bit)
    return 0x9B007C00 | ((rm & 0x1F) << 16) | ((rn & 0x1F) << 5) | (rd & 0x1F)


def ldr_uoff(rt: int, rn: int, offset_bytes: int) -> int:
    assert offset_bytes >= 0 and offset_bytes % 8 == 0 and offset_bytes < 32768
    return 0xF9400000 | (((offset_bytes // 8) & 0xFFF) << 10) | ((rn & 0x1F) << 5) | (rt & 0x1F)


def str_uoff(rt: int, rn: int, offset_bytes: int) -> int:
    assert offset_bytes >= 0 and offset_bytes % 8 == 0 and offset_bytes < 32768
    return 0xF9000000 | (((offset_bytes // 8) & 0xFFF) << 10) | ((rn & 0x1F) << 5) | (rt & 0x1F)


def movz(rd: int, imm16: int, hw: int = 0) -> int:
    assert 0 <= imm16 <= 0xFFFF and 0 <= hw <= 3
    return 0xD2800000 | ((hw & 0x3) << 21) | ((imm16 & 0xFFFF) << 5) | (rd & 0x1F)


def movk(rd: int, imm16: int, hw: int = 0) -> int:
    assert 0 <= imm16 <= 0xFFFF and 0 <= hw <= 3
    return 0xF2800000 | ((hw & 0x3) << 21) | ((imm16 & 0xFFFF) << 5) | (rd & 0x1F)


def mov_reg(rd: int, rm: int) -> int:
    assert rd != 31 and rm != 31, "use add_imm(..., 31, 0) for SP moves"
    return 0xAA0003E0 | ((rm & 0x1F) << 16) | (rd & 0x1F)


def cmp_reg(rn: int, rm: int) -> int:
    return 0xEB00001F | ((rm & 0x1F) << 16) | ((rn & 0x1F) << 5)


def b_cond(cond: int, pc: int, target: int) -> int:
    delta = target - pc
    assert delta % 4 == 0
    imm19 = delta >> 2
    assert -(1 << 18) <= imm19 < (1 << 18)
    return 0x54000000 | ((imm19 & 0x7FFFF) << 5) | (cond & 0xF)


def cbz(rt: int, pc: int, target: int) -> int:
    delta = target - pc
    assert delta % 4 == 0
    imm19 = delta >> 2
    assert -(1 << 18) <= imm19 < (1 << 18)
    return 0xB4000000 | ((imm19 & 0x7FFFF) << 5) | (rt & 0x1F)


def b_uncond(pc: int, target: int) -> int:
    delta = target - pc
    assert delta % 4 == 0
    imm26 = delta >> 2
    assert -(1 << 25) <= imm26 < (1 << 25)
    return 0x14000000 | (imm26 & 0x3FFFFFF)


def stp_pre(rt1: int, rt2: int, rn: int, imm_bytes: int) -> int:
    assert imm_bytes % 8 == 0
    imm7 = imm_bytes // 8
    assert -64 <= imm7 <= 63
    return 0xA9800000 | ((imm7 & 0x7F) << 15) | ((rt2 & 0x1F) << 10) | ((rn & 0x1F) << 5) | (rt1 & 0x1F)


def stp_off(rt1: int, rt2: int, rn: int, imm_bytes: int) -> int:
    assert imm_bytes % 8 == 0
    imm7 = imm_bytes // 8
    assert -64 <= imm7 <= 63
    return 0xA9000000 | ((imm7 & 0x7F) << 15) | ((rt2 & 0x1F) << 10) | ((rn & 0x1F) << 5) | (rt1 & 0x1F)


def ldp_off(rt1: int, rt2: int, rn: int, imm_bytes: int) -> int:
    assert imm_bytes % 8 == 0
    imm7 = imm_bytes // 8
    assert -64 <= imm7 <= 63
    return 0xA9400000 | ((imm7 & 0x7F) << 15) | ((rt2 & 0x1F) << 10) | ((rn & 0x1F) << 5) | (rt1 & 0x1F)


def ldp_post(rt1: int, rt2: int, rn: int, imm_bytes: int) -> int:
    assert imm_bytes % 8 == 0
    imm7 = imm_bytes // 8
    assert -64 <= imm7 <= 63
    return 0xA8C00000 | ((imm7 & 0x7F) << 15) | ((rt2 & 0x1F) << 10) | ((rn & 0x1F) << 5) | (rt1 & 0x1F)


def blr(rn: int) -> int:
    return 0xD63F0000 | ((rn & 0x1F) << 5)


RET = 0xD65F03C0
NOP = 0xD503201F
COND_NE = 0x1


# ---------- Mach-O & Chained Fixups helpers ----------

def pad16(s: bytes) -> bytes:
    assert len(s) <= 16
    return s + b"\x00" * (16 - len(s))


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def pack_section64(
    sectname: bytes,
    segname: bytes,
    addr: int,
    size: int,
    offset: int,
    align_log2: int,
    flags: int,
    reserved1: int = 0,
    reserved2: int = 0,
) -> bytes:
    return struct.pack(
        "<16s16sQQIIIIIIII",
        pad16(sectname),
        pad16(segname),
        addr,
        size,
        offset,
        align_log2,
        0,  # reloff
        0,  # nreloc
        flags,
        reserved1,
        reserved2,
        0,  # reserved3
    )


def pack_segment64(
    segname: bytes,
    vmaddr: int,
    vmsize: int,
    fileoff: int,
    filesize: int,
    maxprot: int,
    initprot: int,
    sections: List[bytes],
) -> bytes:
    cmdsize = 72 + sum(len(s) for s in sections)
    hdr = struct.pack(
        "<II16sQQQQIIII",
        LC_SEGMENT_64,
        cmdsize,
        pad16(segname),
        vmaddr,
        vmsize,
        fileoff,
        filesize,
        maxprot,
        initprot,
        len(sections),
        0,  # flags
    )
    return hdr + b"".join(sections)


def pack_dylib_cmd(
    cmd: int,
    path: bytes,
    cur_ver: int = 0x00010000,
    compat_ver: int = 0x00010000,
) -> bytes:
    """Pack LC_LOAD_DYLIB (0xC) or LC_ID_DYLIB (0xD): 24-byte header + NUL-terminated path padded to 8 bytes."""
    raw_name = path + b"\x00"
    cmdsize = align_up(24 + len(raw_name), 8)
    pad = b"\x00" * (cmdsize - 24 - len(raw_name))
    return struct.pack("<IIIIII", cmd, cmdsize, 24, 2, cur_ver, compat_ver) + raw_name + pad


def pack_rpath(path: bytes) -> bytes:
    """Pack LC_RPATH (0x8000001C): 12-byte header (cmd, cmdsize, path_offset=12) + NUL-terminated path padded to 8 bytes."""
    raw_path = path + b"\x00"
    cmdsize = align_up(12 + len(raw_path), 8)
    pad = b"\x00" * (cmdsize - 12 - len(raw_path))
    return struct.pack("<III", LC_RPATH, cmdsize, 12) + raw_path + pad


def encode_chained_ptr_64_bind(ordinal: int, next_units: int, addend: int = 0) -> int:
    assert 0 <= ordinal <= 0xFFFFFF
    assert 0 <= next_units <= 0xFFF
    assert 0 <= addend <= 0xFF
    return (1 << 63) | ((next_units & 0xFFF) << 51) | ((addend & 0xFF) << 24) | (ordinal & 0xFFFFFF)


def encode_chained_ptr_64_offset_rebase(target_offset_from_text: int, next_units: int, high8: int = 0) -> int:
    assert 0 <= target_offset_from_text <= 0xFFFFFFFFF
    assert 0 <= next_units <= 0xFFF
    assert 0 <= high8 <= 0xFF
    return ((next_units & 0xFFF) << 51) | ((high8 & 0xFF) << 36) | (target_offset_from_text & 0xFFFFFFFFF)


def build_chained_fixups_blob(
    seg_count: int,
    data_seg_index: int,
    data_seg_offset_from_base: int,
    first_page_start: int,
    imports: List[Tuple[int, bytes]],
) -> bytes:
    """Build LC_DYLD_CHAINED_FIXUPS payload matching Apple <mach-o/fixup-chains.h> & bir/chained_fixups.cc."""
    starts_offset = 32  # 8-byte aligned past 28-byte DyldChainedFixupsHeader

    # DyldChainedStartsInImage: uint32 seg_count + uint32 seg_info_offset[seg_count], padded to 8 bytes
    seg_info_rel = align_up(4 + 4 * seg_count, 8)
    seg_offs = [0] * seg_count
    seg_offs[data_seg_index] = seg_info_rel
    starts_in_image = struct.pack(f"<I{seg_count}I", seg_count, *seg_offs)
    starts_in_image += b"\x00" * (seg_info_rel - len(starts_in_image))
    assert len(starts_in_image) == seg_info_rel

    # Packed DyldChainedStartsInSegment (22 bytes) + page_start[1] (2 bytes) = 24 bytes
    page_count = 1
    seg_info_size = 22 + 2 * page_count
    starts_in_seg = struct.pack(
        "<IHHQIHH",
        seg_info_size,
        PAGE,
        DYLD_CHAINED_PTR_64_OFFSET,
        data_seg_offset_from_base,
        0,  # max_valid_pointer
        page_count,
        first_page_start,
    )
    assert len(starts_in_seg) == seg_info_size == 24

    imports_offset = align_up(starts_offset + len(starts_in_image) + len(starts_in_seg), 8)

    # Symbol pool (leading NUL, standard ld64 convention) + DYLD_CHAINED_IMPORT entries
    sym_pool = bytearray(b"\x00")
    import_entries = bytearray()
    for lib_ordinal, sym_name in imports:
        name_off = len(sym_pool)
        sym_pool += sym_name + b"\x00"
        word = (lib_ordinal & 0xFF) | (0 << 8) | ((name_off & 0x7FFFFF) << 9)
        import_entries += struct.pack("<I", word)

    symbols_offset = align_up(imports_offset + len(import_entries), 4)
    total_size = align_up(symbols_offset + len(sym_pool), 8)

    blob = bytearray(total_size)
    struct.pack_into(
        "<7I",
        blob,
        0,
        0,  # fixups_version
        starts_offset,
        imports_offset,
        symbols_offset,
        len(imports),
        DYLD_CHAINED_IMPORT,
        0,  # symbols_format (uncompressed)
    )
    blob[starts_offset : starts_offset + len(starts_in_image)] = starts_in_image
    blob[starts_offset + seg_info_rel : starts_offset + seg_info_rel + len(starts_in_seg)] = starts_in_seg
    blob[imports_offset : imports_offset + len(import_entries)] = import_entries
    blob[symbols_offset : symbols_offset + len(sym_pool)] = sym_pool
    return bytes(blob)


# ---------- Binary 1: Frameworks/libBerryMath.dylib (MH_DYLIB, filetype = 6) ----------

def build_lib_berry_math_dylib(out_path: str) -> None:
    text_vm = 0x0
    data_vm = text_vm + PAGE       # 0x4000
    linkedit_vm = data_vm + PAGE   # 0x8000

    # __TEXT internal offsets
    ctor_off = 0x1000
    add_mul_off = 0x1020

    # __DATA internal offsets (8-byte aligned)
    mod_init_off = 0x0000          # __DATA,__mod_init_func (8 bytes, rebased -> ctor_off)
    dylib_inited_off = 0x0008      # __DATA,__data: uint64_t g_dylib_inited = 0 -> 0x1337BEEF

    # 1) __mod_init_func static constructor: sets g_dylib_inited = 0x1337BEEF
    ctor_insns: List[int] = []

    def emit_ctor(w: int) -> None:
        ctor_insns.append(w)

    def ctor_pc() -> int:
        return text_vm + ctor_off + len(ctor_insns) * 4

    emit_ctor(adrp(9, ctor_pc(), data_vm + dylib_inited_off))
    emit_ctor(add_imm(9, 9, (data_vm + dylib_inited_off) & 0xFFF))
    emit_ctor(movz(8, 0xBEEF, 0))
    emit_ctor(movk(8, 0x1337, 1))
    emit_ctor(str_uoff(8, 9, 0))
    emit_ctor(RET)
    assert ctor_off + len(ctor_insns) * 4 <= add_mul_off

    # 2) Exported C function: int64_t berry_add_mul(int64_t a, int64_t b, int64_t c)
    #      mul x0, x0, x1
    #      add x0, x0, x2
    #      ret
    add_mul_insns: List[int] = [
        mul_reg(0, 0, 1),   # 0x9B017C00: mul x0, x0, x1
        add_reg(0, 0, 2),   # 0x8B020000: add x0, x0, x2
        RET,                # 0xD65F03C0: ret
    ]
    text_code_end = add_mul_off + len(add_mul_insns) * 4

    # __DATA page: __mod_init_func[0] encoded as DYLD_CHAINED_PTR_64_OFFSET rebase -> ctor_off
    data_page = bytearray(PAGE)
    rebased_ctor = encode_chained_ptr_64_offset_rebase(ctor_off, next_units=0)
    struct.pack_into("<Q", data_page, mod_init_off, rebased_ctor)

    # __LINKEDIT:
    #   [0] LC_DYLD_CHAINED_FIXUPS blob (3 segments: 0=__TEXT, 1=__DATA, 2=__LINKEDIT)
    #   [1] LC_SYMTAB nlist_64 table (1 exported symbol: _berry_add_mul, n_type=0x0F, n_sect=1)
    #   [2] LC_SYMTAB string table
    chained_blob = build_chained_fixups_blob(
        seg_count=3,
        data_seg_index=1,
        data_seg_offset_from_base=data_vm - text_vm,
        first_page_start=mod_init_off,
        imports=[],
    )

    strtab = bytearray(b"\x00")
    sym_name_idx = len(strtab)
    strtab += b"_berry_add_mul\x00"
    while len(strtab) % 8 != 0:
        strtab += b"\x00"

    # Nlist64: n_strx(4), n_type(1)=N_EXT|N_SECT(0x0F), n_sect(1)=1 (__TEXT,__text), n_desc(2)=0, n_value(8)
    nlists = struct.pack(
        "<IBBHQ",
        sym_name_idx,
        N_EXT | N_SECT,  # 0x0F
        1,               # 1-based section index of __TEXT,__text
        0,               # n_desc
        text_vm + add_mul_off,
    )

    linkedit_off = PAGE * 2
    chained_off = linkedit_off
    chained_sz = len(chained_blob)
    symoff = align_up(chained_off + chained_sz, 8)
    stroff = symoff + len(nlists)
    linkedit_sz = (stroff + len(strtab)) - linkedit_off

    # Load commands (3 segments: __TEXT, __DATA, __LINKEDIT)
    text_sections = [
        pack_section64(
            b"__text", b"__TEXT",
            text_vm + ctor_off, text_code_end - ctor_off, ctor_off, 2,
            S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS,
        ),
    ]
    lc_text = pack_segment64(b"__TEXT", text_vm, PAGE, 0, PAGE, 5, 5, text_sections)

    data_sections = [
        pack_section64(
            b"__mod_init_func", b"__DATA",
            data_vm + mod_init_off, 8, PAGE + mod_init_off, 3,
            S_MOD_INIT_FUNC_POINTERS,
        ),
        pack_section64(
            b"__data", b"__DATA",
            data_vm + dylib_inited_off, 8, PAGE + dylib_inited_off, 3,
            S_REGULAR,
        ),
    ]
    lc_data = pack_segment64(b"__DATA", data_vm, PAGE, PAGE, PAGE, 3, 3, data_sections)

    lc_linkedit = pack_segment64(
        b"__LINKEDIT",
        linkedit_vm,
        align_up(linkedit_sz, PAGE),
        linkedit_off,
        linkedit_sz,
        1,
        1,
        [],
    )

    lc_id_dylib = pack_dylib_cmd(LC_ID_DYLIB, b"@rpath/libBerryMath.dylib")
    # Deterministic LC_UUID (cmd=0x1B, cmdsize=24, 16-byte UUID) for Apple dyld_info/otool parity
    lc_uuid = struct.pack("<II16s", LC_UUID, 24, b"BERRYMATHDYLIB01")
    lc_chained = struct.pack("<IIII", LC_DYLD_CHAINED_FIXUPS, 16, chained_off, chained_sz)
    lc_symtab = struct.pack("<IIIIII", LC_SYMTAB, 24, symoff, 1, stroff, len(strtab))
    # LC_DYSYMTAB: 0 local, 1 extdef at index 0, 0 undef
    lc_dysymtab = struct.pack(
        "<20I",
        LC_DYSYMTAB, 80,
        0, 0,  # ilocalsym, nlocalsym
        0, 1,  # iextdefsym, nextdefsym
        1, 0,  # iundefsym, nundefsym
        0, 0,  # tocoff, ntoc
        0, 0,  # modtaboff, nmodtab
        0, 0,  # extrefsymoff, nextrefsyms
        0, 0,  # indirectsymoff, nindirectsyms
        0, 0,  # extreloff, nextrel
        0, 0,  # locreloff, nlocrel
    )
    # LC_BUILD_VERSION: platform=2 (iOS), minos=15.0 (0x000F0000), sdk=18.0 (0x00120000), ntools=0
    lc_build_ver = struct.pack("<IIIIII", LC_BUILD_VERSION, 24, 2, 0x000F0000, 0x00120000, 0)

    all_cmds = [
        lc_text,
        lc_data,
        lc_linkedit,
        lc_id_dylib,
        lc_uuid,
        lc_chained,
        lc_symtab,
        lc_dysymtab,
        lc_build_ver,
    ]
    cmds_blob = b"".join(all_cmds)
    mach_hdr = struct.pack(
        "<IIIIIIII",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        0,  # CPU_SUBTYPE_ARM64_ALL
        MH_DYLIB,
        len(all_cmds),
        len(cmds_blob),
        MH_FLAGS_DYLIB,
        0,
    )
    assert len(mach_hdr) + len(cmds_blob) <= ctor_off, (
        f"dylib header+cmds ({len(mach_hdr) + len(cmds_blob):#x}) overlaps __text ({ctor_off:#x})"
    )

    img = bytearray(linkedit_off + linkedit_sz)
    img[0 : len(mach_hdr)] = mach_hdr
    img[len(mach_hdr) : len(mach_hdr) + len(cmds_blob)] = cmds_blob

    nop_bytes = struct.pack("<I", NOP)
    for off in range(ctor_off, text_code_end, 4):
        img[off : off + 4] = nop_bytes
    ctor_bytes = b"".join(struct.pack("<I", w) for w in ctor_insns)
    add_mul_bytes = b"".join(struct.pack("<I", w) for w in add_mul_insns)
    img[ctor_off : ctor_off + len(ctor_bytes)] = ctor_bytes
    img[add_mul_off : add_mul_off + len(add_mul_bytes)] = add_mul_bytes

    img[PAGE : PAGE + PAGE] = data_page
    img[chained_off : chained_off + chained_sz] = chained_blob
    img[symoff : symoff + len(nlists)] = nlists
    img[stroff : stroff + len(strtab)] = strtab

    with open(out_path, "wb") as f:
        f.write(img)
    os.chmod(out_path, 0o755)


# ---------- Binary 2: DylibClient (MH_EXECUTE, filetype = 2) ----------

def build_dylib_client_exe(out_path: str) -> None:
    text_vm = 0x100000000
    data_vm = text_vm + PAGE       # 0x100004000
    linkedit_vm = data_vm + PAGE   # 0x100008000

    # __TEXT internal offsets
    main_off = 0x1000
    cstring_off = 0x1400

    s_cls = b"NSString\x00"
    s_sel = b"stringWithUTF8String:\x00"
    s_msg = b"Multi-Dylib @rpath ARM64 Mach-O OK: 43\x00"

    off_cls = cstring_off
    off_sel = off_cls + len(s_cls)
    off_msg = off_sel + len(s_sel)
    cstring_blob = s_cls + s_sel + s_msg

    # __DATA,__got offsets (5 bound function pointers = 40 bytes)
    got_off = 0x0000
    got_berry_add_mul = got_off + 0x00
    got_objc_getClass = got_off + 0x08
    got_sel_registerName = got_off + 0x10
    got_objc_msgSend = got_off + 0x18
    got_NSLog = got_off + 0x20
    got_size = 0x28

    # Assemble LC_MAIN ARM64 code
    main_insns: List[int] = []
    labels: Dict[str, int] = {}
    branch_patches: List[Tuple[int, str, str, int]] = []

    def emit_main(w: int) -> None:
        main_insns.append(w)

    def main_pc() -> int:
        return text_vm + main_off + len(main_insns) * 4

    def mark(name: str) -> None:
        labels[name] = main_pc()

    def emit_branch(kind: str, label: str, param: int = 0) -> None:
        branch_patches.append((len(main_insns), kind, label, param))
        main_insns.append(0)

    # Prologue: 48-byte 16-byte-aligned stack frame
    #   [sp+0..15]  = x29 (fp), x30 (lr)
    #   [sp+16..31] = x19 (NSString Class), x20 (SEL stringWithUTF8String:)
    #   [sp+32..47] = x21 (__DATA runtime base), x22 (reserved pair)
    emit_main(stp_pre(29, 30, 31, -48))
    emit_main(add_imm(29, 31, 0))
    emit_main(stp_off(19, 20, 31, 16))
    emit_main(stp_off(21, 22, 31, 32))

    # x21 = runtime base of __DATA (PC-relative ADRP+ADD, ASLR slide-safe)
    emit_main(adrp(21, main_pc(), data_vm))
    emit_main(add_imm(21, 21, data_vm & 0xFFF))

    # 1) Call _berry_add_mul(6, 7, 1) from @rpath/libBerryMath.dylib
    emit_main(movz(0, 6, 0))
    emit_main(movz(1, 7, 0))
    emit_main(movz(2, 1, 0))
    emit_main(ldr_uoff(16, 21, got_berry_add_mul))
    emit_branch("cbz", "fail_math", 16)
    emit_main(blr(16))

    # Verify return value == 43 (6 * 7 + 1), else return exit code 3
    emit_main(movz(9, 43, 0))
    emit_main(cmp_reg(0, 9))
    emit_branch("b_cond", "fail_math", COND_NE)

    # 2) x19 = _objc_getClass("NSString")
    emit_main(adrp(0, main_pc(), text_vm + off_cls))
    emit_main(add_imm(0, 0, (text_vm + off_cls) & 0xFFF))
    emit_main(ldr_uoff(16, 21, got_objc_getClass))
    emit_main(blr(16))
    emit_branch("cbz", "fail_cls", 0)
    emit_main(mov_reg(19, 0))

    # 3) x20 = _sel_registerName("stringWithUTF8String:")
    emit_main(adrp(0, main_pc(), text_vm + off_sel))
    emit_main(add_imm(0, 0, (text_vm + off_sel) & 0xFFF))
    emit_main(ldr_uoff(16, 21, got_sel_registerName))
    emit_main(blr(16))
    emit_branch("cbz", "fail_sel", 0)
    emit_main(mov_reg(20, 0))

    # 4) x0 = _objc_msgSend(NSString, @selector(stringWithUTF8String:), "Multi-Dylib @rpath ARM64 Mach-O OK: 43")
    emit_main(mov_reg(0, 19))
    emit_main(mov_reg(1, 20))
    emit_main(adrp(2, main_pc(), text_vm + off_msg))
    emit_main(add_imm(2, 2, (text_vm + off_msg) & 0xFFF))
    emit_main(ldr_uoff(16, 21, got_objc_msgSend))
    emit_main(blr(16))
    emit_branch("cbz", "fail_str", 0)

    # 5) _NSLog(ns_str)
    emit_main(ldr_uoff(16, 21, got_NSLog))
    emit_main(blr(16))

    # Success -> return 0
    emit_main(movz(0, 0, 0))
    emit_branch("b", "epilogue")

    mark("fail_math")
    emit_main(movz(0, 3, 0))
    emit_branch("b", "epilogue")

    mark("fail_cls")
    emit_main(movz(0, 4, 0))
    emit_branch("b", "epilogue")

    mark("fail_sel")
    emit_main(movz(0, 5, 0))
    emit_branch("b", "epilogue")

    mark("fail_str")
    emit_main(movz(0, 6, 0))

    mark("epilogue")
    emit_main(ldp_off(21, 22, 31, 32))
    emit_main(ldp_off(19, 20, 31, 16))
    emit_main(ldp_post(29, 30, 31, 48))
    emit_main(RET)

    for idx, kind, lbl, param in branch_patches:
        pc = text_vm + main_off + idx * 4
        target = labels[lbl]
        if kind == "b_cond":
            main_insns[idx] = b_cond(param, pc, target)
        elif kind == "cbz":
            main_insns[idx] = cbz(param, pc, target)
        elif kind == "b":
            main_insns[idx] = b_uncond(pc, target)
        else:
            raise ValueError(kind)

    text_code_end = main_off + len(main_insns) * 4
    assert text_code_end <= cstring_off, (
        f"__text end ({text_code_end:#x}) overlaps __cstring ({cstring_off:#x})"
    )

    # __DATA chained bind pointers:
    #   dylib ordinal 1: @rpath/libBerryMath.dylib
    #   dylib ordinal 2: /usr/lib/libobjc.A.dylib
    #   dylib ordinal 3: /System/Library/Frameworks/Foundation.framework/Foundation
    imports: List[Tuple[int, bytes]] = [
        (1, b"_berry_add_mul"),      # ordinal 0
        (2, b"_objc_getClass"),      # ordinal 1
        (2, b"_sel_registerName"),   # ordinal 2
        (2, b"_objc_msgSend"),       # ordinal 3
        (3, b"_NSLog"),              # ordinal 4
    ]

    fixups: List[Tuple[int, int]] = [
        (got_berry_add_mul,    0),
        (got_objc_getClass,    1),
        (got_sel_registerName, 2),
        (got_objc_msgSend,     3),
        (got_NSLog,            4),
    ]

    data_page = bytearray(PAGE)
    for i, (off, ordinal) in enumerate(fixups):
        assert off % 8 == 0 and 0 <= off <= PAGE - 8
        if i + 1 < len(fixups):
            delta = fixups[i + 1][0] - off
            assert delta >= 8 and delta % 4 == 0
            next_units = delta // 4
        else:
            next_units = 0
        struct.pack_into("<Q", data_page, off, encode_chained_ptr_64_bind(ordinal, next_units))

    chained_blob = build_chained_fixups_blob(
        seg_count=4,
        data_seg_index=2,  # 0=__PAGEZERO, 1=__TEXT, 2=__DATA, 3=__LINKEDIT
        data_seg_offset_from_base=data_vm - text_vm,
        first_page_start=fixups[0][0],
        imports=imports,
    )

    linkedit_off = PAGE * 2
    chained_off = linkedit_off
    chained_sz = len(chained_blob)

    lc_pagezero = pack_segment64(b"__PAGEZERO", 0, text_vm, 0, 0, 0, 0, [])

    text_sections = [
        pack_section64(
            b"__text", b"__TEXT",
            text_vm + main_off, text_code_end - main_off, main_off, 2,
            S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS,
        ),
        pack_section64(
            b"__cstring", b"__TEXT",
            text_vm + cstring_off, len(cstring_blob), cstring_off, 0,
            S_CSTRING_LITERALS,
        ),
    ]
    lc_text = pack_segment64(b"__TEXT", text_vm, PAGE, 0, PAGE, 5, 5, text_sections)

    data_sections = [
        pack_section64(
            b"__got", b"__DATA",
            data_vm + got_off, got_size, PAGE + got_off, 3,
            S_NON_LAZY_SYMBOL_POINTERS,
        ),
    ]
    lc_data = pack_segment64(b"__DATA", data_vm, PAGE, PAGE, PAGE, 3, 3, data_sections)

    lc_linkedit = pack_segment64(
        b"__LINKEDIT",
        linkedit_vm,
        align_up(chained_sz, PAGE),
        linkedit_off,
        chained_sz,
        1,
        1,
        [],
    )

    lc_chained = struct.pack("<IIII", LC_DYLD_CHAINED_FIXUPS, 16, chained_off, chained_sz)
    lc_main = struct.pack("<IIQQ", LC_MAIN, 24, main_off, 0)
    # LC_BUILD_VERSION: platform=2 (iOS), minos=15.0 (0x000F0000), sdk=18.0 (0x00120000), ntools=0
    lc_build_ver = struct.pack("<IIIIII", LC_BUILD_VERSION, 24, 2, 0x000F0000, 0x00120000, 0)
    lc_rpath = pack_rpath(b"@executable_path/Frameworks")
    lc_dylib_math = pack_dylib_cmd(LC_LOAD_DYLIB, b"@rpath/libBerryMath.dylib")
    lc_dylib_objc = pack_dylib_cmd(LC_LOAD_DYLIB, b"/usr/lib/libobjc.A.dylib")
    lc_dylib_fnd = pack_dylib_cmd(LC_LOAD_DYLIB, b"/System/Library/Frameworks/Foundation.framework/Foundation")

    all_cmds = [
        lc_pagezero,
        lc_text,
        lc_data,
        lc_linkedit,
        lc_chained,
        lc_main,
        lc_build_ver,
        lc_rpath,
        lc_dylib_math,
        lc_dylib_objc,
        lc_dylib_fnd,
    ]
    cmds_blob = b"".join(all_cmds)
    mach_hdr = struct.pack(
        "<IIIIIIII",
        MH_MAGIC_64,
        CPU_TYPE_ARM64,
        0,  # CPU_SUBTYPE_ARM64_ALL
        MH_EXECUTE,
        len(all_cmds),
        len(cmds_blob),
        MH_FLAGS_EXE_PIE,
        0,
    )
    assert len(mach_hdr) + len(cmds_blob) <= main_off, (
        f"exe header+cmds ({len(mach_hdr) + len(cmds_blob):#x}) overlaps __text ({main_off:#x})"
    )

    img = bytearray(linkedit_off + chained_sz)
    img[0 : len(mach_hdr)] = mach_hdr
    img[len(mach_hdr) : len(mach_hdr) + len(cmds_blob)] = cmds_blob

    main_bytes = b"".join(struct.pack("<I", w) for w in main_insns)
    img[main_off : main_off + len(main_bytes)] = main_bytes
    img[cstring_off : cstring_off + len(cstring_blob)] = cstring_blob
    img[PAGE : PAGE + PAGE] = data_page
    img[linkedit_off : linkedit_off + chained_sz] = chained_blob

    with open(out_path, "wb") as f:
        f.write(img)
    os.chmod(out_path, 0o755)


def build_bundle(out_dir: str) -> None:
    frameworks_dir = os.path.join(out_dir, "Frameworks")
    os.makedirs(frameworks_dir, exist_ok=True)
    dylib_path = os.path.join(frameworks_dir, "libBerryMath.dylib")
    exe_path = os.path.join(out_dir, "DylibClient")
    build_lib_berry_math_dylib(dylib_path)
    build_dylib_client_exe(exe_path)


if __name__ == "__main__":
    build_bundle(sys.argv[1] if len(sys.argv) > 1 else "build/dylib_e2e")
