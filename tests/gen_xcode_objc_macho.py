#!/usr/bin/env python3
"""Synthesize a real 64-bit ARM64 Mach-O executable using modern Xcode 15/16 iOS 15-18 conventions:
  1) LC_DYLD_CHAINED_FIXUPS (DYLD_CHAINED_PTR_64_OFFSET = 6) for BOTH external binds
     (_objc_getClass, _objc_msgSend, _objc_msgSendSuper2, _NSLog, ___CFConstantStringClassReference)
     AND internal rebases (__mod_init_func, __objc_classlist, __objc_selrefs, AppleClass64,
     AppleClassRo64, __cfstring->data) so every pointer relocates accurately at any ASLR mmap slide.
  2) __DATA,__mod_init_func (S_MOD_INIT_FUNC_POINTERS = 0x9): ARM64 static constructor that writes
     magic 0x1337BEEF into a __DATA global before LC_MAIN runs.
  3) Static __DATA,__objc_classlist + __DATA,__objc_selrefs defining ObjC class "XcodeDemoObj"
     (superclass NSObject) with an iOS 14+ SMALL RELATIVE method list (entsizeAndFlags = 0x8000000C,
     int32_t name_off -> __objc_selrefs slot, types_off, imp_off -> real ARM64 -[XcodeDemoObj greet]).
  4) Static __DATA,__cfstring containing an Apple @"Xcode Chained+ObjC+Super2 OK!" literal.
  5) LC_MAIN ARM64 entry verifying the __mod_init_func magic (else returning 2), allocating
     XcodeDemoObj via objc_getClass + objc_msgSend(cls, "alloc"), calling [super init] via
     _objc_msgSendSuper2(&objc_super2{obj, cls}, "init"), invoking [obj greet] -> _NSLog(@"...")
     and returning 0.
"""
import struct
import sys
from typing import Dict, List, Tuple

PAGE = 0x4000  # 16 KB alignment (compatible with both 4 KB and 16 KB ARM64 kernels)

# Mach-O / Dyld Chained Fixups constants
MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
MH_EXECUTE = 2
MH_FLAGS_PIE = 0x00200085  # MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_PIE

LC_SEGMENT_64 = 0x19
LC_LOAD_DYLIB = 0x0C
LC_BUILD_VERSION = 0x32
LC_MAIN = 0x80000028
LC_DYLD_CHAINED_FIXUPS = 0x80000034

S_REGULAR = 0x0
S_CSTRING_LITERALS = 0x2
S_LITERAL_POINTERS = 0x5
S_NON_LAZY_SYMBOL_POINTERS = 0x6
S_MOD_INIT_FUNC_POINTERS = 0x9
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_NO_DEAD_STRIP = 0x10000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

DYLD_CHAINED_IMPORT = 1
DYLD_CHAINED_PTR_64_OFFSET = 6

OBJC_SMALL_METHOD_LIST_FLAG = 0x80000000
OBJC_SMALL_METHOD_ENTSIZE = 12
OBJC_RO_META = 0x1
CFSTR_FLAGS_ASCII_IMMUTABLE = 0x00000000000007C8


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


def pack_load_dylib(path: bytes, cur_ver: int = 0x00010000, compat_ver: int = 0x00010000) -> bytes:
    raw_name = path + b"\x00"
    cmdsize = align_up(24 + len(raw_name), 8)
    pad = b"\x00" * (cmdsize - 24 - len(raw_name))
    return struct.pack("<IIIIII", LC_LOAD_DYLIB, cmdsize, 24, 2, cur_ver, compat_ver) + raw_name + pad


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
    data_seg_offset_from_base: int,
    first_page_start: int,
    imports: List[Tuple[int, bytes]],
) -> bytes:
    """Build LC_DYLD_CHAINED_FIXUPS payload matching Apple <mach-o/fixup-chains.h> & bir/chained_fixups.cc.

    Segments layout in starts_in_image (seg_count = 4):
      0: __PAGEZERO (0)
      1: __TEXT     (0)
      2: __DATA     (seg_info_offset -> DyldChainedStartsInSegment)
      3: __LINKEDIT (0)
    """
    starts_offset = 32  # 8-byte aligned past 28-byte DyldChainedFixupsHeader

    # DyldChainedStartsInImage: seg_count(4) + 4 * uint32 seg_info_offset(16) = 20 bytes
    # Pad to 24 bytes so DyldChainedStartsInSegment sits at starts_offset + 24 (8-byte aligned)
    seg_info_rel = 24
    starts_in_image = struct.pack("<IIIII", 4, 0, 0, seg_info_rel, 0) + b"\x00" * 4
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
    # DyldChainedFixupsHeader (28 bytes)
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


