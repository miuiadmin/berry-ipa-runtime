#!/usr/bin/env python3
"""生成一个合法的 64 位 ARM64 Mach-O 可执行文件（0xFEEDFACF），供 bir 运行时 CI 验证：
   1) LC_SEGMENT_64 (__TEXT @ 0x100000000 + __DATA/__got @ 0x100004000)
   2) LC_SYMTAB + LC_DYSYMTAB 间接符号表：导入 _objc_getClass / _sel_registerName / _objc_msgSend / _NSLog
   3) 真实 ARM64 机器码：调用 [NSString stringWithUTF8String:"Hello from real ARM64 Mach-O inside Berry iOS Wine!"] 并经 NSLog 打印后返回 0
"""
import struct
import sys

PAGE = 0x4000  # 16 KB 对齐，兼容 4 KB 与 16 KB Android/Linux 内核

def adrp(rd: int, pc: int, target: int) -> int:
    imm = ((target & ~0xfff) - (pc & ~0xfff)) >> 12
    immlo = imm & 3
    immhi = (imm >> 2) & 0x7ffff
    return 0x90000000 | (immlo << 29) | (immhi << 5) | rd

def add_imm(rd: int, rn: int, imm12: int) -> int:
    return 0x91000000 | ((imm12 & 0xfff) << 10) | (rn << 5) | rd

def ldr_uoff(rt: int, rn: int, offset_bytes: int) -> int:
    return 0xF9400000 | (((offset_bytes // 8) & 0xfff) << 10) | (rn << 5) | rt

def blr(rn: int) -> int:
    return 0xD63F0000 | (rn << 5)

def mov_reg(rd: int, rm: int) -> int:
    return 0xAA0003E0 | (rm << 16) | rd

def build_macho(out_path: str) -> None:
    text_vm = 0x100000000
    data_vm = 0x100004000
    code_off = 0x1000
    str_off = 0x1200

    # 字符串常量区（位于 __TEXT 偏移 0x1200）
    s_cls = b"NSString\x00"
    s_sel = b"stringWithUTF8String:\x00"
    s_msg = b"Hello from real ARM64 Mach-O inside Berry iOS Wine!\x00"
    off_cls = str_off
    off_sel = off_cls + len(s_cls)
    off_msg = off_sel + len(s_sel)

    # GOT 槽位位于 __DATA 起始（data_vm + 0, +8, +16, +24）：
    # [0]=_objc_getClass, [1]=_sel_registerName, [2]=_objc_msgSend, [3]=_NSLog
    insns = []
    def emit(w: int) -> None:
        insns.append(w)
    def cur_pc() -> int:
        return text_vm + code_off + len(insns) * 4

    # stp x29, x30, [sp, #-48]!; stp x19, x20, [sp, #16]; stp x21, x22, [sp, #32]
    emit(0xA9BD7BFD)
    emit(0xA90153F3)
    emit(0xA9025BF5)

    # x21 = data_vm (GOT 基址)
    emit(adrp(21, cur_pc(), data_vm))
    emit(add_imm(21, 21, data_vm & 0xfff))

    # x19 = objc_getClass("NSString")
    emit(adrp(0, cur_pc(), text_vm + off_cls))
    emit(add_imm(0, 0, (text_vm + off_cls) & 0xfff))
    emit(ldr_uoff(16, 21, 0))
    emit(blr(16))
    emit(mov_reg(19, 0))

    # x20 = sel_registerName("stringWithUTF8String:")
    emit(adrp(0, cur_pc(), text_vm + off_sel))
    emit(add_imm(0, 0, (text_vm + off_sel) & 0xfff))
    emit(ldr_uoff(16, 21, 8))
    emit(blr(16))
    emit(mov_reg(20, 0))

    # x0 = objc_msgSend(x19, x20, s_msg)
    emit(mov_reg(0, 19))
    emit(mov_reg(1, 20))
    emit(adrp(2, cur_pc(), text_vm + off_msg))
    emit(add_imm(2, 2, (text_vm + off_msg) & 0xfff))
    emit(ldr_uoff(16, 21, 16))
    emit(blr(16))

    # NSLog(x0)
    emit(ldr_uoff(16, 21, 24))
    emit(blr(16))

    # return 0
    emit(0xD2800000)  # mov x0, #0
    emit(0xA9425BF5)  # ldp x21, x22, [sp, #32]
    emit(0xA94153F3)  # ldp x19, x20, [sp, #16]
    emit(0xA8C37BFD)  # ldp x29, x30, [sp], #48
    emit(0xD65F03C0)  # ret

    # 符号表与字符串表（放在文件末尾 __LINKEDIT）
    sym_names = [b"_objc_getClass", b"_sel_registerName", b"_objc_msgSend", b"_NSLog"]
    strtab = bytearray(b"\x00")
    nlists = bytearray()
    for nm in sym_names:
        idx = len(strtab)
        strtab += nm + b"\x00"
        nlists += struct.pack("<IBBHQ", idx, 0x01, 0, 0, 0)
    indirects = struct.pack("<4I", 0, 1, 2, 3)

    linkedit_off = PAGE * 2
    symoff = linkedit_off
    indirectoff = symoff + len(nlists)
    stroff = indirectoff + len(indirects)
    linkedit_blob = bytes(nlists) + indirects + bytes(strtab)

    # Load Commands
    def pad16(s: bytes) -> bytes:
        return s + b"\x00" * (16 - len(s))

    lc_text = struct.pack("<II16sQQQQIIII",
                          0x19, 72, pad16(b"__TEXT"),
                          text_vm, PAGE, 0, PAGE, 5, 5, 0, 0)
    sec_got = struct.pack("<16s16sQQIIIIIIII",
                          pad16(b"__got"), pad16(b"__DATA"),
                          data_vm, 32, PAGE, 3, 0, 0, 0x6, 0, 0, 0)
    lc_data = struct.pack("<II16sQQQQIIII",
                          0x19, 72 + 80, pad16(b"__DATA"),
                          data_vm, PAGE, PAGE, PAGE, 3, 3, 1, 0) + sec_got
    lc_sym = struct.pack("<IIIIII", 0x02, 24, symoff, len(sym_names), stroff, len(strtab))
    lc_dysym = struct.pack("<20I", 0x0B, 80, 0, 0, 0, 0, 0, len(sym_names),
                           0, 0, 0, 0, 0, 0, indirectoff, len(sym_names), 0, 0, 0, 0)
    lc_main = struct.pack("<IIQQ", 0x80000028, 24, code_off, 0)

    cmds = lc_text + lc_data + lc_sym + lc_dysym + lc_main
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 5, len(cmds), 0x200000, 0)

    img = bytearray(linkedit_off + len(linkedit_blob))
    img[0:len(hdr)] = hdr
    img[len(hdr):len(hdr) + len(cmds)] = cmds
    code_bytes = b"".join(struct.pack("<I", w) for w in insns)
    img[code_off:code_off + len(code_bytes)] = code_bytes
    str_blob = s_cls + s_sel + s_msg
    img[str_off:str_off + len(str_blob)] = str_blob
    img[linkedit_off:linkedit_off + len(linkedit_blob)] = linkedit_blob

    with open(out_path, "wb") as f:
        f.write(img)

if __name__ == "__main__":
    build_macho(sys.argv[1] if len(sys.argv) > 1 else "build/test_arm64.macho")
