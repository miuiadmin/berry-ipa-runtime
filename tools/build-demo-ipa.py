#!/usr/bin/env python3
"""生成零 Apple SDK、100% 开源洁净室的真实 ARM64 Mach-O UIKit GUI 演示包 (BerryUIKitDemo.ipa)：
   - Payload/BerryUIKitDemo.app/Info.plist (XML Plist)
   - Payload/BerryUIKitDemo.app/AppIcon60x60@3x.png (真实 Apple CgBI 预乘 BGRA PNG)
   - Payload/BerryUIKitDemo.app/BerryUIKitDemo (真实 ARM64 Mach-O 64-bit 可执行文件：
       1) 创建 UIWindow + 圆角 UILabel("IOS WINE") + 圆角 UIButton("TAP")
       2) 动态注册 ObjC 类 TapHandler 与真实 ARM64 方法 onTap:(UIButton*)sender
       3) 绑定 [btn addTarget:handler action:@selector(onTap:) forControlEvents:64]
       4) 点击按钮时由 Mach-O 自身 ARM64 机器码把按钮颜色从珊瑚粉(#FB7185)改为翡翠绿(#10B981)并改文字为 "TAPPED"!)
"""
import struct
import sys
import zipfile
import zlib

PAGE = 0x4000

def adrp(rd: int, pc: int, target: int) -> int:
    imm = ((target & ~0xfff) - (pc & ~0xfff)) >> 12
    return 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7ffff) << 5) | rd

def add_imm(rd: int, rn: int, imm12: int) -> int:
    return 0x91000000 | ((imm12 & 0xfff) << 10) | (rn << 5) | rd