# ---------- Main Mach-O builder ----------

def build_xcode_objc_macho(out_path: str) -> None:
    text_vm = 0x100000000
    data_vm = text_vm + PAGE       # 0x100004000
    linkedit_vm = data_vm + PAGE   # 0x100008000

    # --- __TEXT internal offsets ---
    ctor_off = 0x1000
    greet_off = 0x1020
    main_off = 0x1060

    cstring_off = 0x1400
    s_cfstr_raw = b"Xcode Chained+ObjC+Super2 OK!"
    s_cfstr_cstr = s_cfstr_raw + b"\x00"

    methname_off = 0x1500
    s_sel_alloc = b"alloc\x00"
    s_sel_init = b"init\x00"
    s_sel_greet = b"greet\x00"
    off_sel_alloc = methname_off
    off_sel_init = off_sel_alloc + len(s_sel_alloc)
    off_sel_greet = off_sel_init + len(s_sel_init)
    methname_blob = s_sel_alloc + s_sel_init + s_sel_greet

    classname_off = 0x1540
    s_cls_name = b"XcodeDemoObj\x00"

    methtype_off = 0x1580
    s_type_greet = b"v16@0:8\x00"

    methlist_off = 0x1600  # AppleMethodListHeader (8) + 1 * AppleMethodSmall (12) = 20 bytes

    # --- __DATA internal offsets (all 8-byte aligned) ---
    got_off = 0x0000              # 4 * 8 = 32 bytes
    got_objc_getClass = got_off + 0x00
    got_objc_msgSend = got_off + 0x08
    got_objc_msgSendSuper2 = got_off + 0x10
    got_NSLog = got_off + 0x18

    mod_init_off = 0x0020         # 1 * 8 = 8 bytes
    classlist_off = 0x0028        # 1 * 8 = 8 bytes

    selrefs_off = 0x0030          # 3 * 8 = 24 bytes
    selref_alloc_off = selrefs_off + 0x00
    selref_init_off = selrefs_off + 0x08
    selref_greet_off = selrefs_off + 0x10

    cfstring_off = 0x0050         # AppleCFConstantString64 = 32 bytes (0x0050..0x006F)

    objc_data_off = 0x0080        # 2 * AppleClass64 (40 bytes each) = 80 bytes
    cls_obj_off = objc_data_off   # 0x0080..0x00A7
    meta_obj_off = cls_obj_off + 40  # 0x00A8..0x00CF

    objc_const_off = 0x00E0       # 2 * AppleClassRo64 (72 bytes each, 8-byte aligned)
    ro_cls_off = objc_const_off   # 0x00E0..0x0127
    ro_meta_off = 0x0130          # 0x0130..0x0177
    objc_const_size = (ro_meta_off + 72) - objc_const_off  # 0x98 = 152 bytes

    data_global_off = 0x0180      # uint64_t g_init_magic = 0 (set to 0x1337BEEF by __mod_init_func)

    # --- Assemble ARM64 functions ---

    # 1) __mod_init_func static constructor: g_init_magic = 0x1337BEEF
    ctor_insns: List[int] = []
    def emit_ctor(w: int) -> None:
        ctor_insns.append(w)
    def ctor_pc() -> int:
        return text_vm + ctor_off + len(ctor_insns) * 4

    emit_ctor(adrp(9, ctor_pc(), data_vm + data_global_off))
    emit_ctor(add_imm(9, 9, (data_vm + data_global_off) & 0xFFF))
    emit_ctor(movz(8, 0xBEEF, 0))
    emit_ctor(movk(8, 0x1337, 1))
    emit_ctor(str_uoff(8, 9, 0))
    emit_ctor(RET)
    assert ctor_off + len(ctor_insns) * 4 <= greet_off

    # 2) -[XcodeDemoObj greet]: NSLog(@"Xcode Chained+ObjC+Super2 OK!")
    greet_insns: List[int] = []
    def emit_greet(w: int) -> None:
        greet_insns.append(w)
    def greet_pc() -> int:
        return text_vm + greet_off + len(greet_insns) * 4

    emit_greet(stp_pre(29, 30, 31, -16))
    emit_greet(add_imm(29, 31, 0))
    emit_greet(adrp(0, greet_pc(), data_vm + cfstring_off))
    emit_greet(add_imm(0, 0, (data_vm + cfstring_off) & 0xFFF))
    emit_greet(adrp(16, greet_pc(), data_vm + got_NSLog))
    emit_greet(ldr_uoff(16, 16, (data_vm + got_NSLog) & 0xFFF))
    emit_greet(blr(16))
    emit_greet(ldp_post(29, 30, 31, 16))
    emit_greet(RET)
    assert greet_off + len(greet_insns) * 4 <= main_off

    # 3) LC_MAIN entry with label fixups
    main_insns: List[int] = []
    labels: Dict[str, int] = {}
    branch_patches: List[Tuple[int, str, str, int]] = []  # (idx, kind, label, reg_or_cond)

    def emit_main(w: int) -> None:
        main_insns.append(w)
    def main_pc() -> int:
        return text_vm + main_off + len(main_insns) * 4
    def mark(name: str) -> None:
        labels[name] = main_pc()
    def emit_branch(kind: str, label: str, param: int = 0) -> None:
        branch_patches.append((len(main_insns), kind, label, param))
        main_insns.append(0)  # placeholder

    # Prologue: 64-byte frame ([sp+0..15]=fp/lr, [sp+16..31]=x19/x20, [sp+32..47]=x21/x22, [sp+48..63]=objc_super2)
    emit_main(stp_pre(29, 30, 31, -64))
    emit_main(add_imm(29, 31, 0))
    emit_main(stp_off(19, 20, 31, 16))
    emit_main(stp_off(21, 22, 31, 32))

    # x21 = runtime base of __DATA
    emit_main(adrp(21, main_pc(), data_vm))
    emit_main(add_imm(21, 21, data_vm & 0xFFF))

    # Verify __mod_init_func wrote 0x1337BEEF into g_init_magic (else return 2)
    emit_main(ldr_uoff(8, 21, data_global_off))
    emit_main(movz(9, 0xBEEF, 0))
    emit_main(movk(9, 0x1337, 1))
    emit_main(cmp_reg(8, 9))
    emit_branch("b_cond", "fail_init", COND_NE)

    # x19 = objc_getClass("XcodeDemoObj")
    emit_main(adrp(0, main_pc(), text_vm + classname_off))
    emit_main(add_imm(0, 0, (text_vm + classname_off) & 0xFFF))
    emit_main(ldr_uoff(16, 21, got_objc_getClass))
    emit_main(blr(16))
    emit_branch("cbz", "fail_cls", 0)
    emit_main(mov_reg(19, 0))

    # x20 = objc_msgSend(cls, @selector(alloc))
    emit_main(mov_reg(0, 19))
    emit_main(ldr_uoff(1, 21, selref_alloc_off))
    emit_main(ldr_uoff(16, 21, got_objc_msgSend))
    emit_main(blr(16))
    emit_branch("cbz", "fail_alloc", 0)
    emit_main(mov_reg(20, 0))

    # x20 = objc_msgSendSuper2(&objc_super2{obj, cls}, @selector(init))
    emit_main(stp_off(20, 19, 31, 48))  # [sp+48]=receiver(obj), [sp+56]=current_class(cls)
    emit_main(add_imm(0, 31, 48))       # x0 = &super2
    emit_main(ldr_uoff(1, 21, selref_init_off))
    emit_main(ldr_uoff(16, 21, got_objc_msgSendSuper2))
    emit_main(blr(16))
    emit_branch("cbz", "fail_super", 0)
    emit_main(mov_reg(20, 0))

    # objc_msgSend(obj, @selector(greet))
    emit_main(mov_reg(0, 20))
    emit_main(ldr_uoff(1, 21, selref_greet_off))
    emit_main(ldr_uoff(16, 21, got_objc_msgSend))
    emit_main(blr(16))

    # Success -> return 0
    emit_main(movz(0, 0, 0))
    emit_branch("b", "epilogue")

    mark("fail_init")
    emit_main(movz(0, 2, 0))
    emit_branch("b", "epilogue")

    mark("fail_cls")
    emit_main(movz(0, 3, 0))
    emit_branch("b", "epilogue")

    mark("fail_alloc")
    emit_main(movz(0, 4, 0))
    emit_branch("b", "epilogue")

    mark("fail_super")
    emit_main(movz(0, 5, 0))

    mark("epilogue")
    emit_main(ldp_off(21, 22, 31, 32))
    emit_main(ldp_off(19, 20, 31, 16))
    emit_main(ldp_post(29, 30, 31, 64))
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
    assert text_code_end <= cstring_off

    # --- Build iOS 14+ small relative method list in __TEXT,__objc_methlist ---
    # AppleMethodListHeader: entsizeAndFlags (0x8000000C), count (1)
    # AppleMethodSmall @ methlist_vm + 8:
    #   name_off  @ +0: relative to &name_off  -> __objc_selrefs[2] ("greet")
    #   types_off @ +4: relative to &types_off -> __objc_methtype ("v16@0:8")
    #   imp_off   @ +8: relative to &imp_off   -> greet_imp in __TEXT,__text
    sm_vm = text_vm + methlist_off + 8
    name_rel = (data_vm + selref_greet_off) - (sm_vm + 0)
    types_rel = (text_vm + methtype_off) - (sm_vm + 4)
    imp_rel = (text_vm + greet_off) - (sm_vm + 8)
    methlist_blob = struct.pack(
        "<IIiii",
        OBJC_SMALL_METHOD_LIST_FLAG | OBJC_SMALL_METHOD_ENTSIZE,
        1,
        name_rel,
        types_rel,
        imp_rel,
    )
    assert len(methlist_blob) == 20

    # --- Build __DATA static structs + LC_DYLD_CHAINED_FIXUPS pointer chain ---
    data_page = bytearray(PAGE)

    # Non-pointer fields of __cfstring (AppleCFConstantString64)
    struct.pack_into("<Q", data_page, cfstring_off + 8, CFSTR_FLAGS_ASCII_IMMUTABLE)
    struct.pack_into("<Q", data_page, cfstring_off + 24, len(s_cfstr_raw))

    # Non-pointer fields of AppleClassRo64 (instance class & metaclass)
    # flags, instanceStart, instanceSize, reserved
    struct.pack_into("<IIII", data_page, ro_cls_off, 0, 8, 8, 0)
    struct.pack_into("<IIII", data_page, ro_meta_off, OBJC_RO_META, 40, 40, 0)

    # Imports table (dylib ordinals: 1 = libobjc.A.dylib, 2 = Foundation)
    imports: List[Tuple[int, bytes]] = [
        (1, b"_objc_getClass"),                      # ordinal 0
        (1, b"_objc_msgSend"),                       # ordinal 1
        (1, b"_objc_msgSendSuper2"),                 # ordinal 2
        (2, b"_NSLog"),                              # ordinal 3
        (2, b"___CFConstantStringClassReference"),   # ordinal 4
    ]

    # Every pointer slot in __DATA that must be relocated/bound by LC_DYLD_CHAINED_FIXUPS:
    # (slot_offset_in_data, kind: "bind"|"rebase", ordinal_or_target_vm)
    fixups: List[Tuple[int, str, int]] = [
        # __got binds
        (got_objc_getClass,        "bind",   0),
        (got_objc_msgSend,         "bind",   1),
        (got_objc_msgSendSuper2,   "bind",   2),
        (got_NSLog,                "bind",   3),
        # __mod_init_func -> ctor_func
        (mod_init_off,             "rebase", text_vm + ctor_off),
        # __objc_classlist[0] -> AppleClass64 XcodeDemoObj
        (classlist_off,            "rebase", data_vm + cls_obj_off),
        # __objc_selrefs[0..2] -> selector C strings in __TEXT,__objc_methname
        (selref_alloc_off,         "rebase", text_vm + off_sel_alloc),
        (selref_init_off,          "rebase", text_vm + off_sel_init),
        (selref_greet_off,         "rebase", text_vm + off_sel_greet),
        # __cfstring: isa (bind) & data (rebase -> __TEXT,__cstring)
        (cfstring_off + 0,         "bind",   4),
        (cfstring_off + 16,        "rebase", text_vm + cstring_off),
        # AppleClass64 XcodeDemoObj: isa -> metaclass, data_bits -> ro_cls
        (cls_obj_off + 0,          "rebase", data_vm + meta_obj_off),
        (cls_obj_off + 32,         "rebase", data_vm + ro_cls_off),
        # AppleClass64 metaclass: data_bits -> ro_meta
        (meta_obj_off + 32,        "rebase", data_vm + ro_meta_off),
        # AppleClassRo64 XcodeDemoObj: name -> __objc_classname, baseMethods -> __objc_methlist
        (ro_cls_off + 24,          "rebase", text_vm + classname_off),
        (ro_cls_off + 32,          "rebase", text_vm + methlist_off),
        # AppleClassRo64 metaclass: name -> __objc_classname
        (ro_meta_off + 24,         "rebase", text_vm + classname_off),
    ]

    fixups.sort(key=lambda x: x[0])
    for i, (off, kind, val) in enumerate(fixups):
        assert off % 8 == 0 and 0 <= off <= PAGE - 8, f"invalid fixup slot offset: {off:#x}"
        if i + 1 < len(fixups):
            delta = fixups[i + 1][0] - off
            assert delta >= 8 and delta % 4 == 0, f"bad chain delta: {delta}"
            next_units = delta // 4
            assert next_units <= 0xFFF, f"next_units overflow: {next_units}"
        else:
            next_units = 0

        if kind == "bind":
            encoded = encode_chained_ptr_64_bind(val, next_units)
        else:
            encoded = encode_chained_ptr_64_offset_rebase(val - text_vm, next_units)
        struct.pack_into("<Q", data_page, off, encoded)

    first_page_start = fixups[0][0]
    chained_blob = build_chained_fixups_blob(data_vm - text_vm, first_page_start, imports)

    # --- Build Mach-O Load Commands ---
    linkedit_off = PAGE * 2
    chained_off = linkedit_off
    chained_sz = len(chained_blob)

    lc_pagezero = pack_segment64(b"__PAGEZERO", 0, text_vm, 0, 0, 0, 0, [])

    text_sections = [
        pack_section64(
            b"__text", b"__TEXT",
            text_vm + ctor_off, text_code_end - ctor_off, ctor_off, 2,
            S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS,
        ),
        pack_section64(
            b"__cstring", b"__TEXT",
            text_vm + cstring_off, len(s_cfstr_cstr), cstring_off, 0,
            S_CSTRING_LITERALS,
        ),
        pack_section64(
            b"__objc_methname", b"__TEXT",
            text_vm + methname_off, len(methname_blob), methname_off, 0,
            S_CSTRING_LITERALS,
        ),
        pack_section64(
            b"__objc_classname", b"__TEXT",
            text_vm + classname_off, len(s_cls_name), classname_off, 0,
            S_CSTRING_LITERALS,
        ),
        pack_section64(
            b"__objc_methtype", b"__TEXT",
            text_vm + methtype_off, len(s_type_greet), methtype_off, 0,
            S_CSTRING_LITERALS,
        ),
        pack_section64(
            b"__objc_methlist", b"__TEXT",
            text_vm + methlist_off, len(methlist_blob), methlist_off, 2,
            S_REGULAR,
        ),
    ]
    lc_text = pack_segment64(b"__TEXT", text_vm, PAGE, 0, PAGE, 5, 5, text_sections)

    data_sections = [
        pack_section64(
            b"__got", b"__DATA",
            data_vm + got_off, 32, PAGE + got_off, 3,
            S_NON_LAZY_SYMBOL_POINTERS,
        ),
        pack_section64(
            b"__mod_init_func", b"__DATA",
            data_vm + mod_init_off, 8, PAGE + mod_init_off, 3,
            S_MOD_INIT_FUNC_POINTERS,
        ),
        pack_section64(
            b"__objc_classlist", b"__DATA",
            data_vm + classlist_off, 8, PAGE + classlist_off, 3,
            S_ATTR_NO_DEAD_STRIP,
        ),
        pack_section64(
            b"__objc_selrefs", b"__DATA",
            data_vm + selrefs_off, 24, PAGE + selrefs_off, 3,
            S_LITERAL_POINTERS | S_ATTR_NO_DEAD_STRIP,
        ),
        pack_section64(
            b"__cfstring", b"__DATA",
            data_vm + cfstring_off, 32, PAGE + cfstring_off, 3,
            S_REGULAR,
        ),
        pack_section64(
            b"__objc_data", b"__DATA",
            data_vm + objc_data_off, 80, PAGE + objc_data_off, 3,
            S_REGULAR,
        ),
        pack_section64(
            b"__objc_const", b"__DATA",
            data_vm + objc_const_off, objc_const_size, PAGE + objc_const_off, 3,
            S_REGULAR,
        ),
        pack_section64(
            b"__data", b"__DATA",
            data_vm + data_global_off, 8, PAGE + data_global_off, 3,
            S_REGULAR,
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
    lc_dylib_objc = pack_load_dylib(b"/usr/lib/libobjc.A.dylib")
    lc_dylib_fnd = pack_load_dylib(b"/System/Library/Frameworks/Foundation.framework/Foundation")

    all_cmds = [
        lc_pagezero,
        lc_text,
        lc_data,
        lc_linkedit,
        lc_chained,
        lc_main,
        lc_build_ver,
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
        MH_FLAGS_PIE,
        0,
    )
    assert len(mach_hdr) + len(cmds_blob) <= ctor_off, (
        f"header+cmds ({len(mach_hdr) + len(cmds_blob):#x}) overlaps __text ({ctor_off:#x})"
    )

    # --- Assemble final Mach-O image ---
    img = bytearray(linkedit_off + chained_sz)
    img[0 : len(mach_hdr)] = mach_hdr
    img[len(mach_hdr) : len(mach_hdr) + len(cmds_blob)] = cmds_blob

    ctor_bytes = b"".join(struct.pack("<I", w) for w in ctor_insns)
    greet_bytes = b"".join(struct.pack("<I", w) for w in greet_insns)
    main_bytes = b"".join(struct.pack("<I", w) for w in main_insns)
    # Fill inter-function alignment gaps in __TEXT,__text with ARM64 NOPs
    nop_bytes = struct.pack("<I", NOP)
    for off in range(ctor_off, text_code_end, 4):
        img[off : off + 4] = nop_bytes
    img[ctor_off : ctor_off + len(ctor_bytes)] = ctor_bytes
    img[greet_off : greet_off + len(greet_bytes)] = greet_bytes
    img[main_off : main_off + len(main_bytes)] = main_bytes

    img[cstring_off : cstring_off + len(s_cfstr_cstr)] = s_cfstr_cstr
    img[methname_off : methname_off + len(methname_blob)] = methname_blob
    img[classname_off : classname_off + len(s_cls_name)] = s_cls_name
    img[methtype_off : methtype_off + len(s_type_greet)] = s_type_greet
    img[methlist_off : methlist_off + len(methlist_blob)] = methlist_blob

    img[PAGE : PAGE + PAGE] = data_page
    img[linkedit_off : linkedit_off + chained_sz] = chained_blob

    with open(out_path, "wb") as f:
        f.write(img)


if __name__ == "__main__":
    build_xcode_objc_macho(sys.argv[1] if len(sys.argv) > 1 else "build/test_xcode_objc.macho")
