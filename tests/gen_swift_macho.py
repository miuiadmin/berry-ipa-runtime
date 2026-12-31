#!/usr/bin/env python3
"""Synthesize a real 64-bit ARM64 Swift 5/6 Mach-O PIE executable using LC_DYLD_CHAINED_FIXUPS
(DYLD_CHAINED_PTR_64_OFFSET = 6) for Berry IPA Runtime CI Gate #4:
  a) Calls _swift_once(&predicate, init_fn, &counter) TWICE (with init_fn loaded via a
     chained-fixup rebased pointer in __DATA,__const) and verifies counter == 1 (else exit code 2).
  b) Calls _swift_allocObject(fake_meta, 48, 15) -> _swift_retain -> _swift_release ->
     _swift_release cleanly (with fake_meta's value_witnesses slot rebased via chained fixups).
  c) Calls _$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC(
     "Hello from real ARM64 Swift Mach-O!", 35, 1) receiving a 16-byte BirSwiftString in x0, x1.
  d) Passes x0, x1 directly to _$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF
     receiving a live Foundation NSString* in x0.
  e) Calls _NSLog(ns_str) printing "[NSLog] Hello from real ARM64 Swift Mach-O!" and returns 0.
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
S_NON_LAZY_SYMBOL_POINTERS = 0x6
S_ATTR_PURE_INSTRUCTIONS = 0x80000000
S_ATTR_SOME_INSTRUCTIONS = 0x00000400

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


def ldr_uoff(rt: int, rn: int, offset_bytes: int) -> int:
    assert offset_bytes >= 0 and offset_bytes % 8 == 0 and offset_bytes < 32768
    return 0xF9400000 | (((offset_bytes // 8) & 0xFFF) << 10) | ((rn & 0x1F) << 5) | (rt & 0x1F)


def str_uoff(rt: int, rn: int, offset_bytes: int) -> int:
    assert offset_bytes >= 0 and offset_bytes % 8 == 0 and offset_bytes < 32768
    return 0xF9000000 | (((offset_bytes // 8) & 0xFFF) << 10) | ((rn & 0x1F) << 5) | (rt & 0x1F)


def movz(rd: int, imm16: int, hw: int = 0) -> int:
    assert 0 <= imm16 <= 0xFFFF and 0 <= hw <= 3
    return 0xD2800000 | ((hw & 0x3) << 21) | ((imm16 & 0xFFFF) << 5) | (rd & 0x1F)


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
      2: __DATA     (seg_info_offset -> packed DyldChainedStartsInSegment)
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


# ---------- Main Swift 5/6 Mach-O builder ----------

def build_swift_macho(out_path: str) -> None:
    text_vm = 0x100000000
    data_vm = text_vm + PAGE       # 0x100004000
    linkedit_vm = data_vm + PAGE   # 0x100008000

    # --- __TEXT internal offsets ---
    init_fn_off = 0x1000
    main_off = 0x1040

    cstring_off = 0x1400
    s_msg_raw = b"Hello from real ARM64 Swift Mach-O!"
    assert len(s_msg_raw) == 35, f"expected 35-byte literal, got {len(s_msg_raw)}"
    s_msg_cstr = s_msg_raw + b"\x00"

    # --- __DATA internal offsets (all 8-byte aligned) ---
    # __DATA,__got (7 * 8 = 56 bytes = 0x38)
    got_off = 0x0000
    got_swift_once = got_off + 0x00
    got_swift_allocObject = got_off + 0x08
    got_swift_retain = got_off + 0x10
    got_swift_release = got_off + 0x18
    got_str_init_literal = got_off + 0x20
    got_str_bridge_objc = got_off + 0x28
    got_NSLog = got_off + 0x30
    got_size = 0x38

    # __DATA,__const (0x0040..0x00FF, size 0xC0)
    const_off = 0x0040
    init_fn_ptr_off = 0x0040       # rebased pointer -> text_vm + init_fn_off
    fake_vwt_off = 0x0050          # 88-byte SwiftValueWitnessTable (0x0050..0x00A7)
    fake_meta_record_off = 0x00B0  # +0: value_witnesses (rebased -> fake_vwt), +8: metadata address point
    fake_meta_off = fake_meta_record_off + 8  # 0x00B8 (Swift metadata address point)
    const_size = 0x0100 - const_off

    # __DATA,__data (0x0100..0x010F, size 16 bytes)
    data_vars_off = 0x0100
    once_predicate_off = 0x0100    # int64_t g_once_predicate = 0
    once_counter_off = 0x0108      # int64_t g_once_counter = 0
    data_vars_size = 16

    # --- Assemble ARM64 functions ---

    # 1) swift_once callback: void init_fn(void* ctx) { *(int64_t*)ctx += 1; }
    #    Leaf function: only uses caller-saved x8 and parameter x0; preserves x19..x30 & sp.
    init_insns: List[int] = [
        ldr_uoff(8, 0, 0),    # ldr x8, [x0]
        add_imm(8, 8, 1),     # add x8, x8, #1
        str_uoff(8, 0, 0),    # str x8, [x0]
        RET,                  # ret
    ]
    assert init_fn_off + len(init_insns) * 4 <= main_off

    # 2) LC_MAIN entry point with label fixups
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

    # Prologue: 48-byte 16-byte-aligned frame
    #   [sp+0..15]  = x29 (fp), x30 (lr)
    #   [sp+16..31] = x19 (SwiftHeapObject*), x20 (rebased init_fn ptr)
    #   [sp+32..47] = x21 (__DATA runtime base), x22 (reserved pair)
    emit_main(stp_pre(29, 30, 31, -48))
    emit_main(add_imm(29, 31, 0))
    emit_main(stp_off(19, 20, 31, 16))
    emit_main(stp_off(21, 22, 31, 32))

    # x21 = runtime base of __DATA (ASLR slide-safe via PC-relative ADRP+ADD)
    emit_main(adrp(21, main_pc(), data_vm))
    emit_main(add_imm(21, 21, data_vm & 0xFFF))

    # --- (a) Call _swift_once(&predicate, init_fn, &counter) TWICE & verify counter == 1 ---
    emit_main(ldr_uoff(20, 21, init_fn_ptr_off))  # x20 = rebased init_fn

    # First _swift_once(&g_once_predicate, init_fn, &g_once_counter) -> invokes init_fn, counter = 1
    emit_main(add_imm(0, 21, once_predicate_off))
    emit_main(mov_reg(1, 20))
    emit_main(add_imm(2, 21, once_counter_off))
    emit_main(ldr_uoff(16, 21, got_swift_once))
    emit_main(blr(16))

    # Second _swift_once(&g_once_predicate, init_fn, &g_once_counter) -> must be a no-op, counter stays 1
    emit_main(add_imm(0, 21, once_predicate_off))
    emit_main(mov_reg(1, 20))
    emit_main(add_imm(2, 21, once_counter_off))
    emit_main(ldr_uoff(16, 21, got_swift_once))
    emit_main(blr(16))

    # Verify g_once_counter == 1 (else exit code 2)
    emit_main(ldr_uoff(8, 21, once_counter_off))
    emit_main(movz(9, 1, 0))
    emit_main(cmp_reg(8, 9))
    emit_branch("b_cond", "fail_once", COND_NE)

    # --- (b) _swift_allocObject(fake_meta, 48, 15) -> _swift_retain -> _swift_release -> _swift_release ---
    emit_main(add_imm(0, 21, fake_meta_off))
    emit_main(movz(1, 48, 0))
    emit_main(movz(2, 15, 0))
    emit_main(ldr_uoff(16, 21, got_swift_allocObject))
    emit_main(blr(16))
    emit_branch("cbz", "fail_alloc", 0)
    emit_main(mov_reg(19, 0))  # x19 = obj (refcount = 1)

    # _swift_retain(obj) -> refcount = 2
    emit_main(mov_reg(0, 19))
    emit_main(ldr_uoff(16, 21, got_swift_retain))
    emit_main(blr(16))
    emit_branch("cbz", "fail_retain", 0)
    emit_main(mov_reg(19, 0))

    # _swift_release(obj) -> refcount = 1 (still live)
    emit_main(mov_reg(0, 19))
    emit_main(ldr_uoff(16, 21, got_swift_release))
    emit_main(blr(16))

    # _swift_release(obj) -> refcount = 0 (freed cleanly)
    emit_main(mov_reg(0, 19))
    emit_main(ldr_uoff(16, 21, got_swift_release))
    emit_main(blr(16))

    # --- (c) _$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC(
    #         "Hello from real ARM64 Swift Mach-O!", 35, 1) -> BirSwiftString in (x0, x1) ---
    emit_main(adrp(0, main_pc(), text_vm + cstring_off))
    emit_main(add_imm(0, 0, (text_vm + cstring_off) & 0xFFF))
    emit_main(movz(1, len(s_msg_raw), 0))  # 35 UTF-8 code units
    emit_main(movz(2, 1, 0))               # isASCII = 1
    emit_main(ldr_uoff(16, 21, got_str_init_literal))
    emit_main(blr(16))
    emit_branch("cbz", "fail_str", 1)      # check x1 (storage ptr) non-null without clobbering x0/x1

    # --- (d) Pass (x0, x1) directly to _$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF -> NSString* in x0 ---
    emit_main(ldr_uoff(16, 21, got_str_bridge_objc))
    emit_main(blr(16))
    emit_branch("cbz", "fail_bridge", 0)

    # --- (e) Call _NSLog(ns_str) with x0 directly & return 0 ---
    emit_main(ldr_uoff(16, 21, got_NSLog))
    emit_main(blr(16))

    emit_main(movz(0, 0, 0))
    emit_branch("b", "epilogue")

    mark("fail_once")
    emit_main(movz(0, 2, 0))
    emit_branch("b", "epilogue")

    mark("fail_alloc")
    emit_main(movz(0, 3, 0))
    emit_branch("b", "epilogue")

    mark("fail_retain")
    emit_main(movz(0, 4, 0))
    emit_branch("b", "epilogue")

    mark("fail_str")
    emit_main(movz(0, 5, 0))
    emit_branch("b", "epilogue")

    mark("fail_bridge")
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
    assert text_code_end <= cstring_off, f"__text end ({text_code_end:#x}) overlaps __cstring ({cstring_off:#x})"

    # --- Build __DATA static structs + LC_DYLD_CHAINED_FIXUPS pointer chain ---
    data_page = bytearray(PAGE)

    # Non-pointer layout fields of SwiftValueWitnessTable at fake_vwt_off + 64:
    # size=48, stride=48, flags=15 (align_mask), extra_inhabitant_count=0
    struct.pack_into("<QQII", data_page, fake_vwt_off + 64, 48, 48, 15, 0)

    # Non-pointer fields of Swift ClassMetadata at fake_meta_off:
    # +0..+39: kind(0), superclass(0), cache_data[2](0,0), data(0) (already zeroed)
    # +40: flags=2 (UsesSwiftRefcounting), instance_address_point=0, instance_size=48,
    #      instance_align_mask=15, reserved=0, class_size=64, class_address_point=16
    struct.pack_into("<IIIHHII", data_page, fake_meta_off + 40, 2, 0, 48, 15, 0, 64, 16)

    # Imports table:
    #   dylib ordinal 1: /usr/lib/swift/libswiftCore.dylib
    #   dylib ordinal 2: /usr/lib/swift/libswiftFoundation.dylib
    #   dylib ordinal 3: /System/Library/Frameworks/Foundation.framework/Foundation
    imports: List[Tuple[int, bytes]] = [
        (1, b"_swift_once"),                                                             # ordinal 0
        (1, b"_swift_allocObject"),                                                      # ordinal 1
        (1, b"_swift_retain"),                                                           # ordinal 2
        (1, b"_swift_release"),                                                          # ordinal 3
        (1, b"_$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC"),   # ordinal 4
        (2, b"_$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF"),                   # ordinal 5
        (3, b"_NSLog"),                                                                  # ordinal 6
    ]

    # Every pointer slot in __DATA relocated/bound by LC_DYLD_CHAINED_FIXUPS:
    # (slot_offset_in_data, kind: "bind"|"rebase", ordinal_or_target_vm)
    fixups: List[Tuple[int, str, int]] = [
        (got_swift_once,         "bind",   0),
        (got_swift_allocObject,  "bind",   1),
        (got_swift_retain,       "bind",   2),
        (got_swift_release,      "bind",   3),
        (got_str_init_literal,   "bind",   4),
        (got_str_bridge_objc,    "bind",   5),
        (got_NSLog,              "bind",   6),
        (init_fn_ptr_off,        "rebase", text_vm + init_fn_off),
        (fake_meta_record_off,   "rebase", data_vm + fake_vwt_off),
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
            text_vm + init_fn_off, text_code_end - init_fn_off, init_fn_off, 2,
            S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS,
        ),
        pack_section64(
            b"__cstring", b"__TEXT",
            text_vm + cstring_off, len(s_msg_cstr), cstring_off, 0,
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
        pack_section64(
            b"__const", b"__DATA",
            data_vm + const_off, const_size, PAGE + const_off, 3,
            S_REGULAR,
        ),
        pack_section64(
            b"__data", b"__DATA",
            data_vm + data_vars_off, data_vars_size, PAGE + data_vars_off, 3,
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
    lc_dylib_swift_core = pack_load_dylib(b"/usr/lib/swift/libswiftCore.dylib")
    lc_dylib_swift_fnd = pack_load_dylib(b"/usr/lib/swift/libswiftFoundation.dylib")
    lc_dylib_fnd = pack_load_dylib(b"/System/Library/Frameworks/Foundation.framework/Foundation")

    all_cmds = [
        lc_pagezero,
        lc_text,
        lc_data,
        lc_linkedit,
        lc_chained,
        lc_main,
        lc_build_ver,
        lc_dylib_swift_core,
        lc_dylib_swift_fnd,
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
    assert len(mach_hdr) + len(cmds_blob) <= init_fn_off, (
        f"header+cmds ({len(mach_hdr) + len(cmds_blob):#x}) overlaps __text ({init_fn_off:#x})"
    )

    # --- Assemble final Mach-O image ---
    img = bytearray(linkedit_off + chained_sz)
    img[0 : len(mach_hdr)] = mach_hdr
    img[len(mach_hdr) : len(mach_hdr) + len(cmds_blob)] = cmds_blob

    init_bytes = b"".join(struct.pack("<I", w) for w in init_insns)
    main_bytes = b"".join(struct.pack("<I", w) for w in main_insns)
    # Fill inter-function alignment gap in __TEXT,__text with ARM64 NOPs
    nop_bytes = struct.pack("<I", NOP)
    for off in range(init_fn_off, text_code_end, 4):
        img[off : off + 4] = nop_bytes
    img[init_fn_off : init_fn_off + len(init_bytes)] = init_bytes
    img[main_off : main_off + len(main_bytes)] = main_bytes

    img[cstring_off : cstring_off + len(s_msg_cstr)] = s_msg_cstr

    img[PAGE : PAGE + PAGE] = data_page
    img[linkedit_off : linkedit_off + chained_sz] = chained_blob

    with open(out_path, "wb") as f:
        f.write(img)


if __name__ == "__main__":
    build_swift_macho(sys.argv[1] if len(sys.argv) > 1 else "build/test_swift.macho")
