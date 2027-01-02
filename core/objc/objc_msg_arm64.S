// ARM64 Objective-C 2.0 真实汇编消息分发入口（_objc_msgSend）：
//   x0 = id self (若为 nil 直接返回 0)
//   x1 = SEL _cmd (C 字符串指针)
//   完整保留 x0..x7、d0..d7 后尾跳 (br x16) 至目标 IMP，保证 AAPCS64 零 ABI 破坏。
.text
.global bir_objc_msgSend
.type bir_objc_msgSend, %function
.p2align 4
bir_objc_msgSend:
    cbz     x0, .Lnil_receiver

    stp     x29, x30, [sp, #-144]!
    mov     x29, sp
    stp     x0,  x1,  [sp, #16]
    stp     x2,  x3,  [sp, #32]
    stp     x4,  x5,  [sp, #48]
    stp     x6,  x7,  [sp, #64]
    stp     d0,  d1,  [sp, #80]
    stp     d2,  d3,  [sp, #96]
    stp     d4,  d5,  [sp, #112]
    stp     d6,  d7,  [sp, #128]

    ldr     x2,  [sp, #8]
    ldr     x3,  [sp, #32]
    bl      bir_objc_lookup_imp_ra
    mov     x16, x0

    ldp     d6,  d7,  [sp, #128]
    ldp     d4,  d5,  [sp, #112]
    ldp     d2,  d3,  [sp, #96]
    ldp     d0,  d1,  [sp, #80]
    ldp     x6,  x7,  [sp, #64]
    ldp     x4,  x5,  [sp, #48]
    ldp     x2,  x3,  [sp, #32]
    ldp     x0,  x1,  [sp, #16]
    ldp     x29, x30, [sp], #144

    cbz     x16, .Lnil_receiver
    br      x16

.Lnil_receiver:
    mov     x0, #0
    ret
.size bir_objc_msgSend, .-bir_objc_msgSend

// ARM64 _objc_msgSendSuper2(struct objc_super2 *super, SEL _cmd, ...):
//   super->receiver = [x0, #0], super->current_class = [x0, #8]
//   将 x0 替换为 receiver 后尾跳到 current_class->superclass 的 IMP！
.global bir_objc_msgSendSuper2
.type bir_objc_msgSendSuper2, %function
.p2align 4
bir_objc_msgSendSuper2:
    cbz     x0, .Lsuper_nil

    stp     x29, x30, [sp, #-144]!
    mov     x29, sp
    stp     x0,  x1,  [sp, #16]
    stp     x2,  x3,  [sp, #32]
    stp     x4,  x5,  [sp, #48]
    stp     x6,  x7,  [sp, #64]
    stp     d0,  d1,  [sp, #80]
    stp     d2,  d3,  [sp, #96]
    stp     d4,  d5,  [sp, #112]
    stp     d6,  d7,  [sp, #128]

    bl      bir_objc_lookup_super2_imp
    mov     x16, x0

    ldp     d6,  d7,  [sp, #128]
    ldp     d4,  d5,  [sp, #112]
    ldp     d2,  d3,  [sp, #96]
    ldp     d0,  d1,  [sp, #80]
    ldp     x6,  x7,  [sp, #64]
    ldp     x4,  x5,  [sp, #48]
    ldp     x2,  x3,  [sp, #32]
    ldp     x0,  x1,  [sp, #16]
    ldp     x29, x30, [sp], #144

    ldr     x0, [x0]        // x0 = super->receiver
    cbz     x0, .Lsuper_nil
    cbz     x16, .Lsuper_nil
    br      x16

.Lsuper_nil:
    mov     x0, #0
    ret
.size bir_objc_msgSendSuper2, .-bir_objc_msgSendSuper2

// ARM64 LLVM/Apple 专用寄存器 ARC 桩：_objc_retain_xN (N=0..28)
//   输入：xN = 待 retain 的 ObjC 对象指针
//   输出：x0 = retain 后的对象指针（保留 x1..x15、d0..d7 及所有被调用者保存寄存器）
.macro BIR_OBJC_RETAIN_REG n
.global bir_objc_retain_x\n
.type bir_objc_retain_x\n, %function
.p2align 4
bir_objc_retain_x\n:
    cbz     x\n, .Lbir_retain_nil_\n
    stp     x29, x30, [sp, #-208]!
    mov     x29, sp
    stp     x1,  x2,  [sp, #16]
    stp     x3,  x4,  [sp, #32]
    stp     x5,  x6,  [sp, #48]
    stp     x7,  x8,  [sp, #64]
    stp     x9,  x10, [sp, #80]
    stp     x11, x12, [sp, #96]
    stp     x13, x14, [sp, #112]
    str     x15,      [sp, #128]
    stp     d0,  d1,  [sp, #144]
    stp     d2,  d3,  [sp, #160]
    stp     d4,  d5,  [sp, #176]
    stp     d6,  d7,  [sp, #192]
    mov     x0, x\n
    bl      bir_objc_retain_c
    ldp     d6,  d7,  [sp, #192]
    ldp     d4,  d5,  [sp, #176]
    ldp     d2,  d3,  [sp, #160]
    ldp     d0,  d1,  [sp, #144]
    ldr     x15,      [sp, #128]
    ldp     x13, x14, [sp, #112]
    ldp     x11, x12, [sp, #96]
    ldp     x9,  x10, [sp, #80]
    ldp     x7,  x8,  [sp, #64]
    ldp     x5,  x6,  [sp, #48]
    ldp     x3,  x4,  [sp, #32]
    ldp     x1,  x2,  [sp, #16]
    ldp     x29, x30, [sp], #208
    ret
.Lbir_retain_nil_\n:
    mov     x0, #0
    ret
.size bir_objc_retain_x\n, .-bir_objc_retain_x\n
.endm

// ARM64 LLVM/Apple 专用寄存器 ARC 桩：_objc_release_xN (N=0..28)
//   输入：xN = 待 release 的 ObjC 对象指针
//   输出：void（完整保留 x0..x15、d0..d7 及所有被调用者保存寄存器）
.macro BIR_OBJC_RELEASE_REG n
.global bir_objc_release_x\n
.type bir_objc_release_x\n, %function
.p2align 4
bir_objc_release_x\n:
    cbz     x\n, .Lbir_release_nil_\n
    stp     x29, x30, [sp, #-208]!
    mov     x29, sp
    stp     x0,  x1,  [sp, #16]
    stp     x2,  x3,  [sp, #32]
    stp     x4,  x5,  [sp, #48]
    stp     x6,  x7,  [sp, #64]
    stp     x8,  x9,  [sp, #80]
    stp     x10, x11, [sp, #96]
    stp     x12, x13, [sp, #112]
    stp     x14, x15, [sp, #128]
    stp     d0,  d1,  [sp, #144]
    stp     d2,  d3,  [sp, #160]
    stp     d4,  d5,  [sp, #176]
    stp     d6,  d7,  [sp, #192]
    mov     x0, x\n
    bl      bir_objc_release_c
    ldp     d6,  d7,  [sp, #192]
    ldp     d4,  d5,  [sp, #176]
    ldp     d2,  d3,  [sp, #160]
    ldp     d0,  d1,  [sp, #144]
    ldp     x14, x15, [sp, #128]
    ldp     x12, x13, [sp, #112]
    ldp     x10, x11, [sp, #96]
    ldp     x8,  x9,  [sp, #80]
    ldp     x6,  x7,  [sp, #64]
    ldp     x4,  x5,  [sp, #48]
    ldp     x2,  x3,  [sp, #32]
    ldp     x0,  x1,  [sp, #16]
    ldp     x29, x30, [sp], #208
.Lbir_release_nil_\n:
    ret
.size bir_objc_release_x\n, .-bir_objc_release_x\n
.endm

.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28
    BIR_OBJC_RETAIN_REG \r
    BIR_OBJC_RELEASE_REG \r
.endr