def ldr_uoff(rt: int, rn: int, off_b: int) -> int:
    return 0xF9400000 | (((off_b // 8) & 0xfff) << 10) | (rn << 5) | rt

def ldr_d_uoff(dt: int, rn: int, off_b: int) -> int:
    return 0xFD400000 | (((off_b // 8) & 0xfff) << 10) | (rn << 5) | dt

def blr(rn: int) -> int:
    return 0xD63F0000 | (rn << 5)

def mov_reg(rd: int, rm: int) -> int:
    return 0xAA0003E0 | (rm << 16) | rd

def movz_x(rd: int, imm16: int) -> int:
    return 0xD2800000 | ((imm16 & 0xffff) << 5) | rd

def build_uikit_macho() -> bytes:
    text_vm = 0x100000000
    data_vm = 0x100004000
    code_off = 0x1000
    ontap_off = 0x1800   # 真实 ARM64 ObjC 回调方法 onTap:(id)sender
    ro_off = 0x2000
    flt_off = 0x2400

    strings = [
        b"NSObject", b"UIWindow", b"UILabel", b"UIButton", b"UIColor", b"NSString",
        b"TapHandler", b"onTap:", b"v@:@",
        b"alloc", b"initWithFrame:", b"colorWithRed:green:blue:alpha:",
        b"setBackgroundColor:", b"setCornerRadius:", b"setText:",
        b"setTitle:forState:", b"addTarget:action:forControlEvents:",
        b"addSubview:", b"makeKeyAndVisible",
        b"stringWithUTF8String:", b"IOS WINE", b"TAP", b"TAPPED",
    ]
    str_addrs = {}
    str_blob = bytearray()
    for s in strings:
        str_addrs[s.decode()] = text_vm + ro_off + len(str_blob)
        str_blob += s + b"\x00"

    doubles = [
        0.0, 1.0,
        30.0 / 255.0, 27.0 / 255.0, 75.0 / 255.0,      # [2..4]   #1E1B4B bg
        79.0 / 255.0, 70.0 / 255.0, 229.0 / 255.0,     # [5..7]   #4F46E5 label
        251.0 / 255.0, 113.0 / 255.0, 133.0 / 255.0,   # [8..10]  #FB7185 button (initial)
        1080.0, 2400.0,                                # [11..12] window w, h
        32.0, 64.0, 440.0, 80.0, 16.0,                 # [13..17] label frame + radius
        64.0, 200.0, 260.0, 72.0, 18.0,                # [18..22] button frame + radius
        16.0 / 255.0, 185.0 / 255.0, 129.0 / 255.0,    # [23..25] #10B981 emerald green (after tap!)
    ]
    flt_blob = b"".join(struct.pack("<d", d) for d in doubles)

    # GOT slots:
    # [0]=_objc_getClass, [1]=_sel_registerName, [2]=_objc_msgSend, [3]=_UIApplicationMain,
    # [4]=_objc_allocateClassPair, [5]=_class_addMethod, [6]=_objc_registerClassPair
    def emit_fn(base_off: int):
        buf = []
        def emit(w: int) -> None: buf.append(w)
        def pc() -> int: return text_vm + base_off + len(buf) * 4
        def load_addr(reg: int, addr: int) -> None:
            emit(adrp(reg, pc(), addr))
            emit(add_imm(reg, reg, addr & 0xfff))
        def call_got(slot: int) -> None:
            emit(ldr_uoff(16, 19, slot * 8))
            emit(blr(16))
        def get_class(dst_reg: int, name: str) -> None:
            load_addr(0, str_addrs[name]); call_got(0); emit(mov_reg(dst_reg, 0))
        def get_sel(dst_reg: int, name: str) -> None:
            load_addr(0, str_addrs[name]); call_got(1); emit(mov_reg(dst_reg, 0))
        def load_d(dreg: int, idx: int) -> None:
            emit(ldr_d_uoff(dreg, 20, idx * 8))
        return buf, emit, load_addr, call_got, get_class, get_sel, load_d

    # ---- 函数 2: onTap:(UIButton*)sender (x0=self, x1=_cmd, x2=sender UIButton*) ----
    ontap_insns, emit, load_addr, call_got, get_class, get_sel, load_d = emit_fn(ontap_off)
    emit(0xA9BB7BFD)  # stp x29, x30, [sp, #-80]!
    emit(0xA90153F3)  # stp x19, x20, [sp, #16]
    emit(0xA9025BF5)  # stp x21, x22, [sp, #32]
    emit(0xA90363F7)  # stp x23, x24, [sp, #48]
    emit(mov_reg(21, 2))             # x21 = sender (UIButton*)
    load_addr(19, data_vm)           # x19 = GOT
    load_addr(20, text_vm + flt_off) # x20 = double table
    # [UIColor colorWithRed:16/255 green:185/255 blue:129/255 alpha:1.0]
    get_class(22, "UIColor")
    get_sel(1, "colorWithRed:green:blue:alpha:")
    emit(mov_reg(0, 22))
    load_d(0, 23); load_d(1, 24); load_d(2, 25); load_d(3, 1)
    call_got(2)
    emit(mov_reg(23, 0))
    # [sender setBackgroundColor:emerald]
    get_sel(1, "setBackgroundColor:")
    emit(mov_reg(0, 21)); emit(mov_reg(2, 23)); call_got(2)
    # [sender setTitle:@"TAPPED" forState:0]
    get_class(22, "NSString")
    get_sel(1, "stringWithUTF8String:")
    emit(mov_reg(0, 22)); load_addr(2, str_addrs["TAPPED"]); call_got(2)
    emit(mov_reg(23, 0))
    get_sel(1, "setTitle:forState:")
    emit(mov_reg(0, 21)); emit(mov_reg(2, 23)); emit(movz_x(3, 0)); call_got(2)
    emit(0xA94363F7)  # ldp x23, x24, [sp, #48]
    emit(0xA9425BF5)  # ldp x21, x22, [sp, #32]
    emit(0xA94153F3)  # ldp x19, x20, [sp, #16]
    emit(0xA8C57BFD)  # ldp x29, x30, [sp], #80
    emit(0xD65F03C0)  # ret

    # ---- 函数 1: main ----
    insns, emit, load_addr, call_got, get_class, get_sel, load_d = emit_fn(code_off)

    def make_color(dst_reg: int, r_idx: int, g_idx: int, b_idx: int) -> None:
        get_sel(1, "colorWithRed:green:blue:alpha:")
        emit(mov_reg(0, 24))
        load_d(0, r_idx); load_d(1, g_idx); load_d(2, b_idx); load_d(3, 1)
        call_got(2); emit(mov_reg(dst_reg, 0))

    def make_nsstr(dst_reg: int, text: str) -> None:
        get_sel(1, "stringWithUTF8String:")
        emit(mov_reg(0, 25)); load_addr(2, str_addrs[text])
        call_got(2); emit(mov_reg(dst_reg, 0))

    def alloc_class(dst_reg: int, cls_name: str) -> None:
        get_class(27, cls_name); get_sel(1, "alloc")
        emit(mov_reg(0, 27)); call_got(2); emit(mov_reg(dst_reg, 0))

    def msg_void_1(recv_reg: int, sel_name: str, arg2_reg: int) -> None:
        get_sel(1, sel_name); emit(mov_reg(0, recv_reg)); emit(mov_reg(2, arg2_reg)); call_got(2)

    emit(0xA9B87BFD)  # stp x29, x30, [sp, #-128]!
    emit(0xA90153F3)  # stp x19, x20, [sp, #16]
    emit(0xA9025BF5)  # stp x21, x22, [sp, #32]
    emit(0xA90363F7)  # stp x23, x24, [sp, #48]
    emit(0xA9046BF9)  # stp x25, x26, [sp, #64]
    emit(0xA90573FB)  # stp x27, x28, [sp, #80]

    load_addr(19, data_vm)
    load_addr(20, text_vm + flt_off)
    get_class(24, "UIColor")
    get_class(25, "NSString")

    # 动态注册 ObjC 类 TapHandler 并挂上真实 ARM64 方法 onTap:
    get_class(0, "NSObject"); load_addr(1, str_addrs["TapHandler"]); emit(movz_x(2, 0)); call_got(4)
    emit(mov_reg(28, 0))  # x28 = TapHandler Class
    get_sel(1, "onTap:"); emit(mov_reg(0, 28)); load_addr(2, text_vm + ontap_off); load_addr(3, str_addrs["v@:@"]); call_got(5)
    emit(mov_reg(0, 28)); call_got(6)
    # x28 = [TapHandler alloc]
    get_sel(1, "alloc"); emit(mov_reg(0, 28)); call_got(2); emit(mov_reg(28, 0))

    # 1. UIWindow (#1E1B4B)
    alloc_class(21, "UIWindow")
    get_sel(1, "initWithFrame:"); emit(mov_reg(0, 21))
    load_d(0, 0); load_d(1, 0); load_d(2, 11); load_d(3, 12); call_got(2)
    emit(mov_reg(21, 0))
    make_color(26, 2, 3, 4); msg_void_1(21, "setBackgroundColor:", 26)

    # 2. UILabel("IOS WINE") (#4F46E5)
    alloc_class(22, "UILabel")
    get_sel(1, "initWithFrame:"); emit(mov_reg(0, 22))
    load_d(0, 13); load_d(1, 14); load_d(2, 15); load_d(3, 16); call_got(2)
    emit(mov_reg(22, 0))
    make_color(26, 5, 6, 7); msg_void_1(22, "setBackgroundColor:", 26)
    get_sel(1, "setCornerRadius:"); emit(mov_reg(0, 22)); load_d(0, 17); call_got(2)
    make_nsstr(26, "IOS WINE"); msg_void_1(22, "setText:", 26)
    msg_void_1(21, "addSubview:", 22)

    # 3. UIButton("TAP") (#FB7185) + 绑定 [btn addTarget:handler action:@selector(onTap:) forControlEvents:64]
    alloc_class(23, "UIButton")
    get_sel(1, "initWithFrame:"); emit(mov_reg(0, 23))
    load_d(0, 18); load_d(1, 19); load_d(2, 20); load_d(3, 21); call_got(2)
    emit(mov_reg(23, 0))
    make_color(26, 8, 9, 10); msg_void_1(23, "setBackgroundColor:", 26)
    get_sel(1, "setCornerRadius:"); emit(mov_reg(0, 23)); load_d(0, 22); call_got(2)
    make_nsstr(26, "TAP")
    get_sel(1, "setTitle:forState:"); emit(mov_reg(0, 23)); emit(mov_reg(2, 26)); emit(movz_x(3, 0)); call_got(2)
    get_sel(26, "onTap:")
    get_sel(1, "addTarget:action:forControlEvents:")
    emit(mov_reg(0, 23)); emit(mov_reg(2, 28)); emit(mov_reg(3, 26)); emit(movz_x(4, 64)); call_got(2)
    msg_void_1(21, "addSubview:", 23)

    # 4. [win makeKeyAndVisible] -> UIApplicationMain
    get_sel(1, "makeKeyAndVisible"); emit(mov_reg(0, 21)); call_got(2)
    emit(movz_x(0, 0)); emit(movz_x(1, 0)); emit(movz_x(2, 0)); emit(movz_x(3, 0))
    call_got(3)

    emit(movz_x(0, 0))
    emit(0xA94573FB); emit(0xA9446BF9); emit(0xA94363F7); emit(0xA9425BF5); emit(0xA94153F3); emit(0xA8C87BFD)
    emit(0xD65F03C0)

    sym_names = [
        b"_objc_getClass", b"_sel_registerName", b"_objc_msgSend", b"_UIApplicationMain",
        b"_objc_allocateClassPair", b"_class_addMethod", b"_objc_registerClassPair",
    ]
    strtab = bytearray(b"\x00")
    nlists = bytearray()
    for nm in sym_names:
        idx = len(strtab); strtab += nm + b"\x00"
        nlists += struct.pack("<IBBHQ", idx, 0x01, 0, 0, 0)
    indirects = struct.pack(f"<{len(sym_names)}I", *range(len(sym_names)))
    linkedit_off = PAGE * 2
    symoff = linkedit_off
    indirectoff = symoff + len(nlists)
    stroff = indirectoff + len(indirects)
    linkedit = bytes(nlists) + indirects + bytes(strtab)

    def pad16(s: bytes) -> bytes: return s + b"\x00" * (16 - len(s))
    lc_text = struct.pack("<II16sQQQQIIII", 0x19, 72, pad16(b"__TEXT"), text_vm, PAGE, 0, PAGE, 5, 5, 0, 0)
    sec_got = struct.pack("<16s16sQQIIIIIIII", pad16(b"__got"), pad16(b"__DATA"), data_vm, len(sym_names) * 8, PAGE, 3, 0, 0, 0x6, 0, 0, 0)
    lc_data = struct.pack("<II16sQQQQIIII", 0x19, 152, pad16(b"__DATA"), data_vm, PAGE, PAGE, PAGE, 3, 3, 1, 0) + sec_got
    lc_sym = struct.pack("<IIIIII", 0x02, 24, symoff, len(sym_names), stroff, len(strtab))
    lc_dysym = struct.pack("<20I", 0x0B, 80, 0, 0, 0, 0, 0, len(sym_names), 0, 0, 0, 0, 0, 0, indirectoff, len(sym_names), 0, 0, 0, 0)
    lc_main = struct.pack("<IIQQ", 0x80000028, 24, code_off, 0)
    lc_build = struct.pack("<IIIIII", 0x32, 24, 2, (15 << 16), (17 << 16), 0)

    cmds = lc_text + lc_data + lc_sym + lc_dysym + lc_main + lc_build
    hdr = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 6, len(cmds), 0x200000, 0)

    img = bytearray(linkedit_off + len(linkedit))
    img[0:len(hdr)] = hdr
    img[len(hdr):len(hdr) + len(cmds)] = cmds
    code_b = b"".join(struct.pack("<I", w) for w in insns)
    ontap_b = b"".join(struct.pack("<I", w) for w in ontap_insns)
    img[code_off:code_off + len(code_b)] = code_b
    img[ontap_off:ontap_off + len(ontap_b)] = ontap_b
    img[ro_off:ro_off + len(str_blob)] = str_blob
    img[flt_off:flt_off + len(flt_blob)] = flt_blob
    img[linkedit_off:linkedit_off + len(linkedit)] = linkedit
    return bytes(img)

def build_cgbi_icon_png(size: int = 32) -> bytes:
    def chunk(t: bytes, d: bytes) -> bytes:
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xffffffff)
    ihdr = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    raw = bytearray()
    for y in range(size):
        raw.append(0)
        for x in range(size):
            dx, dy = x - size / 2.0, y - size / 2.0
            if dx * dx + dy * dy <= (size * 0.28) ** 2:
                r, g, b, a = 251, 113, 133, 255
            else:
                r, g, b, a = 79, 70, 229, 255
            raw += bytes([b, g, r, a])
    comp = zlib.compressobj(level=6, wbits=-15)
    raw_deflate = comp.compress(bytes(raw)) + comp.flush()
    return b"\x89PNG\r\n\x1a\n" + chunk(b"CgBI", b"\x30\x00\x20\x02") + chunk(b"IHDR", ihdr) + chunk(b"IDAT", raw_deflate) + chunk(b"IEND", b"")

def build_ipa(out_path: str) -> None:
    plist = (
        '<?xml version="1.0" encoding="UTF-8"?>\n'
        '<plist version="1.0"><dict>\n'
        '  <key>CFBundleIdentifier</key><string>com.berry.uikitdemo</string>\n'
        '  <key>CFBundleDisplayName</key><string>Berry iOS</string>\n'
        '  <key>CFBundleExecutable</key><string>BerryUIKitDemo</string>\n'
        '  <key>CFBundleShortVersionString</key><string>1.0</string>\n'
        '  <key>MinimumOSVersion</key><string>15.0</string>\n'
        '</dict></plist>\n'
    ).encode()
    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as z:
        z.writestr("Payload/BerryUIKitDemo.app/Info.plist", plist)
        z.writestr("Payload/BerryUIKitDemo.app/BerryUIKitDemo", build_uikit_macho())
        z.writestr("Payload/BerryUIKitDemo.app/AppIcon60x60@3x.png", build_cgbi_icon_png(32))

if __name__ == "__main__":
    out = sys.argv[1] if len(sys.argv) > 1 else "build/BerryUIKitDemo.ipa"
    build_ipa(out)
    print(f"Generated interactive ARM64 UIKit Mach-O IPA: {out}")
