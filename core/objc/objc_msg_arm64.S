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

    bl      bir_objc_lookup_imp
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
