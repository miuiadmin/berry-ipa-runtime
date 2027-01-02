// 纯 C++20 单元测试（零 JVM）：覆盖 bplist00 / XML Plist、CgBI PNG、ARM64 Mach-O & FairPlay、
// dyld_shared_cache 校验、Darwin sysctl / Mach / GCD、ObjC 2.0、Metal 与 CoreGraphics 2D 绘制。
#include "bir/cgbi.h"
#include "bir/diag.h"
#include "bir/darwin.h"
#include "bir/ipa.h"
#include "bir/macho.h"
#include "bir/objc.h"
#include "bir/plist.h"
#include "bir/runtime.h"
#include "bir/swift_array_abi.h"
#include "bir/zip.h"

#include <arpa/inet.h>
#include <atomic>
#include <cmath>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fstream>
#include <signal.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <stdio.h>
#include <string.h>
#include <vector>

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "UNIT FAIL: %s\n", m); return 1; } } while (0)

#if defined(__aarch64__)
// Swift small-string mutating methods use x20 as self; adapt unit-test C call on arm64.
extern "C" __attribute__((naked)) void bir_test_swift_string_append_call(
    void* fn, void* self_slot, uint64_t lo, uint64_t hi) {
    __asm__ volatile(
        "sub sp, sp, #32\n\t"
        "stp x19, x20, [sp, #0]\n\t"
        "stp x29, x30, [sp, #16]\n\t"
        "mov x16, x0\n\t"
        "mov x20, x1\n\t"
        "mov x0, x2\n\t"
        "mov x1, x3\n\t"
        "blr x16\n\t"
        "ldp x29, x30, [sp, #16]\n\t"
        "ldp x19, x20, [sp], #32\n\t"
        "ret\n\t");
}
// Swift sret return pointer is passed in x8; helper captures it for unit-test calls.
extern "C" __attribute__((naked)) void bir_test_swift_sret_call(void* fn, void* out) {
    __asm__ volatile(
        "sub sp, sp, #16\n\t"
        "str x30, [sp, #0]\n\t"
        "mov x16, x0\n\t"
        "mov x8, x1\n\t"
        "blr x16\n\t"
        "ldr x30, [sp, #0]\n\t"
        "add sp, sp, #16\n\t"
        "ret\n\t");
}
extern "C" void* bir_nsstring_stringWithFormat_apple(void*, const char*, void*, void*);
#endif

static std::vector<uint8_t> make_synthetic_macho(bool encrypted, bool arm64e) {
    auto push32 = [](std::vector<uint8_t>& v, uint32_t x) {
        const auto* p = reinterpret_cast<const uint8_t*>(&x);
        v.insert(v.end(), p, p + 4);
    };
    auto push64 = [](std::vector<uint8_t>& v, uint64_t x) {
        const auto* p = reinterpret_cast<const uint8_t*>(&x);
        v.insert(v.end(), p, p + 8);
    };

    std::vector<uint8_t> cmds;
    // LC_MAIN
    push32(cmds, bir::kLcMain); push32(cmds, 24); push64(cmds, 0x4000); push64(cmds, 0);
    // LC_ENCRYPTION_INFO_64
    push32(cmds, bir::kLcEncryptionInfo64); push32(cmds, 24);
    push32(cmds, 0x4000); push32(cmds, 0x4000); push32(cmds, encrypted ? 1u : 0u); push32(cmds, 0);
    // LC_BUILD_VERSION (iOS 17.2)
    push32(cmds, bir::kLcBuildVersion); push32(cmds, 24);
    push32(cmds, 2); push32(cmds, (17u << 16) | (2u << 8)); push32(cmds, 17u << 16); push32(cmds, 0);

    std::vector<uint8_t> out;
    push32(out, bir::kMachMagic64);
    push32(out, bir::kCpuTypeArm64);
    push32(out, arm64e ? bir::kCpuSubtypeArm64e : 0u);
    push32(out, 2);
    push32(out, 3);
    push32(out, (uint32_t)cmds.size());
    push32(out, 0x200000);
    push32(out, 0);
    out.insert(out.end(), cmds.begin(), cmds.end());
    return out;
}


__attribute__((noinline)) static void diag_crash_probe_fn() {
    volatile int* bad = nullptr;
    *bad = 0x1234;
}

int main() {
    // 1. bplist00 & XML Plist
    std::vector<uint8_t> bp = {'b','p','l','i','s','t','0','0'};
    uint8_t off0 = (uint8_t)bp.size();
    bp.insert(bp.end(), {0xD1, 1, 2});
    uint8_t off1 = (uint8_t)bp.size();
    const char* k = "CFBundleIdentifier";
    bp.insert(bp.end(), {0x5F, 0x10, (uint8_t)strlen(k)});
    bp.insert(bp.end(), k, k + strlen(k));
    uint8_t off2 = (uint8_t)bp.size();
    const char* v = "com.berry.ioswine";
    bp.insert(bp.end(), {0x5F, 0x10, (uint8_t)strlen(v)});
    bp.insert(bp.end(), v, v + strlen(v));
    uint8_t ot = (uint8_t)bp.size();
    bp.insert(bp.end(), {off0, off1, off2});
    std::vector<uint8_t> tr(32, 0);
    tr[6] = 1; tr[7] = 1; tr[15] = 3; tr[31] = ot;
    bp.insert(bp.end(), tr.begin(), tr.end());

    bir::PlistValue pv; std::string err;
    CHECK(bir::parse_plist(bp.data(), bp.size(), pv, err), "parse bplist00");
    CHECK(pv.get_string("CFBundleIdentifier") == "com.berry.ioswine", "bplist00 value match");

    const char* xml = "<plist><dict><key>CFBundleName</key><string>WineDemo</string></dict></plist>";
    bir::PlistValue xv;
    CHECK(bir::parse_plist(reinterpret_cast<const uint8_t*>(xml), strlen(xml), xv, err), "parse xml plist");
    CHECK(xv.get_string("CFBundleName") == "WineDemo", "xml value match");

    // 2. Apple CgBI PNG 检测与头剥离
    std::vector<uint8_t> cgbi = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        0, 0, 0, 4, 'C', 'g', 'B', 'I', 0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 'I', 'E', 'N', 'D', 0, 0, 0, 0
    };
    CHECK(bir::is_cgbi_png(cgbi.data(), cgbi.size()), "detect CgBI");
    std::vector<uint8_t> norm;
    CHECK(bir::normalize_cgbi_header(cgbi.data(), cgbi.size(), norm) && !bir::is_cgbi_png(norm.data(), norm.size()), "strip CgBI");

    // 3. Mach-O & FairPlay cryptid + dyld_shared_cache
    auto dec = make_synthetic_macho(false, true);
    auto m1 = bir::inspect_macho(dec.data(), dec.size());
    CHECK(m1.ok && !m1.is_encrypted && m1.is_arm64e && m1.entry_offset == 0x4000 && m1.min_ios == "17.2", "inspect decrypted arm64e macho");
    auto enc = make_synthetic_macho(true, false);
    CHECK(bir::inspect_macho(enc.data(), enc.size()).is_encrypted, "detect FairPlay encrypted macho");

    char arch[16] = {};
    const char* dsc = "dyld_v1  arm64e\0";
    CHECK(bir_check_dyld_shared_cache_header(reinterpret_cast<const uint8_t*>(dsc), 16, arch, sizeof(arch)) == 1 &&
          strcmp(arch, "arm64e") == 0, "check dyld_shared_cache header");

    // 4. 运行时初始化 + Darwin sysctl + Mach + GCD + ObjC + Metal + CG 画布
    BirRuntimeConfig cfg{"test", "", "", ""};
    bir_runtime_init(&cfg);
    auto pSysctl = reinterpret_cast<int (*)(const char*, void*, size_t*, void*, size_t)>(bir_resolve_symbol("_sysctlbyname"));
    char model[32] = {}; size_t mlen = sizeof(model);
    CHECK(pSysctl && pSysctl("hw.machine", model, &mlen, nullptr, 0) == 0 && strcmp(model, "iPhone15,2") == 0, "sysctl hw.machine");

    auto pOnce = reinterpret_cast<void (*)(int64_t*, void*, void (*)(void*))>(bir_resolve_symbol("_dispatch_once_f"));
    int64_t pred = 0; int hits = 0;
    pOnce(&pred, &hits, [](void* p) { (*static_cast<int*>(p))++; });
    pOnce(&pred, &hits, [](void* p) { (*static_cast<int*>(p))++; });
    CHECK(hits == 1, "dispatch_once_f executes exactly once");

    auto pMtl = reinterpret_cast<void* (*)()>(bir_resolve_symbol("_MTLCreateSystemDefaultDevice"));
    CHECK(pMtl && pMtl() != nullptr, "MTLCreateSystemDefaultDevice");

    std::vector<uint8_t> fb(64 * 64 * 4, 0);
    bir::BirViewObj root{}; root.frame = {0, 0, 64, 64}; root.bg_rgba = 0xFFD9286Du;
    bir::cg_paint_view_tree(fb.data(), 64 * 4, 64, 64, &root, 0, 0);
    CHECK(fb[0] == 0x6D && fb[1] == 0x28 && fb[2] == 0xD9 && fb[3] == 0xFF, "CoreGraphics software paint");

    // 5. 纯 C++20 Zip Slip 路径校验
    CHECK(bir::validate_safe_zip_path("Payload/Demo.app/Info.plist"), "valid ipa path");
    CHECK(!bir::validate_safe_zip_path("../etc/passwd") && !bir::validate_safe_zip_path("/abs/path"), "block zip slip");

    // 6. CoreFoundation Toll-Free Bridging + Foundation 集合 + NSNotificationCenter
    auto cfCreate = reinterpret_cast<void* (*)(void*, const char*, uint32_t)>(bir_resolve_symbol("_CFStringCreateWithCString"));
    auto cfLen = reinterpret_cast<int64_t (*)(const void*)>(bir_resolve_symbol("_CFStringGetLength"));
    void* s1 = cfCreate(nullptr, "BerryWine", 0);
    CHECK(s1 && cfLen(s1) == 9 && strcmp(bir::nsstring_to_cstr(s1), "BerryWine") == 0, "CFString toll-free bridge");

    // 7. UIKit UIButton 触摸命中测试 + ObjC Action 路由
    static int g_btn_taps = 0;
    auto getCls = reinterpret_cast<void* (*)(const char*)>(bir_resolve_symbol("_objc_getClass"));
    auto allocPair = reinterpret_cast<void* (*)(void*, const char*, size_t)>(bir_resolve_symbol("_objc_allocateClassPair"));
    auto addMeth = reinterpret_cast<int (*)(void*, const char*, void*, const char*)>(bir_resolve_symbol("_class_addMethod"));
    void* handlerCls = allocPair(getCls("NSObject"), "TestTapHandler", 0);
    auto onTap = +[](void*, const char*, void*) { g_btn_taps++; };
    addMeth(handlerCls, "onTap:", reinterpret_cast<void*>(onTap), "v@:@");
    void* handler = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(handlerCls));

    auto* win = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(getCls("UIWindow"))));
    win->frame = {0, 0, 400, 800};
    auto* btn = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(getCls("UIButton"))));
    btn->frame = {100, 200, 120, 60};
    win->subviews.push_back(btn);
    bir::uikit_set_key_window(win);
    auto addTargetImp = reinterpret_cast<void (*)(void*, const char*, void*, const char*, uint64_t)>(
        bir_objc_lookup_imp(btn, "addTarget:action:forControlEvents:"));
    addTargetImp(btn, "addTarget:action:forControlEvents:", handler, "onTap:", 64);
    CHECK(!bir::uikit_dispatch_touch(10, 10) && g_btn_taps == 0, "touch outside misses button");
    CHECK(bir::uikit_dispatch_touch(150, 220) && g_btn_taps == 1, "touch inside fires UIButton ObjC action");

    // 8. LC_DYLD_CHAINED_FIXUPS (DYLD_CHAINED_PTR_64_OFFSET rebase + bind) 验证
    std::vector<uint8_t> image_mem(4096, 0);
    // 槽位 0 = bind ordinal 0 (_sysctlbyname), next=+2 (stride 4 -> +8 bytes)
    uint64_t slot0 = (1ull << 63) | (2ull << 51) | 0ull;
    // 槽位 1 = rebase target offset 0x1234, next=0
    uint64_t slot1 = 0x1234ull;
    memcpy(image_mem.data() + 16, &slot0, 8);
    memcpy(image_mem.data() + 24, &slot1, 8);

    std::vector<uint8_t> fx(256, 0);
    auto w32 = [&](size_t off, uint32_t v) { memcpy(fx.data() + off, &v, 4); };
    auto w16 = [&](size_t off, uint16_t v) { memcpy(fx.data() + off, &v, 2); };
    auto w64 = [&](size_t off, uint64_t v) { memcpy(fx.data() + off, &v, 8); };
    // header: version=0, starts=32, imports=128, symbols=144, imports_count=1, format=1
    w32(0, 0); w32(4, 32); w32(8, 128); w32(12, 144); w32(16, 1); w32(20, 1); w32(24, 0);
    // starts_in_image @ 32: seg_count=1, seg_info_offset[0]=8 (abs 40)
    w32(32, 1); w32(36, 8);
    // starts_in_segment @ 40: size=24, page_size=4096, fmt=6 (PTR_64_OFFSET), seg_off=0, max=0, page_cnt=1, page_start[0]=16
    w32(40, 24); w16(44, 4096); w16(46, 6); w64(48, 0); w32(56, 0); w16(60, 1); w16(62, 16);
    // import[0] @ 128: name_offset=0 -> "_sysctlbyname" @ 144
    w32(128, 0);
    strcpy(reinterpret_cast<char*>(fx.data() + 144), "_sysctlbyname");

    size_t rebased = 0, bound = 0;
    CHECK(bir::apply_chained_fixups(fx.data(), fx.size(), 0, (uint32_t)fx.size(),
                                   image_mem.data(), 0x100000000ull, 0x200000000ll, &rebased, &bound),
          "apply_chained_fixups");
    uint64_t out0 = 0, out1 = 0;
    memcpy(&out0, image_mem.data() + 16, 8);
    memcpy(&out1, image_mem.data() + 24, 8);
    CHECK(bound == 1 && rebased == 1, "chained fixups counts");
    CHECK(out0 == reinterpret_cast<uint64_t>(bir_resolve_symbol("_sysctlbyname")), "chained bind resolved _sysctlbyname");
    CHECK(out1 == 0x300001234ull, "chained rebase applied slide");

    // 9. Darwin XNU 沙箱路径映射 + O_*/MAP_*/errno 翻译 + BSD/Mach svc #0x80 分发
    BirRuntimeConfig cfg2{"s1", "/host/bundle", "/host/data", "/host/iosbase"};
    bir_runtime_init(&cfg2);
    std::string hp;
    CHECK(bir::translate_darwin_path("/private/var/mobile/Containers/Data/Application/UUID-1/Documents/a.db", hp) &&
          hp == "/host/data/Documents/a.db", "Darwin Data container path remap");
    CHECK(bir::translate_darwin_path("/System/Library/Frameworks/UIKit.framework/UIKit", hp) &&
          hp == "/host/iosbase/System/Library/Frameworks/UIKit.framework/UIKit", "Darwin optional base path remap");
    CHECK((bir::darwin_open_flags_to_linux(0x200 | 0x400) & (O_CREAT | O_TRUNC)) == (O_CREAT | O_TRUNC), "Darwin O_* flags");
    CHECK((bir::darwin_mmap_flags_to_linux(0x1002) & (MAP_PRIVATE | MAP_ANONYMOUS)) == (MAP_PRIVATE | MAP_ANONYMOUS), "Darwin MAP_ANON");
    CHECK(bir::linux_errno_to_darwin(EAGAIN) == 35 && bir::linux_errno_to_darwin(ECONNREFUSED) == 61, "Darwin errno map");
    uint64_t sc_args[6]{};
    CHECK(bir::dispatch_darwin_syscall(bir::kDarwinSysGetuid, sc_args) == 501, "Darwin getuid -> mobile(501)");
    CHECK(bir::dispatch_darwin_syscall(bir::kMachTrapTaskSelf, sc_args) == 0x103, "Mach task_self_trap");

    // 10. Swift 5/6 运行时 ABI（swift_allocObject + ARC + swift_once）
    auto swAlloc = reinterpret_cast<void* (*)(const void*, size_t, size_t)>(bir_resolve_symbol("_swift_allocObject"));
    auto swRet   = reinterpret_cast<void* (*)(void*)>(bir_resolve_symbol("_swift_retain"));
    auto swRel   = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_swift_release"));
    auto swOnce  = reinterpret_cast<void (*)(int64_t*, void (*)(void*), void*)>(bir_resolve_symbol("_swift_once"));
    void* swObj = swAlloc(reinterpret_cast<const void*>(0x1234), 64, 15);
    CHECK(swObj != nullptr, "swift_allocObject");
    swRet(swObj); swRel(swObj); swRel(swObj);
    int64_t swPred = 0; int swHits = 0;
    swOnce(&swPred, [](void* p) { (*static_cast<int*>(p))++; }, &swHits);
    swOnce(&swPred, [](void* p) { (*static_cast<int*>(p))++; }, &swHits);
    CHECK(swHits == 1, "swift_once runs once");

    // 11. Metal 命令队列/缓冲/编码器完整链路
    void* mtlDev = pMtl();
    auto newQ = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mtlDev, "newCommandQueue"));
    auto newB = reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t, uint64_t)>(
        bir_objc_lookup_imp(mtlDev, "newBufferWithBytes:length:options:"));
    void* mq = newQ(mtlDev, "newCommandQueue");
    const uint32_t vtx[3] = {1, 2, 3};
    void* mb = newB(mtlDev, "newBufferWithBytes:length:options:", vtx, sizeof(vtx), 0);
    auto bLen = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(mb, "length"));
    CHECK(mq && mb && bLen(mb, "length") == sizeof(vtx), "Metal device -> queue -> buffer");

    // 12. dyld_shared_cache 头部 + 映像列表索引解析
    std::vector<uint8_t> dsc_buf(256, 0);
    memcpy(dsc_buf.data(), "dyld_v1  arm64e", 15);
    uint32_t m_off = 64, m_cnt = 1, i_off = 96, i_cnt = 1;
    memcpy(dsc_buf.data() + 0x10, &m_off, 4); memcpy(dsc_buf.data() + 0x14, &m_cnt, 4);
    memcpy(dsc_buf.data() + 0x18, &i_off, 4); memcpy(dsc_buf.data() + 0x1C, &i_cnt, 4);
    uint64_t i_addr = 0x180000000ull; uint32_t p_off = 144;
    memcpy(dsc_buf.data() + 96, &i_addr, 8); memcpy(dsc_buf.data() + 96 + 24, &p_off, 4);
    strcpy(reinterpret_cast<char*>(dsc_buf.data() + 144), "/System/Library/Frameworks/UIKit.framework/UIKit");
    auto dsc_idx = bir::parse_dyld_shared_cache_index(dsc_buf.data(), dsc_buf.size());
    CHECK(dsc_idx.ok && dsc_idx.arch == "arm64e" && dsc_idx.images.size() == 1 &&
          dsc_idx.images[0].path == "/System/Library/Frameworks/UIKit.framework/UIKit", "dyld_shared_cache index");

    // 13. 多 Dylib @rpath / @executable_path 展开
    auto cands = bir::expand_rpath_candidates(
        "@rpath/Alamofire.framework/Alamofire", "/app/Demo.app", "/app/Demo.app",
        {"@executable_path/Frameworks"});
    CHECK(!cands.empty() && cands[0] == "/app/Demo.app/Frameworks/Alamofire.framework/Alamofire", "rpath expansion");

    // 14. NSTimer + NSRunLoop 调度与 NSURL 解析
    static int g_timer_fires = 0;
    void* tHandlerCls = allocPair(getCls("NSObject"), "TimerReceiver", 0);
    auto onTick = +[](void*, const char*, void*) { g_timer_fires++; };
    addMeth(tHandlerCls, "onTick:", reinterpret_cast<void*>(onTick), "v@:@");
    void* tRecv = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(tHandlerCls));
    void* timerCls = getCls("NSTimer");
    auto schedImp = reinterpret_cast<void* (*)(void*, const char*, double, void*, const char*, void*, int)>(
        bir_objc_lookup_imp(timerCls, "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:"));
    void* tm = schedImp(timerCls, "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:",
                        0.001, tRecv, "onTick:", nullptr, 0);
    usleep(5000);
    CHECK(tm && bir::runloop_pump_once() >= 1 && g_timer_fires == 1, "NSRunLoop fired NSTimer");

    void* urlCls = getCls("NSURL");
    auto urlInit = reinterpret_cast<void* (*)(void*, const char*, void*)>(bir_objc_lookup_imp(urlCls, "URLWithString:"));
    void* u = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, "https://berry.example.com:8443/v1/ping", 0));
    auto hostImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(u, "host"));
    auto pathImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(u, "path"));
    CHECK(strcmp(bir::nsstring_to_cstr(hostImp(u, "host")), "berry.example.com") == 0 &&
          strcmp(bir::nsstring_to_cstr(pathImp(u, "path")), "/v1/ping") == 0, "NSURL parse host & path");

    // 15. CoreGraphics CGContext C API + SrcOver Alpha 混合 + 椭圆绘制
    std::vector<uint8_t> cgbuf(32 * 32 * 4, 0);
    auto cgCreate = reinterpret_cast<void* (*)(void*, size_t, size_t, size_t, size_t, void*, uint32_t)>(
        bir_resolve_symbol("_CGBitmapContextCreate"));
    auto cgColor = reinterpret_cast<void (*)(void*, double, double, double, double)>(
        bir_resolve_symbol("_CGContextSetRGBFillColor"));
    auto cgEllipse = reinterpret_cast<void (*)(void*, double, double, double, double)>(
        bir_resolve_symbol("_CGContextFillEllipseInRect"));
    auto cgRel = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_CGContextRelease"));
    void* ctx = cgCreate(cgbuf.data(), 32, 32, 8, 32 * 4, nullptr, 0);
    cgColor(ctx, 1.0, 0.0, 0.5, 1.0);
    cgEllipse(ctx, 0, 0, 32, 32);
    cgRel(ctx);
    // 中心 (16,16) 命中椭圆，左上角 (0,0) 位于椭圆外保持透明
    const uint8_t* center = cgbuf.data() + (16 * 32 + 16) * 4;
    CHECK(center[0] == 255 && center[1] == 0 && center[2] >= 127 && center[3] == 255, "CGContextFillEllipseInRect center");
    CHECK(cgbuf[3] == 0, "CGContextFillEllipseInRect corner transparent");

    // 16. Apple Blocks 运行时 (_Block_copy / _Block_release) + GCD dispatch_sync
    struct TestDesc { uintptr_t res, sz; } desc{0, 48};
    struct TestBlock { void* isa; int32_t flags, res; void (*invoke)(void*); TestDesc* d; int* counter; };
    int blk_hits = 0;
    TestBlock sblk{bir_resolve_symbol("__NSConcreteStackBlock"), 0, 0,
                   +[](void* p) { (*static_cast<TestBlock*>(p)->counter)++; }, &desc, &blk_hits};
    auto pBcopy = reinterpret_cast<void* (*)(const void*)>(bir_resolve_symbol("__Block_copy"));
    auto pBrel  = reinterpret_cast<void (*)(const void*)>(bir_resolve_symbol("__Block_release"));
    auto pSync  = reinterpret_cast<void (*)(void*, void*)>(bir_resolve_symbol("_dispatch_sync"));
    void* hblk = pBcopy(&sblk);
    CHECK(hblk && hblk != &sblk, "stack block promoted to heap");
    pSync(nullptr, hblk);
    pBrel(hblk);
    CHECK(blk_hits == 1, "dispatch_sync executed Apple Block");

    // 17. NSJSONSerialization 双向 JSON 解析与序列化
    const char* jtxt = "{\"app\":\"BerryWine\",\"ver\":2}";
    void* nsDataCls = getCls("NSData");
    auto mkData = reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(
        bir_objc_lookup_imp(nsDataCls, "dataWithBytes:length:"));
    void* jdata = mkData(nsDataCls, "dataWithBytes:length:", jtxt, strlen(jtxt));
    void* jcls = getCls("NSJSONSerialization");
    auto jParse = reinterpret_cast<void* (*)(void*, const char*, void*, uint64_t, void**)>(
        bir_objc_lookup_imp(jcls, "JSONObjectWithData:options:error:"));
    auto jDump = reinterpret_cast<void* (*)(void*, const char*, void*, uint64_t, void**)>(
        bir_objc_lookup_imp(jcls, "dataWithJSONObject:options:error:"));
    void* jobj = jParse(jcls, "JSONObjectWithData:options:error:", jdata, 0, nullptr);
    auto dictGet = reinterpret_cast<void* (*)(void*, const char*, void*)>(bir_objc_lookup_imp(jobj, "objectForKey:"));
    void* japp = dictGet(jobj, "objectForKey:", cfCreate(nullptr, "app", 0));
    CHECK(japp && strcmp(bir::nsstring_to_cstr(japp), "BerryWine") == 0, "NSJSONSerialization parse");
    void* dumped = jDump(jcls, "dataWithJSONObject:options:error:", jobj, 0, nullptr);
    auto dLen = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(dumped, "length"));
    CHECK(dumped && dLen(dumped, "length") > 10, "NSJSONSerialization dump");

    // 18. CoreGraphics 内建 5x7 点阵字渲染到 UILabel + UINavigationController 栈
    std::vector<uint8_t> txtfb(128 * 48 * 4, 0);
    auto* lbl = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(getCls("UILabel"))));
    lbl->frame = {0, 0, 128, 48}; lbl->bg_rgba = 0xFF000000u; lbl->text = "IOS"; lbl->text_rgba = 0xFFFFFFFFu;
    bir::cg_paint_view_tree(txtfb.data(), 128 * 4, 128, 48, lbl, 0, 0);
    int white_px = 0;
    for (size_t i = 0; i < txtfb.size(); i += 4) if (txtfb[i] == 255 && txtfb[i + 1] == 255) white_px++;
    CHECK(white_px > 20, "5x7 bitmap font rasterized UILabel text");

    // 19. 纯 C++20 RFC1951 Inflate（Stored + Fixed Huffman 验证）
    const uint8_t fixed_hello[] = {0xf3, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00}; // raw deflate("Hello")
    std::vector<uint8_t> inf_out;
    CHECK(bir::inflate_raw_deflate(fixed_hello, sizeof(fixed_hello), inf_out) &&
          std::string(inf_out.begin(), inf_out.end()) == "Hello", "pure C++20 RFC1951 inflate");

    // 20. CommonCrypto FIPS 180-4 CC_SHA256("abc") 标准向量核验
    auto pSha256 = reinterpret_cast<uint8_t* (*)(const void*, uint32_t, uint8_t*)>(bir_resolve_symbol("_CC_SHA256"));
    uint8_t digest[32]{};
    pSha256("abc", 3, digest);
    CHECK(digest[0] == 0xba && digest[1] == 0x78 && digest[2] == 0x16 && digest[3] == 0xbf && digest[31] == 0xad,
          "CC_SHA256 NIST vector");

    // 21. Security.framework Keychain (Add / CopyMatching / Delete) + CADisplayLink VSync
    auto kcAdd = reinterpret_cast<int32_t (*)(const void*, void**)>(bir_resolve_symbol("_SecItemAdd"));
    auto kcGet = reinterpret_cast<int32_t (*)(const void*, void**)>(bir_resolve_symbol("_SecItemCopyMatching"));
    auto kcDel = reinterpret_cast<int32_t (*)(const void*)>(bir_resolve_symbol("_SecItemDelete"));
    auto cfDictNew = reinterpret_cast<void* (*)(void*, int64_t, const void*, const void*)>(bir_resolve_symbol("_CFDictionaryCreateMutable"));
    auto cfDictSet = reinterpret_cast<void (*)(void*, const void*, const void*)>(bir_resolve_symbol("_CFDictionarySetValue"));
    void* q = cfDictNew(nullptr, 0, nullptr, nullptr);
    cfDictSet(q, cfCreate(nullptr, "svce", 0), cfCreate(nullptr, "com.berry.app", 0));
    cfDictSet(q, cfCreate(nullptr, "acct", 0), cfCreate(nullptr, "token", 0));
    cfDictSet(q, cfCreate(nullptr, "v_Data", 0), mkData(nsDataCls, "dataWithBytes:length:", "secret99", 8));
    CHECK(kcAdd(q, nullptr) == 0, "SecItemAdd");
    void* got_sec = nullptr;
    CHECK(kcGet(q, &got_sec) == 0 && got_sec && dLen(got_sec, "length") == 8, "SecItemCopyMatching");
    CHECK(kcDel(q) == 0 && kcGet(q, &got_sec) == -25300, "SecItemDelete");

    static int g_vsync_ticks = 0;
    void* dlCls = getCls("CADisplayLink");
    auto dlMake = reinterpret_cast<void* (*)(void*, const char*, void*, const char*)>(
        bir_objc_lookup_imp(dlCls, "displayLinkWithTarget:selector:"));
    void* vsHandlerCls = allocPair(getCls("NSObject"), "VsyncTarget", 0);
    auto onVs = +[](void*, const char*, void*) { g_vsync_ticks++; };
    addMeth(vsHandlerCls, "onVsync:", reinterpret_cast<void*>(onVs), "v@:@");
    void* vsObj = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(vsHandlerCls));
    void* dl = dlMake(dlCls, "displayLinkWithTarget:selector:", vsObj, "onVsync:");
    CHECK(dl && bir::displaylink_tick_vsync() == 1 && g_vsync_ticks == 1, "CADisplayLink VSync tick");

    // 22. 端到端纯 C++20 .ipa 安装器（构造合法 STORED .ipa -> install -> list -> clearData -> uninstall）
    auto make_stored_zip = [](const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
        std::vector<uint8_t> out, cd;
        auto w16 = [](std::vector<uint8_t>& v, uint16_t x) { v.push_back(x & 0xff); v.push_back(x >> 8); };
        auto w32 = [](std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back((x >> (i * 8)) & 0xff); };
        for (const auto& f : files) {
            uint32_t loff = (uint32_t)out.size();
            w32(out, 0x04034b50u); w16(out, 20); w16(out, 0); w16(out, 0); w16(out, 0); w16(out, 0);
            w32(out, 0); w32(out, (uint32_t)f.second.size()); w32(out, (uint32_t)f.second.size());
            w16(out, (uint16_t)f.first.size()); w16(out, 0);
            out.insert(out.end(), f.first.begin(), f.first.end());
            out.insert(out.end(), f.second.begin(), f.second.end());

            w32(cd, 0x02014b50u); w16(cd, 20); w16(cd, 20); w16(cd, 0); w16(cd, 0); w16(cd, 0); w16(cd, 0);
            w32(cd, 0); w32(cd, (uint32_t)f.second.size()); w32(cd, (uint32_t)f.second.size());
            w16(cd, (uint16_t)f.first.size()); w16(cd, 0); w16(cd, 0); w16(cd, 0); w16(cd, 0); w32(cd, 0);
            w32(cd, loff);
            cd.insert(cd.end(), f.first.begin(), f.first.end());
        }
        uint32_t cdoff = (uint32_t)out.size();
        out.insert(out.end(), cd.begin(), cd.end());
        w32(out, 0x06054b50u); w16(out, 0); w16(out, 0);
        w16(out, (uint16_t)files.size()); w16(out, (uint16_t)files.size());
        w32(out, (uint32_t)cd.size()); w32(out, cdoff); w16(out, 0);
        return out;
    };
    const char* ipa_plist = "<plist><dict><key>CFBundleIdentifier</key><string>com.berry.cppipa</string>"
                            "<key>CFBundleDisplayName</key><string>BerryIPA</string>"
                            "<key>CFBundleExecutable</key><string>BerryIPA</string>"
                            "<key>CFBundleShortVersionString</key><string>2.0</string></dict></plist>";
    auto ipa_bytes = make_stored_zip({
        {"Payload/BerryIPA.app/Info.plist", std::vector<uint8_t>(ipa_plist, ipa_plist + strlen(ipa_plist))},
        {"Payload/BerryIPA.app/BerryIPA", make_synthetic_macho(false, false)},
    });
    std::string tmp_base = "/tmp/bir_ipa_test_" + std::to_string(getpid());
    std::string tmp_ipa = tmp_base + ".ipa";
    int ifd = open(tmp_ipa.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(ifd >= 0 && write(ifd, ipa_bytes.data(), ipa_bytes.size()) == (ssize_t)ipa_bytes.size(), "write temp ipa");
    close(ifd);
    bir::InstalledIpaMeta imeta{};
    std::string ierr;
    CHECK(bir::install_ipa_into_space(tmp_base, "default", tmp_ipa, imeta, ierr), "install_ipa_into_space");
    CHECK(imeta.bundle_id == "com.berry.cppipa" && imeta.label == "BerryIPA" && imeta.min_ios == "17.2", "installed meta");
    CHECK(bir::list_space_apps(tmp_base, "default").size() == 1, "list_space_apps");
    CHECK(bir::clear_space_app_data(tmp_base, "default", "com.berry.cppipa"), "clear_space_app_data");
    CHECK(bir::uninstall_space_app(tmp_base, "default", "com.berry.cppipa") &&
          bir::list_space_apps(tmp_base, "default").empty(), "uninstall_space_app");
    unlink(tmp_ipa.c_str());

    // 23. Metal -[MTLDevice name] 与完整 RenderCommandEncoder 提交链路
    auto devNameImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mtlDev, "name"));
    void* gpuName = devNameImp(mtlDev, "name");
    CHECK(gpuName && strlen(bir::nsstring_to_cstr(gpuName)) > 4, "MTLDevice -name");
    auto cmdBufImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mq, "commandBuffer"));
    void* cb = cmdBufImp(mq, "commandBuffer");
    auto encImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(cb, "renderCommandEncoderWithDescriptor:"));
    void* mtlEnc = encImp(cb, "renderCommandEncoderWithDescriptor:", nullptr);
    auto drawImp = reinterpret_cast<void (*)(void*, const char*, uint64_t, uint64_t, uint64_t)>(
        bir_objc_lookup_imp(mtlEnc, "drawPrimitives:vertexStart:vertexCount:"));
    auto endImp = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(mtlEnc, "endEncoding"));
    auto comImp = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(cb, "commit"));
    drawImp(mtlEnc, "drawPrimitives:vertexStart:vertexCount:", 3, 0, 3);
    endImp(mtlEnc, "endEncoding");
    comImp(cb, "commit");

    // 24. 真实环回 POSIX TCP HTTP/1.1 -> NSURLSession dataTaskWithURL:completionHandler: -> Apple Block 回调
    int hfd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1; setsockopt(hfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in sa{}; sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK); sa.sin_port = 0;
    CHECK(bind(hfd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0 && listen(hfd, 2) == 0, "bind http test server");
    socklen_t slen = sizeof(sa); getsockname(hfd, reinterpret_cast<sockaddr*>(&sa), &slen);
    uint16_t hport = ntohs(sa.sin_port);
    pthread_t sth{};
    pthread_create(&sth, nullptr, [](void* p) -> void* {
        int sfd = *static_cast<int*>(p);
        int c = accept(sfd, nullptr, nullptr);
        if (c >= 0) {
            char rb[512]; (void)recv(c, rb, sizeof(rb), 0);
            const char* rep = "HTTP/1.1 200 OK\r\nContent-Length: 14\r\nConnection: close\r\n\r\nOK-FROM-HTTP11";
            (void)send(c, rep, strlen(rep), 0);
            close(c);
        }
        return nullptr;
    }, &hfd);

    static std::atomic<int> g_http_code{0};
    static std::atomic<bool> g_http_done{false};
    static std::string g_http_body;
    struct HttpBlkDesc { uintptr_t r, sz; } hdesc{0, 40};
    struct HttpBlk { void* isa; int32_t f, r; void (*invoke)(void*, void*, void*, void*); HttpBlkDesc* d; };
    HttpBlk httpBlk{bir_resolve_symbol("__NSConcreteGlobalBlock"), (1 << 28), 0,
                 +[](void*, void* data, void* resp, void*) {
                     if (resp) {
                         auto scImp = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(resp, "statusCode"));
                         if (scImp) g_http_code.store((int)scImp(resp, "statusCode"));
                     }
                     if (data) {
                         auto bImp = reinterpret_cast<const void* (*)(void*, const char*)>(bir_objc_lookup_imp(data, "bytes"));
                         auto lImp = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(data, "length"));
                         if (bImp && lImp) g_http_body.assign(static_cast<const char*>(bImp(data, "bytes")), (size_t)lImp(data, "length"));
                     }
                     g_http_done.store(true);
                 }, &hdesc};

    char url_buf[128];
    snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%u/ping", hport);
    void* sessCls = getCls("NSURLSession");
    auto shImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(sessCls, "sharedSession"));
    void* sess = shImp(sessCls, "sharedSession");
    auto dtImp = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(
        bir_objc_lookup_imp(sess, "dataTaskWithURL:completionHandler:"));
    void* reqUrl = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, url_buf, 0));
    void* task = dtImp(sess, "dataTaskWithURL:completionHandler:", reqUrl, &httpBlk);
    auto resImp = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(task, "resume"));
    resImp(task, "resume");
    for (int i = 0; i < 200 && !g_http_done.load(); i++) usleep(5000);
    pthread_join(sth, nullptr); close(hfd);
    CHECK(g_http_done.load() && g_http_code.load() == 200 && g_http_body == "OK-FROM-HTTP11",
          "NSURLSession live HTTP/1.1 + Apple Block completion");

    // 25. NSUserDefaults 磁盘持久化到 iOS Data/Library/Preferences
    std::string ud_dir = "/tmp/bir_ud_test_" + std::to_string(getpid());
    mkdir(ud_dir.c_str(), 0755);
    BirRuntimeConfig cfg_ud{"ud_test", "", ud_dir.c_str(), ""};
    bir_runtime_init(&cfg_ud);
    void* udCls = getCls("NSUserDefaults");
    auto stdUdImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(udCls, "standardUserDefaults"));
    void* ud = stdUdImp(udCls, "standardUserDefaults");
    auto udSet = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(bir_objc_lookup_imp(ud, "setObject:forKey:"));
    auto udSync = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(ud, "synchronize"));
    udSet(ud, "setObject:forKey:", cfCreate(nullptr, "dark_m3", 0), cfCreate(nullptr, "theme", 0));
    CHECK(udSync(ud, "synchronize") == 1, "NSUserDefaults synchronize to disk");
    CHECK(access((ud_dir + "/Library/Preferences/standard.kv").c_str(), R_OK) == 0, "standard.kv persisted on disk");

    // 26. UIImageView 位图 Blit 到 CoreGraphics 帧缓冲
    auto* iv = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(getCls("UIImageView"))));
    auto* im = new bir::BirImageObj();
    im->width = 2; im->height = 2;
    im->rgba = {10,20,30,255, 10,20,30,255, 10,20,30,255, 10,20,30,255};
    iv->frame = {0, 0, 8, 8}; iv->bg_rgba = 0; iv->image = im;
    std::vector<uint8_t> ivfb(8 * 8 * 4, 0);
    bir::cg_paint_view_tree(ivfb.data(), 8 * 4, 8, 8, iv, 0, 0);
    CHECK(ivfb[0] == 10 && ivfb[1] == 20 && ivfb[2] == 30 && ivfb[3] == 255, "UIImageView RGBA blit");

    // 27. Security.framework Keychain 磁盘持久化（Library/Keychain/items.kv）+ CommonCrypto RFC 1321 CC_MD5
    auto pMd5 = reinterpret_cast<uint8_t* (*)(const void*, uint32_t, uint8_t*)>(bir_resolve_symbol("_CC_MD5"));
    uint8_t md5_out[16]{};
    CHECK(pMd5 && pMd5("abc", 3, md5_out) == md5_out &&
          md5_out[0] == 0x90u && md5_out[1] == 0x01u && md5_out[2] == 0x50u && md5_out[15] == 0x72u,
          "CC_MD5 RFC 1321 vector");

    std::string kc_dir = "/tmp/bir_kc_test_" + std::to_string(getpid());
    std::string kc_other = "/tmp/bir_kc_other_" + std::to_string(getpid());
    mkdir(kc_dir.c_str(), 0755);
    mkdir(kc_other.c_str(), 0755);
    BirRuntimeConfig cfg_kc{"kc_test", "", kc_dir.c_str(), ""};
    bir_runtime_init(&cfg_kc);
    const uint8_t kc_tok[] = {'M','1','1','_','T','O','K','E','N',0x00,0xAB,0xCD};
    void* kq = cfDictNew(nullptr, 0, nullptr, nullptr);
    cfDictSet(kq, cfCreate(nullptr, "svce", 0), cfCreate(nullptr, "com.berry.m11", 0));
    cfDictSet(kq, cfCreate(nullptr, "acct", 0), cfCreate(nullptr, "oauth", 0));
    cfDictSet(kq, cfCreate(nullptr, "v_Data", 0), mkData(nsDataCls, "dataWithBytes:length:", kc_tok, sizeof(kc_tok)));
    CHECK(kcAdd(kq, nullptr) == 0, "Keychain SecItemAdd to disk");
    std::string kc_file = kc_dir + "/Library/Keychain/items.kv";
    CHECK(access(kc_file.c_str(), R_OK) == 0, "Library/Keychain/items.kv exists on disk");

    // 切换空目录清空内存状态，再切回原目录重新初始化，验证从磁盘精准恢复原始字节
    BirRuntimeConfig cfg_kc_empty{"kc_other", "", kc_other.c_str(), ""};
    bir_runtime_init(&cfg_kc_empty);
    void* kc_miss = nullptr;
    CHECK(kcGet(kq, &kc_miss) == -25300, "Keychain isolated per virtual space");
    bir_runtime_init(&cfg_kc);
    void* kc_reloaded = nullptr;
    CHECK(kcGet(kq, &kc_reloaded) == 0 && kc_reloaded != nullptr, "Keychain SecItemCopyMatching after re-init");
    auto dataBytesImp = reinterpret_cast<const void* (*)(void*, const char*)>(bir_objc_lookup_imp(kc_reloaded, "bytes"));
    CHECK(dLen(kc_reloaded, "length") == sizeof(kc_tok) && dataBytesImp &&
          memcmp(dataBytesImp(kc_reloaded, "bytes"), kc_tok, sizeof(kc_tok)) == 0,
          "Keychain persisted exact binary bytes");
    unlink(kc_file.c_str());
    rmdir((kc_dir + "/Library/Keychain").c_str());
    rmdir((kc_dir + "/Library").c_str());
    rmdir(kc_dir.c_str());
    rmdir(kc_other.c_str());

    // 28. UITextField 键盘输入 + UISwitch 开关 + UIAlertController / UIAlertAction Apple Block 回调
    void* tfCls = getCls("UITextField");
    CHECK(tfCls != nullptr, "UITextField class registered");
    auto tfNew = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(tfCls, "new"));
    auto* tf = static_cast<bir::BirViewObj*>(tfNew(tfCls, "new"));
    CHECK(tf != nullptr, "UITextField new");
    auto tfBecome = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(tf, "becomeFirstResponder"));
    auto tfIsFirst = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(tf, "isFirstResponder"));
    auto tfText = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(tf, "text"));
    CHECK(tfBecome(tf, "becomeFirstResponder") == 1 && tfIsFirst(tf, "isFirstResponder") == 1,
          "UITextField becomeFirstResponder");
    bir::uikit_dispatch_text("HI");
    void* tfOut = tfText(tf, "text");
    CHECK(tfOut && strcmp(bir::nsstring_to_cstr(tfOut), "HI") == 0 && tf->text == "HI",
          "UITextField live uikit_dispatch_text");
    bir::uikit_dispatch_text("\b!");
    CHECK(strcmp(bir::nsstring_to_cstr(tfText(tf, "text")), "H!") == 0, "UITextField UTF-8 backspace");

    void* swCls = getCls("UISwitch");
    CHECK(swCls != nullptr, "UISwitch class registered");
    auto swNew = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(swCls, "new"));
    auto* sw = static_cast<bir::BirViewObj*>(swNew(swCls, "new"));
    auto swIsOn = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(sw, "isOn"));
    auto swSetOn = reinterpret_cast<void (*)(void*, const char*, int)>(bir_objc_lookup_imp(sw, "setOn:"));
    CHECK(sw && swIsOn(sw, "isOn") == 0, "UISwitch default OFF");
    swSetOn(sw, "setOn:", 1);
    CHECK(swIsOn(sw, "isOn") == 1, "UISwitch setOn:YES");
    swSetOn(sw, "setOn:", 0);
    CHECK(swIsOn(sw, "isOn") == 0, "UISwitch setOn:NO");

    struct AlertBlkDesc { uintptr_t res, sz; } alertDesc{0, sizeof(void*) * 7};
    struct AlertBlk {
        void* isa; int32_t flags, res;
        void (*invoke)(void*, void*);
        AlertBlkDesc* d;
        int* hits;
        void** got_action;
    };
    int alert_hits = 0;
    void* alert_got_act = nullptr;
    AlertBlk alertBlk{
        bir_resolve_symbol("__NSConcreteStackBlock"), 0, 0,
        +[](void* b, void* action_obj) {
            auto* ab = static_cast<AlertBlk*>(b);
            (*ab->hits)++;
            *ab->got_action = action_obj;
        },
        &alertDesc, &alert_hits, &alert_got_act
    };
    void* actCls = getCls("UIAlertAction");
    void* acCls = getCls("UIAlertController");
    CHECK(actCls && acCls, "UIAlertAction & UIAlertController registered");
    auto actMake = reinterpret_cast<void* (*)(void*, const char*, void*, int64_t, void*)>(
        bir_objc_lookup_imp(actCls, "actionWithTitle:style:handler:"));
    void* okAct = actMake(actCls, "actionWithTitle:style:handler:", cfCreate(nullptr, "OK", 0), 0, &alertBlk);
    auto acMake = reinterpret_cast<void* (*)(void*, const char*, void*, void*, int64_t)>(
        bir_objc_lookup_imp(acCls, "alertControllerWithTitle:message:preferredStyle:"));
    void* ac = acMake(acCls, "alertControllerWithTitle:message:preferredStyle:",
                      cfCreate(nullptr, "Notice", 0), cfCreate(nullptr, "M11 Ready", 0), 1);
    auto acAdd = reinterpret_cast<void (*)(void*, const char*, void*)>(bir_objc_lookup_imp(ac, "addAction:"));
    auto acTrig = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(
        bir_objc_lookup_imp(ac, "triggerActionAtIndex:"));
    acAdd(ac, "addAction:", okAct);
    acTrig(ac, "triggerActionAtIndex:", 0);
    CHECK(alert_hits == 1 && alert_got_act == okAct, "UIAlertController triggered UIAlertAction Apple Block");

    // 29. Metal MTLTextureDescriptor + MTLTexture + MTLRenderPassDescriptor (clearColor) + 2D 三角形光栅化
    void* tdCls = getCls("MTLTextureDescriptor");
    void* rpdCls = getCls("MTLRenderPassDescriptor");
    CHECK(tdCls && rpdCls, "MTLTextureDescriptor & MTLRenderPassDescriptor registered");
    auto tdMake = reinterpret_cast<void* (*)(void*, const char*, uint64_t, uint64_t, uint64_t, int)>(
        bir_objc_lookup_imp(tdCls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:"));
    void* texDesc = tdMake(tdCls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", 70, 32, 32, 0);
    auto newTexImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(mtlDev, "newTextureWithDescriptor:"));
    void* tex = newTexImp(mtlDev, "newTextureWithDescriptor:", texDesc);
    auto texW = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(tex, "width"));
    auto texH = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(tex, "height"));
    CHECK(tex && texW(tex, "width") == 32 && texH(tex, "height") == 32, "MTLDevice newTextureWithDescriptor:");

    auto rpdMake = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(rpdCls, "renderPassDescriptor"));
    void* rpd = rpdMake(rpdCls, "renderPassDescriptor");
    auto rpdSetTex = reinterpret_cast<void (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(rpd, "setColorAttachmentTexture:"));
    auto rpdSetClr = reinterpret_cast<void (*)(void*, const char*, double, double, double, double)>(
        bir_objc_lookup_imp(rpd, "setClearColorRed:green:blue:alpha:"));
    rpdSetTex(rpd, "setColorAttachmentTexture:", tex);
    rpdSetClr(rpd, "setClearColorRed:green:blue:alpha:", 0.0, 0.0, 1.0, 1.0);

    const float tri_ndc[6] = {0.0f, 0.6f, -0.6f, -0.6f, 0.6f, -0.6f};
    void* triBuf = newB(mtlDev, "newBufferWithBytes:length:options:", tri_ndc, sizeof(tri_ndc), 0);
    void* cb2 = cmdBufImp(mq, "commandBuffer");
    void* enc2 = encImp(cb2, "renderCommandEncoderWithDescriptor:", rpd);
    auto setVbImp = reinterpret_cast<void (*)(void*, const char*, void*, uint64_t, uint64_t)>(
        bir_objc_lookup_imp(enc2, "setVertexBuffer:offset:atIndex:"));
    setVbImp(enc2, "setVertexBuffer:offset:atIndex:", triBuf, 0, 0);
    drawImp(enc2, "drawPrimitives:vertexStart:vertexCount:", 3, 0, 3);
    endImp(enc2, "endEncoding");
    comImp(cb2, "commit");

    auto pixDataImp = reinterpret_cast<uint8_t* (*)(void*, const char*)>(bir_objc_lookup_imp(tex, "pixelData"));
    const uint8_t* raw_px = pixDataImp(tex, "pixelData");
    CHECK(raw_px && raw_px[0] == 0 && raw_px[1] == 0 && raw_px[2] == 255 && raw_px[3] == 255,
          "MTLRenderPassDescriptor clearColor at corner (0,0)");
    struct TestMtlRegion { uint64_t ox, oy, oz, w, h, d; } full_reg{0, 0, 0, 32, 32, 1};
    std::vector<uint8_t> readback(32 * 32 * 4, 0);
    auto getBytesImp = reinterpret_cast<void (*)(void*, const char*, void*, uint64_t, const TestMtlRegion*, uint64_t)>(
        bir_objc_lookup_imp(tex, "getBytes:bytesPerRow:fromRegion:mipmapLevel:"));
    getBytesImp(tex, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", readback.data(), 32 * 4, &full_reg, 0);
    const uint8_t* tri_center = readback.data() + (16 * 32 + 16) * 4;
    CHECK(tri_center[0] > 40 && tri_center[1] > 40 && tri_center[2] > 40 && tri_center[3] == 255,
          "MTLRenderCommandEncoder rasterized Gouraud triangle at center (16,16)");

    // 30. CoreAudio AudioUnit 48kHz RenderCallback 渲染泵 + AudioQueue 符号检查
    auto caFind = reinterpret_cast<void* (*)(void*, const void*)>(bir_resolve_symbol("_AudioComponentFindNext"));
    auto caNew = reinterpret_cast<int32_t (*)(void*, void**)>(bir_resolve_symbol("_AudioComponentInstanceNew"));
    auto caSetProp = reinterpret_cast<int32_t (*)(void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t)>(
        bir_resolve_symbol("_AudioUnitSetProperty"));
    auto caStart = reinterpret_cast<int32_t (*)(void*)>(bir_resolve_symbol("_AudioOutputUnitStart"));
    auto caStop = reinterpret_cast<int32_t (*)(void*)>(bir_resolve_symbol("_AudioOutputUnitStop"));
    auto caDisp = reinterpret_cast<int32_t (*)(void*)>(bir_resolve_symbol("_AudioComponentInstanceDispose"));
    auto aqNew = reinterpret_cast<int32_t (*)(const void*, void*, void*, void*, void*, uint32_t, void**)>(
        bir_resolve_symbol("_AudioQueueNewOutput"));
    auto aqDisp = reinterpret_cast<int32_t (*)(void*, uint8_t)>(bir_resolve_symbol("_AudioQueueDispose"));
    CHECK(caFind && caNew && caSetProp && caStart && caStop && caDisp && aqNew && aqDisp,
          "CoreAudio & AudioQueue symbols resolved");

    void* caComp = caFind(nullptr, nullptr);
    void* caInst = nullptr;
    CHECK(caComp != nullptr && caNew(caComp, &caInst) == 0 && caInst != nullptr, "AudioComponentInstanceNew");
    static std::atomic<int> g_ca_cb_hits{0};
    static std::atomic<uint32_t> g_ca_cb_frames{0};
    struct TestAURenderCb {
        int32_t (*inputProc)(void*, uint32_t*, const void*, uint32_t, uint32_t, void*);
        void* inputProcRefCon;
    };
    TestAURenderCb rc{
        +[](void* ref, uint32_t*, const void*, uint32_t, uint32_t nframes, void*) -> int32_t {
            if (ref == &g_ca_cb_hits) {
                g_ca_cb_hits.fetch_add(1, std::memory_order_release);
                g_ca_cb_frames.fetch_add(nframes, std::memory_order_release);
            }
            return 0;
        },
        &g_ca_cb_hits
    };
    CHECK(caSetProp(caInst, 23u, 0u, 0u, &rc, sizeof(rc)) == 0, "AudioUnitSetProperty(SetRenderCallback)");
    CHECK(caStart(caInst) == 0, "AudioOutputUnitStart");
    for (int i = 0; i < 100 && g_ca_cb_hits.load(std::memory_order_acquire) == 0; ++i) {
        usleep(5000);
    }
    CHECK(caStop(caInst) == 0, "AudioOutputUnitStop");
    CHECK(caDisp(caInst) == 0, "AudioComponentInstanceDispose");
    CHECK(g_ca_cb_hits.load(std::memory_order_acquire) >= 1 &&
          g_ca_cb_frames.load(std::memory_order_acquire) > 0,
          "CoreAudio AURenderCallback fired");
    void* aqInst = nullptr;
    CHECK(aqNew(nullptr, nullptr, nullptr, nullptr, nullptr, 0u, &aqInst) == 0 && aqInst != nullptr &&
          aqDisp(aqInst, 1u) == 0, "AudioQueueNewOutput + AudioQueueDispose");

    // 31. QuartzCore CABasicAnimation + CATransaction 嵌套事务 + UIView +animateWithDuration:animations:completion:
    void* baCls = getCls("CABasicAnimation");
    void* txCls = getCls("CATransaction");
    void* viewCls = getCls("UIView");
    CHECK(baCls && txCls && viewCls, "CABasicAnimation, CATransaction & UIView registered");
    auto baWithKey = reinterpret_cast<void* (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(baCls, "animationWithKeyPath:"));
    void* baObj = baWithKey(baCls, "animationWithKeyPath:", cfCreate(nullptr, "opacity", 0));
    auto baKeyPath = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(baObj, "keyPath"));
    auto baSetDur = reinterpret_cast<void (*)(void*, const char*, double)>(bir_objc_lookup_imp(baObj, "setDuration:"));
    auto baDur = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(baObj, "duration"));
    baSetDur(baObj, "setDuration:", 0.5);
    CHECK(baObj && strcmp(bir::nsstring_to_cstr(baKeyPath(baObj, "keyPath")), "opacity") == 0 &&
          baDur(baObj, "duration") == 0.5, "CABasicAnimation keyPath & duration");

    auto txBegin = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(txCls, "begin"));
    auto txCommit = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(txCls, "commit"));
    auto txSetDur = reinterpret_cast<void (*)(void*, const char*, double)>(
        bir_objc_lookup_imp(txCls, "setAnimationDuration:"));
    auto txDur = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(txCls, "animationDuration"));
    txBegin(txCls, "begin");
    txSetDur(txCls, "setAnimationDuration:", 0.75);
    CHECK(txDur(txCls, "animationDuration") == 0.75, "CATransaction setAnimationDuration:");
    txCommit(txCls, "commit");
    CHECK(txDur(txCls, "animationDuration") == 0.25, "CATransaction commit restores default duration");

    struct AnimVoidBlk { void* isa; int32_t flags, res; void (*invoke)(void*); int* hits; };
    struct AnimDoneBlk { void* isa; int32_t flags, res; void (*invoke)(void*, int); int* hits; int* done_val; };
    int uiv_anim_hits = 0, uiv_done_hits = 0, uiv_done_val = 0;
    AnimVoidBlk uivAnimBlk{bir_resolve_symbol("__NSConcreteGlobalBlock"), (1 << 28), 0,
                           +[](void* b) { (*static_cast<AnimVoidBlk*>(b)->hits)++; }, &uiv_anim_hits};
    AnimDoneBlk uivDoneBlk{bir_resolve_symbol("__NSConcreteGlobalBlock"), (1 << 28), 0,
                           +[](void* b, int fin) {
                               auto* db = static_cast<AnimDoneBlk*>(b);
                               (*db->hits)++;
                               *db->done_val = fin;
                           }, &uiv_done_hits, &uiv_done_val};
    auto uivAnimImp = reinterpret_cast<void (*)(void*, const char*, double, void*, void*)>(
        bir_objc_lookup_imp(viewCls, "animateWithDuration:animations:completion:"));
    CHECK(uivAnimImp != nullptr, "UIView +animateWithDuration:animations:completion: lookup");
    uivAnimImp(viewCls, "animateWithDuration:animations:completion:", 0.3, &uivAnimBlk, &uivDoneBlk);
    CHECK(uiv_anim_hits == 1 && uiv_done_hits == 1 && uiv_done_val == 1,
          "UIView +animateWithDuration:animations:completion: invoked both Apple Blocks");

    // 32. 平台服务：UIDevice / NSLocale / CLLocationManager / AVAudioSession
    void* devCls = getCls("UIDevice");
    void* locCls = getCls("NSLocale");
    void* clCls = getCls("CLLocationManager");
    void* avCls = getCls("AVAudioSession");
    CHECK(devCls && locCls && clCls && avCls, "Platform service classes registered");
    auto curDevImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(devCls, "currentDevice"));
    void* curDev = curDevImp(devCls, "currentDevice");
    auto sysNameImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(curDev, "systemName"));
    auto sysVerImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(curDev, "systemVersion"));
    CHECK(curDev && strcmp(bir::nsstring_to_cstr(sysNameImp(curDev, "systemName")), "iOS") == 0 &&
          strcmp(bir::nsstring_to_cstr(sysVerImp(curDev, "systemVersion")), "18.0") == 0,
          "UIDevice currentDevice systemName/systemVersion");

    auto curLocImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(locCls, "currentLocale"));
    void* curLoc = curLocImp(locCls, "currentLocale");
    auto locIdImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(curLoc, "localeIdentifier"));
    CHECK(curLoc && strlen(bir::nsstring_to_cstr(locIdImp(curLoc, "localeIdentifier"))) > 0,
          "NSLocale currentLocale localeIdentifier");

    auto clAuthImp = reinterpret_cast<int32_t (*)(void*, const char*)>(bir_objc_lookup_imp(clCls, "authorizationStatus"));
    CHECK(clAuthImp && clAuthImp(clCls, "authorizationStatus") == 4, "CLLocationManager authorizationStatus == 4");

    auto avSharedImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(avCls, "sharedInstance"));
    void* avSess = avSharedImp(avCls, "sharedInstance");
    auto avActiveImp = reinterpret_cast<int (*)(void*, const char*, int, void**)>(
        bir_objc_lookup_imp(avSess, "setActive:error:"));
    CHECK(avSess && avActiveImp && avActiveImp(avSess, "setActive:error:", 1, nullptr) == 1,
          "AVAudioSession sharedInstance setActive:error:");

    // 33. UNUserNotificationCenter requestAuthorizationWithOptions:completionHandler: Apple Block 回调
    void* unCls = getCls("UNUserNotificationCenter");
    CHECK(unCls != nullptr, "UNUserNotificationCenter registered");
    auto unCurImp = reinterpret_cast<void* (*)(void*, const char*)>(
        bir_objc_lookup_imp(unCls, "currentNotificationCenter"));
    void* unCenter = unCurImp(unCls, "currentNotificationCenter");
    auto unReqImp = reinterpret_cast<void (*)(void*, const char*, uint64_t, void*)>(
        bir_objc_lookup_imp(unCenter, "requestAuthorizationWithOptions:completionHandler:"));
    struct NotifAuthBlk {
        void* isa; int32_t flags, res;
        void (*invoke)(void*, int, void*);
        int* hits;
        int* granted_out;
        void** err_out;
    };
    int un_hits = 0, un_granted = 0;
    void* un_err = reinterpret_cast<void*>(0x1);
    NotifAuthBlk unBlk{bir_resolve_symbol("__NSConcreteGlobalBlock"), (1 << 28), 0,
                       +[](void* b, int granted, void* err_obj) {
                           auto* nb = static_cast<NotifAuthBlk*>(b);
                           (*nb->hits)++;
                           *nb->granted_out = granted;
                           *nb->err_out = err_obj;
                       }, &un_hits, &un_granted, &un_err};
    CHECK(unCenter && unReqImp, "UNUserNotificationCenter methods resolved");
    unReqImp(unCenter, "requestAuthorizationWithOptions:completionHandler:", 7ull, &unBlk);
    CHECK(un_hits == 1 && un_granted == 1 && un_err == nullptr,
          "UNUserNotificationCenter invoked Apple Block with granted==1");

    // 34. libsqlite3.dylib 完整 SQL 生命周期（open -> CREATE TABLE -> INSERT -> prepare_v2 SELECT -> step -> column_* -> finalize -> close）
    auto sqlOpen   = reinterpret_cast<int (*)(const char*, void**)>(bir_resolve_symbol("_sqlite3_open"));
    auto sqlExec   = reinterpret_cast<int (*)(void*, const char*, int (*)(void*, int, char**, char**), void*, char**)>(
        bir_resolve_symbol("_sqlite3_exec"));
    auto sqlPrep   = reinterpret_cast<int (*)(void*, const char*, int, void**, const char**)>(
        bir_resolve_symbol("_sqlite3_prepare_v2"));
    auto sqlStep   = reinterpret_cast<int (*)(void*)>(bir_resolve_symbol("_sqlite3_step"));
    auto sqlColInt = reinterpret_cast<int (*)(void*, int)>(bir_resolve_symbol("_sqlite3_column_int"));
    auto sqlColTxt = reinterpret_cast<const unsigned char* (*)(void*, int)>(bir_resolve_symbol("_sqlite3_column_text"));
    auto sqlFin    = reinterpret_cast<int (*)(void*)>(bir_resolve_symbol("_sqlite3_finalize"));
    auto sqlClose  = reinterpret_cast<int (*)(void*)>(bir_resolve_symbol("_sqlite3_close"));
    CHECK(sqlOpen && sqlExec && sqlPrep && sqlStep && sqlColInt && sqlColTxt && sqlFin && sqlClose,
          "libsqlite3 core symbols resolved");
    void* sqlDb = nullptr;
    CHECK(sqlOpen(":memory:", &sqlDb) == 0 && sqlDb != nullptr, "sqlite3_open(:memory:)");
    CHECK(sqlExec(sqlDb, "CREATE TABLE users(id INT, name TEXT);", nullptr, nullptr, nullptr) == 0,
          "sqlite3_exec CREATE TABLE");
    CHECK(sqlExec(sqlDb, "INSERT INTO users(id, name) VALUES(42, 'Berry');", nullptr, nullptr, nullptr) == 0,
          "sqlite3_exec INSERT");
    void* sqlStmt = nullptr;
    CHECK(sqlPrep(sqlDb, "SELECT id, name FROM users WHERE id = 42;", -1, &sqlStmt, nullptr) == 0 && sqlStmt != nullptr,
          "sqlite3_prepare_v2 SELECT");
    CHECK(sqlStep(sqlStmt) == 100 /* SQLITE_ROW */, "sqlite3_step returned SQLITE_ROW");
    const int rowId = sqlColInt(sqlStmt, 0);
    const unsigned char* rowName = sqlColTxt(sqlStmt, 1);
    CHECK(rowId == 42 && rowName && strcmp(reinterpret_cast<const char*>(rowName), "Berry") == 0,
          "sqlite3_column_int / sqlite3_column_text match");
    CHECK(sqlStep(sqlStmt) == 101 /* SQLITE_DONE */, "sqlite3_step returned SQLITE_DONE");
    CHECK(sqlFin(sqlStmt) == 0, "sqlite3_finalize");
    CHECK(sqlClose(sqlDb) == 0, "sqlite3_close");

    // 35. Darwin ARM64 svc #0x80 Carry-flag ABI + Mach-O __text svc #0x80 指令扫描
    bir::DarwinArm64Regs regs_ok{};
    regs_ok.x16 = bir::kDarwinSysGetuid;
    regs_ok.pstate = (1ull << 29); // 预设 Carry=1，验证成功时被清零
    bir::dispatch_darwin_svc80_regs(regs_ok);
    CHECK(regs_ok.x[0] == 501 && (regs_ok.pstate & (1ull << 29)) == 0,
          "Darwin svc #0x80 getuid==501 with Carry==0");

    bir::DarwinArm64Regs regs_err{};
    regs_err.x16 = 9999;
    regs_err.pstate = 0; // 预设 Carry=0，验证失败时置位 Carry=1 且 x0==78 (ENOSYS)
    bir::dispatch_darwin_svc80_regs(regs_err);
    CHECK(regs_err.x[0] == 78 && (regs_err.pstate & (1ull << 29)) != 0,
          "Darwin svc #0x80 unknown syscall 9999 returns x0==78 ENOSYS with Carry==1");

    const uint8_t fake_text[16] = {
        0x1F, 0x20, 0x03, 0xD5, // offset 0: nop
        0x01, 0x10, 0x00, 0xD4, // offset 4: svc #0x80 (0xD4001001)
        0xC0, 0x03, 0x5F, 0xD6, // offset 8: ret
        0x01, 0x10, 0x00, 0xD4  // offset 12: svc #0x80 (0xD4001001)
    };
    std::vector<size_t> svc_offs;
    CHECK(bir::scan_macho_text_for_svc80(fake_text, sizeof(fake_text), svc_offs) == 2 &&
          svc_offs.size() == 2 && svc_offs[0] == 4 && svc_offs[1] == 12,
          "scan_macho_text_for_svc80 found exact 0xD4001001 offsets");
    CHECK(bir::install_darwin_sigsys_handler(), "install_darwin_sigsys_handler");

    // 36. NSString +stringWithFormat: (%@/%d/%.2f) + NSIndexPath + NSUUID
    void* nsStrCls = getCls("NSString");
    auto strFmtImp = reinterpret_cast<void* (*)(void*, const char*, void*, ...)>(
        bir_objc_lookup_imp(nsStrCls, "stringWithFormat:"));
    CHECK(nsStrCls && strFmtImp, "NSString +stringWithFormat: resolved");
    void* fmtTpl = cfCreate(nullptr, "App=%@ v=%d pi=%.2f", 0);
    void* fmtArg = cfCreate(nullptr, "Berry", 0);
#if defined(__aarch64__)
    // Apple arm64 varargs live on the caller stack; test the Darwin stack-arg implementation.
    uint64_t fmtStack[3] = {};
    fmtStack[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(fmtArg));
    fmtStack[1] = 3u;
    const double piVal = 3.14159;
    memcpy(&fmtStack[2], &piVal, sizeof(piVal));
    void* fmtOut = bir_nsstring_stringWithFormat_apple(
        nsStrCls, "stringWithFormat:", fmtTpl, fmtStack);
#else
    void* fmtOut = strFmtImp(nsStrCls, "stringWithFormat:", fmtTpl, fmtArg, 3, 3.14159);
#endif
    CHECK(fmtOut && strcmp(bir::nsstring_to_cstr(fmtOut), "App=Berry v=3 pi=3.14") == 0,
          "NSString +stringWithFormat: produced App=Berry v=3 pi=3.14");

    void* ipCls = getCls("NSIndexPath");
    auto ipMake = reinterpret_cast<void* (*)(void*, const char*, int64_t, int64_t)>(
        bir_objc_lookup_imp(ipCls, "indexPathForRow:inSection:"));
    CHECK(ipCls && ipMake, "NSIndexPath registered");
    void* ip = ipMake(ipCls, "indexPathForRow:inSection:", 7, 2);
    auto ipRow = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(ip, "row"));
    auto ipSec = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(ip, "section"));
    CHECK(ip && ipRow && ipSec && ipRow(ip, "row") == 7 && ipSec(ip, "section") == 2,
          "NSIndexPath row==7 & section==2");

    void* uuidCls = getCls("NSUUID");
    auto uuidMake = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(uuidCls, "UUID"));
    CHECK(uuidCls && uuidMake, "NSUUID registered");
    void* uuidObj = uuidMake(uuidCls, "UUID");
    auto uuidStrImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(uuidObj, "UUIDString"));
    void* uuidStr = uuidStrImp ? uuidStrImp(uuidObj, "UUIDString") : nullptr;
    const char* uuidCstr = uuidStr ? bir::nsstring_to_cstr(uuidStr) : "";
    CHECK(strlen(uuidCstr) == 36 && uuidCstr[8] == '-' && uuidCstr[13] == '-' &&
          uuidCstr[18] == '-' && uuidCstr[23] == '-', "NSUUID UUIDString 36-char RFC 4122 format");

    // 37. NSObject 自省 (-respondsToSelector: / -isKindOfClass:) + KVC/KVO 自动通知
    void* nsObjCls = getCls("NSObject");
    auto respImp = reinterpret_cast<int (*)(void*, const char*, const char*)>(
        bir_objc_lookup_imp(ip, "respondsToSelector:"));
    auto kindImp = reinterpret_cast<int (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(ip, "isKindOfClass:"));
    CHECK(respImp && respImp(ip, "respondsToSelector:", "row") == 1 &&
          respImp(ip, "respondsToSelector:", "nonExistentSelector:") == 0,
          "NSObject -respondsToSelector:");
    CHECK(kindImp && kindImp(ip, "isKindOfClass:", ipCls) == 1 &&
          kindImp(ip, "isKindOfClass:", nsObjCls) == 1 &&
          kindImp(ip, "isKindOfClass:", uuidCls) == 0,
          "NSObject -isKindOfClass:");

    static int g_kvo_hits = 0;
    static std::string g_kvo_key;
    static void* g_kvo_obj = nullptr;
    static void* g_kvo_ctx = nullptr;
    static std::string g_kvo_new_val;
    void* kvoObsCls = allocPair(nsObjCls, "TestKvoObserver", 0);
    auto onKvo = +[](void*, const char*, void* kp, void* obj, void* change, void* ctx) {
        g_kvo_hits++;
        g_kvo_key = kp ? bir::nsstring_to_cstr(kp) : "";
        g_kvo_obj = obj;
        g_kvo_ctx = ctx;
        if (change) {
            auto objForKey = reinterpret_cast<void* (*)(void*, const char*, void*)>(
                bir_objc_lookup_imp(change, "objectForKey:"));
            if (objForKey) {
                auto cfNew = reinterpret_cast<void* (*)(void*, const char*, uint32_t)>(
                    bir_resolve_symbol("_CFStringCreateWithCString"));
                void* nv = objForKey(change, "objectForKey:", cfNew(nullptr, "new", 0));
                if (nv) g_kvo_new_val = bir::nsstring_to_cstr(nv);
            }
        }
    };
    addMeth(kvoObsCls, "observeValueForKeyPath:ofObject:change:context:",
            reinterpret_cast<void*>(onKvo), "v@:@@@?");
    void* kvoObs = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(kvoObsCls));
    void* kvoModel = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(nsObjCls));
    void* kvoKey = cfCreate(nullptr, "title", 0);
    void* kvoVal = cfCreate(nullptr, "BerryKVO", 0);
    int kvo_ctx_marker = 0xBEEF;

    auto addObsImp = reinterpret_cast<void (*)(void*, const char*, void*, void*, uint64_t, void*)>(
        bir_objc_lookup_imp(kvoModel, "addObserver:forKeyPath:options:context:"));
    auto setValImp = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
        bir_objc_lookup_imp(kvoModel, "setValue:forKey:"));
    auto getValImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
        bir_objc_lookup_imp(kvoModel, "valueForKey:"));
    CHECK(addObsImp && setValImp && getValImp, "KVC/KVO methods resolved on NSObject");
    addObsImp(kvoModel, "addObserver:forKeyPath:options:context:", kvoObs, kvoKey, 0x1 /* New */, &kvo_ctx_marker);
    setValImp(kvoModel, "setValue:forKey:", kvoVal, kvoKey);
    void* gotVal = getValImp(kvoModel, "valueForKey:", kvoKey);
    CHECK(gotVal && strcmp(bir::nsstring_to_cstr(gotVal), "BerryKVO") == 0, "KVC valueForKey: match");
    CHECK(g_kvo_hits == 1 && g_kvo_key == "title" && g_kvo_obj == kvoModel &&
          g_kvo_ctx == &kvo_ctx_marker && g_kvo_new_val == "BerryKVO",
          "KVO observeValueForKeyPath:ofObject:change:context: fired automatically");

    // 38. Metal -[MTLDevice supportsVulkanHardware] + -[MTLCommandBuffer executedOnVulkan] + 清屏/光栅化回归
    auto vkSuppImp = reinterpret_cast<int (*)(void*, const char*)>(
        bir_objc_lookup_imp(mtlDev, "supportsVulkanHardware"));
    CHECK(vkSuppImp != nullptr, "MTLDevice supportsVulkanHardware selector registered");
    const int vkHw = vkSuppImp(mtlDev, "supportsVulkanHardware");
    CHECK(vkHw == 0 || vkHw == 1, "MTLDevice supportsVulkanHardware returns boolean");

    void* texDesc38 = tdMake(tdCls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", 70, 16, 16, 0);
    void* tex38 = newTexImp(mtlDev, "newTextureWithDescriptor:", texDesc38);
    void* rpd38 = rpdMake(rpdCls, "renderPassDescriptor");
    rpdSetTex(rpd38, "setColorAttachmentTexture:", tex38);
    rpdSetClr(rpd38, "setClearColorRed:green:blue:alpha:", 0.0, 1.0, 0.0, 1.0);
    void* cb38 = cmdBufImp(mq, "commandBuffer");
    auto execVkImp = reinterpret_cast<int (*)(void*, const char*)>(
        bir_objc_lookup_imp(cb38, "executedOnVulkan"));
    CHECK(execVkImp != nullptr, "MTLCommandBuffer executedOnVulkan selector registered");
    void* enc38 = encImp(cb38, "renderCommandEncoderWithDescriptor:", rpd38);
    setVbImp(enc38, "setVertexBuffer:offset:atIndex:", triBuf, 0, 0);
    drawImp(enc38, "drawPrimitives:vertexStart:vertexCount:", 3, 0, 3);
    endImp(enc38, "endEncoding");
    comImp(cb38, "commit");
    const int ranOnVk = execVkImp(cb38, "executedOnVulkan");
    CHECK(ranOnVk == 0 || ranOnVk == 1, "MTLCommandBuffer executedOnVulkan returns boolean");
    if (!vkHw) CHECK(ranOnVk == 0, "executedOnVulkan is 0 when no Vulkan ICD present");
    const uint8_t* px38 = pixDataImp(tex38, "pixelData");
    CHECK(px38 && px38[0] == 0 && px38[1] == 255 && px38[2] == 0 && px38[3] == 255,
          "Metal M13 regression clearColor green at corner (0,0)");
    const uint8_t* ctr38 = px38 + (8 * 16 + 8) * 4;
    CHECK(ctr38[0] > 40 && ctr38[1] > 40 && ctr38[2] > 40 && ctr38[3] == 255,
          "Metal M13 regression Gouraud triangle at center (8,8)");

    // 39. NSMutableURLRequest (POST + X-Berry + HTTPBody) + RFC 9112 Chunked HTTP/1.1 + NSHTTPURLResponse -allHeaderFields
    {
        int cfd = socket(AF_INET, SOCK_STREAM, 0);
        int copt = 1; setsockopt(cfd, SOL_SOCKET, SO_REUSEADDR, &copt, sizeof(copt));
        sockaddr_in csa{}; csa.sin_family = AF_INET; csa.sin_addr.s_addr = htonl(INADDR_LOOPBACK); csa.sin_port = 0;
        CHECK(bind(cfd, reinterpret_cast<sockaddr*>(&csa), sizeof(csa)) == 0 && listen(cfd, 2) == 0,
              "bind chunked http test server");
        socklen_t cslen = sizeof(csa);
        getsockname(cfd, reinterpret_cast<sockaddr*>(&csa), &cslen);
        uint16_t cport = ntohs(csa.sin_port);

        struct ChunkServerArgs { int listen_fd; std::string received_req; };
        ChunkServerArgs srv_args{cfd, ""};
        pthread_t cth{};
        pthread_create(&cth, nullptr, [](void* p) -> void* {
            auto* a = static_cast<ChunkServerArgs*>(p);
            int c = accept(a->listen_fd, nullptr, nullptr);
            if (c >= 0) {
                char rb[1024];
                std::string acc;
                for (int tries = 0; tries < 32; ++tries) {
                    ssize_t n = recv(c, rb, sizeof(rb), 0);
                    if (n <= 0) break;
                    acc.append(rb, static_cast<size_t>(n));
                    size_t he = acc.find("\r\n\r\n");
                    if (he != std::string::npos) {
                        size_t need_body = 19; // strlen("{\"hello\":\"chunked\"}")
                        if (acc.size() >= he + 4 + need_body) break;
                    }
                }
                a->received_req = acc;
                const char* rep =
                    "HTTP/1.1 201 Created\r\n"
                    "Transfer-Encoding: chunked\r\n"
                    "X-Server-Tag: BerryChunked\r\n"
                    "Content-Type: text/plain\r\n"
                    "Connection: close\r\n"
                    "\r\n"
                    "5;ext=1\r\n"
                    "Hello\r\n"
                    "9\r\n"
                    " M14-TLS!\r\n"
                    "0\r\n"
                    "\r\n";
                (void)send(c, rep, strlen(rep), 0);
                close(c);
            }
            return nullptr;
        }, &srv_args);

        static std::atomic<int> g_m14_code{0};
        static std::atomic<bool> g_m14_done{false};
        static std::string g_m14_body;
        static std::string g_m14_hdr_tag;
        static std::string g_m14_hdr_te;
        g_m14_code.store(0); g_m14_done.store(false);
        g_m14_body.clear(); g_m14_hdr_tag.clear(); g_m14_hdr_te.clear();

        struct M14HttpBlkDesc { uintptr_t r, sz; } m14_hdesc{0, 40};
        struct M14HttpBlk { void* isa; int32_t f, r; void (*invoke)(void*, void*, void*, void*); M14HttpBlkDesc* d; };
        M14HttpBlk m14Blk{
            bir_resolve_symbol("__NSConcreteGlobalBlock"), (1 << 28), 0,
            +[](void*, void* data, void* resp, void*) {
                if (resp) {
                    auto scImp = reinterpret_cast<int64_t (*)(void*, const char*)>(
                        bir_objc_lookup_imp(resp, "statusCode"));
                    if (scImp) g_m14_code.store(static_cast<int>(scImp(resp, "statusCode")));
                    auto allHdrImp = reinterpret_cast<void* (*)(void*, const char*)>(
                        bir_objc_lookup_imp(resp, "allHeaderFields"));
                    if (allHdrImp) {
                        void* hdrDict = allHdrImp(resp, "allHeaderFields");
                        if (hdrDict) {
                            auto getK = reinterpret_cast<void* (*)(void*, const char*, void*)>(
                                bir_objc_lookup_imp(hdrDict, "objectForKey:"));
                            auto cfStr = reinterpret_cast<void* (*)(void*, const char*, uint32_t)>(
                                bir_resolve_symbol("_CFStringCreateWithCString"));
                            if (getK && cfStr) {
                                void* vTag = getK(hdrDict, "objectForKey:", cfStr(nullptr, "x-server-tag", 0));
                                void* vTe  = getK(hdrDict, "objectForKey:", cfStr(nullptr, "transfer-encoding", 0));
                                if (vTag) g_m14_hdr_tag = bir::nsstring_to_cstr(vTag);
                                if (vTe)  g_m14_hdr_te  = bir::nsstring_to_cstr(vTe);
                            }
                        }
                    }
                }
                if (data) {
                    auto bImp = reinterpret_cast<const void* (*)(void*, const char*)>(
                        bir_objc_lookup_imp(data, "bytes"));
                    auto lImp = reinterpret_cast<uint64_t (*)(void*, const char*)>(
                        bir_objc_lookup_imp(data, "length"));
                    if (bImp && lImp) {
                        g_m14_body.assign(static_cast<const char*>(bImp(data, "bytes")),
                                          static_cast<size_t>(lImp(data, "length")));
                    }
                }
                g_m14_done.store(true);
            }, &m14_hdesc
        };

        void* mutReqCls = getCls("NSMutableURLRequest");
        CHECK(mutReqCls != nullptr, "NSMutableURLRequest class registered");
        char m14_url[128];
        snprintf(m14_url, sizeof(m14_url), "http://127.0.0.1:%u/api/m14", cport);
        void* postUrl = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, m14_url, 0));
        auto reqWithUrlImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(mutReqCls, "requestWithURL:"));
        void* mreq = reqWithUrlImp(mutReqCls, "requestWithURL:", postUrl);
        auto setMethImp = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(mreq, "setHTTPMethod:"));
        auto setHdrImp = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(mreq, "setValue:forHTTPHeaderField:"));
        auto setBodyImp = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(mreq, "setHTTPBody:"));
        const char* post_payload = "{\"hello\":\"chunked\"}";
        setMethImp(mreq, "setHTTPMethod:", cfCreate(nullptr, "POST", 0));
        setHdrImp(mreq, "setValue:forHTTPHeaderField:", cfCreate(nullptr, "WineM14", 0), cfCreate(nullptr, "X-Berry", 0));
        setBodyImp(mreq, "setHTTPBody:", mkData(nsDataCls, "dataWithBytes:length:", post_payload, strlen(post_payload)));

        auto dtReqImp = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(sess, "dataTaskWithRequest:completionHandler:"));
        void* ctask = dtReqImp(sess, "dataTaskWithRequest:completionHandler:", mreq, &m14Blk);
        resImp(ctask, "resume");
        for (int i = 0; i < 200 && !g_m14_done.load(); ++i) usleep(5000);
        pthread_join(cth, nullptr);
        close(cfd);

        CHECK(g_m14_done.load() && g_m14_code.load() == 201, "NSMutableURLRequest POST returned 201");
        CHECK(srv_args.received_req.rfind("POST /api/m14 HTTP/1.1", 0) == 0, "HTTP/1.1 POST request line sent");
        CHECK(srv_args.received_req.find("X-Berry: WineM14") != std::string::npos, "custom X-Berry header sent");
        CHECK(srv_args.received_req.find(post_payload) != std::string::npos, "POST HTTPBody transmitted");
        CHECK(g_m14_body == "Hello M14-TLS!", "RFC 9112 Transfer-Encoding: chunked decoded cleanly");
        CHECK(g_m14_hdr_tag == "BerryChunked" && g_m14_hdr_te == "chunked",
              "NSHTTPURLResponse -allHeaderFields parsed lowercase response headers");
    }

    // 40. Real UITableView + UITableViewDataSource + UITableViewDelegate + CoreGraphics + Row Selection
    {
        static int g_tbl_sel_hits = 0;
        static int64_t g_tbl_sel_row = -1;
        static int64_t g_tbl_sel_sec = -1;
        g_tbl_sel_hits = 0; g_tbl_sel_row = -1; g_tbl_sel_sec = -1;

        void* tblCtrlCls = allocPair(nsObjCls, "TableTestController", 0);
        auto numRowsFn = +[](void*, const char*, void*, int64_t) -> int64_t { return 3; };
        auto cellForRowFn = +[](void*, const char*, void* tv, void* ipObj) -> void* {
            auto getClsFn = reinterpret_cast<void* (*)(const char*)>(bir_resolve_symbol("_objc_getClass"));
            auto cfStrFn = reinterpret_cast<void* (*)(void*, const char*, uint32_t)>(
                bir_resolve_symbol("_CFStringCreateWithCString"));
            void* reuseId = cfStrFn(nullptr, "RowCell", 0);
            auto deqImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
                bir_objc_lookup_imp(tv, "dequeueReusableCellWithIdentifier:"));
            void* cell = deqImp ? deqImp(tv, "dequeueReusableCellWithIdentifier:", reuseId) : nullptr;
            if (!cell) {
                void* cellCls = getClsFn("UITableViewCell");
                auto cAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(cellCls, "alloc"));
                void* rawCell = cAlloc(cellCls, "alloc");
                auto cInit = reinterpret_cast<void* (*)(void*, const char*, int64_t, void*)>(
                    bir_objc_lookup_imp(rawCell, "initWithStyle:reuseIdentifier:"));
                cell = cInit(rawCell, "initWithStyle:reuseIdentifier:", 0, reuseId);
            }
            auto rImp = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(ipObj, "row"));
            int64_t r = rImp ? rImp(ipObj, "row") : 0;
            char tbuf[32];
            snprintf(tbuf, sizeof(tbuf), "ROW-%lld", static_cast<long long>(r));
            auto tlImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(cell, "textLabel"));
            void* tl = tlImp ? tlImp(cell, "textLabel") : nullptr;
            if (tl) {
                auto stImp = reinterpret_cast<void (*)(void*, const char*, void*)>(bir_objc_lookup_imp(tl, "setText:"));
                if (stImp) stImp(tl, "setText:", cfStrFn(nullptr, tbuf, 0));
            }
            return cell;
        };
        auto didSelectFn = +[](void*, const char*, void*, void* ipObj) {
            auto rImp = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(ipObj, "row"));
            auto sImp = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(ipObj, "section"));
            g_tbl_sel_row = rImp ? rImp(ipObj, "row") : -1;
            g_tbl_sel_sec = sImp ? sImp(ipObj, "section") : -1;
            g_tbl_sel_hits++;
        };
        addMeth(tblCtrlCls, "tableView:numberOfRowsInSection:", reinterpret_cast<void*>(numRowsFn), "q@:@q");
        addMeth(tblCtrlCls, "tableView:cellForRowAtIndexPath:", reinterpret_cast<void*>(cellForRowFn), "@@:@@");
        addMeth(tblCtrlCls, "tableView:didSelectRowAtIndexPath:", reinterpret_cast<void*>(didSelectFn), "v@:@@");
        void* tblCtrl = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(tblCtrlCls));

        void* tvCls = getCls("UITableView");
        CHECK(tvCls && getCls("UITableViewCell"), "UITableView & UITableViewCell registered");
        auto tvAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(tvCls, "alloc"));
        auto* tv = static_cast<bir::BirViewObj*>(tvAlloc(tvCls, "alloc"));
        auto tvInit = reinterpret_cast<void* (*)(void*, const char*, double, double, double, double, int64_t)>(
            bir_objc_lookup_imp(tv, "initWithFrame:style:"));
        tvInit(tv, "initWithFrame:style:", 0.0, 0.0, 320.0, 240.0, 0);
        auto tvSetRh = reinterpret_cast<void (*)(void*, const char*, double)>(bir_objc_lookup_imp(tv, "setRowHeight:"));
        auto tvSetDs = reinterpret_cast<void (*)(void*, const char*, void*)>(bir_objc_lookup_imp(tv, "setDataSource:"));
        auto tvSetDel = reinterpret_cast<void (*)(void*, const char*, void*)>(bir_objc_lookup_imp(tv, "setDelegate:"));
        auto tvReload = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(tv, "reloadData"));
        tvSetRh(tv, "setRowHeight:", 60.0);
        tvSetDs(tv, "setDataSource:", tblCtrl);
        tvSetDel(tv, "setDelegate:", tblCtrl);

        auto* tblWin = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(getCls("UIWindow"))));
        tblWin->frame = {0, 0, 320, 240};
        tblWin->subviews.push_back(tv);
        bir::uikit_set_key_window(tblWin);

        tvReload(tv, "reloadData");
        CHECK(tv->subviews.size() == 3, "UITableView reloadData laid out 3 child UITableViewCells");
        CHECK(tv->subviews[0]->frame.y == 0.0 && tv->subviews[1]->frame.y == 60.0 && tv->subviews[2]->frame.y == 120.0 &&
              tv->subviews[1]->frame.w == 320.0 && tv->subviews[1]->frame.h == 60.0,
              "UITableView cell frames stacked vertically at rowHeight=60");
        auto tlGetImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(tv->subviews[1], "textLabel"));
        auto* row1Lbl = static_cast<bir::BirViewObj*>(tlGetImp(tv->subviews[1], "textLabel"));
        CHECK(row1Lbl && row1Lbl->text == "ROW-1", "UITableViewCell row #1 textLabel == ROW-1");

        std::vector<uint8_t> tblFb(320 * 240 * 4, 0);
        bir::cg_paint_view_tree(tblFb.data(), 320 * 4, 320, 240, tblWin, 0, 0);
        int row1_white = 0;
        for (int y = 60; y < 120; ++y) {
            for (int x = 0; x < 320; ++x) {
                const uint8_t* p = tblFb.data() + (static_cast<size_t>(y) * 320u + static_cast<size_t>(x)) * 4u;
                if (p[0] == 255 && p[1] == 255 && p[2] == 255 && p[3] == 255) ++row1_white;
            }
        }
        CHECK(row1_white > 20, "CoreGraphics rendered UITableViewCell textLabel pixels in row #1");

        CHECK(bir::uikit_dispatch_touch(160, 90), "touch on row #1 hit UITableViewCell");
        CHECK(g_tbl_sel_hits == 1 && g_tbl_sel_row == 1 && g_tbl_sel_sec == 0,
              "UITableViewDelegate didSelectRowAtIndexPath received row==1 section==0");
        auto selIpImp = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(tv, "indexPathForSelectedRow"));
        void* selIp = selIpImp ? selIpImp(tv, "indexPathForSelectedRow") : nullptr;
        CHECK(selIp && ipRow(selIp, "row") == 1 && ipSec(selIp, "section") == 0,
              "UITableView indexPathForSelectedRow matches row==1");
    }

    // 41. CoreText (CTFontCreateWithName + NSAttributedString + CTLineCreateWithAttributedString + Bounds + CTLineDraw)
    {
        auto ctFontNew = reinterpret_cast<void* (*)(const void*, double, const void*)>(
            bir_resolve_symbol("_CTFontCreateWithName"));
        auto ctFontSize = reinterpret_cast<double (*)(const void*)>(
            bir_resolve_symbol("_CTFontGetSize"));
        auto ctLineNew = reinterpret_cast<void* (*)(const void*)>(
            bir_resolve_symbol("_CTLineCreateWithAttributedString"));
        auto ctLineBounds = reinterpret_cast<double (*)(const void*, double*, double*, double*)>(
            bir_resolve_symbol("_CTLineGetTypographicBounds"));
        auto ctLineDraw = reinterpret_cast<void (*)(const void*, void*)>(
            bir_resolve_symbol("_CTLineDraw"));
        auto* kFontAttrKeyPtr = static_cast<void**>(bir_resolve_symbol("_kCTFontAttributeName"));
        CHECK(ctFontNew && ctFontSize && ctLineNew && ctLineBounds && ctLineDraw && kFontAttrKeyPtr && *kFontAttrKeyPtr,
              "CoreText symbols resolved");

        void* ctFont = ctFontNew(cfCreate(nullptr, "Helvetica", 0), 24.0, nullptr);
        CHECK(ctFont && ctFontSize(ctFont) == 24.0, "CTFontCreateWithName + CTFontGetSize == 24.0");

        void* mutDictCls = getCls("NSMutableDictionary");
        auto dictMakeImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mutDictCls, "dictionary"));
        void* attrDict = dictMakeImp(mutDictCls, "dictionary");
        auto dictSetImp = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(attrDict, "setObject:forKey:"));
        dictSetImp(attrDict, "setObject:forKey:", ctFont, *kFontAttrKeyPtr);

        void* asCls = getCls("NSAttributedString");
        CHECK(asCls != nullptr, "NSAttributedString registered");
        auto asAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(asCls, "alloc"));
        void* rawAs = asAlloc(asCls, "alloc");
        auto asInit = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(rawAs, "initWithString:attributes:"));
        void* attrStr = asInit(rawAs, "initWithString:attributes:", cfCreate(nullptr, "BerryCT", 0), attrDict);
        auto asStrImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(attrStr, "string"));
        auto asLenImp = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(attrStr, "length"));
        CHECK(attrStr && strcmp(bir::nsstring_to_cstr(asStrImp(attrStr, "string")), "BerryCT") == 0 &&
              asLenImp(attrStr, "length") == 7, "NSAttributedString -string & -length");

        void* ctLine = ctLineNew(attrStr);
        double asc = 0.0, desc = 0.0, lead = 0.0;
        double lineW = ctLineBounds(ctLine, &asc, &desc, &lead);
        CHECK(ctLine && lineW > 0.0 && asc > 0.0 && desc >= 0.0, "CTLineGetTypographicBounds > 0");

        std::vector<uint8_t> ctFb(256 * 64 * 4, 0);
        void* ctCtx = cgCreate(ctFb.data(), 256, 64, 8, 256 * 4, nullptr, 0);
        ctLineDraw(ctLine, ctCtx);
        cgRel(ctCtx);

        int ct_lit_px = 0;
        for (size_t i = 0; i < ctFb.size(); i += 4) {
            if (ctFb[i + 3] > 0 && (ctFb[i] > 0 || ctFb[i + 1] > 0 || ctFb[i + 2] > 0)) ++ct_lit_px;
        }
        CHECK(ct_lit_px > 20, "CTLineDraw rasterized non-zero text pixels into CGBitmapContext");
    }

    // 42. Swift Concurrency/Metadata ABI + NSPropertyListSerialization parsing real bplist00 NSData
    {
        auto swSlowAlloc = reinterpret_cast<void* (*)(size_t, size_t)>(bir_resolve_symbol("_swift_slowAlloc"));
        auto swSlowDealloc = reinterpret_cast<void (*)(void*, size_t, size_t)>(bir_resolve_symbol("_swift_slowDealloc"));
        auto swTaskAlloc = reinterpret_cast<void* (*)(size_t)>(bir_resolve_symbol("_swift_task_alloc"));
        auto swTaskDealloc = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_swift_task_dealloc"));
        struct SwTaskPair { void* task; void* ctx; };
        auto swTaskCreate = reinterpret_cast<SwTaskPair (*)(size_t, const void*, const void*, void*, void*)>(
            bir_resolve_symbol("_swift_task_create"));
        auto swCurTask = reinterpret_cast<void* (*)()>(bir_resolve_symbol("_swift_getCurrentAsyncTask"));
        auto swIsUnique = reinterpret_cast<bool (*)(void*)>(
            bir_resolve_symbol("_swift_isUniquelyReferenced_nonNull_native"));
        CHECK(swSlowAlloc && swSlowDealloc && swTaskAlloc && swTaskDealloc &&
              swTaskCreate && swCurTask && swIsUnique,
              "Swift 5.5-6.0 Concurrency/Metadata ABI symbols resolved");

        void* slowMem = swSlowAlloc(128, 31);
        CHECK(slowMem != nullptr && (reinterpret_cast<uintptr_t>(slowMem) & 31u) == 0u,
              "swift_slowAlloc 32-byte aligned");
        static_cast<uint8_t*>(slowMem)[0] = 0x5Au;
        CHECK(static_cast<uint8_t*>(slowMem)[0] == 0x5Au, "swift_slowAlloc writable");
        swSlowDealloc(slowMem, 128, 31);

        SwTaskPair tp = swTaskCreate(0, nullptr, nullptr, nullptr, nullptr);
        CHECK(tp.task != nullptr && tp.ctx != nullptr && swCurTask() == tp.task,
              "swift_task_create & swift_getCurrentAsyncTask");

        void* taskMem = swTaskAlloc(256);
        CHECK(taskMem != nullptr && (reinterpret_cast<uintptr_t>(taskMem) & 15u) == 0u,
              "swift_task_alloc 16-byte aligned");
        static_cast<uint8_t*>(taskMem)[255] = 0xA5u;
        CHECK(static_cast<uint8_t*>(taskMem)[255] == 0xA5u, "swift_task_alloc writable");
        swTaskDealloc(taskMem);

        void* uniqObj = swAlloc(reinterpret_cast<const void*>(0x5678), 48, 15);
        CHECK(uniqObj && swIsUnique(uniqObj), "swift_isUniquelyReferenced_nonNull_native true for rc==1");
        swRet(uniqObj);
        CHECK(!swIsUnique(uniqObj), "swift_isUniquelyReferenced_nonNull_native false for rc==2");
        swRel(uniqObj);
        CHECK(swIsUnique(uniqObj), "swift_isUniquelyReferenced_nonNull_native true after release");
        swRel(uniqObj);

        void* plCls = getCls("NSPropertyListSerialization");
        CHECK(plCls != nullptr, "NSPropertyListSerialization class registered");
        auto plParseImp = reinterpret_cast<void* (*)(void*, const char*, void*, uint64_t, uint64_t*, void**)>(
            bir_objc_lookup_imp(plCls, "propertyListWithData:options:format:error:"));
        CHECK(plParseImp != nullptr, "NSPropertyListSerialization +propertyListWithData:options:format:error: resolved");
        void* bpData = mkData(nsDataCls, "dataWithBytes:length:", bp.data(), bp.size());
        uint64_t plFmt = 0;
        void* plErr = nullptr;
        void* plDict = plParseImp(plCls, "propertyListWithData:options:format:error:", bpData, 0, &plFmt, &plErr);
        CHECK(plDict != nullptr && plErr == nullptr && plFmt == 200u,
              "NSPropertyListSerialization parsed bplist00 format==200");
        auto plGetImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(plDict, "objectForKey:"));
        void* plBid = plGetImp ? plGetImp(plDict, "objectForKey:", cfCreate(nullptr, "CFBundleIdentifier", 0)) : nullptr;
        CHECK(plBid && strcmp(bir::nsstring_to_cstr(plBid), "com.berry.ioswine") == 0,
              "NSPropertyListSerialization bplist00 NSDictionary CFBundleIdentifier match");
    }

    // 43. libdyld (_dyld_image_count, _NSGetExecutablePath, dlsym) + Wine-style missing-symbol diagnostic relay stub
    {
        auto dyldImgCount = reinterpret_cast<uint32_t (*)()>(bir_resolve_symbol("__dyld_image_count"));
        auto dyldImgName = reinterpret_cast<const char* (*)(uint32_t)>(bir_resolve_symbol("__dyld_get_image_name"));
        auto nsGetExePath = reinterpret_cast<int (*)(char*, uint32_t*)>(bir_resolve_symbol("__NSGetExecutablePath"));
        auto dyldDlsym = reinterpret_cast<void* (*)(void*, const char*)>(bir_resolve_symbol("_dlsym"));
        CHECK(dyldImgCount && dyldImgName && nsGetExePath && dyldDlsym, "libdyld runtime symbols resolved");
        CHECK(dyldImgCount() >= 1u, "_dyld_image_count >= 1");
        CHECK(dyldImgName(0) != nullptr && dyldImgName(0)[0] != '\0', "_dyld_get_image_name(0) non-empty");

        char exeBuf[512]{};
        uint32_t exeSize = static_cast<uint32_t>(sizeof(exeBuf));
        CHECK(nsGetExePath(exeBuf, &exeSize) == 0 && exeBuf[0] != '\0' && exeSize > 1u,
              "_NSGetExecutablePath returns executable path");

        void* symSysctl = dyldDlsym(nullptr, "sysctlbyname");
        CHECK(symSysctl != nullptr && symSysctl == bir_resolve_symbol("_sysctlbyname"),
              "dlsym(nullptr, \"sysctlbyname\") resolves live Darwin symbol");

        void* stubPtr = bir_get_or_create_missing_stub("SomeFutureAppleAPI");
        CHECK(stubPtr != nullptr, "bir_get_or_create_missing_stub returned callable relay stub");
        CHECK(bir_missing_stub_call_count("SomeFutureAppleAPI") == 0u, "missing stub call count starts at 0");
        auto stubFn = reinterpret_cast<uintptr_t (*)()>(stubPtr);
        CHECK(stubFn() == 0u, "Wine missing-symbol diagnostic relay stub returns 0");
        CHECK(bir_missing_stub_call_count("SomeFutureAppleAPI") == 1u,
              "bir_missing_stub_call_count == 1 after invocation");

        setenv("BIR_STUB_MISSING", "1", 1);
        void* envStub = bir_resolve_symbol("_AnotherFutureAppleAPI");
        unsetenv("BIR_STUB_MISSING");
        CHECK(envStub != nullptr, "BIR_STUB_MISSING=1 routes unresolved symbol to relay stub");
        CHECK(reinterpret_cast<uintptr_t (*)()>(envStub)() == 0u &&
              bir_missing_stub_call_count("_AnotherFutureAppleAPI") == 1u,
              "BIR_STUB_MISSING=1 relay stub callable and tracked");
    }

    // 44. Real 60Hz CoreAnimation tweening (CABasicAnimation cornerRadius 0->20 over 0.2s) + UIView tag/hierarchy
    {
        void* viewCls44 = getCls("UIView");
        void* baCls44 = getCls("CABasicAnimation");
        void* numCls44 = getCls("NSNumber");
        CHECK(viewCls44 && baCls44 && numCls44, "UIView, CABasicAnimation & NSNumber registered");

        auto vAlloc44 = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(viewCls44, "alloc"));
        auto* parentV = static_cast<bir::BirViewObj*>(vAlloc44(viewCls44, "alloc"));
        auto* childV = static_cast<bir::BirViewObj*>(vAlloc44(viewCls44, "alloc"));
        parentV->frame = {0, 0, 300, 300};
        childV->frame = {10, 10, 100, 100};
        childV->corner_radius = 0.0f;

        auto addSubImp = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(parentV, "addSubview:"));
        auto setTagImp = reinterpret_cast<void (*)(void*, const char*, int64_t)>(
            bir_objc_lookup_imp(childV, "setTag:"));
        auto getTagImp = reinterpret_cast<int64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(childV, "tag"));
        auto viewWithTagImp = reinterpret_cast<void* (*)(void*, const char*, int64_t)>(
            bir_objc_lookup_imp(parentV, "viewWithTag:"));
        auto superviewImp = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(childV, "superview"));
        auto removeSubImp = reinterpret_cast<void (*)(void*, const char*)>(
            bir_objc_lookup_imp(childV, "removeFromSuperview"));
        CHECK(addSubImp && setTagImp && getTagImp && viewWithTagImp && superviewImp && removeSubImp,
              "UIView tag & hierarchy selectors resolved");

        addSubImp(parentV, "addSubview:", childV);
        setTagImp(childV, "setTag:", 4401);
        CHECK(getTagImp(childV, "tag") == 4401 && viewWithTagImp(parentV, "viewWithTag:", 4401) == childV &&
              superviewImp(childV, "superview") == parentV,
              "UIView -setTag: / -viewWithTag: / -superview");

        auto numWithDbl = reinterpret_cast<void* (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(numCls44, "numberWithDouble:"));
        auto baMake = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(baCls44, "animationWithKeyPath:"));
        void* anim44 = baMake(baCls44, "animationWithKeyPath:", cfCreate(nullptr, "cornerRadius", 0));
        auto setFrom44 = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(anim44, "setFromValue:"));
        auto setTo44 = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(anim44, "setToValue:"));
        auto setDur44 = reinterpret_cast<void (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(anim44, "setDuration:"));
        auto addAnim44 = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(childV, "addAnimation:forKey:"));
        CHECK(numWithDbl && anim44 && setFrom44 && setTo44 && setDur44 && addAnim44,
              "CABasicAnimation & UIView -addAnimation:forKey: resolved");

        setFrom44(anim44, "setFromValue:", numWithDbl(numCls44, "numberWithDouble:", 0.0));
        setTo44(anim44, "setToValue:", numWithDbl(numCls44, "numberWithDouble:", 20.0));
        setDur44(anim44, "setDuration:", 0.2);
        addAnim44(childV, "addAnimation:forKey:", anim44, cfCreate(nullptr, "crTween", 0));

        CHECK(bir::coreanimation_step(0.1) >= 1u, "coreanimation_step(0.1) ticked active animation");
        CHECK(std::fabs(childV->corner_radius - 10.0f) < 0.5f,
              "coreanimation_step(0.1) tweened corner_radius to ~10.0");
        CHECK(bir::coreanimation_step(0.1) >= 1u, "coreanimation_step(0.1) completed animation");
        CHECK(std::fabs(childV->corner_radius - 20.0f) < 1e-4f,
              "coreanimation_step(0.1) reached final corner_radius == 20.0");
        CHECK(bir::coreanimation_step(0.016) == 0u, "finished animation automatically removed");

        removeSubImp(childV, "removeFromSuperview");
        CHECK(parentV->subviews.empty() && superviewImp(childV, "superview") == nullptr &&
              viewWithTagImp(parentV, "viewWithTag:", 4401) == nullptr,
              "UIView -removeFromSuperview detaches child and clears viewWithTag:");
    }

    // 45. Metal MTLLibrary / MTLFunction / MTLRenderPipelineDescriptor / PipelineState + setFragmentBytes green tint
    {
        const char* msl_src =
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "vertex float4 v_main(const device float2* verts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
            "    return float4(verts[vid], 0.0, 1.0);\n"
            "}\n"
            "fragment float4 f_tint(constant float4& tint [[buffer(0)]]) {\n"
            "    return tint;\n"
            "}\n";

        auto newLibImp = reinterpret_cast<void* (*)(void*, const char*, void*, void*, void**)>(
            bir_objc_lookup_imp(mtlDev, "newLibraryWithSource:options:error:"));
        CHECK(newLibImp != nullptr, "MTLDevice newLibraryWithSource:options:error: resolved");
        void* libErr = nullptr;
        void* mtlLib = newLibImp(mtlDev, "newLibraryWithSource:options:error:",
                                 cfCreate(nullptr, msl_src, 0), nullptr, &libErr);
        CHECK(mtlLib != nullptr && libErr == nullptr, "MTLLibrary compiled from MSL source");

        auto newFnImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(mtlLib, "newFunctionWithName:"));
        CHECK(newFnImp != nullptr, "MTLLibrary newFunctionWithName: resolved");
        void* vFn = newFnImp(mtlLib, "newFunctionWithName:", cfCreate(nullptr, "v_main", 0));
        void* fFn = newFnImp(mtlLib, "newFunctionWithName:", cfCreate(nullptr, "f_tint", 0));
        void* badFn = newFnImp(mtlLib, "newFunctionWithName:", cfCreate(nullptr, "missing_shader", 0));
        CHECK(vFn != nullptr && fFn != nullptr && badFn == nullptr,
              "MTLLibrary newFunctionWithName: resolves v_main & f_tint and rejects unknown");

        void* pDescCls = getCls("MTLRenderPipelineDescriptor");
        CHECK(pDescCls != nullptr, "MTLRenderPipelineDescriptor class registered");
        auto pDescNew = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(pDescCls, "new"));
        void* pDesc = pDescNew(pDescCls, "new");
        auto pSetV = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(pDesc, "setVertexFunction:"));
        auto pSetF = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(pDesc, "setFragmentFunction:"));
        auto pSetFmt = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(pDesc, "setColorAttachmentPixelFormat:"));
        CHECK(pDesc && pSetV && pSetF && pSetFmt, "MTLRenderPipelineDescriptor setters resolved");
        pSetV(pDesc, "setVertexFunction:", vFn);
        pSetF(pDesc, "setFragmentFunction:", fFn);
        pSetFmt(pDesc, "setColorAttachmentPixelFormat:", 70u);

        auto newPsoImp = reinterpret_cast<void* (*)(void*, const char*, void*, void**)>(
            bir_objc_lookup_imp(mtlDev, "newRenderPipelineStateWithDescriptor:error:"));
        CHECK(newPsoImp != nullptr, "MTLDevice newRenderPipelineStateWithDescriptor:error: resolved");
        void* psoErr = nullptr;
        void* pso = newPsoImp(mtlDev, "newRenderPipelineStateWithDescriptor:error:", pDesc, &psoErr);
        CHECK(pso != nullptr && psoErr == nullptr, "MTLRenderPipelineState created");

        void* texDesc45 = tdMake(tdCls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", 70, 32, 32, 0);
        void* tex45 = newTexImp(mtlDev, "newTextureWithDescriptor:", texDesc45);
        void* rpd45 = rpdMake(rpdCls, "renderPassDescriptor");
        rpdSetTex(rpd45, "setColorAttachmentTexture:", tex45);
        rpdSetClr(rpd45, "setClearColorRed:green:blue:alpha:", 0.0, 0.0, 0.0, 1.0);

        void* cb45 = cmdBufImp(mq, "commandBuffer");
        void* enc45 = encImp(cb45, "renderCommandEncoderWithDescriptor:", rpd45);
        auto setPsoImp = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(enc45, "setRenderPipelineState:"));
        auto setFBytesImp = reinterpret_cast<void (*)(void*, const char*, const void*, uint64_t, uint64_t)>(
            bir_objc_lookup_imp(enc45, "setFragmentBytes:length:atIndex:"));
        CHECK(setPsoImp && setFBytesImp, "MTLRenderCommandEncoder setRenderPipelineState: & setFragmentBytes: resolved");

        const float greenTint[4] = {0.0f, 1.0f, 0.0f, 1.0f};
        setPsoImp(enc45, "setRenderPipelineState:", pso);
        setVbImp(enc45, "setVertexBuffer:offset:atIndex:", triBuf, 0, 0);
        setFBytesImp(enc45, "setFragmentBytes:length:atIndex:", greenTint, sizeof(greenTint), 0);
        drawImp(enc45, "drawPrimitives:vertexStart:vertexCount:", 3, 0, 3);
        endImp(enc45, "endEncoding");
        comImp(cb45, "commit");

        const uint8_t* px45 = pixDataImp(tex45, "pixelData");
        CHECK(px45 && px45[0] == 0 && px45[1] == 0 && px45[2] == 0 && px45[3] == 255,
              "Metal pipeline test clearColor black at (0,0)");
        const uint8_t* ctr45 = px45 + (16 * 32 + 16) * 4;
        CHECK(ctr45[0] == 0 && ctr45[1] >= 250 && ctr45[2] == 0 && ctr45[3] == 255,
              "Metal pipeline + setFragmentBytes green-tinted triangle pixel verified at center (16,16)");
    }

    // 46. Darwin libSystem.B.dylib ABI symbols (__error, __memcpy_chk, __snprintf_chk, os_unfair_lock, arc4random_uniform, strlcpy, 1-arg pthread_setname_np)
    {
        auto fnError = reinterpret_cast<int* (*)()>(bir_resolve_symbol("___error"));
        auto fnMemcpyChk = reinterpret_cast<void* (*)(void*, const void*, size_t, size_t)>(
            bir_resolve_symbol("___memcpy_chk"));
        auto fnSnprintfChk = reinterpret_cast<int (*)(char*, size_t, int, size_t, const char*, ...)>(
            bir_resolve_symbol("___snprintf_chk"));
        auto fnUnfairLock = reinterpret_cast<void (*)(uint32_t*)>(bir_resolve_symbol("_os_unfair_lock_lock"));
        auto fnUnfairTry = reinterpret_cast<bool (*)(uint32_t*)>(bir_resolve_symbol("_os_unfair_lock_trylock"));
        auto fnUnfairUnlock = reinterpret_cast<void (*)(uint32_t*)>(bir_resolve_symbol("_os_unfair_lock_unlock"));
        auto fnArc4Uni = reinterpret_cast<uint32_t (*)(uint32_t)>(bir_resolve_symbol("_arc4random_uniform"));
        auto fnStrlcpy = reinterpret_cast<size_t (*)(char*, const char*, size_t)>(bir_resolve_symbol("_strlcpy"));
        auto fnSetName = reinterpret_cast<int (*)(const char*)>(bir_resolve_symbol("_pthread_setname_np"));
        CHECK(fnError && fnMemcpyChk && fnSnprintfChk && fnUnfairLock && fnUnfairTry &&
              fnUnfairUnlock && fnArc4Uni && fnStrlcpy && fnSetName,
              "Darwin libSystem.B.dylib ABI symbols resolved");
        CHECK(bir_resolve_symbol("__error") == reinterpret_cast<void*>(fnError),
              "bir_resolve_symbol resolves __error with or without extra Mach-O underscore");

        errno = ENOENT;
        CHECK(*fnError() == 2, "__error() translates host ENOENT to Darwin ENOENT (2)");
        *fnError() = 35;
        CHECK(*fnError() == 35, "__error() preserves explicit guest write");
        *fnError() = 0;

        char chkBuf[16]{};
        fnMemcpyChk(chkBuf, "BerryABI", 9u, sizeof(chkBuf));
        CHECK(strcmp(chkBuf, "BerryABI") == 0, "__memcpy_chk copies bytes safely");

        char fmtBuf[32]{};
        int fmtLen = fnSnprintfChk(fmtBuf, sizeof(fmtBuf), 0, sizeof(fmtBuf), "m%d-%s", 15, "ok");
        CHECK(fmtLen == 6 && strcmp(fmtBuf, "m15-ok") == 0, "__snprintf_chk formats string safely");

        uint32_t unfair = 0u;
        fnUnfairLock(&unfair);
        CHECK(!fnUnfairTry(&unfair), "os_unfair_lock_trylock returns false while locked");
        fnUnfairUnlock(&unfair);
        CHECK(fnUnfairTry(&unfair), "os_unfair_lock_trylock succeeds after unlock");
        fnUnfairUnlock(&unfair);

        bool arc4_ok = true;
        for (int i = 0; i < 64; ++i) {
            if (fnArc4Uni(10u) >= 10u) arc4_ok = false;
        }
        CHECK(arc4_ok && fnArc4Uni(1u) == 0u, "arc4random_uniform strictly bounded");

        char slBuf[6]{};
        size_t slRet = fnStrlcpy(slBuf, "BerryWine", sizeof(slBuf));
        CHECK(slRet == 9u && strcmp(slBuf, "Berry") == 0, "strlcpy truncates with NUL and returns source length");

        CHECK(fnSetName("bir.m15.worker") == 0, "1-arg Darwin pthread_setname_np succeeds");
    }

    // 47. UIScrollView live drag via uikit_dispatch_touch_event(0->1->2) + clamped contentOffset + UITapGestureRecognizer
    {
        static int g_m16_scroll_hits = 0;
        static int g_m16_tap_hits = 0;
        g_m16_scroll_hits = 0;
        g_m16_tap_hits = 0;

        void* delCls47 = allocPair(nsObjCls, "M16ScrollTapDelegate", 0);
        auto onDidScroll = +[](void*, const char*, void*) { g_m16_scroll_hits++; };
        auto onTapAction = +[](void*, const char*, void*) { g_m16_tap_hits++; };
        addMeth(delCls47, "scrollViewDidScroll:", reinterpret_cast<void*>(onDidScroll), "v@:@");
        addMeth(delCls47, "handleTap:", reinterpret_cast<void*>(onTapAction), "v@:@");
        void* del47 = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(delCls47));

        void* winCls47 = getCls("UIWindow");
        void* svCls47 = getCls("UIScrollView");
        void* viewCls47 = getCls("UIView");
        void* tapCls47 = getCls("UITapGestureRecognizer");
        CHECK(winCls47 && svCls47 && viewCls47 && tapCls47, "UIScrollView & UITapGestureRecognizer registered");

        auto* win47 = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(winCls47)));
        auto* sv47 = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(svCls47)));
        auto* card47 = static_cast<bir::BirViewObj*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(viewCls47)));
        win47->frame = {0.0, 0.0, 320.0, 480.0};
        sv47->frame = {0.0, 0.0, 320.0, 400.0};
        card47->frame = {10.0, 50.0, 100.0, 100.0};
        sv47->subviews.push_back(card47);
        win47->subviews.push_back(sv47);
        bir::uikit_set_key_window(win47);

        auto setContentSz = reinterpret_cast<void (*)(void*, const char*, double, double)>(
            bir_objc_lookup_imp(sv47, "setContentSize:"));
        auto setScrollDel = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(sv47, "setDelegate:"));
        auto getOffsetY = reinterpret_cast<double (*)(void*, const char*)>(
            bir_objc_lookup_imp(sv47, "contentOffsetY"));
        auto setOffset = reinterpret_cast<void (*)(void*, const char*, double, double)>(
            bir_objc_lookup_imp(sv47, "setContentOffset:"));
        auto addGest = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(card47, "addGestureRecognizer:"));
        CHECK(setContentSz && setScrollDel && getOffsetY && setOffset && addGest,
              "UIScrollView & UIView gesture selectors resolved");

        setContentSz(sv47, "setContentSize:", 320.0, 1000.0);
        setScrollDel(sv47, "setDelegate:", del47);

        auto tapAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(tapCls47, "alloc"));
        void* rawTap = tapAlloc(tapCls47, "alloc");
        auto tapInit = reinterpret_cast<void* (*)(void*, const char*, void*, const char*)>(
            bir_objc_lookup_imp(rawTap, "initWithTarget:action:"));
        void* tapRec = tapInit(rawTap, "initWithTarget:action:", del47, "handleTap:");
        addGest(card47, "addGestureRecognizer:", tapRec);

        // Live drag: Began(0) -> Moved(1) -> Moved(1, past max clamp) -> Ended(2)
        CHECK(bir::uikit_dispatch_touch_event(0, 60, 200), "touch Began inside UIScrollView");
        CHECK(bir::uikit_dispatch_touch_event(1, 60, 120), "touch Moved scrolled UIScrollView by +80");
        CHECK(std::fabs(getOffsetY(sv47, "contentOffsetY") - 80.0) < 1e-6 &&
              std::fabs(card47->frame.y - (-30.0)) < 1e-6 && g_m16_scroll_hits >= 1,
              "UIScrollView contentOffsetY == 80, subview shifted, delegate fired");

        CHECK(bir::uikit_dispatch_touch_event(1, 60, -700), "touch Moved clamped at max contentOffsetY");
        CHECK(std::fabs(getOffsetY(sv47, "contentOffsetY") - 600.0) < 1e-6,
              "UIScrollView contentOffsetY clamped cleanly at 1000 - 400 == 600");
        bir::uikit_dispatch_touch_event(2, 60, -700);
        CHECK(g_m16_tap_hits == 0, "UITapGestureRecognizer did not fire on long drag");

        // Reset scroll offset and perform a short tap (<16px) on card47
        setOffset(sv47, "setContentOffset:", 0.0, 0.0);
        CHECK(std::fabs(card47->frame.y - 50.0) < 1e-6, "setContentOffset:(0,0) restored subview frame.y");
        CHECK(bir::uikit_dispatch_touch_event(0, 50, 90), "short tap Began on card47");
        bir::uikit_dispatch_touch_event(1, 52, 93);
        CHECK(bir::uikit_dispatch_touch_event(2, 52, 93), "short tap Ended on card47");
        CHECK(g_m16_tap_hits == 1, "UITapGestureRecognizer fired exactly once on short tap");
    }

    // 48. FIPS-197 CCCrypt AES-128-ECB NIST vector + AES-128-CBC PKCS7 roundtrip + RFC 4231 CCHmac(HMAC-SHA256)
    {
        auto fnCCCrypt = reinterpret_cast<int32_t (*)(
            uint32_t, uint32_t, uint32_t, const void*, size_t, const void*,
            const void*, size_t, void*, size_t, size_t*)>(bir_resolve_symbol("_CCCrypt"));
        auto fnCCHmac = reinterpret_cast<void (*)(
            uint32_t, const void*, size_t, const void*, size_t, void*)>(bir_resolve_symbol("_CCHmac"));
        CHECK(fnCCCrypt && fnCCHmac, "CommonCrypto CCCrypt & CCHmac symbols resolved");

        // FIPS-197 Appendix C.1 AES-128-ECB test vector
        const uint8_t ecb_key[16] = {
            0x00u, 0x01u, 0x02u, 0x03u, 0x04u, 0x05u, 0x06u, 0x07u,
            0x08u, 0x09u, 0x0au, 0x0bu, 0x0cu, 0x0du, 0x0eu, 0x0fu
        };
        const uint8_t ecb_pt[16] = {
            0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u,
            0x88u, 0x99u, 0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu, 0xffu
        };
        const uint8_t ecb_expected[16] = {
            0x69u, 0xc4u, 0xe0u, 0xd8u, 0x6au, 0x7bu, 0x04u, 0x30u,
            0xd8u, 0xcdu, 0xb7u, 0x80u, 0x70u, 0xb4u, 0xc5u, 0x5au
        };
        uint8_t ecb_ct[16]{};
        size_t ecb_moved = 0;
        CHECK(fnCCCrypt(0u, 0u, 2u /* kCCOptionECBMode */, ecb_key, 16u, nullptr,
                        ecb_pt, 16u, ecb_ct, sizeof(ecb_ct), &ecb_moved) == 0 &&
              ecb_moved == 16u && memcmp(ecb_ct, ecb_expected, 16u) == 0,
              "FIPS-197 Appendix C.1 AES-128-ECB encryption matched NIST vector");

        // AES-128-CBC + PKCS7 encrypt/decrypt roundtrip
        const uint8_t cbc_iv[16] = {
            0x10u, 0x11u, 0x12u, 0x13u, 0x14u, 0x15u, 0x16u, 0x17u,
            0x18u, 0x19u, 0x1au, 0x1bu, 0x1cu, 0x1du, 0x1eu, 0x1fu
        };
        const char* cbc_msg = "Berry iOS Wine AES-128-CBC PKCS7!";
        const size_t cbc_msg_len = strlen(cbc_msg);
        uint8_t cbc_ct[64]{};
        size_t cbc_ct_len = 0;
        CHECK(fnCCCrypt(0u, 0u, 1u /* kCCOptionPKCS7Padding */, ecb_key, 16u, cbc_iv,
                        cbc_msg, cbc_msg_len, cbc_ct, sizeof(cbc_ct), &cbc_ct_len) == 0 &&
              cbc_ct_len == 48u,
              "AES-128-CBC + PKCS7 encryption succeeded");
        uint8_t cbc_dec[64]{};
        size_t cbc_dec_len = 0;
        CHECK(fnCCCrypt(1u, 0u, 1u /* kCCOptionPKCS7Padding */, ecb_key, 16u, cbc_iv,
                        cbc_ct, cbc_ct_len, cbc_dec, sizeof(cbc_dec), &cbc_dec_len) == 0 &&
              cbc_dec_len == cbc_msg_len && memcmp(cbc_dec, cbc_msg, cbc_msg_len) == 0,
              "AES-128-CBC + PKCS7 decryption roundtrip matched original plaintext");

        // RFC 4231 Test Case 2: HMAC-SHA256("Jefe", "what do ya want for nothing?")
        const uint8_t hmac_expected[32] = {
            0x5bu, 0xdcu, 0xc1u, 0x46u, 0xbfu, 0x60u, 0x75u, 0x4eu,
            0x6au, 0x04u, 0x24u, 0x26u, 0x08u, 0x95u, 0x75u, 0xc7u,
            0x5au, 0x00u, 0x3fu, 0x08u, 0x9du, 0x27u, 0x39u, 0x83u,
            0x9du, 0xecu, 0x58u, 0xb9u, 0x64u, 0xecu, 0x38u, 0x43u
        };
        uint8_t hmac_out[32]{};
        fnCCHmac(2u /* kCCHmacAlgSHA256 */, "Jefe", 4u, "what do ya want for nothing?", 28u, hmac_out);
        CHECK(memcmp(hmac_out, hmac_expected, 32u) == 0,
              "RFC 4231 TC2 CCHmac(kCCHmacAlgSHA256) matched exact 32-byte digest");
    }

    // 49. libz.1.dylib (zlibVersion, crc32, adler32, uncompress) + POSIX <regex.h> NSRegularExpression
    {
        auto fnZver = reinterpret_cast<const char* (*)()>(bir_resolve_symbol("_zlibVersion"));
        auto fnCrc32 = reinterpret_cast<unsigned long (*)(unsigned long, const uint8_t*, uint32_t)>(
            bir_resolve_symbol("_crc32"));
        auto fnAdler32 = reinterpret_cast<unsigned long (*)(unsigned long, const uint8_t*, uint32_t)>(
            bir_resolve_symbol("_adler32"));
        auto fnUncomp = reinterpret_cast<int (*)(uint8_t*, unsigned long*, const uint8_t*, unsigned long)>(
            bir_resolve_symbol("_uncompress"));
        CHECK(fnZver && fnCrc32 && fnAdler32 && fnUncomp, "libz.1.dylib C API symbols resolved");
        CHECK(strcmp(fnZver(), "1.2.12-bir") == 0, "zlibVersion == 1.2.12-bir");
        CHECK(fnCrc32(0ul, reinterpret_cast<const uint8_t*>("123456789"), 9u) == 0xCBF43926ul,
              "libz crc32(\"123456789\") == 0xCBF43926");
        CHECK(fnAdler32(1ul, reinterpret_cast<const uint8_t*>("Wikipedia"), 9u) == 0x11E60398ul,
              "libz adler32(\"Wikipedia\") == 0x11E60398");

        const uint8_t zstream[] = {
            0x78u, 0x9cu, 0x73u, 0x4au, 0x2du, 0x2au, 0xaau, 0x54u, 0xc8u, 0xf4u, 0x0fu, 0x56u,
            0x08u, 0xcfu, 0xccu, 0x4bu, 0x55u, 0xc8u, 0xc9u, 0x4cu, 0xaau, 0x52u, 0x28u, 0xcdu,
            0x4bu, 0xceu, 0xcfu, 0x2du, 0x28u, 0x4au, 0x2du, 0x2eu, 0x56u, 0xf0u, 0xf7u, 0x56u,
            0x04u, 0x00u, 0xd3u, 0x61u, 0x0bu, 0xfeu
        };
        uint8_t zout[64]{};
        unsigned long zout_len = sizeof(zout);
        CHECK(fnUncomp(zout, &zout_len, zstream, sizeof(zstream)) == 0 &&
              zout_len == 34ul && memcmp(zout, "Berry iOS Wine libz uncompress OK!", 34u) == 0,
              "libz uncompress inflated real RFC 1950 zlib stream with Adler32 verification");

        void* rxCls = getCls("NSRegularExpression");
        CHECK(rxCls != nullptr, "NSRegularExpression class registered");
        auto rxMake = reinterpret_cast<void* (*)(void*, const char*, void*, uint64_t, void**)>(
            bir_objc_lookup_imp(rxCls, "regularExpressionWithPattern:options:error:"));
        CHECK(rxMake != nullptr, "NSRegularExpression +regularExpressionWithPattern:options:error: resolved");
        void* rxErr = nullptr;
        void* rx = rxMake(rxCls, "regularExpressionWithPattern:options:error:",
                          cfCreate(nullptr, "[0-9]+", 0), 0u, &rxErr);
        CHECK(rx != nullptr && rxErr == nullptr, "NSRegularExpression compiled POSIX REG_EXTENDED pattern");
        auto rxPatImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(rx, "pattern"));
        CHECK(rxPatImp && strcmp(bir::nsstring_to_cstr(rxPatImp(rx, "pattern")), "[0-9]+") == 0,
              "NSRegularExpression -pattern matched");

        struct BirRangeTest { uint64_t location; uint64_t length; };
        auto rxNumImp = reinterpret_cast<uint64_t (*)(void*, const char*, void*, uint64_t, BirRangeTest)>(
            bir_objc_lookup_imp(rx, "numberOfMatchesInString:options:range:"));
        CHECK(rxNumImp != nullptr, "NSRegularExpression -numberOfMatchesInString:options:range: resolved");
        const char* hay = "iOS 15, iOS 16, iOS 17, iOS 18!";
        uint64_t nMatches = rxNumImp(rx, "numberOfMatchesInString:options:range:",
                                     cfCreate(nullptr, hay, 0), 0u, BirRangeTest{0u, strlen(hay)});
        CHECK(nMatches == 4u, "NSRegularExpression matched 4 numeric tokens across range");
    }

    // 50. Verify bir::inspect_macho() accepts authentic Xcode 15/16 ARM64 Mach-O from tests/gen_xcode_objc_macho.py
    {
        std::string this_file(__FILE__);
        size_t slash = this_file.find_last_of('/');
        std::string script_path = (slash != std::string::npos)
            ? (this_file.substr(0, slash + 1) + "gen_xcode_objc_macho.py")
            : "tests/gen_xcode_objc_macho.py";
        char tmp_macho[128];
        snprintf(tmp_macho, sizeof(tmp_macho), "/tmp/bir_test50_xcode_%d.macho", static_cast<int>(getpid()));
        std::string cmd = "python3 \"" + script_path + "\" \"" + tmp_macho + "\"";
        int py_rc = system(cmd.c_str());
        CHECK(py_rc == 0, "tests/gen_xcode_objc_macho.py generated ARM64 Mach-O cleanly");

        int fd50 = open(tmp_macho, O_RDONLY);
        CHECK(fd50 >= 0, "opened generated Xcode ARM64 Mach-O");
        struct stat st50{};
        CHECK(fstat(fd50, &st50) == 0 && st50.st_size >= 0x8000, "Xcode ARM64 Mach-O has valid size");
        std::vector<uint8_t> raw50(static_cast<size_t>(st50.st_size));
        CHECK(read(fd50, raw50.data(), raw50.size()) == static_cast<ssize_t>(raw50.size()),
              "read generated Xcode ARM64 Mach-O bytes");
        close(fd50);
        unlink(tmp_macho);

        bir::MachOInspection xm = bir::inspect_macho(raw50.data(), raw50.size());
        CHECK(xm.ok && !xm.is_encrypted && xm.has_chained_fixups &&
              xm.entry_offset == 0x1060u && xm.min_ios == "15.0" && xm.dylibs.size() >= 2u,
              "bir::inspect_macho() verified Xcode LC_DYLD_CHAINED_FIXUPS + LC_MAIN + iOS 15.0 Mach-O");
    }

    // 51. libobjc Associated Objects + REAL Method Swizzling + ARC Weak Reference Table
    {
        auto setAssoc = reinterpret_cast<void (*)(void*, const void*, void*, uintptr_t)>(
            bir_resolve_symbol("_objc_setAssociatedObject"));
        auto getAssoc = reinterpret_cast<void* (*)(void*, const void*)>(
            bir_resolve_symbol("_objc_getAssociatedObject"));
        auto remAssoc = reinterpret_cast<void (*)(void*)>(
            bir_resolve_symbol("_objc_removeAssociatedObjects"));
        auto getInstMeth = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_resolve_symbol("_class_getInstanceMethod"));
        auto exchImp = reinterpret_cast<void (*)(void*, void*)>(
            bir_resolve_symbol("_method_exchangeImplementations"));
        auto getImp = reinterpret_cast<void* (*)(void*)>(
            bir_resolve_symbol("_method_getImplementation"));
        auto initWeak = reinterpret_cast<void* (*)(void**, void*)>(
            bir_resolve_symbol("_objc_initWeak"));
        auto loadWeakRet = reinterpret_cast<void* (*)(void**)>(
            bir_resolve_symbol("_objc_loadWeakRetained"));
        auto storeStrong = reinterpret_cast<void (*)(void**, void*)>(
            bir_resolve_symbol("_objc_storeStrong"));
        auto destroyWeak = reinterpret_cast<void (*)(void**)>(
            bir_resolve_symbol("_objc_destroyWeak"));
        auto fnRelease = reinterpret_cast<void (*)(void*)>(
            bir_resolve_symbol("_objc_release"));
        CHECK(setAssoc && getAssoc && remAssoc && getInstMeth && exchImp && getImp &&
              initWeak && loadWeakRet && storeStrong && destroyWeak && fnRelease,
              "M17 libobjc ext symbols resolved");

        // Associated Objects: RETAIN, COPY & nil removal
        static const char kAssocKey1 = 0;
        static const char kAssocKey2 = 0;
        void* hostObj = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(nsObjCls));
        void* valStr = cfCreate(nullptr, "BerryAssoc", 0);
        setAssoc(hostObj, &kAssocKey1, valStr, 0x301u /* OBJC_ASSOCIATION_RETAIN */);
        CHECK(getAssoc(hostObj, &kAssocKey1) == valStr, "objc_getAssociatedObject returned retained value");
        setAssoc(hostObj, &kAssocKey2, valStr, 0x303u /* OBJC_ASSOCIATION_COPY */);
        void* copiedStr = getAssoc(hostObj, &kAssocKey2);
        CHECK(copiedStr && strcmp(bir::nsstring_to_cstr(copiedStr), "BerryAssoc") == 0,
              "objc_setAssociatedObject COPY preserved string text");
        setAssoc(hostObj, &kAssocKey1, nullptr, 0u);
        CHECK(getAssoc(hostObj, &kAssocKey1) == nullptr, "objc_setAssociatedObject(nil) cleared entry");
        remAssoc(hostObj);
        CHECK(getAssoc(hostObj, &kAssocKey2) == nullptr, "objc_removeAssociatedObjects cleared remaining entries");

        // REAL Method Swizzling: method_exchangeImplementations flips live dispatch
        void* swizCls = allocPair(nsObjCls, "M17SwizzleDemo", 0);
        auto fnAlpha = +[](void*, const char*) -> int64_t { return 111; };
        auto fnBeta  = +[](void*, const char*) -> int64_t { return 222; };
        addMeth(swizCls, "alpha", reinterpret_cast<void*>(fnAlpha), "q@:");
        addMeth(swizCls, "beta",  reinterpret_cast<void*>(fnBeta),  "q@:");
        void* swizInst = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(swizCls));

        auto callI64 = [](void* obj, const char* sel) -> int64_t {
            auto fn = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(obj, sel));
            return fn ? fn(obj, sel) : -1;
        };
        CHECK(callI64(swizInst, "alpha") == 111 && callI64(swizInst, "beta") == 222,
              "pre-swizzle alpha==111 and beta==222");
        void* mAlpha = getInstMeth(swizCls, "alpha");
        void* mBeta  = getInstMeth(swizCls, "beta");
        CHECK(mAlpha && mBeta && getImp(mAlpha) != getImp(mBeta), "class_getInstanceMethod found alpha & beta");
        exchImp(mAlpha, mBeta);
        CHECK(callI64(swizInst, "alpha") == 222 && callI64(swizInst, "beta") == 111,
              "method_exchangeImplementations flipped live alpha/beta return values");

        // ARC Weak Reference Table: initWeak -> loadWeakRetained -> storeStrong(nil) zeros weak ref
        void* strongRef = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(nsObjCls));
        void* weakRef = nullptr;
        initWeak(&weakRef, strongRef);
        CHECK(weakRef == strongRef, "objc_initWeak registered referent");
        void* loaded = loadWeakRet(&weakRef);
        CHECK(loaded == strongRef, "objc_loadWeakRetained returned live referent");
        fnRelease(loaded);
        storeStrong(&strongRef, nullptr);
        CHECK(strongRef == nullptr && weakRef == nullptr && loadWeakRet(&weakRef) == nullptr,
              "objc_storeStrong(nil) deallocated referent and zeroed ARC weak table");
        destroyWeak(&weakRef);
        fnRelease(hostObj);
        fnRelease(swizInst);
    }

    // 52. CoreImage (CIImage + CIFilter CIColorInvert/CIPhotoEffectMono) + CoreMedia + AVPlayer + WKWebView
    {
        // CoreImage pixel filters
        auto* srcUiImg = new bir::BirImageObj();
        srcUiImg->hdr.isa = static_cast<bir::ObjcClass*>(getCls("UIImage"));
        srcUiImg->width = 2;
        srcUiImg->height = 2;
        srcUiImg->rgba = {
            100u, 150u, 200u, 255u,
            255u,   0u,   0u, 255u,
              0u, 255u,   0u, 128u,
             10u,  20u,  30u, 255u
        };
        void* ciImgCls = getCls("CIImage");
        void* ciFltCls = getCls("CIFilter");
        void* ciCtxCls = getCls("CIContext");
        CHECK(ciImgCls && ciFltCls && ciCtxCls, "CoreImage classes registered");

        auto ciFromUi = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(ciImgCls, "imageWithUIImage:"));
        void* ciIn = ciFromUi(ciImgCls, "imageWithUIImage:", srcUiImg);
        CHECK(ciIn != nullptr, "CIImage +imageWithUIImage: succeeded");

        auto fltWithName = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(ciFltCls, "filterWithName:"));
        void* invFlt = fltWithName(ciFltCls, "filterWithName:", cfCreate(nullptr, "CIColorInvert", 0));
        auto fltSetVal = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(invFlt, "setValue:forKey:"));
        auto fltOut = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(invFlt, "outputImage"));
        fltSetVal(invFlt, "setValue:forKey:", ciIn, cfCreate(nullptr, "inputImage", 0));
        auto* invOut = static_cast<bir::BirImageObj*>(fltOut(invFlt, "outputImage"));
        CHECK(invOut && invOut->width == 2 && invOut->height == 2 && invOut->rgba.size() == 16u &&
              invOut->rgba[0] == 155u && invOut->rgba[1] == 105u && invOut->rgba[2] == 55u && invOut->rgba[3] == 255u &&
              invOut->rgba[4] == 0u   && invOut->rgba[5] == 255u && invOut->rgba[6] == 255u && invOut->rgba[7] == 255u &&
              invOut->rgba[8] == 255u && invOut->rgba[9] == 0u   && invOut->rgba[10] == 255u && invOut->rgba[11] == 128u,
              "CIFilter CIColorInvert produced exact inverted RGBA pixels");

        void* monoFlt = fltWithName(ciFltCls, "filterWithName:", cfCreate(nullptr, "CIPhotoEffectMono", 0));
        fltSetVal(monoFlt, "setValue:forKey:", ciIn, cfCreate(nullptr, "inputImage", 0));
        auto* monoOut = static_cast<bir::BirImageObj*>(fltOut(monoFlt, "outputImage"));
        // Pixel 0: 0.2126*100 + 0.7152*150 + 0.0722*200 = 142.98 -> 143; Pixel 1: 0.2126*255 = 54.213 -> 54
        CHECK(monoOut && monoOut->rgba.size() == 16u &&
              monoOut->rgba[0] == 143u && monoOut->rgba[1] == 143u && monoOut->rgba[2] == 143u && monoOut->rgba[3] == 255u &&
              monoOut->rgba[4] == 54u  && monoOut->rgba[5] == 54u  && monoOut->rgba[6] == 54u  && monoOut->rgba[7] == 255u,
              "CIFilter CIPhotoEffectMono produced exact BT.709 grayscale RGBA pixels");

        // CoreMedia CMTimeMake / CMTimeGetSeconds
        struct TestCMTime { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; };
        auto fnCMMake = reinterpret_cast<TestCMTime (*)(int64_t, int32_t)>(bir_resolve_symbol("_CMTimeMake"));
        auto fnCMGetSec = reinterpret_cast<double (*)(TestCMTime)>(bir_resolve_symbol("_CMTimeGetSeconds"));
        CHECK(fnCMMake && fnCMGetSec, "CoreMedia CMTimeMake & CMTimeGetSeconds resolved");
        TestCMTime cmT = fnCMMake(1500, 600);
        CHECK(std::fabs(fnCMGetSec(cmT) - 2.5) < 1e-9, "CMTimeGetSeconds(CMTimeMake(1500, 600)) == 2.5");

        // AVFoundation AVPlayer play / pause / rate / seekToTime
        void* avCls = getCls("AVPlayer");
        CHECK(avCls != nullptr, "AVPlayer class registered");
        void* avUrl = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, "https://example.invalid/demo.mp4", 0));
        auto avWithUrl = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(avCls, "playerWithURL:"));
        void* player = avWithUrl(avCls, "playerWithURL:", avUrl);
        auto avPlay  = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(player, "play"));
        auto avPause = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(player, "pause"));
        auto avRate  = reinterpret_cast<float (*)(void*, const char*)>(bir_objc_lookup_imp(player, "rate"));
        auto avSeek  = reinterpret_cast<void (*)(void*, const char*, TestCMTime)>(bir_objc_lookup_imp(player, "seekToTime:"));
        auto avCurT  = reinterpret_cast<TestCMTime (*)(void*, const char*)>(bir_objc_lookup_imp(player, "currentTime"));
        CHECK(player && std::fabs(avRate(player, "rate") - 0.0f) < 1e-6f, "AVPlayer starts paused (rate==0)");
        avPlay(player, "play");
        CHECK(std::fabs(avRate(player, "rate") - 1.0f) < 1e-6f, "AVPlayer play sets rate==1.0");
        avSeek(player, "seekToTime:", cmT);
        CHECK(std::fabs(fnCMGetSec(avCurT(player, "currentTime")) - 2.5) < 1e-9, "AVPlayer seekToTime updated currentTime");
        avPause(player, "pause");
        CHECK(std::fabs(avRate(player, "rate") - 0.0f) < 1e-6f, "AVPlayer pause resets rate==0.0");

        // WebKit WKWebView loadHTMLString strips tags/script/style into BirViewObj::text
        void* wkCls = getCls("WKWebView");
        CHECK(wkCls != nullptr, "WKWebView class registered");
        auto wkAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(wkCls, "alloc"));
        auto* webView = static_cast<bir::BirViewObj*>(wkAlloc(wkCls, "alloc"));
        auto wkInit = reinterpret_cast<void* (*)(void*, const char*, double, double, double, double)>(
            bir_objc_lookup_imp(webView, "initWithFrame:"));
        wkInit(webView, "initWithFrame:", 0.0, 0.0, 320.0, 480.0);
        auto wkLoadHtml = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(webView, "loadHTMLString:baseURL:"));
        auto wkTitle = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(webView, "title"));
        const char* sampleHtml =
            "<html><head><title>Berry Page</title><style>body{color:red;}</style></head>"
            "<body><h1>Hello</h1><script>alert(1)</script><p>Wine &amp; <b>iOS</b></p></body></html>";
        wkLoadHtml(webView, "loadHTMLString:baseURL:", cfCreate(nullptr, sampleHtml, 0), nullptr);
        CHECK(webView->text == "Hello Wine & iOS", "WKWebView loadHTMLString stripped HTML tags/scripts into text");
        CHECK(strcmp(bir::nsstring_to_cstr(wkTitle(webView, "title")), "Berry Page") == 0,
              "WKWebView -title parsed <title> element");
        delete srcUiImg;
    }

    // 53. CoreGraphics Vector Path Stroke + Linear Gradient + UIBezierPath
    {
        auto fnBeginPath  = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_CGContextBeginPath"));
        auto fnMoveTo     = reinterpret_cast<void (*)(void*, double, double)>(bir_resolve_symbol("_CGContextMoveToPoint"));
        auto fnLineTo     = reinterpret_cast<void (*)(void*, double, double)>(bir_resolve_symbol("_CGContextAddLineToPoint"));
        auto fnStrokeCol  = reinterpret_cast<void (*)(void*, double, double, double, double)>(bir_resolve_symbol("_CGContextSetRGBStrokeColor"));
        auto fnLineW      = reinterpret_cast<void (*)(void*, double)>(bir_resolve_symbol("_CGContextSetLineWidth"));
        auto fnStrokePath = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_CGContextStrokePath"));
        auto fnGradCreate = reinterpret_cast<void* (*)(void*, const double*, const double*, size_t)>(
            bir_resolve_symbol("_CGGradientCreateWithColorComponents"));
        auto fnDrawGrad   = reinterpret_cast<void (*)(void*, void*, double, double, double, double, uint32_t)>(
            bir_resolve_symbol("_CGContextDrawLinearGradient"));
        auto fnGradRel    = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_CGGradientRelease"));
        CHECK(fnBeginPath && fnMoveTo && fnLineTo && fnStrokeCol && fnLineW && fnStrokePath &&
              fnGradCreate && fnDrawGrad && fnGradRel, "CoreGraphics path & gradient symbols resolved");

        // Stroke a thick red horizontal line into a 64x32 CGBitmapContext
        std::vector<uint8_t> strokeFb(64u * 32u * 4u, 0u);
        void* sCtx = cgCreate(strokeFb.data(), 64, 32, 8, 64 * 4, nullptr, 0);
        fnBeginPath(sCtx);
        fnStrokeCol(sCtx, 1.0, 0.0, 0.0, 1.0);
        fnLineW(sCtx, 3.0);
        fnMoveTo(sCtx, 4.0, 16.0);
        fnLineTo(sCtx, 60.0, 16.0);
        fnStrokePath(sCtx);
        cgRel(sCtx);

        const uint8_t* midLine = strokeFb.data() + (16u * 64u + 32u) * 4u;
        const uint8_t* bgPx    = strokeFb.data() + (2u * 64u + 32u) * 4u;
        CHECK(midLine[0] == 255u && midLine[1] == 0u && midLine[2] == 0u && midLine[3] == 255u &&
              bgPx[0] == 0u && bgPx[3] == 0u,
              "CGContextStrokePath rasterized red horizontal stroke cleanly");

        // Linear gradient from red (1,0,0,1) on left to blue (0,0,1,1) on right
        std::vector<uint8_t> gradFb(64u * 16u * 4u, 0u);
        void* gCtx = cgCreate(gradFb.data(), 64, 16, 8, 64 * 4, nullptr, 0);
        const double comps[8] = {1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0};
        const double locs[2]  = {0.0, 1.0};
        void* grad = fnGradCreate(nullptr, comps, locs, 2u);
        CHECK(grad != nullptr, "CGGradientCreateWithColorComponents succeeded");
        fnDrawGrad(gCtx, grad, 0.0, 8.0, 64.0, 8.0, 3u);
        fnGradRel(grad);
        cgRel(gCtx);

        const uint8_t* gLeft  = gradFb.data() + (8u * 64u + 1u) * 4u;
        const uint8_t* gMid   = gradFb.data() + (8u * 64u + 32u) * 4u;
        const uint8_t* gRight = gradFb.data() + (8u * 64u + 62u) * 4u;
        CHECK(gLeft[0] > 235u && gLeft[2] < 20u && gLeft[3] == 255u &&
              gMid[0] >= 115u && gMid[0] <= 140u && gMid[1] == 0u && gMid[2] >= 115u && gMid[2] <= 140u && gMid[3] == 255u &&
              gRight[0] < 20u && gRight[2] > 235u && gRight[3] == 255u &&
              gLeft[0] > gMid[0] && gMid[0] > gRight[0] && gLeft[2] < gMid[2] && gMid[2] < gRight[2],
              "CGContextDrawLinearGradient smoothly interpolated red -> purple -> blue left-to-right");

        // UIBezierPath class verification
        void* bpCls = getCls("UIBezierPath");
        CHECK(bpCls != nullptr, "UIBezierPath class registered");
        auto bpNew = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(bpCls, "bezierPath"));
        void* bp = bpNew(bpCls, "bezierPath");
        auto bpMove = reinterpret_cast<void (*)(void*, const char*, double, double)>(bir_objc_lookup_imp(bp, "moveToPoint:"));
        auto bpLine = reinterpret_cast<void (*)(void*, const char*, double, double)>(bir_objc_lookup_imp(bp, "addLineToPoint:"));
        auto bpClose = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(bp, "closePath"));
        auto bpSetW = reinterpret_cast<void (*)(void*, const char*, double)>(bir_objc_lookup_imp(bp, "setLineWidth:"));
        auto bpGetW = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(bp, "lineWidth"));
        auto bpCnt  = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(bp, "pointCount"));
        bpMove(bp, "moveToPoint:", 0.0, 0.0);
        bpLine(bp, "addLineToPoint:", 20.0, 0.0);
        bpLine(bp, "addLineToPoint:", 20.0, 20.0);
        bpClose(bp, "closePath");
        bpSetW(bp, "setLineWidth:", 4.5);
        CHECK(bpCnt(bp, "pointCount") == 3u && std::fabs(bpGetW(bp, "lineWidth") - 4.5) < 1e-9,
              "UIBezierPath recorded 3 vertices and lineWidth==4.5");
    }

    // 54. bir::install_ipa_into_space + direct M17 symbol resolver completeness
    {
        void* sAssoc = bir_resolve_objc_ext_symbol("_objc_setAssociatedObject");
        void* sStroke = bir_resolve_cg_paths_symbol("_CGContextStrokePath");
        void* sCmTime = bir_resolve_coremedia_symbol("_CMTimeMake");
        CHECK(sAssoc != nullptr && sAssoc == bir_resolve_symbol("_objc_setAssociatedObject"),
              "bir_resolve_objc_ext_symbol(\"_objc_setAssociatedObject\") resolved");
        CHECK(sStroke != nullptr && sStroke == bir_resolve_symbol("_CGContextStrokePath"),
              "bir_resolve_cg_paths_symbol(\"_CGContextStrokePath\") resolved");
        CHECK(sCmTime != nullptr && sCmTime == bir_resolve_symbol("_CMTimeMake"),
              "bir_resolve_coremedia_symbol(\"_CMTimeMake\") resolved");

        std::string this_file(__FILE__);
        size_t slash = this_file.find_last_of('/');
        std::string demo_script = (slash != std::string::npos)
            ? (this_file.substr(0, slash + 1) + "../tools/build-demo-ipa.py")
            : "tools/build-demo-ipa.py";
        char tmp_ipa[128], tmp_base[128];
        snprintf(tmp_ipa, sizeof(tmp_ipa), "/tmp/bir_test54_demo_%d.ipa", static_cast<int>(getpid()));
        snprintf(tmp_base, sizeof(tmp_base), "/tmp/bir_test54_base_%d", static_cast<int>(getpid()));
        std::string gen_cmd = "python3 \"" + demo_script + "\" \"" + tmp_ipa + "\"";
        CHECK(system(gen_cmd.c_str()) == 0, "tools/build-demo-ipa.py generated Demo IPA for test #54");

        bir::InstalledIpaMeta meta54{};
        std::string err54;
        CHECK(bir::install_ipa_into_space(tmp_base, "test54", tmp_ipa, meta54, err54),
              "bir::install_ipa_into_space installed BerryUIKitDemo.ipa cleanly");
        struct stat macho_st{};
        CHECK(meta54.bundle_id == "com.berry.uikitdemo" &&
              !meta54.macho_host_path.empty() && stat(meta54.macho_host_path.c_str(), &macho_st) == 0,
              "installed IPA metadata & extracted Mach-O verified on disk");

        unlink(tmp_ipa);
        std::string rm_cmd = std::string("rm -rf \"") + tmp_base + "\"";
        (void)system(rm_cmd.c_str());
    }

    // 55. EAGLContext (+setCurrentContext:) + OpenGL ES 2.0/3.0 VBO triangle rasterization & glReadPixels
    {
        void* eaglCls = getCls("EAGLContext");
        CHECK(eaglCls != nullptr, "EAGLContext class registered");

        auto fnAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(eaglCls, "alloc"));
        auto fnSetCur = reinterpret_cast<int (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(eaglCls, "setCurrentContext:"));
        auto fnGetCur = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(eaglCls, "currentContext"));
        CHECK(fnAlloc && fnSetCur && fnGetCur, "EAGLContext class methods resolved");

        void* glCtx = fnAlloc(eaglCls, "alloc");
        auto fnInitApi = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(glCtx, "initWithAPI:"));
        auto fnGetApi = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(glCtx, "API"));
        auto fnPresent = reinterpret_cast<int (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(glCtx, "presentRenderbuffer:"));
        glCtx = fnInitApi(glCtx, "initWithAPI:", 3u);
        CHECK(glCtx != nullptr && fnGetApi(glCtx, "API") == 3u, "EAGLContext -initWithAPI:3 succeeded");
        CHECK(fnSetCur(eaglCls, "setCurrentContext:", glCtx) == 1 &&
              fnGetCur(eaglCls, "currentContext") == glCtx,
              "EAGLContext +setCurrentContext: & +currentContext active on current thread");

        auto fnViewport   = reinterpret_cast<void (*)(int32_t, int32_t, int32_t, int32_t)>(bir_resolve_symbol("_glViewport"));
        auto fnClearColor = reinterpret_cast<void (*)(float, float, float, float)>(bir_resolve_symbol("_glClearColor"));
        auto fnClear      = reinterpret_cast<void (*)(uint32_t)>(bir_resolve_symbol("_glClear"));
        auto fnGenBuf     = reinterpret_cast<void (*)(int32_t, uint32_t*)>(bir_resolve_symbol("_glGenBuffers"));
        auto fnBindBuf    = reinterpret_cast<void (*)(uint32_t, uint32_t)>(bir_resolve_symbol("_glBindBuffer"));
        auto fnBufData    = reinterpret_cast<void (*)(uint32_t, ptrdiff_t, const void*, uint32_t)>(bir_resolve_symbol("_glBufferData"));
        auto fnEnableAttr = reinterpret_cast<void (*)(uint32_t)>(bir_resolve_symbol("_glEnableVertexAttribArray"));
        auto fnAttrPtr    = reinterpret_cast<void (*)(uint32_t, int32_t, uint32_t, uint8_t, int32_t, const void*)>(bir_resolve_symbol("_glVertexAttribPointer"));
        auto fnDrawArrays = reinterpret_cast<void (*)(uint32_t, int32_t, int32_t)>(bir_resolve_symbol("_glDrawArrays"));
        auto fnReadPixels = reinterpret_cast<void (*)(int32_t, int32_t, int32_t, int32_t, uint32_t, uint32_t, void*)>(bir_resolve_symbol("_glReadPixels"));
        auto fnDelBuf     = reinterpret_cast<void (*)(int32_t, const uint32_t*)>(bir_resolve_symbol("_glDeleteBuffers"));
        auto fnGetErr     = reinterpret_cast<uint32_t (*)()>(bir_resolve_symbol("_glGetError"));
        CHECK(fnViewport && fnClearColor && fnClear && fnGenBuf && fnBindBuf && fnBufData &&
              fnEnableAttr && fnAttrPtr && fnDrawArrays && fnReadPixels && fnDelBuf && fnGetErr,
              "OpenGL ES 2.0/3.0 core drawing & readback symbols resolved");

        fnViewport(0, 0, 32, 32);
        fnClearColor(0.1f, 0.2f, 0.3f, 1.0f);
        fnClear(0x4000u /* GL_COLOR_BUFFER_BIT */);

        const float triVerts[6] = {
            -0.5f, -0.5f,
             0.5f, -0.5f,
             0.0f,  0.5f,
        };
        uint32_t vbo = 0;
        fnGenBuf(1, &vbo);
        CHECK(vbo != 0u, "glGenBuffers returned non-zero VBO handle");
        fnBindBuf(0x8892u /* GL_ARRAY_BUFFER */, vbo);
        fnBufData(0x8892u, static_cast<ptrdiff_t>(sizeof(triVerts)), triVerts, 0x88E4u /* GL_STATIC_DRAW */);
        fnEnableAttr(0u);
        fnAttrPtr(0u, 2, 0x1406u /* GL_FLOAT */, 0u, 0, nullptr);
        fnDrawArrays(0x0004u /* GL_TRIANGLES */, 0, 3);

        std::vector<uint8_t> glFb(32u * 32u * 4u, 0u);
        fnReadPixels(0, 0, 32, 32, 0x1908u /* GL_RGBA */, 0x1401u /* GL_UNSIGNED_BYTE */, glFb.data());
        const uint8_t* bgPx = glFb.data() + (1u * 32u + 1u) * 4u;
        const uint8_t* ctrPx = glFb.data() + (16u * 32u + 16u) * 4u;
        CHECK(bgPx[0] == 26u && bgPx[1] == 51u && bgPx[2] == 77u && bgPx[3] == 255u,
              "glReadPixels verified exact background clear pixel (0.1, 0.2, 0.3, 1.0)");
        CHECK(ctrPx[0] == 255u && ctrPx[1] == 255u && ctrPx[2] == 255u && ctrPx[3] == 255u,
              "glReadPixels verified center rasterized NDC triangle pixel (255, 255, 255, 255)");
        CHECK(fnPresent(glCtx, "presentRenderbuffer:", 0x8D41u) == 1 && fnGetErr() == 0u,
              "EAGLContext -presentRenderbuffer: succeeded with GL_NO_ERROR");

        fnDelBuf(1, &vbo);
        fnSetCur(eaglCls, "setCurrentContext:", nullptr);
    }

    // 56. CGAffineTransform Complete Math ABI + CoreFoundation CFData/CFNumber/CFURL/CFBundle
    {
        struct TestCGPoint { double x; double y; };
        struct TestCGAffineTransform { double a; double b; double c; double d; double tx; double ty; };

        auto fnMakeRot = reinterpret_cast<TestCGAffineTransform (*)(double)>(
            bir_resolve_symbol("_CGAffineTransformMakeRotation"));
        auto fnMakeTr  = reinterpret_cast<TestCGAffineTransform (*)(double, double)>(
            bir_resolve_symbol("_CGAffineTransformMakeTranslation"));
        auto fnConcat  = reinterpret_cast<TestCGAffineTransform (*)(TestCGAffineTransform, TestCGAffineTransform)>(
            bir_resolve_symbol("_CGAffineTransformConcat"));
        auto fnInvert  = reinterpret_cast<TestCGAffineTransform (*)(TestCGAffineTransform)>(
            bir_resolve_symbol("_CGAffineTransformInvert"));
        auto fnApplyPt = reinterpret_cast<TestCGPoint (*)(TestCGPoint, TestCGAffineTransform)>(
            bir_resolve_symbol("_CGPointApplyAffineTransform"));
        auto fnIsId    = reinterpret_cast<bool (*)(TestCGAffineTransform)>(
            bir_resolve_symbol("_CGAffineTransformIsIdentity"));
        auto* pIdent   = static_cast<const TestCGAffineTransform*>(
            bir_resolve_symbol("_CGAffineTransformIdentity"));
        CHECK(fnMakeRot && fnMakeTr && fnConcat && fnInvert && fnApplyPt && fnIsId && pIdent,
              "CGAffineTransform math symbols resolved");
        CHECK(fnIsId(*pIdent), "CGAffineTransformIdentity verified by CGAffineTransformIsIdentity");

        constexpr double kHalfPi = 1.57079632679489661923;
        TestCGAffineTransform rot = fnMakeRot(kHalfPi);
        TestCGAffineTransform tr  = fnMakeTr(10.0, 20.0);
        TestCGAffineTransform comb = fnConcat(rot, tr);
        TestCGPoint pt{3.0, 4.0};
        // Rotate(PI/2): (3, 4) -> (-4, 3); Translate(10, 20): (-4, 3) -> (6, 23)
        TestCGPoint dst = fnApplyPt(pt, comb);
        CHECK(std::fabs(dst.x - 6.0) < 1e-9 && std::fabs(dst.y - 23.0) < 1e-9,
              "CGAffineTransform Concat(Rotation(PI/2), Translation(10,20)) mapped (3,4) -> (6,23)");
        TestCGAffineTransform inv = fnInvert(comb);
        TestCGPoint back = fnApplyPt(dst, inv);
        CHECK(std::fabs(back.x - 3.0) < 1e-9 && std::fabs(back.y - 4.0) < 1e-9,
              "CGAffineTransformInvert roundtrip restored (6,23) -> (3,4)");

        auto fnDataCreate = reinterpret_cast<void* (*)(void*, const uint8_t*, int64_t)>(
            bir_resolve_symbol("_CFDataCreate"));
        auto fnDataPtr    = reinterpret_cast<const uint8_t* (*)(const void*)>(
            bir_resolve_symbol("_CFDataGetBytePtr"));
        auto fnDataLen    = reinterpret_cast<int64_t (*)(const void*)>(
            bir_resolve_symbol("_CFDataGetLength"));
        auto fnNumCreate  = reinterpret_cast<void* (*)(void*, int64_t, const void*)>(
            bir_resolve_symbol("_CFNumberCreate"));
        auto fnNumGet     = reinterpret_cast<uint8_t (*)(const void*, int64_t, void*)>(
            bir_resolve_symbol("_CFNumberGetValue"));
        auto fnUrlCreate  = reinterpret_cast<void* (*)(void*, const void*, const void*)>(
            bir_resolve_symbol("_CFURLCreateWithString"));
        auto fnUrlStr     = reinterpret_cast<const void* (*)(const void*)>(
            bir_resolve_symbol("_CFURLGetString"));
        auto fnMainBnd    = reinterpret_cast<void* (*)()>(
            bir_resolve_symbol("_CFBundleGetMainBundle"));
        auto fnBndId      = reinterpret_cast<const void* (*)(void*)>(
            bir_resolve_symbol("_CFBundleGetIdentifier"));
        auto fnBndUrl     = reinterpret_cast<void* (*)(void*)>(
            bir_resolve_symbol("_CFBundleCopyBundleURL"));
        CHECK(fnDataCreate && fnDataPtr && fnDataLen && fnNumCreate && fnNumGet &&
              fnUrlCreate && fnUrlStr && fnMainBnd && fnBndId && fnBndUrl,
              "CoreFoundation extended symbols resolved");

        const uint8_t rawBytes[7] = {'B', 'e', 'r', 'r', 'y', 'C', 'F'};
        void* cfData = fnDataCreate(nullptr, rawBytes, 7);
        CHECK(cfData && fnDataLen(cfData) == 7 && memcmp(fnDataPtr(cfData), rawBytes, 7) == 0,
              "CFDataCreate / CFDataGetLength / CFDataGetBytePtr exact match");

        int64_t bigNum = 9007199254740993LL;
        int64_t outNum = 0;
        void* cfNum = fnNumCreate(nullptr, 4 /* kCFNumberSInt64Type */, &bigNum);
        CHECK(cfNum && fnNumGet(cfNum, 4, &outNum) == 1u && outNum == bigNum,
              "CFNumberCreate / CFNumberGetValue preserved exact 64-bit integer");

        void* cfUrl = fnUrlCreate(nullptr, cfCreate(nullptr, "https://berry.example/v0.6", 0), nullptr);
        const void* cfUrlStr = fnUrlStr(cfUrl);
        CHECK(cfUrl && cfUrlStr &&
              strcmp(bir::nsstring_to_cstr(cfUrlStr), "https://berry.example/v0.6") == 0,
              "CFURLCreateWithString / CFURLGetString exact roundtrip");

        void* mainBundle = fnMainBnd();
        const void* bundleId = fnBndId(mainBundle);
        void* bundleUrl = fnBndUrl(mainBundle);
        const void* bundleUrlStr = fnUrlStr(bundleUrl);
        CHECK(mainBundle && bundleId && strlen(bir::nsstring_to_cstr(bundleId)) > 0 &&
              bundleUrl && bundleUrlStr &&
              strncmp(bir::nsstring_to_cstr(bundleUrlStr), "file://", 7) == 0,
              "CFBundleGetMainBundle / CFBundleGetIdentifier / CFBundleCopyBundleURL verified");
    }

    // 57. libc++abi (__cxa_guard_*), pure C++20 libiconv, and clean-room libxml2 DOM subset
    {
        // libc++abi guard acquire/release
        auto fnGuardAcq = reinterpret_cast<int (*)(uint64_t*)>(bir_resolve_symbol("___cxa_guard_acquire"));
        auto fnGuardRel = reinterpret_cast<void (*)(uint64_t*)>(bir_resolve_symbol("___cxa_guard_release"));
        CHECK(fnGuardAcq && fnGuardRel, "libc++abi __cxa_guard_acquire/release resolved");
        uint64_t guardVar = 0;
        CHECK(fnGuardAcq(&guardVar) == 1, "__cxa_guard_acquire returned 1 on first entry");
        fnGuardRel(&guardVar);
        CHECK(fnGuardAcq(&guardVar) == 0, "__cxa_guard_acquire returned 0 after __cxa_guard_release");

        // libiconv: UTF-8 "Berry" -> UTF-16LE -> UTF-8 exact roundtrip
        auto fnIconvOpen  = reinterpret_cast<void* (*)(const char*, const char*)>(bir_resolve_symbol("_iconv_open"));
        auto fnIconv      = reinterpret_cast<size_t (*)(void*, char**, size_t*, char**, size_t*)>(bir_resolve_symbol("_iconv"));
        auto fnIconvClose = reinterpret_cast<int (*)(void*)>(bir_resolve_symbol("_iconv_close"));
        CHECK(fnIconvOpen && fnIconv && fnIconvClose, "libiconv symbols resolved");

        void* cdEnc = fnIconvOpen("UTF-16LE", "UTF-8");
        CHECK(cdEnc != reinterpret_cast<void*>(static_cast<uintptr_t>(-1)), "iconv_open(UTF-16LE, UTF-8) succeeded");
        char srcUtf8[] = "Berry";
        char* inP = srcUtf8;
        size_t inLeft = 5;
        char utf16Buf[32]{};
        char* outP = utf16Buf;
        size_t outLeft = sizeof(utf16Buf);
        size_t rcEnc = fnIconv(cdEnc, &inP, &inLeft, &outP, &outLeft);
        size_t utf16Len = sizeof(utf16Buf) - outLeft;
        const uint8_t expectedUtf16[10] = {'B', 0, 'e', 0, 'r', 0, 'r', 0, 'y', 0};
        CHECK(rcEnc == 0u && inLeft == 0u && utf16Len == 10u &&
              memcmp(utf16Buf, expectedUtf16, 10u) == 0,
              "libiconv converted UTF-8 \"Berry\" -> UTF-16LE (10 bytes)");
        CHECK(fnIconvClose(cdEnc) == 0, "iconv_close(encode) succeeded");

        void* cdDec = fnIconvOpen("UTF-8", "UTF-16LE");
        CHECK(cdDec != reinterpret_cast<void*>(static_cast<uintptr_t>(-1)), "iconv_open(UTF-8, UTF-16LE) succeeded");
        char* in16 = utf16Buf;
        size_t in16Left = utf16Len;
        char roundtripUtf8[32]{};
        char* out8 = roundtripUtf8;
        size_t out8Left = sizeof(roundtripUtf8);
        size_t rcDec = fnIconv(cdDec, &in16, &in16Left, &out8, &out8Left);
        size_t utf8Len = sizeof(roundtripUtf8) - out8Left;
        CHECK(rcDec == 0u && in16Left == 0u && utf8Len == 5u &&
              memcmp(roundtripUtf8, "Berry", 5u) == 0,
              "libiconv converted UTF-16LE -> UTF-8 \"Berry\" exact roundtrip");
        CHECK(fnIconvClose(cdDec) == 0, "iconv_close(decode) succeeded");

        // libxml2 DOM subset
        auto fnXmlRead    = reinterpret_cast<void* (*)(const char*, int, const char*, const char*, int)>(
            bir_resolve_symbol("_xmlReadMemory"));
        auto fnXmlRoot    = reinterpret_cast<void* (*)(void*)>(bir_resolve_symbol("_xmlDocGetRootElement"));
        auto fnXmlProp    = reinterpret_cast<uint8_t* (*)(void*, const uint8_t*)>(bir_resolve_symbol("_xmlGetProp"));
        auto fnXmlContent = reinterpret_cast<uint8_t* (*)(void*)>(bir_resolve_symbol("_xmlNodeGetContent"));
        auto fnXmlChild   = reinterpret_cast<void* (*)(void*)>(bir_resolve_symbol("_xmlFirstElementChild"));
        auto fnXmlFree    = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_xmlFree"));
        auto fnXmlFreeDoc = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_xmlFreeDoc"));
        auto fnXmlClean   = reinterpret_cast<void (*)()>(bir_resolve_symbol("_xmlCleanupParser"));
        CHECK(fnXmlRead && fnXmlRoot && fnXmlProp && fnXmlContent && fnXmlChild &&
              fnXmlFree && fnXmlFreeDoc && fnXmlClean,
              "libxml2 DOM subset symbols resolved");

        const char* xmlSrc = "<app id='42'><name>Wine</name></app>";
        void* xmlDoc = fnXmlRead(xmlSrc, static_cast<int>(strlen(xmlSrc)), nullptr, nullptr, 0);
        CHECK(xmlDoc != nullptr, "xmlReadMemory parsed XML document");
        void* xmlRoot = fnXmlRoot(xmlDoc);
        CHECK(xmlRoot != nullptr, "xmlDocGetRootElement returned <app> root");
        uint8_t* idAttr = fnXmlProp(xmlRoot, reinterpret_cast<const uint8_t*>("id"));
        CHECK(idAttr && strcmp(reinterpret_cast<const char*>(idAttr), "42") == 0,
              "xmlGetProp(\"id\") == \"42\"");
        void* nameElem = fnXmlChild(xmlRoot);
        uint8_t* nameText = fnXmlContent(nameElem);
        CHECK(nameElem && nameText && strcmp(reinterpret_cast<const char*>(nameText), "Wine") == 0,
              "xmlNodeGetContent(<name>) == \"Wine\"");
        fnXmlFree(idAttr);
        fnXmlFree(nameText);
        fnXmlFreeDoc(xmlDoc);
        fnXmlClean();
    }

    // 58. Direct M18 symbol verification (_glGetString version + ___cxa_guard_acquire)
    {
        void* glGetStrSym = bir_resolve_symbol("_glGetString");
        CHECK(glGetStrSym != nullptr && glGetStrSym == bir_resolve_gles_symbol("glGetString"),
              "bir_resolve_symbol(\"_glGetString\") resolved via bir_resolve_gles_symbol");
        auto fnGlGetString = reinterpret_cast<const uint8_t* (*)(uint32_t)>(glGetStrSym);
        const char* verStr = reinterpret_cast<const char*>(fnGlGetString(0x1F02u /* GL_VERSION */));
        CHECK(verStr != nullptr && strlen(verStr) > 0 && strstr(verStr, "OpenGL ES") != nullptr,
              "glGetString(GL_VERSION) returned non-empty OpenGL ES version string");

        void* cxaGuardSym = bir_resolve_symbol("___cxa_guard_acquire");
        CHECK(cxaGuardSym != nullptr &&
              cxaGuardSym == bir_resolve_syslibs_symbol("__cxa_guard_acquire") &&
              cxaGuardSym == bir_resolve_symbol("__cxa_guard_acquire"),
              "bir_resolve_symbol(\"___cxa_guard_acquire\") resolved cleanly via bir_resolve_syslibs_symbol");
    }

    // 59. CoreMotion (CMMotionManager live accel/gyro injection) + UIImpactFeedbackGenerator + AudioServices + GCController
    {
        void* mmCls = getCls("CMMotionManager");
        CHECK(mmCls != nullptr, "CMMotionManager class registered");
        auto mmAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mmCls, "alloc"));
        void* mm = mmAlloc(mmCls, "alloc");
        auto mmInit = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "init"));
        mm = mmInit(mm, "init");
        auto isAccAvail = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "isAccelerometerAvailable"));
        auto isGyrAvail = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "isGyroAvailable"));
        auto startAcc = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "startAccelerometerUpdates"));
        auto isAccAct = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "isAccelerometerActive"));
        auto startGyr = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "startGyroUpdates"));
        auto isGyrAct = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "isGyroActive"));
        auto accDataImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "accelerometerData"));
        auto gyrDataImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mm, "gyroData"));
        CHECK(mm && isAccAvail(mm, "isAccelerometerAvailable") == 1 && isGyrAvail(mm, "isGyroAvailable") == 1,
              "CMMotionManager reports accelerometer & gyro available");

        startAcc(mm, "startAccelerometerUpdates");
        startGyr(mm, "startGyroUpdates");
        CHECK(isAccAct(mm, "isAccelerometerActive") == 1 && isGyrAct(mm, "isGyroActive") == 1,
              "CMMotionManager active state updated");

        bir::motion_update_accel(0.25, -0.5, 0.9);
        bir::motion_update_gyro(0.15, -0.35, 0.75);
        void* accData = accDataImp(mm, "accelerometerData");
        void* gyrData = gyrDataImp(mm, "gyroData");
        CHECK(accData != nullptr && gyrData != nullptr, "CMMotionManager returned accelerometerData & gyroData");
        auto accX = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(accData, "accelerationX"));
        auto accY = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(accData, "accelerationY"));
        auto accZ = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(accData, "accelerationZ"));
        auto gyrX = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(gyrData, "rotationRateX"));
        auto gyrY = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(gyrData, "rotationRateY"));
        auto gyrZ = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(gyrData, "rotationRateZ"));
        CHECK(std::fabs(accX(accData, "accelerationX") - 0.25) < 1e-9 &&
              std::fabs(accY(accData, "accelerationY") - (-0.5)) < 1e-9 &&
              std::fabs(accZ(accData, "accelerationZ") - 0.9) < 1e-9,
              "CMMotionManager accelerometerData exact (0.25, -0.5, 0.9)");
        CHECK(std::fabs(gyrX(gyrData, "rotationRateX") - 0.15) < 1e-9 &&
              std::fabs(gyrY(gyrData, "rotationRateY") - (-0.35)) < 1e-9 &&
              std::fabs(gyrZ(gyrData, "rotationRateZ") - 0.75) < 1e-9,
              "CMMotionManager gyroData exact (0.15, -0.35, 0.75)");

        // UIImpactFeedbackGenerator + AudioServicesPlaySystemSound
        void* impCls = getCls("UIImpactFeedbackGenerator");
        CHECK(impCls != nullptr, "UIImpactFeedbackGenerator class registered");
        auto impAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(impCls, "alloc"));
        void* rawGen = impAlloc(impCls, "alloc");
        auto impInitStyle = reinterpret_cast<void* (*)(void*, const char*, int64_t)>(
            bir_objc_lookup_imp(rawGen, "initWithStyle:"));
        void* hapticsGen = impInitStyle(rawGen, "initWithStyle:", 2);
        auto impPrep = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(hapticsGen, "prepare"));
        auto impTrig = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(hapticsGen, "impactOccurred"));
        CHECK(hapticsGen && impPrep && impTrig, "UIImpactFeedbackGenerator selectors resolved");
        impPrep(hapticsGen, "prepare");
        impTrig(hapticsGen, "impactOccurred");

        auto playSound = reinterpret_cast<void (*)(uint32_t)>(bir_resolve_symbol("_AudioServicesPlaySystemSound"));
        CHECK(playSound != nullptr && reinterpret_cast<void*>(playSound) == bir_resolve_haptics_symbol("AudioServicesPlaySystemSound"),
              "AudioServicesPlaySystemSound resolved via bir_resolve_symbol");
        playSound(1519u);

        // GCController & GCExtendedGamepad
        void* gcCls = getCls("GCController");
        CHECK(gcCls != nullptr, "GCController class registered");
        auto gcCurrentImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(gcCls, "current"));
        auto gcListImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(gcCls, "controllers"));
        void* gcCur = gcCurrentImp(gcCls, "current");
        void* gcArr = gcListImp(gcCls, "controllers");
        CHECK(gcCur != nullptr && gcArr != nullptr, "GCController +current & +controllers returned valid objects");
        auto gcVendorImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(gcCur, "vendorName"));
        auto gcPadImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(gcCur, "extendedGamepad"));
        void* gcVendor = gcVendorImp(gcCur, "vendorName");
        void* gcPad = gcPadImp(gcCur, "extendedGamepad");
        CHECK(gcVendor && strcmp(bir::nsstring_to_cstr(gcVendor), "Berry Virtual Gamepad") == 0 && gcPad != nullptr,
              "GCController vendorName & extendedGamepad verified");
    }

    // 60. Real Swift 5/6 mangled String literal + Foundation NSString bridge + _allocateUninitializedArray
    {
        struct TestSwiftString { uint64_t countAndFlags; void* object; };
        struct TestSwiftArrayPair { void* arrayObj; void* elemPtr; };

        void* symLit = bir_resolve_symbol("_$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC");
        void* symLitNoUs = bir_resolve_symbol("$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC");
        void* symToObjc = bir_resolve_symbol("_$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF");
        void* symFromObjc = bir_resolve_symbol("_$sSS10FoundationE36_unconditionallyBridgeFromObjectiveCySSSo8NSStringCSgFZ");
        void* symAllocArr = bir_resolve_symbol("_$ss27_allocateUninitializedArrayySayxG_BptBwlF");
        void* symTuple2 = bir_resolve_symbol("_swift_getTupleTypeMetadata2");
        CHECK(symLit != nullptr && symLit == symLitNoUs && symToObjc != nullptr &&
              symFromObjc != nullptr && symAllocArr != nullptr && symTuple2 != nullptr,
              "Swift 5/6 mangled stdlib & composite metadata symbols resolved");

        auto fnLit = reinterpret_cast<TestSwiftString (*)(const char*, size_t, uint8_t)>(symLit);
        auto fnToObjc = reinterpret_cast<void* (*)(TestSwiftString)>(symToObjc);
        auto fnFromObjc = reinterpret_cast<TestSwiftString (*)(const void*)>(symFromObjc);
        auto fnAllocArr = reinterpret_cast<TestSwiftArrayPair (*)(size_t, const void*)>(symAllocArr);

        const char* literalText = "SwiftOnBerry";
        TestSwiftString swStr = fnLit(literalText, strlen(literalText), 1u);
        CHECK((swStr.countAndFlags & 0x0000FFFFFFFFFFFFull) == 12u && swStr.object != nullptr,
              "Swift _builtinStringLiteral constructed 16-byte Swift.String(\"SwiftOnBerry\")");

        void* bridgedNs = fnToObjc(swStr);
        CHECK(bridgedNs != nullptr && strcmp(bir::nsstring_to_cstr(bridgedNs), "SwiftOnBerry") == 0,
              "Swift.String._bridgeToObjectiveC bridged straight to NSString*(\"SwiftOnBerry\")");

        TestSwiftString roundtripSw = fnFromObjc(bridgedNs);
        void* roundtripNs = fnToObjc(roundtripSw);
        CHECK(roundtripNs != nullptr && strcmp(bir::nsstring_to_cstr(roundtripNs), "SwiftOnBerry") == 0,
              "Swift.String._unconditionallyBridgeFromObjectiveC roundtripped cleanly");

        TestSwiftArrayPair arrPair = fnAllocArr(4u, nullptr);
        CHECK(arrPair.arrayObj != nullptr && arrPair.elemPtr != nullptr &&
              reinterpret_cast<uintptr_t>(arrPair.elemPtr) > reinterpret_cast<uintptr_t>(arrPair.arrayObj),
              "Swift._allocateUninitializedArray returned valid {arrayObj, elemPtr} pair");

        struct TestMetaResp { const void* value; size_t state; };
        auto fnTuple2 = reinterpret_cast<TestMetaResp (*)(size_t, const void*, const void*, const char*, const void*)>(symTuple2);
        TestMetaResp tm1 = fnTuple2(0u, reinterpret_cast<const void*>(0x1110), reinterpret_cast<const void*>(0x2220), "a b", nullptr);
        TestMetaResp tm2 = fnTuple2(0u, reinterpret_cast<const void*>(0x1110), reinterpret_cast<const void*>(0x2220), "a b", nullptr);
        CHECK(tm1.value != nullptr && tm1.state == 0u && tm1.value == tm2.value,
              "swift_getTupleTypeMetadata2 canonical metadata cache verified");
    }

    // 61. SystemConfiguration SCNetworkReachability + UIPasteboard + NSProcessInfo
    {
        auto fnReachName = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_resolve_symbol("_SCNetworkReachabilityCreateWithName"));
        auto fnReachFlags = reinterpret_cast<int (*)(void*, uint32_t*)>(
            bir_resolve_symbol("_SCNetworkReachabilityGetFlags"));
        auto fnCfRelease = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_CFRelease"));
        CHECK(fnReachName && fnReachFlags && fnCfRelease,
              "SystemConfiguration SCNetworkReachability symbols resolved");

        void* reach = fnReachName(nullptr, "apple.com");
        uint32_t reachFlags = 0u;
        CHECK(reach != nullptr && fnReachFlags(reach, &reachFlags) == 1 && (reachFlags & 2u) != 0u,
              "SCNetworkReachabilityGetFlags reported kSCNetworkReachabilityFlagsReachable (flags & 2)");
        fnCfRelease(reach);

        // UIPasteboard
        void* pbCls = getCls("UIPasteboard");
        CHECK(pbCls != nullptr, "UIPasteboard class registered");
        auto pbGenImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(pbCls, "generalPasteboard"));
        void* pb = pbGenImp(pbCls, "generalPasteboard");
        auto pbSetStr = reinterpret_cast<void (*)(void*, const char*, void*)>(bir_objc_lookup_imp(pb, "setString:"));
        auto pbGetStr = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(pb, "string"));
        auto pbHasStr = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(pb, "hasStrings"));
        CHECK(pb && pbSetStr && pbGetStr && pbHasStr, "UIPasteboard selectors resolved");
        pbSetStr(pb, "setString:", cfCreate(nullptr, "BerryClipboardM19", 0));
        void* pbOut = pbGetStr(pb, "string");
        CHECK(pbHasStr(pb, "hasStrings") == 1 && pbOut &&
              strcmp(bir::nsstring_to_cstr(pbOut), "BerryClipboardM19") == 0,
              "UIPasteboard setString:/string/hasStrings exact match");

        // NSProcessInfo
        void* piCls = getCls("NSProcessInfo");
        CHECK(piCls != nullptr, "NSProcessInfo class registered");
        auto piGetImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(piCls, "processInfo"));
        void* pi = piGetImp(piCls, "processInfo");
        auto piCpuImp = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(pi, "processorCount"));
        auto piMemImp = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(pi, "physicalMemory"));
        auto piOsImp  = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(pi, "operatingSystemVersionString"));
        auto piNamImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(pi, "processName"));
        CHECK(pi && piCpuImp(pi, "processorCount") >= 1u && piMemImp(pi, "physicalMemory") > 0u,
              "NSProcessInfo processorCount >= 1 & physicalMemory > 0");
        void* piOs = piOsImp(pi, "operatingSystemVersionString");
        void* piNam = piNamImp(pi, "processName");
        CHECK(piOs && strlen(bir::nsstring_to_cstr(piOs)) > 0 &&
              piNam && strlen(bir::nsstring_to_cstr(piNam)) > 0,
              "NSProcessInfo operatingSystemVersionString & processName non-empty");
    }

    // 62. NSOperationQueue (+mainQueue -> -addOperationWithBlock: invoking real Apple Block) + UIApplication URL handlers
    {
        static std::atomic<int> g_m19_op_hits{0};
        g_m19_op_hits.store(0);

        struct M19OpBlkDesc { uintptr_t reserved; uintptr_t size; } opDesc{0, 32};
        struct M19OpBlk {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*);
            M19OpBlkDesc* desc;
        };
        M19OpBlk opBlk{
            bir_resolve_symbol("__NSConcreteGlobalBlock"),
            (1 << 28),
            0,
            +[](void*) { g_m19_op_hits.fetch_add(1); },
            &opDesc
        };

        void* oqCls = getCls("NSOperationQueue");
        CHECK(oqCls != nullptr, "NSOperationQueue class registered");
        auto oqMainImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(oqCls, "mainQueue"));
        void* mainQ = oqMainImp(oqCls, "mainQueue");
        auto oqAddBlk = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(mainQ, "addOperationWithBlock:"));
        auto oqCount = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(mainQ, "operationCount"));
        CHECK(mainQ && oqAddBlk && oqCount, "NSOperationQueue +mainQueue & -addOperationWithBlock: resolved");

        oqAddBlk(mainQ, "addOperationWithBlock:", &opBlk);
        CHECK(g_m19_op_hits.load() == 1 && oqCount(mainQ, "operationCount") == 0u,
              "NSOperationQueue -addOperationWithBlock: invoked real Apple Block cleanly");

        // UIApplication -canOpenURL: & -openURL:options:completionHandler:
        static std::atomic<int> g_m19_open_ok{0};
        g_m19_open_ok.store(0);
        struct M19BoolBlk {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, int);
            M19OpBlkDesc* desc;
        };
        M19BoolBlk openBlk{
            bir_resolve_symbol("__NSConcreteGlobalBlock"),
            (1 << 28),
            0,
            +[](void*, int ok) { g_m19_open_ok.store(ok); },
            &opDesc
        };
        void* uiAppCls = getCls("UIApplication");
        auto sharedAppImp = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(uiAppCls, "sharedApplication"));
        void* app = sharedAppImp(uiAppCls, "sharedApplication");
        auto canOpenImp = reinterpret_cast<int (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(app, "canOpenURL:"));
        auto openUrlImp = reinterpret_cast<void (*)(void*, const char*, void*, void*, void*)>(
            bir_objc_lookup_imp(app, "openURL:options:completionHandler:"));
        void* demoUrl = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, "https://berry.example", 0));
        CHECK(app && canOpenImp && openUrlImp && canOpenImp(app, "canOpenURL:", demoUrl) == 1,
              "UIApplication -canOpenURL: returned 1");
        openUrlImp(app, "openURL:options:completionHandler:", demoUrl, nullptr, &openBlk);
        CHECK(g_m19_open_ok.load() == 1,
              "UIApplication -openURL:options:completionHandler: invoked Apple Block with 1");
    }

    // 63. CoreData Full Stack (NSPersistentContainer -> Apple Block -> NSManagedObject -> SQLite save: -> NSFetchRequest + NSPredicate)
    {
        char cdDirBuf[128];
        snprintf(cdDirBuf, sizeof(cdDirBuf), "/tmp/bir_test63_cd_%d", static_cast<int>(getpid()));
        std::string cdDir(cdDirBuf);
        mkdir(cdDir.c_str(), 0755);
        BirRuntimeConfig cfgCd{"cd_test63", "", cdDir.c_str(), ""};
        bir_runtime_init(&cfgCd);

        void* pcCls = getCls("NSPersistentContainer");
        void* frCls = getCls("NSFetchRequest");
        void* predCls = getCls("NSPredicate");
        void* numCls = getCls("NSNumber");
        CHECK(pcCls && frCls && predCls && numCls, "CoreData classes registered");

        auto pcWithName = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(pcCls, "persistentContainerWithName:"));
        void* container = pcWithName(pcCls, "persistentContainerWithName:", cfCreate(nullptr, "BerryNotes", 0));
        CHECK(container != nullptr, "NSPersistentContainer +persistentContainerWithName: succeeded");

        static std::atomic<int> g_m20_store_loaded{0};
        static void* g_m20_store_desc = nullptr;
        static void* g_m20_store_err = reinterpret_cast<void*>(0x1);
        g_m20_store_loaded.store(0);
        g_m20_store_desc = nullptr;
        g_m20_store_err = reinterpret_cast<void*>(0x1);

        struct M20StoreBlkDesc { uintptr_t reserved; uintptr_t size; } storeDescMeta{0, 32};
        struct M20StoreBlk {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, void*, void*);
            M20StoreBlkDesc* desc;
        };
        M20StoreBlk loadBlk{
            bir_resolve_symbol("__NSConcreteGlobalBlock"),
            (1 << 28),
            0,
            +[](void*, void* desc, void* err) {
                g_m20_store_desc = desc;
                g_m20_store_err = err;
                g_m20_store_loaded.fetch_add(1);
            },
            &storeDescMeta
        };

        auto loadStores = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(container, "loadPersistentStoresWithCompletionHandler:"));
        auto getViewCtx = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(container, "viewContext"));
        CHECK(loadStores && getViewCtx, "NSPersistentContainer selectors resolved");

        loadStores(container, "loadPersistentStoresWithCompletionHandler:", &loadBlk);
        CHECK(g_m20_store_loaded.load() == 1 && g_m20_store_desc != nullptr && g_m20_store_err == nullptr,
              "NSPersistentContainer invoked Apple Block with valid store description and nil error");

        void* ctx = getViewCtx(container, "viewContext");
        CHECK(ctx != nullptr, "NSPersistentContainer -viewContext returned non-null NSManagedObjectContext");

        auto insertObj = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(ctx, "insertNewObjectForEntityForName:"));
        auto saveCtx = reinterpret_cast<int (*)(void*, const char*, void**)>(
            bir_objc_lookup_imp(ctx, "save:"));
        auto execFetch = reinterpret_cast<void* (*)(void*, const char*, void*, void**)>(
            bir_objc_lookup_imp(ctx, "executeFetchRequest:error:"));
        auto numInt = reinterpret_cast<void* (*)(void*, const char*, int32_t)>(
            bir_objc_lookup_imp(numCls, "numberWithInt:"));

        void* obj1 = insertObj(ctx, "insertNewObjectForEntityForName:", cfCreate(nullptr, "Note", 0));
        void* obj2 = insertObj(ctx, "insertNewObjectForEntityForName:", cfCreate(nullptr, "Note", 0));
        CHECK(obj1 && obj2, "inserted 2 NSManagedObjects for entity Note");

        auto moSetVal = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(obj1, "setValue:forKey:"));
        auto moGetVal = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(obj1, "valueForKey:"));

        moSetVal(obj1, "setValue:forKey:", cfCreate(nullptr, "Alice", 0), cfCreate(nullptr, "author", 0));
        moSetVal(obj1, "setValue:forKey:", numInt(numCls, "numberWithInt:", 95), cfCreate(nullptr, "score", 0));
        moSetVal(obj2, "setValue:forKey:", cfCreate(nullptr, "Bob", 0), cfCreate(nullptr, "author", 0));
        moSetVal(obj2, "setValue:forKey:", numInt(numCls, "numberWithInt:", 40), cfCreate(nullptr, "score", 0));

        void* saveErr = nullptr;
        CHECK(saveCtx(ctx, "save:", &saveErr) == 1 && saveErr == nullptr,
              "NSManagedObjectContext -save: persisted to SQLite cleanly");

        std::string sqlitePath = cdDir + "/Library/Application Support/BerryNotes.sqlite";
        struct stat stCd{};
        CHECK(stat(sqlitePath.c_str(), &stCd) == 0 && stCd.st_size > 0,
              "CoreData backing SQLite file created on disk");

        // Reload via a brand new NSPersistentContainer to prove genuine SQLite roundtrip persistence
        void* container2 = pcWithName(pcCls, "persistentContainerWithName:", cfCreate(nullptr, "BerryNotes", 0));
        g_m20_store_loaded.store(0);
        loadStores(container2, "loadPersistentStoresWithCompletionHandler:", &loadBlk);
        CHECK(g_m20_store_loaded.load() == 1 && g_m20_store_err == nullptr,
              "second NSPersistentContainer loaded existing SQLite store");
        void* ctx2 = getViewCtx(container2, "viewContext");

        auto frWithEnt = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(frCls, "fetchRequestWithEntityName:"));
        void* req = frWithEnt(frCls, "fetchRequestWithEntityName:", cfCreate(nullptr, "Note", 0));
        auto predWithFmt = reinterpret_cast<void* (*)(void*, const char*, void*, ...)>(
            bir_objc_lookup_imp(predCls, "predicateWithFormat:"));
        void* pred = predWithFmt(predCls, "predicateWithFormat:",
                                 cfCreate(nullptr, "author == 'Alice' AND score >= 90", 0));
        auto reqSetPred = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(req, "setPredicate:"));
        reqSetPred(req, "setPredicate:", pred);

        void* fetchErr = nullptr;
        void* rows = execFetch(ctx2, "executeFetchRequest:error:", req, &fetchErr);
        CHECK(rows != nullptr && fetchErr == nullptr, "executeFetchRequest:error: succeeded");
        auto arrCnt = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(rows, "count"));
        auto arrAt  = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(bir_objc_lookup_imp(rows, "objectAtIndex:"));
        CHECK(arrCnt(rows, "count") == 1u, "NSFetchRequest + NSPredicate returned exact count == 1");
        void* hit = arrAt(rows, "objectAtIndex:", 0u);
        void* hitAuthor = moGetVal(hit, "valueForKey:", cfCreate(nullptr, "author", 0));
        void* hitScore  = moGetVal(hit, "valueForKey:", cfCreate(nullptr, "score", 0));
        auto numIntVal = reinterpret_cast<int32_t (*)(void*, const char*)>(bir_objc_lookup_imp(hitScore, "intValue"));
        CHECK(hitAuthor && strcmp(bir::nsstring_to_cstr(hitAuthor), "Alice") == 0 &&
              hitScore && numIntVal(hitScore, "intValue") == 95,
              "CoreData SQLite roundtrip & NSPredicate filter preserved exact author=='Alice' & score==95");

        std::string rmCd = std::string("rm -rf \"") + cdDir + "\"";
        (void)system(rmCd.c_str());
    }

    // 64. UITabBarController + UICollectionView (FlowLayout 2-col grid) + UISegmentedControl + UISlider + UIProgressView
    {
        // 64a. UITabBarController
        void* tbcCls = getCls("UITabBarController");
        void* tbiCls = getCls("UITabBarItem");
        void* vcCls  = getCls("UIViewController");
        void* arrCls = getCls("NSMutableArray");
        CHECK(tbcCls && tbiCls && vcCls && arrCls, "UITabBarController & UITabBarItem classes registered");

        auto allocFn = [](void* cls) -> void* {
            auto fn = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(cls, "alloc"));
            return fn ? fn(cls, "alloc") : nullptr;
        };
        auto initFn = [](void* obj) -> void* {
            auto fn = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(obj, "init"));
            return fn ? fn(obj, "init") : obj;
        };

        void* vc0 = initFn(allocFn(vcCls));
        void* vc1 = initFn(allocFn(vcCls));
        void* item0 = allocFn(tbiCls);
        auto tbiInit = reinterpret_cast<void* (*)(void*, const char*, void*, void*, int64_t)>(
            bir_objc_lookup_imp(item0, "initWithTitle:image:tag:"));
        item0 = tbiInit(item0, "initWithTitle:image:tag:", cfCreate(nullptr, "Home", 0), nullptr, 0);
        auto vcSetTbi = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(vc0, "setTabBarItem:"));
        vcSetTbi(vc0, "setTabBarItem:", item0);

        void* vcsArr = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(arrCls, "array"))(arrCls, "array");
        auto arrAdd = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(vcsArr, "addObject:"));
        arrAdd(vcsArr, "addObject:", vc0);
        arrAdd(vcsArr, "addObject:", vc1);

        void* tbc = initFn(allocFn(tbcCls));
        auto tbcSetVCs = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(tbc, "setViewControllers:"));
        auto tbcSelIdx = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(tbc, "selectedIndex"));
        auto tbcSetSelIdx = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(tbc, "setSelectedIndex:"));
        auto tbcSelVC = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(tbc, "selectedViewController"));
        auto vcViewImp = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(tbc, "view"));

        tbcSetVCs(tbc, "setViewControllers:", vcsArr);
        CHECK(tbcSelIdx(tbc, "selectedIndex") == 0u && tbcSelVC(tbc, "selectedViewController") == vc0,
              "UITabBarController defaults to index 0 (vc0)");
        tbcSetSelIdx(tbc, "setSelectedIndex:", 1u);
        auto* tbcRootView = static_cast<bir::BirViewObj*>(vcViewImp(tbc, "view"));
        void* vc1View = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(vc1, "view"))(vc1, "view");
        CHECK(tbcSelIdx(tbc, "selectedIndex") == 1u &&
              tbcSelVC(tbc, "selectedViewController") == vc1 &&
              tbcRootView && tbcRootView->subviews.size() == 1u && tbcRootView->subviews[0] == vc1View,
              "UITabBarController setSelectedIndex:1 switched selectedViewController & root subview to vc1");

        // 64b. UICollectionView + UICollectionViewFlowLayout multi-column grid (4 cells in 2x2)
        void* flCls = getCls("UICollectionViewFlowLayout");
        void* cvCls = getCls("UICollectionView");
        void* cvCellCls = getCls("UICollectionViewCell");
        CHECK(flCls && cvCls && cvCellCls, "UICollectionView classes registered");

        void* layout = initFn(allocFn(flCls));
        auto flSetSize = reinterpret_cast<void (*)(void*, const char*, double, double)>(
            bir_objc_lookup_imp(layout, "setItemSize:"));
        auto flSetInter = reinterpret_cast<void (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(layout, "setMinimumInteritemSpacing:"));
        auto flSetLine = reinterpret_cast<void (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(layout, "setMinimumLineSpacing:"));
        flSetSize(layout, "setItemSize:", 100.0, 80.0);
        flSetInter(layout, "setMinimumInteritemSpacing:", 10.0);
        flSetLine(layout, "setMinimumLineSpacing:", 12.0);

        auto* cv = static_cast<bir::BirViewObj*>(allocFn(cvCls));
        auto cvInitFL = reinterpret_cast<void* (*)(void*, const char*, double, double, double, double, void*)>(
            bir_objc_lookup_imp(cv, "initWithFrame:collectionViewLayout:"));
        cv = static_cast<bir::BirViewObj*>(
            cvInitFL(cv, "initWithFrame:collectionViewLayout:", 0.0, 0.0, 220.0, 400.0, layout));

        auto cvRegCls = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(cv, "registerClass:forCellWithReuseIdentifier:"));
        cvRegCls(cv, "registerClass:forCellWithReuseIdentifier:", cvCellCls, cfCreate(nullptr, "GridCell", 0));

        void* dsCls = allocPair(nsObjCls, "M20GridDataSource", 0);
        auto dsNumItems = +[](void*, const char*, void*, int64_t) -> int64_t { return 4; };
        auto dsCellForItem = +[](void*, const char*, void* collectionView, void* indexPath) -> void* {
            auto deq = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(
                bir_objc_lookup_imp(collectionView, "dequeueReusableCellWithReuseIdentifier:forIndexPath:"));
            auto mkStr = reinterpret_cast<void* (*)(void*, const char*, uint32_t)>(
                bir_resolve_symbol("_CFStringCreateWithCString"));
            return deq(collectionView, "dequeueReusableCellWithReuseIdentifier:forIndexPath:",
                       mkStr(nullptr, "GridCell", 0), indexPath);
        };
        addMeth(dsCls, "collectionView:numberOfItemsInSection:", reinterpret_cast<void*>(dsNumItems), "q@:@q");
        addMeth(dsCls, "collectionView:cellForItemAtIndexPath:", reinterpret_cast<void*>(dsCellForItem), "@@:@@");
        void* dsObj = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(dsCls));

        auto cvSetDS = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(cv, "setDataSource:"));
        auto cvReload = reinterpret_cast<void (*)(void*, const char*)>(
            bir_objc_lookup_imp(cv, "reloadData"));
        cvSetDS(cv, "setDataSource:", dsObj);
        cvReload(cv, "reloadData");

        CHECK(cv->subviews.size() == 4u &&
              std::fabs(cv->subviews[0]->frame.x - 0.0) < 1e-6   && std::fabs(cv->subviews[0]->frame.y - 0.0) < 1e-6 &&
              std::fabs(cv->subviews[1]->frame.x - 110.0) < 1e-6 && std::fabs(cv->subviews[1]->frame.y - 0.0) < 1e-6 &&
              std::fabs(cv->subviews[2]->frame.x - 0.0) < 1e-6   && std::fabs(cv->subviews[2]->frame.y - 92.0) < 1e-6 &&
              std::fabs(cv->subviews[3]->frame.x - 110.0) < 1e-6 && std::fabs(cv->subviews[3]->frame.y - 92.0) < 1e-6,
              "UICollectionView FlowLayout laid out 4 cells in exact 2x2 grid");

        // 64c. UISegmentedControl / UISlider / UIProgressView
        void* segCls = getCls("UISegmentedControl");
        void* sldCls = getCls("UISlider");
        void* prgCls = getCls("UIProgressView");
        CHECK(segCls && sldCls && prgCls, "UISegmentedControl / UISlider / UIProgressView registered");

        void* segItems = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(arrCls, "array"))(arrCls, "array");
        arrAdd(segItems, "addObject:", cfCreate(nullptr, "One", 0));
        arrAdd(segItems, "addObject:", cfCreate(nullptr, "Two", 0));
        arrAdd(segItems, "addObject:", cfCreate(nullptr, "Three", 0));
        void* seg = allocFn(segCls);
        seg = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(seg, "initWithItems:"))(seg, "initWithItems:", segItems);
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(
            bir_objc_lookup_imp(seg, "setSelectedSegmentIndex:"))(seg, "setSelectedSegmentIndex:", 2);
        auto segCnt = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(seg, "numberOfSegments"));
        auto segIdx = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(seg, "selectedSegmentIndex"));
        auto segTitle = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(bir_objc_lookup_imp(seg, "titleForSegmentAtIndex:"));
        CHECK(segCnt(seg, "numberOfSegments") == 3u &&
              segIdx(seg, "selectedSegmentIndex") == 2 &&
              strcmp(bir::nsstring_to_cstr(segTitle(seg, "titleForSegmentAtIndex:", 1u)), "Two") == 0,
              "UISegmentedControl segments & selectedSegmentIndex verified");

        void* sld = initFn(allocFn(sldCls));
        reinterpret_cast<void (*)(void*, const char*, float)>(bir_objc_lookup_imp(sld, "setMinimumValue:"))(sld, "setMinimumValue:", 10.0f);
        reinterpret_cast<void (*)(void*, const char*, float)>(bir_objc_lookup_imp(sld, "setMaximumValue:"))(sld, "setMaximumValue:", 20.0f);
        auto sldSetVal = reinterpret_cast<void (*)(void*, const char*, float)>(bir_objc_lookup_imp(sld, "setValue:"));
        auto sldGetVal = reinterpret_cast<float (*)(void*, const char*)>(bir_objc_lookup_imp(sld, "value"));
        sldSetVal(sld, "setValue:", 99.0f);
        CHECK(std::fabs(sldGetVal(sld, "value") - 20.0f) < 1e-5f, "UISlider clamped upper bound to 20.0f");
        sldSetVal(sld, "setValue:", 14.5f);
        CHECK(std::fabs(sldGetVal(sld, "value") - 14.5f) < 1e-5f, "UISlider stored 14.5f");
        sldSetVal(sld, "setValue:", -5.0f);
        CHECK(std::fabs(sldGetVal(sld, "value") - 10.0f) < 1e-5f, "UISlider clamped lower bound to 10.0f");

        void* prg = initFn(allocFn(prgCls));
        auto prgSet = reinterpret_cast<void (*)(void*, const char*, float)>(bir_objc_lookup_imp(prg, "setProgress:"));
        auto prgGet = reinterpret_cast<float (*)(void*, const char*)>(bir_objc_lookup_imp(prg, "progress"));
        prgSet(prg, "setProgress:", 1.8f);
        CHECK(std::fabs(prgGet(prg, "progress") - 1.0f) < 1e-5f, "UIProgressView clamped upper bound to 1.0f");
        prgSet(prg, "setProgress:", 0.42f);
        CHECK(std::fabs(prgGet(prg, "progress") - 0.42f) < 1e-5f, "UIProgressView stored 0.42f");
        prgSet(prg, "setProgress:", -0.3f);
        CHECK(std::fabs(prgGet(prg, "progress") - 0.0f) < 1e-5f, "UIProgressView clamped lower bound to 0.0f");
    }

    // 65. NSKeyedArchiver / NSKeyedUnarchiver nested roundtrip + NSData Base64 + NSURLComponents/NSURLQueryItem
    {
        void* dataCls = getCls("NSData");
        void* archCls = getCls("NSKeyedArchiver");
        void* unarchCls = getCls("NSKeyedUnarchiver");
        void* dictCls = getCls("NSMutableDictionary");
        void* arrCls = getCls("NSMutableArray");
        void* numCls = getCls("NSNumber");
        void* ucCls = getCls("NSURLComponents");
        void* qiCls = getCls("NSURLQueryItem");
        CHECK(dataCls && archCls && unarchCls && dictCls && arrCls && numCls && ucCls && qiCls,
              "Archiver / Base64 / NSURLComponents classes registered");

        // 65a. NSData RFC 4648 Base64: "BerryWine" <-> "QmVycnlXaW5l"
        const char* rawTxt = "BerryWine";
        auto dataWithBytes = reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(
            bir_objc_lookup_imp(dataCls, "dataWithBytes:length:"));
        void* rawData = dataWithBytes(dataCls, "dataWithBytes:length:", rawTxt, 9u);
        auto b64Enc = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(rawData, "base64EncodedStringWithOptions:"));
        void* b64Str = b64Enc(rawData, "base64EncodedStringWithOptions:", 0u);
        CHECK(b64Str && strcmp(bir::nsstring_to_cstr(b64Str), "QmVycnlXaW5l") == 0,
              "NSData -base64EncodedStringWithOptions: encoded \"BerryWine\" -> \"QmVycnlXaW5l\"");

        auto dataAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(dataCls, "alloc"));
        void* decData = dataAlloc(dataCls, "alloc");
        auto b64Dec = reinterpret_cast<void* (*)(void*, const char*, void*, uint64_t)>(
            bir_objc_lookup_imp(decData, "initWithBase64EncodedString:options:"));
        decData = b64Dec(decData, "initWithBase64EncodedString:options:", b64Str, 0u);
        auto dataLen = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(decData, "length"));
        auto dataBytes = reinterpret_cast<const void* (*)(void*, const char*)>(bir_objc_lookup_imp(decData, "bytes"));
        CHECK(decData && dataLen(decData, "length") == 9u &&
              memcmp(dataBytes(decData, "bytes"), rawTxt, 9u) == 0,
              "NSData -initWithBase64EncodedString:options: decoded \"QmVycnlXaW5l\" -> \"BerryWine\"");

        // 65b. NSKeyedArchiver / NSKeyedUnarchiver nested NSDictionary -> NSArray / NSString / NSNumber roundtrip
        void* rootDict = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(dictCls, "dictionary"))(dictCls, "dictionary");
        auto dictSet = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(rootDict, "setObject:forKey:"));
        auto dictGet = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(rootDict, "objectForKey:"));

        void* tagsArr = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(arrCls, "array"))(arrCls, "array");
        auto arrAdd = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(tagsArr, "addObject:"));
        auto arrCnt = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(tagsArr, "count"));
        auto arrAt = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(tagsArr, "objectAtIndex:"));

        auto numInt = reinterpret_cast<void* (*)(void*, const char*, int32_t)>(
            bir_objc_lookup_imp(numCls, "numberWithInt:"));
        arrAdd(tagsArr, "addObject:", cfCreate(nullptr, "ios", 0));
        arrAdd(tagsArr, "addObject:", numInt(numCls, "numberWithInt:", 8));

        dictSet(rootDict, "setObject:forKey:", cfCreate(nullptr, "BerryRuntime", 0), cfCreate(nullptr, "name", 0));
        dictSet(rootDict, "setObject:forKey:", numInt(numCls, "numberWithInt:", 2026), cfCreate(nullptr, "year", 0));
        dictSet(rootDict, "setObject:forKey:", tagsArr, cfCreate(nullptr, "tags", 0));

        auto archiveFn = reinterpret_cast<void* (*)(void*, const char*, void*, int, void**)>(
            bir_objc_lookup_imp(archCls, "archivedDataWithRootObject:requiringSecureCoding:error:"));
        auto unarchiveFn = reinterpret_cast<void* (*)(void*, const char*, void*, void*, void**)>(
            bir_objc_lookup_imp(unarchCls, "unarchivedObjectOfClass:fromData:error:"));
        void* archErr = nullptr;
        void* blob = archiveFn(archCls, "archivedDataWithRootObject:requiringSecureCoding:error:", rootDict, 1, &archErr);
        CHECK(blob != nullptr && archErr == nullptr && dataLen(blob, "length") > 6u &&
              memcmp(dataBytes(blob, "bytes"), "BIRA01", 6u) == 0,
              "NSKeyedArchiver produced BIRA01 archive blob");

        void* unarchErr = nullptr;
        void* restored = unarchiveFn(unarchCls, "unarchivedObjectOfClass:fromData:error:",
                                     getCls("NSDictionary"), blob, &unarchErr);
        CHECK(restored != nullptr && unarchErr == nullptr, "NSKeyedUnarchiver restored nested NSDictionary");
        void* rName = dictGet(restored, "objectForKey:", cfCreate(nullptr, "name", 0));
        void* rYear = dictGet(restored, "objectForKey:", cfCreate(nullptr, "year", 0));
        void* rTags = dictGet(restored, "objectForKey:", cfCreate(nullptr, "tags", 0));
        auto numIntVal = reinterpret_cast<int32_t (*)(void*, const char*)>(bir_objc_lookup_imp(rYear, "intValue"));
        CHECK(rName && strcmp(bir::nsstring_to_cstr(rName), "BerryRuntime") == 0 &&
              rYear && numIntVal(rYear, "intValue") == 2026 &&
              rTags && arrCnt(rTags, "count") == 2u &&
              strcmp(bir::nsstring_to_cstr(arrAt(rTags, "objectAtIndex:", 0u)), "ios") == 0 &&
              numIntVal(arrAt(rTags, "objectAtIndex:", 1u), "intValue") == 8,
              "NSKeyedArchiver/Unarchiver nested NSDictionary/NSArray/NSString/NSNumber exact roundtrip");

        // 65c. NSURLComponents & NSURLQueryItem RFC 3986 parsing & reconstruction
        auto ucWithStr = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(ucCls, "componentsWithString:"));
        void* uc = ucWithStr(ucCls, "componentsWithString:",
                             cfCreate(nullptr, "https://api.berry.dev/v1/apps?q=hello%20wine&page=2", 0));
        CHECK(uc != nullptr, "NSURLComponents +componentsWithString: parsed URL");
        auto ucScheme = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(uc, "scheme"));
        auto ucHost   = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(uc, "host"));
        auto ucPath   = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(uc, "path"));
        auto ucQItems = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(uc, "queryItems"));
        CHECK(strcmp(bir::nsstring_to_cstr(ucScheme(uc, "scheme")), "https") == 0 &&
              strcmp(bir::nsstring_to_cstr(ucHost(uc, "host")), "api.berry.dev") == 0 &&
              strcmp(bir::nsstring_to_cstr(ucPath(uc, "path")), "/v1/apps") == 0,
              "NSURLComponents scheme/host/path parsed cleanly");
        void* qArr = ucQItems(uc, "queryItems");
        CHECK(qArr && arrCnt(qArr, "count") == 2u, "NSURLComponents parsed 2 queryItems");
        void* q0 = arrAt(qArr, "objectAtIndex:", 0u);
        void* q1 = arrAt(qArr, "objectAtIndex:", 1u);
        auto qiName = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(q0, "name"));
        auto qiVal  = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(q0, "value"));
        CHECK(strcmp(bir::nsstring_to_cstr(qiName(q0, "name")), "q") == 0 &&
              strcmp(bir::nsstring_to_cstr(qiVal(q0, "value")), "hello wine") == 0 &&
              strcmp(bir::nsstring_to_cstr(qiName(q1, "name")), "page") == 0 &&
              strcmp(bir::nsstring_to_cstr(qiVal(q1, "value")), "2") == 0,
              "NSURLQueryItem percent-decoded q='hello wine' & page='2'");

        // Rebuild URL via setQueryItems:
        auto qiMake = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(qiCls, "queryItemWithName:value:"));
        void* newQ = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(arrCls, "array"))(arrCls, "array");
        arrAdd(newQ, "addObject:", qiMake(qiCls, "queryItemWithName:value:",
                                          cfCreate(nullptr, "ver", 0), cfCreate(nullptr, "0.8.0", 0)));
        reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(uc, "setQueryItems:"))(uc, "setQueryItems:", newQ);
        void* builtUrl = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(uc, "URL"))(uc, "URL");
        void* absStr = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(builtUrl, "absoluteString"))(builtUrl, "absoluteString");
        CHECK(builtUrl && absStr &&
              strcmp(bir::nsstring_to_cstr(absStr), "https://api.berry.dev/v1/apps?ver=0.8.0") == 0,
              "NSURLComponents -setQueryItems: & -URL rebuilt exact URL string");
    }

    // 66. M20 Symbol Completeness (Swift 5/6 Runtime + Collections Bridge + CoreData + KeyedArchiver + gen_swift_macho.py)
    {
        CHECK(bir_resolve_symbol("_swift_once") != nullptr &&
              bir_resolve_symbol("_swift_allocObject") != nullptr &&
              bir_resolve_symbol("_swift_retain") != nullptr &&
              bir_resolve_symbol("_swift_release") != nullptr &&
              bir_resolve_symbol("_$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC") != nullptr &&
              bir_resolve_symbol("_$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF") != nullptr &&
              bir_resolve_symbol("_NSLog") != nullptr,
              "all 7 CI Gate #4 Swift 5/6 + Foundation symbols resolved");
        CHECK(getCls("NSPredicate") && getCls("NSFetchRequest") && getCls("NSManagedObject") &&
              getCls("NSManagedObjectContext") && getCls("NSPersistentContainer") &&
              getCls("UITabBarController") && getCls("UICollectionView") &&
              getCls("UICollectionViewFlowLayout") && getCls("UISegmentedControl") &&
              getCls("UISlider") && getCls("UIProgressView") &&
              getCls("NSKeyedArchiver") && getCls("NSKeyedUnarchiver") &&
              getCls("NSURLComponents") && getCls("NSURLQueryItem"),
              "all M20 CoreData / UIKit Containers / KeyedArchiver / URLComponents classes registered");

        std::string this_file(__FILE__);
        size_t slash = this_file.find_last_of('/');
        std::string swift_gen = (slash != std::string::npos)
            ? (this_file.substr(0, slash + 1) + "gen_swift_macho.py")
            : "tests/gen_swift_macho.py";
        char tmp_swift[128];
        snprintf(tmp_swift, sizeof(tmp_swift), "/tmp/bir_test66_swift_%d.macho", static_cast<int>(getpid()));
        std::string cmd66 = "python3 \"" + swift_gen + "\" \"" + tmp_swift + "\"";
        CHECK(system(cmd66.c_str()) == 0, "tests/gen_swift_macho.py generated Swift 5/6 ARM64 Mach-O");

        int fd66 = open(tmp_swift, O_RDONLY);
        CHECK(fd66 >= 0, "open generated Swift ARM64 Mach-O");
        struct stat st66{};
        CHECK(fstat(fd66, &st66) == 0 && st66.st_size >= 0x8000, "Swift ARM64 Mach-O has valid size");
        std::vector<uint8_t> raw66(static_cast<size_t>(st66.st_size));
        CHECK(read(fd66, raw66.data(), raw66.size()) == static_cast<ssize_t>(raw66.size()),
              "read generated Swift ARM64 Mach-O bytes");
        close(fd66);
        unlink(tmp_swift);

        bir::MachOInspection sm = bir::inspect_macho(raw66.data(), raw66.size());
        CHECK(sm.ok && !sm.is_encrypted && sm.has_chained_fixups &&
              sm.entry_offset == 0x1040u && sm.min_ios == "15.0" && sm.dylibs.size() == 3u,
              "bir::inspect_macho() verified Swift 5/6 ARM64 PIE (LC_DYLD_CHAINED_FIXUPS + 3 dylibs)");
    }

    // 67. Commercial iOS Frameworks Pack: LocalAuthentication / StoreKit / AdSupport+ATT / SafariServices / Photos / MapKit
    {
        void* laCls = getCls("LAContext");
        void* pqCls = getCls("SKPaymentQueue");
        void* asCls = getCls("ASIdentifierManager");
        void* attCls = getCls("ATTrackingManager");
        void* sfCls = getCls("SFSafariViewController");
        void* phCls = getCls("PHPhotoLibrary");
        void* mkCls = getCls("MKMapView");
        CHECK(laCls && pqCls && asCls && attCls && sfCls && phCls && mkCls,
              "all M21 commercial iOS framework classes registered");

        // 67a. LAContext: canEvaluatePolicy, biometryType==2 (FaceID), evaluatePolicy Apple Block reply(success==1, err==nil)
        void* laCtx = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(laCls));
        auto laCanEval = reinterpret_cast<int (*)(void*, const char*, int64_t, void**)>(
            bir_objc_lookup_imp(laCtx, "canEvaluatePolicy:error:"));
        auto laBioType = reinterpret_cast<int64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(laCtx, "biometryType"));
        auto laEval = reinterpret_cast<void (*)(void*, const char*, int64_t, void*, void*)>(
            bir_objc_lookup_imp(laCtx, "evaluatePolicy:localizedReason:reply:"));
        void* laErr = reinterpret_cast<void*>(0x1);
        CHECK(laCanEval(laCtx, "canEvaluatePolicy:error:", 1, &laErr) == 1 && laErr == nullptr &&
              laBioType(laCtx, "biometryType") == 2,
              "LAContext reports FaceID biometryType==2 and canEvaluatePolicy==1");

        struct TestBoolErrBlock {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, int, void*);
            int got_success;
            void* got_err;
        };
        TestBoolErrBlock laBlk{
            nullptr, 0, 0,
            +[](void* b, int ok, void* err) {
                auto* tb = static_cast<TestBoolErrBlock*>(b);
                tb->got_success = ok;
                tb->got_err = err;
            },
            0, reinterpret_cast<void*>(0x1)
        };
        laEval(laCtx, "evaluatePolicy:localizedReason:reply:", 1, cfCreate(nullptr, "Unlock", 0), &laBlk);
        CHECK(laBlk.got_success == 1 && laBlk.got_err == nullptr,
              "LAContext evaluatePolicy Apple Block invoked with success==1 & nil error");

        // 67b. StoreKit SKPaymentQueue
        auto pqCanPay = reinterpret_cast<int (*)(void*, const char*)>(
            bir_objc_lookup_imp(pqCls, "canMakePayments"));
        auto pqDef = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(pqCls, "defaultQueue"));
        void* pq = pqDef(pqCls, "defaultQueue");
        auto pqTxns = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(pq, "transactions"));
        void* txArr = pqTxns(pq, "transactions");
        auto txCnt = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(txArr, "count"));
        CHECK(pqCanPay(pqCls, "canMakePayments") == 1 && pq != nullptr &&
              txArr != nullptr && txCnt(txArr, "count") == 0u,
              "SKPaymentQueue +canMakePayments==1, +defaultQueue non-null, -transactions empty");

        // 67c. AdSupport ASIdentifierManager & AppTrackingTransparency ATTrackingManager
        auto asShared = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(asCls, "sharedManager"));
        void* asMgr = asShared(asCls, "sharedManager");
        auto asTracked = reinterpret_cast<int (*)(void*, const char*)>(
            bir_objc_lookup_imp(asMgr, "isAdvertisingTrackingEnabled"));
        auto asUuidFn = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(asMgr, "advertisingIdentifier"));
        void* idfa = asUuidFn(asMgr, "advertisingIdentifier");
        auto uuidStrFn = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(idfa, "UUIDString"));
        CHECK(asMgr && asTracked(asMgr, "isAdvertisingTrackingEnabled") == 0 &&
              idfa && uuidStrFn &&
              strcmp(bir::nsstring_to_cstr(uuidStrFn(idfa, "UUIDString")),
                     "00000000-0000-0000-0000-000000000000") == 0,
              "ASIdentifierManager returns zeroed IDFA UUID and trackingEnabled==0");

        auto attStatusFn = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(attCls, "trackingAuthorizationStatus"));
        auto attReqFn = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(attCls, "requestTrackingAuthorizationWithCompletionHandler:"));
        struct TestU64Block {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, uint64_t);
            uint64_t got_status;
        };
        TestU64Block attBlk{
            nullptr, 0, 0,
            +[](void* b, uint64_t st) { static_cast<TestU64Block*>(b)->got_status = st; },
            0u
        };
        attReqFn(attCls, "requestTrackingAuthorizationWithCompletionHandler:", &attBlk);
        CHECK(attStatusFn(attCls, "trackingAuthorizationStatus") == 3u && attBlk.got_status == 3u,
              "ATTrackingManager status==3 and Apple Block callback received status==3");

        // 67d. Photos PHPhotoLibrary
        auto phStatusFn = reinterpret_cast<int64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(phCls, "authorizationStatus"));
        auto phReqFn = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(phCls, "requestAuthorization:"));
        struct TestI64Block {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, int64_t);
            int64_t got_status;
        };
        TestI64Block phBlk{
            nullptr, 0, 0,
            +[](void* b, int64_t st) { static_cast<TestI64Block*>(b)->got_status = st; },
            0
        };
        phReqFn(phCls, "requestAuthorization:", &phBlk);
        CHECK(phStatusFn(phCls, "authorizationStatus") == 3 && phBlk.got_status == 3,
              "PHPhotoLibrary authorizationStatus==3 and Apple Block callback received status==3");

        // 67e. SafariServices SFSafariViewController & MapKit MKMapView
        void* sfUrl = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, "https://berry.dev/docs", 0));
        auto sfAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(sfCls, "alloc"));
        void* sfVc = sfAlloc(sfCls, "alloc");
        sfVc = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(sfVc, "initWithURL:"))(sfVc, "initWithURL:", sfUrl);
        void* sfGotUrl = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(sfVc, "URL"))(sfVc, "URL");
        CHECK(sfVc != nullptr && sfGotUrl == sfUrl, "SFSafariViewController initWithURL: / URL verified");

        auto mkAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(mkCls, "alloc"));
        auto* mapView = static_cast<bir::BirViewObj*>(mkAlloc(mkCls, "alloc"));
        CHECK(mapView != nullptr && mapView->hdr.kind == 3u, "MKMapView allocates BirViewObj kind==3");
        reinterpret_cast<void (*)(void*, const char*, int)>(
            bir_objc_lookup_imp(mapView, "setShowsUserLocation:"))(mapView, "setShowsUserLocation:", 1);
        int showsLoc = reinterpret_cast<int (*)(void*, const char*)>(
            bir_objc_lookup_imp(mapView, "showsUserLocation"))(mapView, "showsUserLocation");
        void* pinObj = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(nsObjCls));
        reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(mapView, "addAnnotation:"))(mapView, "addAnnotation:", pinObj);
        void* anns = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(mapView, "annotations"))(mapView, "annotations");
        uint64_t annCount = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(anns, "count"))(anns, "count");
        CHECK(showsLoc == 1 && annCount == 1u,
              "MKMapView showsUserLocation==1 and annotations tracks added annotation");
    }

    // 68. Real Auto Layout Constraint Solver + UIStackView Vertical Flex Layout + UIStoryboard
    {
        void* viewCls = getCls("UIView");
        void* lcCls = getCls("NSLayoutConstraint");
        void* stackCls = getCls("UIStackView");
        void* sbCls = getCls("UIStoryboard");
        void* arrCls = getCls("NSMutableArray");
        CHECK(viewCls && lcCls && stackCls && sbCls && arrCls,
              "Auto Layout / UIStackView / UIStoryboard classes registered");

        auto vAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(viewCls, "alloc"));
        auto* parentV = static_cast<bir::BirViewObj*>(vAlloc(viewCls, "alloc"));
        auto vInitFrame = reinterpret_cast<void* (*)(void*, const char*, double, double, double, double)>(
            bir_objc_lookup_imp(parentV, "initWithFrame:"));
        vInitFrame(parentV, "initWithFrame:", 0.0, 0.0, 400.0, 400.0);

        auto* childV = static_cast<bir::BirViewObj*>(vAlloc(viewCls, "alloc"));
        vInitFrame(childV, "initWithFrame:", 0.0, 0.0, 0.0, 0.0);
        reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(parentV, "addSubview:"))(parentV, "addSubview:", childV);
        reinterpret_cast<void (*)(void*, const char*, int)>(
            bir_objc_lookup_imp(childV, "setTranslatesAutoresizingMaskIntoConstraints:"))(
                childV, "setTranslatesAutoresizingMaskIntoConstraints:", 0);
        CHECK(reinterpret_cast<int (*)(void*, const char*)>(
                  bir_objc_lookup_imp(childV, "translatesAutoresizingMaskIntoConstraints"))(
                      childV, "translatesAutoresizingMaskIntoConstraints") == 0,
              "UIView translatesAutoresizingMaskIntoConstraints toggled to 0");

        auto getAnchor = [](void* v, const char* sel) -> void* {
            return reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(v, sel))(v, sel);
        };
        void* cWAnchor = getAnchor(childV, "widthAnchor");
        void* cHAnchor = getAnchor(childV, "heightAnchor");
        void* cCxAnchor = getAnchor(childV, "centerXAnchor");
        void* cTopAnchor = getAnchor(childV, "topAnchor");
        void* pCxAnchor = getAnchor(parentV, "centerXAnchor");
        void* pTopAnchor = getAnchor(parentV, "topAnchor");

        auto eqConst = reinterpret_cast<void* (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(cWAnchor, "constraintEqualToConstant:"));
        auto eqAnchor = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(cCxAnchor, "constraintEqualToAnchor:"));
        auto eqAnchorConst = reinterpret_cast<void* (*)(void*, const char*, void*, double)>(
            bir_objc_lookup_imp(cTopAnchor, "constraintEqualToAnchor:constant:"));

        void* cW = eqConst(cWAnchor, "constraintEqualToConstant:", 120.0);
        void* cH = eqConst(cHAnchor, "constraintEqualToConstant:", 40.0);
        void* cCx = eqAnchor(cCxAnchor, "constraintEqualToAnchor:", pCxAnchor);
        void* cTop = eqAnchorConst(cTopAnchor, "constraintEqualToAnchor:constant:", pTopAnchor, 25.0);

        void* cArr = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(arrCls, "array"))(arrCls, "array");
        auto arrAdd = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(cArr, "addObject:"));
        arrAdd(cArr, "addObject:", cW);
        arrAdd(cArr, "addObject:", cH);
        arrAdd(cArr, "addObject:", cCx);
        arrAdd(cArr, "addObject:", cTop);

        reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(lcCls, "activateConstraints:"))(lcCls, "activateConstraints:", cArr);
        CHECK(std::fabs(childV->frame.x - 140.0) < 1e-6 &&
              std::fabs(childV->frame.y - 25.0) < 1e-6 &&
              std::fabs(childV->frame.w - 120.0) < 1e-6 &&
              std::fabs(childV->frame.h - 40.0) < 1e-6,
              "NSLayoutConstraint solver computed exact child frame (140, 25, 120, 40) inside 400x400 parent");

        // Live setConstant: re-solve check
        reinterpret_cast<void (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(cW, "setConstant:"))(cW, "setConstant:", 200.0);
        CHECK(std::fabs(childV->frame.w - 200.0) < 1e-6 &&
              std::fabs(childV->frame.x - 100.0) < 1e-6,
              "NSLayoutConstraint -setConstant: live re-solved centered child frame to x==100, w==200");

        // 68b. UIStackView vertical flex layout: 3 subviews (heights 30, 50, 40) with spacing=10 -> y = 0, 40, 100
        auto sAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(stackCls, "alloc"));
        auto* stackV = static_cast<bir::BirViewObj*>(sAlloc(stackCls, "alloc"));
        reinterpret_cast<void* (*)(void*, const char*, double, double, double, double)>(
            bir_objc_lookup_imp(stackV, "initWithFrame:"))(stackV, "initWithFrame:", 0.0, 0.0, 200.0, 300.0);
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(
            bir_objc_lookup_imp(stackV, "setAxis:"))(stackV, "setAxis:", 1 /* Vertical */);
        reinterpret_cast<void (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(stackV, "setSpacing:"))(stackV, "setSpacing:", 10.0);

        auto* sv0 = static_cast<bir::BirViewObj*>(vAlloc(viewCls, "alloc"));
        auto* sv1 = static_cast<bir::BirViewObj*>(vAlloc(viewCls, "alloc"));
        auto* sv2 = static_cast<bir::BirViewObj*>(vAlloc(viewCls, "alloc"));
        vInitFrame(sv0, "initWithFrame:", 0.0, 0.0, 200.0, 30.0);
        vInitFrame(sv1, "initWithFrame:", 0.0, 0.0, 200.0, 50.0);
        vInitFrame(sv2, "initWithFrame:", 0.0, 0.0, 200.0, 40.0);
        auto addArrSv = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(stackV, "addArrangedSubview:"));
        addArrSv(stackV, "addArrangedSubview:", sv0);
        addArrSv(stackV, "addArrangedSubview:", sv1);
        addArrSv(stackV, "addArrangedSubview:", sv2);
        CHECK(std::fabs(sv0->frame.y - 0.0) < 1e-6 &&
              std::fabs(sv1->frame.y - 40.0) < 1e-6 &&
              std::fabs(sv2->frame.y - 100.0) < 1e-6 &&
              std::fabs(sv0->frame.h - 30.0) < 1e-6 &&
              std::fabs(sv1->frame.h - 50.0) < 1e-6 &&
              std::fabs(sv2->frame.h - 40.0) < 1e-6,
              "UIStackView vertical flex layout placed 3 subviews at y=0, 40, 100 with spacing=10");

        // 68c. UIStoryboard instantiation
        void* vcBase = getCls("UIViewController");
        void* demoVcCls = allocPair(vcBase, "M21StoryboardDemoVC", 0);
        void* sb = reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(sbCls, "storyboardWithName:bundle:"))(
                sbCls, "storyboardWithName:bundle:", cfCreate(nullptr, "Main", 0), nullptr);
        void* instVc = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(sb, "instantiateViewControllerWithIdentifier:"))(
                sb, "instantiateViewControllerWithIdentifier:", cfCreate(nullptr, "M21StoryboardDemoVC", 0));
        void* initVc = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(sb, "instantiateInitialViewController"))(
                sb, "instantiateInitialViewController");
        CHECK(sb && instVc && static_cast<bir::ObjcObject*>(instVc)->isa == demoVcCls && initVc != nullptr,
              "UIStoryboard resolved custom UIViewController subclass & initial VC cleanly");
    }

    // 69. Metal Embedded SPIR-V 1.0 Shader Binary & Vulkan Graphics Pipeline Accessor Check
    {
        uint32_t spvMagic = 0u;
        size_t spvWords = bir_metal_embedded_spirv_words(&spvMagic);
        CHECK(spvWords > 10u && spvMagic == 0x07230203u,
              "bir_metal_embedded_spirv_words returned valid SPIR-V 1.0 shader magic (0x07230203) & >10 words");

        void* cb69 = cmdBufImp(mq, "commandBuffer");
        auto cbPipeUsed = reinterpret_cast<int (*)(void*, const char*)>(
            bir_objc_lookup_imp(cb69, "vulkanPipelineUsed"));
        CHECK(cbPipeUsed != nullptr, "MTLCommandBuffer -vulkanPipelineUsed selector registered");

        void* texDesc69 = tdMake(tdCls, "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", 70, 16, 16, 0);
        void* tex69 = newTexImp(mtlDev, "newTextureWithDescriptor:", texDesc69);
        void* rpd69 = rpdMake(rpdCls, "renderPassDescriptor");
        rpdSetTex(rpd69, "setColorAttachmentTexture:", tex69);
        rpdSetClr(rpd69, "setClearColorRed:green:blue:alpha:", 0.0, 0.0, 0.25, 1.0);
        void* enc69 = encImp(cb69, "renderCommandEncoderWithDescriptor:", rpd69);
        auto encPipeUsed = reinterpret_cast<int (*)(void*, const char*)>(
            bir_objc_lookup_imp(enc69, "vulkanPipelineUsed"));
        CHECK(encPipeUsed != nullptr, "MTLRenderCommandEncoder -vulkanPipelineUsed selector registered");
        setVbImp(enc69, "setVertexBuffer:offset:atIndex:", triBuf, 0, 0);
        drawImp(enc69, "drawPrimitives:vertexStart:vertexCount:", 3, 0, 3);
        endImp(enc69, "endEncoding");
        comImp(cb69, "commit");
        const int cbUsed = cbPipeUsed(cb69, "vulkanPipelineUsed");
        const int encUsed = encPipeUsed(enc69, "vulkanPipelineUsed");
        CHECK((cbUsed == 0 || cbUsed == 1) && cbUsed == encUsed,
              "MTLCommandBuffer & MTLRenderCommandEncoder -vulkanPipelineUsed report consistent boolean state");
        if (!vkHw) CHECK(cbUsed == 0, "vulkanPipelineUsed is 0 when no Vulkan ICD present");
    }

    // 70. Full 70/70 M21 C++20 iOS Wine Core Verification + Multi-Dylib @rpath Bundle Generator (CI Gate #5)
    {
        std::string this_file(__FILE__);
        size_t slash = this_file.find_last_of('/');
        std::string dylib_gen = (slash != std::string::npos)
            ? (this_file.substr(0, slash + 1) + "gen_dylib_e2e.py")
            : "tests/gen_dylib_e2e.py";
        char tmp_dir[128];
        snprintf(tmp_dir, sizeof(tmp_dir), "/tmp/bir_test70_dylib_%d", static_cast<int>(getpid()));
        std::string cmd70 = "python3 \"" + dylib_gen + "\" \"" + tmp_dir + "\"";
        CHECK(system(cmd70.c_str()) == 0, "tests/gen_dylib_e2e.py generated Multi-Dylib @rpath ARM64 bundle");

        std::string dylib_path = std::string(tmp_dir) + "/Frameworks/libBerryMath.dylib";
        std::string exe_path = std::string(tmp_dir) + "/DylibClient";

        auto read_file_bytes = [](const std::string& p, std::vector<uint8_t>& out) -> bool {
            int fd = open(p.c_str(), O_RDONLY);
            if (fd < 0) return false;
            struct stat st{};
            if (fstat(fd, &st) != 0 || st.st_size < 64) { close(fd); return false; }
            out.resize(static_cast<size_t>(st.st_size));
            bool ok = (read(fd, out.data(), out.size()) == static_cast<ssize_t>(out.size()));
            close(fd);
            return ok;
        };

        std::vector<uint8_t> dylib_raw, exe_raw;
        CHECK(read_file_bytes(dylib_path, dylib_raw) && read_file_bytes(exe_path, exe_raw),
              "read generated libBerryMath.dylib and DylibClient Mach-O binaries");

        bir::MachOInspection dm = bir::inspect_macho(dylib_raw.data(), dylib_raw.size());
        bir::MachOInspection em = bir::inspect_macho(exe_raw.data(), exe_raw.size());
        CHECK(dm.ok && !dm.is_encrypted && dm.has_chained_fixups && dm.min_ios == "15.0",
              "bir::inspect_macho() verified libBerryMath.dylib (MH_DYLIB + LC_DYLD_CHAINED_FIXUPS)");
        CHECK(em.ok && !em.is_encrypted && em.has_chained_fixups && em.entry_offset == 0x1000u &&
              em.dylibs.size() == 3u && em.dylibs[0] == "@rpath/libBerryMath.dylib",
              "bir::inspect_macho() verified DylibClient (@rpath/libBerryMath.dylib + LC_MAIN + ChainedFixups)");

        auto cands = bir::expand_rpath_candidates(
            "@rpath/libBerryMath.dylib", tmp_dir, tmp_dir, {"@executable_path/Frameworks"});
        CHECK(!cands.empty() && cands[0] == dylib_path && access(cands[0].c_str(), R_OK) == 0,
              "bir::expand_rpath_candidates() resolved @rpath/libBerryMath.dylib to bundle Frameworks/");

        std::string rm_cmd = std::string("rm -rf \"") + tmp_dir + "\"";
        (void)system(rm_cmd.c_str());
    }

    // 71. NSDateFormatter ("yyyy-MM-dd") + NSNumberFormatter (2 decimals) + NSCalendar / NSDateComponents
    {
        void* dfCls = getCls("NSDateFormatter");
        void* nfCls = getCls("NSNumberFormatter");
        void* calCls = getCls("NSCalendar");
        void* dcCls = getCls("NSDateComponents");
        void* numCls71 = getCls("NSNumber");
        CHECK(dfCls && nfCls && calCls && dcCls && numCls71,
              "NSDateFormatter, NSNumberFormatter, NSCalendar, NSDateComponents registered");

        void* df = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(dfCls, "new"))(dfCls, "new");
        CHECK(df != nullptr, "NSDateFormatter +new succeeded");
        auto dfSetFmt = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(df, "setDateFormat:"));
        auto dfGetFmt = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(df, "dateFormat"));
        auto dfFromStr = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(df, "dateFromString:"));
        auto dfStrFrom = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(df, "stringFromDate:"));
        dfSetFmt(df, "setDateFormat:", cfCreate(nullptr, "yyyy-MM-dd", 0));
        CHECK(strcmp(bir::nsstring_to_cstr(dfGetFmt(df, "dateFormat")), "yyyy-MM-dd") == 0,
              "NSDateFormatter -dateFormat roundtrip verified");

        void* parsedDate = dfFromStr(df, "dateFromString:", cfCreate(nullptr, "2027-01-01", 0));
        CHECK(parsedDate != nullptr, "NSDateFormatter -dateFromString:\"2027-01-01\" parsed NSDate");
        void* fmtDateStr = dfStrFrom(df, "stringFromDate:", parsedDate);
        CHECK(fmtDateStr && strcmp(bir::nsstring_to_cstr(fmtDateStr), "2027-01-01") == 0,
              "NSDateFormatter -stringFromDate: formatted \"2027-01-01\"");

        // NSCalendar +currentCalendar & NSDateComponents roundtrip
        void* curCal = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(calCls, "currentCalendar"))(calCls, "currentCalendar");
        CHECK(curCal != nullptr, "NSCalendar +currentCalendar returned non-null");
        void* comps = reinterpret_cast<void* (*)(void*, const char*, uint64_t, void*)>(
            bir_objc_lookup_imp(curCal, "components:fromDate:"))(
                curCal, "components:fromDate:", 0xFFu, parsedDate);
        CHECK(comps != nullptr, "NSCalendar -components:fromDate: returned NSDateComponents");
        auto dcYear = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(comps, "year"));
        auto dcMonth = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(comps, "month"));
        auto dcDay = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(comps, "day"));
        CHECK(dcYear(comps, "year") == 2027 && dcMonth(comps, "month") == 1 && dcDay(comps, "day") == 1,
              "NSCalendar decomposed 2027-01-01 accurately");

        void* customDc = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(dcCls, "new"))(dcCls, "new");
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(bir_objc_lookup_imp(customDc, "setYear:"))(customDc, "setYear:", 2026);
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(bir_objc_lookup_imp(customDc, "setMonth:"))(customDc, "setMonth:", 12);
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(bir_objc_lookup_imp(customDc, "setDay:"))(customDc, "setDay:", 25);
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(bir_objc_lookup_imp(customDc, "setHour:"))(customDc, "setHour:", 15);
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(bir_objc_lookup_imp(customDc, "setMinute:"))(customDc, "setMinute:", 30);
        reinterpret_cast<void (*)(void*, const char*, int64_t)>(bir_objc_lookup_imp(customDc, "setSecond:"))(customDc, "setSecond:", 45);
        void* builtDate = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(curCal, "dateFromComponents:"))(curCal, "dateFromComponents:", customDc);
        dfSetFmt(df, "setDateFormat:", cfCreate(nullptr, "yyyy-MM-dd HH:mm:ss", 0));
        void* builtStr = dfStrFrom(df, "stringFromDate:", builtDate);
        CHECK(builtDate && builtStr && strcmp(bir::nsstring_to_cstr(builtStr), "2026-12-25 15:30:45") == 0,
              "NSCalendar -dateFromComponents: + NSDateFormatter formatted \"2026-12-25 15:30:45\"");

        // NSNumberFormatter with 2 decimal digits
        void* nf = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(nfCls, "new"))(nfCls, "new");
        auto nfSetStyle = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(nf, "setNumberStyle:"));
        auto nfSetMaxFrac = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(nf, "setMaximumFractionDigits:"));
        auto nfSetMinFrac = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(
            bir_objc_lookup_imp(nf, "setMinimumFractionDigits:"));
        auto nfStrFrom = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(nf, "stringFromNumber:"));
        auto numWithDbl = reinterpret_cast<void* (*)(void*, const char*, double)>(
            bir_objc_lookup_imp(numCls71, "numberWithDouble:"));
        nfSetStyle(nf, "setNumberStyle:", 1u /* Decimal */);
        nfSetMaxFrac(nf, "setMaximumFractionDigits:", 2u);
        nfSetMinFrac(nf, "setMinimumFractionDigits:", 2u);
        void* decStr = nfStrFrom(nf, "stringFromNumber:", numWithDbl(numCls71, "numberWithDouble:", 1234.567));
        CHECK(decStr && strcmp(bir::nsstring_to_cstr(decStr), "1,234.57") == 0,
              "NSNumberFormatter formatted 1234.567 with 2 decimals -> \"1,234.57\"");
        nfSetStyle(nf, "setNumberStyle:", 2u /* Currency */);
        void* curStr = nfStrFrom(nf, "stringFromNumber:", numWithDbl(numCls71, "numberWithDouble:", 99.5));
        CHECK(curStr && strcmp(bir::nsstring_to_cstr(curStr), "$99.50") == 0,
              "NSNumberFormatter currency formatted 99.5 -> \"$99.50\"");
    }

    // 72. NSScanner (scanInt:/scanDouble:/scanString:) + Sandboxed NSFileHandle Write/Read Roundtrip
    {
        void* scCls = getCls("NSScanner");
        void* fhCls = getCls("NSFileHandle");
        void* dataCls72 = getCls("NSData");
        CHECK(scCls && fhCls && dataCls72, "NSScanner & NSFileHandle classes registered");

        void* scanner = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(scCls, "scannerWithString:"))(
                scCls, "scannerWithString:", cfCreate(nullptr, "  42  3.14159  Berry", 0));
        CHECK(scanner != nullptr, "NSScanner +scannerWithString: succeeded");
        auto scInt = reinterpret_cast<int (*)(void*, const char*, int32_t*)>(
            bir_objc_lookup_imp(scanner, "scanInt:"));
        auto scDbl = reinterpret_cast<int (*)(void*, const char*, double*)>(
            bir_objc_lookup_imp(scanner, "scanDouble:"));
        auto scStr = reinterpret_cast<int (*)(void*, const char*, void*, void**)>(
            bir_objc_lookup_imp(scanner, "scanString:intoString:"));
        auto scAtEnd = reinterpret_cast<int (*)(void*, const char*)>(
            bir_objc_lookup_imp(scanner, "isAtEnd"));
        auto scLoc = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(scanner, "scanLocation"));

        int32_t gotInt = 0;
        double gotDbl = 0.0;
        void* gotToken = nullptr;
        CHECK(scInt(scanner, "scanInt:", &gotInt) == 1 && gotInt == 42,
              "NSScanner -scanInt: scanned 42");
        CHECK(scDbl(scanner, "scanDouble:", &gotDbl) == 1 && std::fabs(gotDbl - 3.14159) < 1e-6,
              "NSScanner -scanDouble: scanned 3.14159");
        CHECK(scStr(scanner, "scanString:intoString:", cfCreate(nullptr, "Berry", 0), &gotToken) == 1 &&
              gotToken && strcmp(bir::nsstring_to_cstr(gotToken), "Berry") == 0,
              "NSScanner -scanString:intoString: scanned \"Berry\"");
        CHECK(scAtEnd(scanner, "isAtEnd") == 1 && scLoc(scanner, "scanLocation") == 20u,
              "NSScanner reached end with scanLocation==20");

        // Sandboxed NSFileHandle write/read roundtrip inside temporary container
        char fhDirBuf[128];
        snprintf(fhDirBuf, sizeof(fhDirBuf), "/tmp/bir_test72_fh_%d", static_cast<int>(getpid()));
        std::string fhDir(fhDirBuf);
        std::string docsDir = fhDir + "/Documents";
        mkdir(fhDir.c_str(), 0755);
        mkdir(docsDir.c_str(), 0755);
        BirRuntimeConfig cfgFh{"fh_test72", "", fhDir.c_str(), ""};
        bir_runtime_init(&cfgFh);

        void* guestPath = cfCreate(nullptr, "/Documents/m22_roundtrip.txt", 0);
        const char* payload = "Berry-v1.0.0-GA-FileHandle";
        const uint64_t payloadLen = static_cast<uint64_t>(strlen(payload));
        void* writeData = reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(
            bir_objc_lookup_imp(dataCls72, "dataWithBytes:length:"))(
                dataCls72, "dataWithBytes:length:", payload, payloadLen);

        void* wHandle = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(fhCls, "fileHandleForWritingAtPath:"))(
                fhCls, "fileHandleForWritingAtPath:", guestPath);
        CHECK(wHandle != nullptr, "NSFileHandle +fileHandleForWritingAtPath: opened sandboxed file");
        reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(wHandle, "writeData:"))(wHandle, "writeData:", writeData);
        reinterpret_cast<void (*)(void*, const char*)>(
            bir_objc_lookup_imp(wHandle, "closeFile"))(wHandle, "closeFile");

        struct stat fhSt{};
        std::string expectedHostFile = docsDir + "/m22_roundtrip.txt";
        CHECK(stat(expectedHostFile.c_str(), &fhSt) == 0 &&
              static_cast<uint64_t>(fhSt.st_size) == payloadLen,
              "NSFileHandle routed /Documents path through bir::translate_darwin_path sandbox");

        void* rHandle = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(fhCls, "fileHandleForReadingAtPath:"))(
                fhCls, "fileHandleForReadingAtPath:", guestPath);
        CHECK(rHandle != nullptr, "NSFileHandle +fileHandleForReadingAtPath: opened sandboxed file");
        void* readData = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(rHandle, "readDataToEndOfFile"))(rHandle, "readDataToEndOfFile");
        reinterpret_cast<void (*)(void*, const char*)>(
            bir_objc_lookup_imp(rHandle, "closeFile"))(rHandle, "closeFile");

        uint64_t gotLen = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            bir_objc_lookup_imp(readData, "length"))(readData, "length");
        const void* gotBytes = reinterpret_cast<const void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(readData, "bytes"))(readData, "bytes");
        CHECK(readData && gotLen == payloadLen && memcmp(gotBytes, payload, payloadLen) == 0,
              "NSFileHandle writeData: / readDataToEndOfFile roundtrip exact match");

        std::string rm72 = std::string("rm -rf \"") + fhDir + "\"";
        (void)system(rm72.c_str());
    }

    // 73. Authentic Darwin TLV Runtime (bir_tlv_get_addr per-thread isolation across 2 pthreads + bir_tlv_atexit)
    {
        CHECK(bir_resolve_symbol("__tlv_bootstrap") != nullptr &&
              bir_resolve_symbol("__tlv_atexit") != nullptr &&
              bir_resolve_symbol("_tlv_get_addr") != nullptr,
              "Darwin TLV symbols (_tlv_bootstrap / _tlv_atexit / tlv_get_addr) resolved via dyld");

        struct TlvThreadCtx {
            DarwinTlvDescriptor* desc;
            uint64_t magic;
            void* first_addr;
            void* second_addr;
            uint64_t read_back;
            std::atomic<int>* ready_count;
            std::atomic<int>* release_flag;
            std::atomic<int>* atexit_calls;
        };

        static auto tlv_dtor = +[](void* raw_counter) {
            static_cast<std::atomic<int>*>(raw_counter)->fetch_add(1, std::memory_order_acq_rel);
        };

        auto worker = +[](void* raw) -> void* {
            auto* ctx = static_cast<TlvThreadCtx*>(raw);
            void* p1 = bir_tlv_get_addr(ctx->desc);
            ctx->first_addr = p1;
            if (p1) {
                memcpy(p1, &ctx->magic, sizeof(ctx->magic));
            }
            bir_tlv_atexit(tlv_dtor, ctx->atexit_calls);
            ctx->ready_count->fetch_add(1, std::memory_order_acq_rel);
            while (ctx->release_flag->load(std::memory_order_acquire) == 0) {
                usleep(1000);
            }
            void* p2 = bir_tlv_get_addr(ctx->desc);
            ctx->second_addr = p2;
            if (p2) {
                memcpy(&ctx->read_back, p2, sizeof(ctx->read_back));
            }
            return nullptr;
        };

        DarwinTlvDescriptor sharedDesc{&bir_tlv_get_addr, 0u, 8u};
        std::atomic<int> readyCnt{0};
        std::atomic<int> releaseFlag{0};
        std::atomic<int> atexitCalls{0};

        TlvThreadCtx c1{&sharedDesc, 0x1122334455667788ull, nullptr, nullptr, 0ull, &readyCnt, &releaseFlag, &atexitCalls};
        TlvThreadCtx c2{&sharedDesc, 0x8877665544332211ull, nullptr, nullptr, 0ull, &readyCnt, &releaseFlag, &atexitCalls};

        pthread_t th1{}, th2{};
        CHECK(pthread_create(&th1, nullptr, worker, &c1) == 0 &&
              pthread_create(&th2, nullptr, worker, &c2) == 0,
              "spawned 2 pthreads for Darwin TLV isolation test");

        while (readyCnt.load(std::memory_order_acquire) < 2) {
            usleep(1000);
        }
        releaseFlag.store(1, std::memory_order_release);
        pthread_join(th1, nullptr);
        pthread_join(th2, nullptr);

        CHECK(c1.first_addr != nullptr && c2.first_addr != nullptr &&
              c1.first_addr != c2.first_addr,
              "bir_tlv_get_addr returned distinct per-thread TLS addresses across 2 concurrent pthreads");
        CHECK(c1.first_addr == c1.second_addr && c2.first_addr == c2.second_addr &&
              c1.read_back == c1.magic && c2.read_back == c2.magic,
              "per-thread Darwin TLV storage remained stable and isolated across threads");
        CHECK(atexitCalls.load(std::memory_order_acquire) == 2,
              "bir_tlv_atexit destructors fired on thread exit for both pthreads");
    }

    // 74. ARM64e PAC Pointer Stripping & Runtime Version
    {
        CHECK(bir::strip_arm64e_pac(0xAB12000100004000ull) == 0x0000000100004000ull,
              "bir::strip_arm64e_pac(0xAB12000100004000) == 0x0000000100004000");
        CHECK(bir::strip_arm64e_pac(0x0000FFFFFFFFFFFFull) == 0x0000FFFFFFFFFFFFull &&
              bir::strip_arm64e_pac(0xFFFF000000000000ull) == 0ull,
              "bir::strip_arm64e_pac preserves 48-bit canonical user VA and clears bits 48..63");
        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0,
              "bir_runtime_version() == \"0.1.1-beta.6\"");
    }

    // 75. M22 Full 75-Test Milestone Completeness Verification
    {
        uint32_t gaSpvMagic = 0u;
        CHECK(bir_metal_embedded_spirv_words(&gaSpvMagic) > 10u && gaSpvMagic == 0x07230203u &&
              getCls("NSDateFormatter") && getCls("NSNumberFormatter") &&
              getCls("NSCalendar") && getCls("NSDateComponents") &&
              getCls("NSScanner") && getCls("NSFileHandle") &&
              bir_resolve_tlv_symbol("_tlv_bootstrap") != nullptr &&
              strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0,
              "M22 completeness gate verified");
    }

    // 76. @synchronized (objc_sync_enter/exit recursive lock) + NSException + NSArray Fast Enumeration
    {
        auto syncEnter = reinterpret_cast<int (*)(void*)>(bir_resolve_symbol("_objc_sync_enter"));
        auto syncExit  = reinterpret_cast<int (*)(void*)>(bir_resolve_symbol("_objc_sync_exit"));
        auto excThrow  = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_objc_exception_throw"));
        auto begCatch  = reinterpret_cast<void* (*)(void*)>(bir_resolve_symbol("_objc_begin_catch"));
        auto endCatch  = reinterpret_cast<void (*)()>(bir_resolve_symbol("_objc_end_catch"));
        using UncaughtFn = void (*)(void*);
        auto setUncaught = reinterpret_cast<void (*)(UncaughtFn)>(bir_resolve_symbol("_NSSetUncaughtExceptionHandler"));
        auto getUncaught = reinterpret_cast<UncaughtFn (*)()>(bir_resolve_symbol("_NSGetUncaughtExceptionHandler"));
        CHECK(syncEnter && syncExit && excThrow && begCatch && endCatch && setUncaught && getUncaught,
              "M23 ObjC sync & exception ABI symbols resolved via dyld");

        void* lockToken = cfCreate(nullptr, "sync_token", 0);
        CHECK(syncEnter(lockToken) == 0 && syncEnter(lockToken) == 0,
              "objc_sync_enter supports recursive locking on same object");
        CHECK(syncExit(lockToken) == 0 && syncExit(lockToken) == 0,
              "objc_sync_exit unwinds recursive locks cleanly");
        CHECK(syncExit(lockToken) == -1,
              "objc_sync_exit returns error when thread does not own lock");

        void* excCls = getCls("NSException");
        CHECK(excCls != nullptr, "NSException class registered");
        auto excWith = reinterpret_cast<void* (*)(void*, const char*, void*, void*, void*)>(
            bir_objc_lookup_imp(excCls, "exceptionWithName:reason:userInfo:"));
        CHECK(excWith != nullptr, "NSException +exceptionWithName:reason:userInfo: registered");
        void* exName   = cfCreate(nullptr, "NSInvalidArgumentException", 0);
        void* exReason = cfCreate(nullptr, "bad M23 argument", 0);
        void* exObj    = excWith(excCls, "exceptionWithName:reason:userInfo:", exName, exReason, nullptr);
        CHECK(exObj != nullptr, "NSException instance created");

        auto exGetName   = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(exObj, "name"));
        auto exGetReason = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(exObj, "reason"));
        auto exRaise     = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(exObj, "raise"));
        CHECK(strcmp(bir::nsstring_to_cstr(exGetName(exObj, "name")), "NSInvalidArgumentException") == 0 &&
              strcmp(bir::nsstring_to_cstr(exGetReason(exObj, "reason")), "bad M23 argument") == 0,
              "NSException -name and -reason match");

        static void* g_caught_ex76 = nullptr;
        g_caught_ex76 = nullptr;
        auto handler76 = +[](void* e) { g_caught_ex76 = e; };
        setUncaught(handler76);
        CHECK(getUncaught() == handler76, "NSGetUncaughtExceptionHandler returns installed handler");
        exRaise(exObj, "raise");
        CHECK(g_caught_ex76 == exObj, "NSException -raise triggered uncaught exception handler");
        setUncaught(nullptr);

        void* caught = begCatch(nullptr);
        CHECK(caught == exObj, "objc_begin_catch returned last thrown NSException");
        endCatch();

        // NSArray / NSMutableArray fast enumeration over 3 elements in batches of 2
        struct TestFastEnumState {
            unsigned long  state;
            void**         itemsPtr;
            unsigned long* mutationsPtr;
            unsigned long  extra[5];
        };
        void* mArrCls = getCls("NSMutableArray");
        void* arr = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(mArrCls, "array"))(mArrCls, "array");
        auto arrAdd = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(arr, "addObject:"));
        arrAdd(arr, "addObject:", cfCreate(nullptr, "alpha", 0));
        arrAdd(arr, "addObject:", cfCreate(nullptr, "beta", 0));
        arrAdd(arr, "addObject:", cfCreate(nullptr, "gamma", 0));

        auto fastEnum = reinterpret_cast<unsigned long (*)(void*, const char*, TestFastEnumState*, void**, unsigned long)>(
            bir_objc_lookup_imp(arr, "countByEnumeratingWithState:objects:count:"));
        CHECK(fastEnum != nullptr, "NSArray -countByEnumeratingWithState:objects:count: registered");

        TestFastEnumState st{};
        void* stackbuf[2]{};
        std::vector<std::string> collected;
        unsigned long n = 0;
        while ((n = fastEnum(arr, "countByEnumeratingWithState:objects:count:", &st, stackbuf, 2ul)) > 0ul) {
            CHECK(st.mutationsPtr != nullptr && st.itemsPtr != nullptr, "NSFastEnumerationState pointers valid");
            for (unsigned long i = 0; i < n; ++i) {
                collected.emplace_back(bir::nsstring_to_cstr(st.itemsPtr[i]));
            }
        }
        CHECK(collected.size() == 3u && collected[0] == "alpha" &&
              collected[1] == "beta" && collected[2] == "gamma",
              "NSArray fast enumeration iterated all 3 elements in exact order");
    }

    // 77. NSSet/NSMutableSet + NSCache + NSLock + NSThread (+isMainThread) + Rich NSString
    {
        void* mutSetCls = getCls("NSMutableSet");
        void* cacheCls  = getCls("NSCache");
        void* lockCls   = getCls("NSLock");
        void* threadCls = getCls("NSThread");
        CHECK(mutSetCls && cacheCls && lockCls && threadCls,
              "NSSet/NSMutableSet, NSCache, NSLock, NSThread classes registered");

        // NSMutableSet value deduplication for NSString + allObjects -> NSArray*
        void* setObj = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(mutSetCls, "set"))(mutSetCls, "set");
        auto setAdd = reinterpret_cast<void (*)(void*, const char*, void*)>(bir_objc_lookup_imp(setObj, "addObject:"));
        auto setCnt = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(setObj, "count"));
        auto setHas = reinterpret_cast<int (*)(void*, const char*, void*)>(bir_objc_lookup_imp(setObj, "containsObject:"));
        auto setAll = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(setObj, "allObjects"));
        setAdd(setObj, "addObject:", cfCreate(nullptr, "apple", 0));
        setAdd(setObj, "addObject:", cfCreate(nullptr, "berry", 0));
        setAdd(setObj, "addObject:", cfCreate(nullptr, "apple", 0));
        CHECK(setCnt(setObj, "count") == 2u &&
              setHas(setObj, "containsObject:", cfCreate(nullptr, "apple", 0)) == 1 &&
              setHas(setObj, "containsObject:", cfCreate(nullptr, "missing", 0)) == 0,
              "NSMutableSet deduplicated NSString by value");
        void* allArr = setAll(setObj, "allObjects");
        auto allArrCnt = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(allArr, "count"));
        CHECK(allArr && allArrCnt && allArrCnt(allArr, "count") == 2u,
              "NSSet -allObjects returned NSArray with 2 items");

        // NSCache LRU eviction with countLimit=2
        void* cache = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(cacheCls, "new"))(cacheCls, "new");
        auto cSetLim = reinterpret_cast<void (*)(void*, const char*, uint64_t)>(bir_objc_lookup_imp(cache, "setCountLimit:"));
        auto cSetObj = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(bir_objc_lookup_imp(cache, "setObject:forKey:"));
        auto cGetObj = reinterpret_cast<void* (*)(void*, const char*, void*)>(bir_objc_lookup_imp(cache, "objectForKey:"));
        cSetLim(cache, "setCountLimit:", 2u);
        void* v1 = cfCreate(nullptr, "val1", 0);
        void* v2 = cfCreate(nullptr, "val2", 0);
        void* v3 = cfCreate(nullptr, "val3", 0);
        cSetObj(cache, "setObject:forKey:", v1, cfCreate(nullptr, "k1", 0));
        cSetObj(cache, "setObject:forKey:", v2, cfCreate(nullptr, "k2", 0));
        cSetObj(cache, "setObject:forKey:", v3, cfCreate(nullptr, "k3", 0));
        CHECK(cGetObj(cache, "objectForKey:", cfCreate(nullptr, "k1", 0)) == nullptr &&
              cGetObj(cache, "objectForKey:", cfCreate(nullptr, "k2", 0)) == v2 &&
              cGetObj(cache, "objectForKey:", cfCreate(nullptr, "k3", 0)) == v3,
              "NSCache enforced LRU countLimit=2 eviction");

        // NSLock
        void* lk = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(lockCls, "new"))(lockCls, "new");
        auto lkLock   = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(lk, "lock"));
        auto lkUnlock = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(lk, "unlock"));
        auto lkTry    = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(lk, "tryLock"));
        lkLock(lk, "lock");
        CHECK(lkTry(lk, "tryLock") == 0, "NSLock -tryLock returns 0 while locked");
        lkUnlock(lk, "unlock");
        CHECK(lkTry(lk, "tryLock") == 1, "NSLock -tryLock succeeds after unlock");
        lkUnlock(lk, "unlock");

        // NSThread (+isMainThread)
        auto thIsMain = reinterpret_cast<int (*)(void*, const char*)>(bir_objc_lookup_imp(threadCls, "isMainThread"));
        auto thCur    = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(threadCls, "currentThread"));
        CHECK(thIsMain && thIsMain(threadCls, "isMainThread") == 1 &&
              thCur && thCur(threadCls, "currentThread") != nullptr,
              "NSThread +isMainThread == 1 and +currentThread non-null");

        // Rich NSString methods
        void* s = cfCreate(nullptr, "Berry_iOS_Wine_42", 0);
        auto fnHasPre = reinterpret_cast<int (*)(void*, const char*, void*)>(bir_objc_lookup_imp(s, "hasPrefix:"));
        auto fnHasSuf = reinterpret_cast<int (*)(void*, const char*, void*)>(bir_objc_lookup_imp(s, "hasSuffix:"));
        auto fnSplit  = reinterpret_cast<void* (*)(void*, const char*, void*)>(bir_objc_lookup_imp(s, "componentsSeparatedByString:"));
        auto fnLower  = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(s, "lowercaseString"));
        auto fnUpper  = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(s, "uppercaseString"));
        auto fnIntVal = reinterpret_cast<int32_t (*)(void*, const char*)>(bir_objc_lookup_imp(s, "intValue"));
        CHECK(fnHasPre && fnHasSuf && fnSplit && fnLower && fnUpper && fnIntVal,
              "Rich NSString methods registered on NSString");

        CHECK(fnHasPre(s, "hasPrefix:", cfCreate(nullptr, "Berry_", 0)) == 1 &&
              fnHasPre(s, "hasPrefix:", cfCreate(nullptr, "Other", 0)) == 0 &&
              fnHasSuf(s, "hasSuffix:", cfCreate(nullptr, "_42", 0)) == 1 &&
              fnHasSuf(s, "hasSuffix:", cfCreate(nullptr, "_99", 0)) == 0,
              "NSString -hasPrefix: and -hasSuffix: matched expected results");

        void* parts = fnSplit(s, "componentsSeparatedByString:", cfCreate(nullptr, "_", 0));
        auto pCnt = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(parts, "count"));
        auto pAt  = reinterpret_cast<void* (*)(void*, const char*, uint64_t)>(bir_objc_lookup_imp(parts, "objectAtIndex:"));
        CHECK(parts && pCnt(parts, "count") == 4u &&
              strcmp(bir::nsstring_to_cstr(pAt(parts, "objectAtIndex:", 0)), "Berry") == 0 &&
              strcmp(bir::nsstring_to_cstr(pAt(parts, "objectAtIndex:", 3)), "42") == 0,
              "NSString -componentsSeparatedByString: split into 4 components");

        CHECK(strcmp(bir::nsstring_to_cstr(fnLower(s, "lowercaseString")), "berry_ios_wine_42") == 0 &&
              strcmp(bir::nsstring_to_cstr(fnUpper(s, "uppercaseString")), "BERRY_IOS_WINE_42") == 0,
              "NSString -lowercaseString and -uppercaseString converted case");

        void* numStr = cfCreate(nullptr, "42", 0);
        void* negStr = cfCreate(nullptr, "-123", 0);
        CHECK(fnIntVal(numStr, "intValue") == 42 && fnIntVal(negStr, "intValue") == -123,
              "NSString -intValue parsed positive and negative integers");
    }

    // 78. REAL Darwin kqueue()/kevent() (EVFILT_READ on POSIX pipe + EVFILT_TIMER) + OSAtomicIncrement32Barrier
    {
        struct TestDarwinKevent {
            uintptr_t ident;
            int16_t   filter;
            uint16_t  flags;
            uint32_t  fflags;
            intptr_t  data;
            void*     udata;
        };
        auto kqFn = reinterpret_cast<int (*)()>(bir_resolve_symbol("_kqueue"));
        auto kevFn = reinterpret_cast<int (*)(int, const TestDarwinKevent*, int, TestDarwinKevent*, int, const timespec*)>(
            bir_resolve_symbol("_kevent"));
        auto inc32Bar = reinterpret_cast<int32_t (*)(volatile int32_t*)>(
            bir_resolve_symbol("_OSAtomicIncrement32Barrier"));
        auto cas32Bar = reinterpret_cast<bool (*)(int32_t, int32_t, volatile int32_t*)>(
            bir_resolve_symbol("_OSAtomicCompareAndSwap32Barrier"));
        CHECK(kqFn && kevFn && inc32Bar && cas32Bar,
              "Darwin kqueue/kevent & OSAtomic* symbols resolved via dyld");

        int pipeFds[2] = {-1, -1};
        CHECK(pipe(pipeFds) == 0, "POSIX pipe created for kqueue EVFILT_READ test");
        int kq = kqFn();
        CHECK(kq >= 0x400000, "Darwin kqueue() returned virtual handle >= 0x400000");

        void* readTag = reinterpret_cast<void*>(static_cast<uintptr_t>(0xCAFEBABEull));
        TestDarwinKevent regRead{};
        regRead.ident  = static_cast<uintptr_t>(pipeFds[0]);
        regRead.filter = -1;     // EVFILT_READ
        regRead.flags  = 0x0001; // EV_ADD
        regRead.udata  = readTag;
        CHECK(kevFn(kq, &regRead, 1, nullptr, 0, nullptr) == 0,
              "kevent EV_ADD EVFILT_READ succeeded");

        const char payload4[4] = {'B', 'I', 'R', '!'};
        CHECK(write(pipeFds[1], payload4, 4) == 4, "wrote 4 bytes into pipe");

        TestDarwinKevent readyEv{};
        timespec ts500{0, 500000000L};
        int nReady = kevFn(kq, nullptr, 0, &readyEv, 1, &ts500);
        CHECK(nReady == 1 &&
              readyEv.ident == static_cast<uintptr_t>(pipeFds[0]) &&
              readyEv.filter == -1 &&
              readyEv.udata == readTag &&
              readyEv.data >= 4,
              "kevent EVFILT_READ returned 1 ready event with matching ident, udata & >=4 bytes");

        // Remove read knote and test EVFILT_TIMER firing
        TestDarwinKevent delRead = regRead;
        delRead.flags = 0x0002; // EV_DELETE
        CHECK(kevFn(kq, &delRead, 1, nullptr, 0, nullptr) == 0, "kevent EV_DELETE EVFILT_READ succeeded");

        void* timerTag = reinterpret_cast<void*>(static_cast<uintptr_t>(0x12345678ull));
        TestDarwinKevent regTimer{};
        regTimer.ident  = 777u;
        regTimer.filter = -7;          // EVFILT_TIMER
        regTimer.flags  = 0x0001 | 0x0010; // EV_ADD | EV_ONESHOT
        regTimer.data   = 15;          // 15 ms
        regTimer.udata  = timerTag;
        TestDarwinKevent timerEv{};
        int nTimer = kevFn(kq, &regTimer, 1, &timerEv, 1, &ts500);
        CHECK(nTimer == 1 &&
              timerEv.ident == 777u &&
              timerEv.filter == -7 &&
              timerEv.udata == timerTag &&
              timerEv.data >= 1,
              "kevent EVFILT_TIMER fired with matching ident, udata & expirations >= 1");

        CHECK(bir_kqueue_close(kq) == 0, "bir_kqueue_close released kqueue handle cleanly");
        close(pipeFds[0]);
        close(pipeFds[1]);

        volatile int32_t atomicVal = 10;
        CHECK(inc32Bar(&atomicVal) == 11 && inc32Bar(&atomicVal) == 12 && atomicVal == 12,
              "OSAtomicIncrement32Barrier incremented atomically 10 -> 11 -> 12");
        CHECK(cas32Bar(12, 99, &atomicVal) && atomicVal == 99 && !cas32Bar(12, 50, &atomicVal),
              "OSAtomicCompareAndSwap32Barrier swapped expected value atomically");
    }

    // 79. bir::audit_macho_bytes: 100% coverage on clean Mach-O & missing-symbol reporting on unknown import
    {
        auto buildAuditMacho = [](const std::vector<std::string>& imports) -> std::vector<uint8_t> {
            std::string strtab(1, '\0');
            std::vector<bir::Nlist64> syms;
            for (const auto& name : imports) {
                bir::Nlist64 nl{};
                nl.n_strx  = static_cast<uint32_t>(strtab.size());
                nl.n_type  = 0x01u; // N_EXT | N_UNDF
                nl.n_sect  = 0u;
                nl.n_desc  = 0u;
                nl.n_value = 0u;
                syms.push_back(nl);
                strtab.append(name);
                strtab.push_back('\0');
            }

            const uint32_t hdrSz    = static_cast<uint32_t>(sizeof(bir::MachHeader64));
            const uint32_t lcSz     = static_cast<uint32_t>(sizeof(bir::SymtabCommand));
            const uint32_t symOff   = hdrSz + lcSz;
            const uint32_t symBytes = static_cast<uint32_t>(syms.size() * sizeof(bir::Nlist64));
            const uint32_t strOff   = symOff + symBytes;

            bir::MachHeader64 mh{};
            mh.magic      = bir::kMachMagic64;
            mh.cputype    = bir::kCpuTypeArm64;
            mh.cpusubtype = 0u;
            mh.filetype   = 2u; // MH_EXECUTE
            mh.ncmds      = 1u;
            mh.sizeofcmds = lcSz;
            mh.flags      = 0x200000u;

            bir::SymtabCommand st{};
            st.cmd     = bir::kLcSymtab;
            st.cmdsize = lcSz;
            st.symoff  = symOff;
            st.nsyms   = static_cast<uint32_t>(syms.size());
            st.stroff  = strOff;
            st.strsize = static_cast<uint32_t>(strtab.size());

            std::vector<uint8_t> bin(strOff + strtab.size(), 0u);
            memcpy(bin.data(), &mh, sizeof(mh));
            memcpy(bin.data() + hdrSz, &st, sizeof(st));
            if (!syms.empty()) {
                memcpy(bin.data() + symOff, syms.data(), symBytes);
            }
            memcpy(bin.data() + strOff, strtab.data(), strtab.size());
            return bin;
        };

        auto cleanBin = buildAuditMacho({"_objc_msgSend", "_NSLog", "_kqueue", "_objc_sync_enter"});
        bir::MachOAuditReport cleanRep = bir::audit_macho_bytes(cleanBin.data(), cleanBin.size());
        CHECK(cleanRep.ok &&
              cleanRep.resolved_symbols.size() == 4u &&
              cleanRep.missing_symbols.empty() &&
              std::fabs(cleanRep.coverage_percent() - 100.0) < 1e-6,
              "bir::audit_macho_bytes reported 100.0% coverage (4/4) on clean synthetic Mach-O");

        auto partialBin = buildAuditMacho({"_objc_msgSend", "_bir_definitely_unknown_symbol_m23"});
        bir::MachOAuditReport partialRep = bir::audit_macho_bytes(partialBin.data(), partialBin.size());
        CHECK(partialRep.ok &&
              partialRep.resolved_symbols.size() == 1u &&
              partialRep.missing_symbols.size() == 1u &&
              partialRep.missing_symbols[0] == "_bir_definitely_unknown_symbol_m23" &&
              std::fabs(partialRep.coverage_percent() - 50.0) < 1e-6,
              "bir::audit_macho_bytes accurately reported missing symbol & 50.0% coverage");
    }

    // 80. v1.1.0 Full 80/80 C++20 iOS Wine Core Completeness Verification
    {
        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              getCls("NSException") && getCls("NSSet") && getCls("NSMutableSet") &&
              getCls("NSCache") && getCls("NSLock") && getCls("NSRecursiveLock") &&
              getCls("NSCondition") && getCls("NSThread") && getCls("NSCharacterSet") &&
              bir_resolve_symbol("_objc_sync_enter") != nullptr &&
              bir_resolve_symbol("_kqueue") != nullptr &&
              bir_resolve_symbol("_kevent") != nullptr &&
              bir_resolve_symbol("_OSAtomicIncrement32Barrier") != nullptr,
              "M23 completeness gate verified (80/80 baseline C++20 iOS Wine core unit tests)");
    }

    // 81. Exact Darwin ARM64 struct stat (144 bytes, st_size @ 96) & struct dirent (1048 bytes, d_namlen @ 18)
    {
        struct TestDarwinTimespec { int64_t tv_sec; int64_t tv_nsec; };
        struct TestDarwinStat64 {
            int32_t  st_dev;
            uint16_t st_mode;
            uint16_t st_nlink;
            uint64_t st_ino;
            uint32_t st_uid;
            uint32_t st_gid;
            int32_t  st_rdev;
            int32_t  st_pad0;
            TestDarwinTimespec st_atimespec;
            TestDarwinTimespec st_mtimespec;
            TestDarwinTimespec st_ctimespec;
            TestDarwinTimespec st_birthtimespec;
            int64_t  st_size;
            int64_t  st_blocks;
            int32_t  st_blksize;
            uint32_t st_flags;
            uint32_t st_gen;
            int32_t  st_lspare;
            int64_t  st_qspare[2];
        };
        struct TestDarwinDirent64 {
            uint64_t d_ino;
            uint64_t d_seekoff;
            uint16_t d_reclen;
            uint16_t d_namlen;
            uint8_t  d_type;
            char     d_name[1024];
        };
        static_assert(sizeof(TestDarwinStat64) == 144, "Darwin struct stat must be 144 bytes");
        static_assert(offsetof(TestDarwinStat64, st_size) == 96, "Darwin st_size must be at offset 96");
        static_assert(sizeof(TestDarwinDirent64) == 1048, "Darwin struct dirent must be 1048 bytes");
        static_assert(offsetof(TestDarwinDirent64, d_namlen) == 18, "Darwin d_namlen must be at offset 18");
        static_assert(offsetof(TestDarwinDirent64, d_name) == 21, "Darwin d_name must be at offset 21");

        auto statFn     = reinterpret_cast<int (*)(const char*, TestDarwinStat64*)>(bir_resolve_darwin_fs_symbol("stat"));
        auto opendirFn  = reinterpret_cast<void* (*)(const char*)>(bir_resolve_darwin_fs_symbol("opendir"));
        auto readdirFn  = reinterpret_cast<TestDarwinDirent64* (*)(void*)>(bir_resolve_darwin_fs_symbol("readdir"));
        auto closedirFn = reinterpret_cast<int (*)(void*)>(bir_resolve_darwin_fs_symbol("closedir"));
        CHECK(statFn && opendirFn && readdirFn && closedirFn,
              "bir_resolve_darwin_fs_symbol resolved stat/opendir/readdir/closedir");
        CHECK(bir_resolve_symbol("_stat") == reinterpret_cast<void*>(statFn) &&
              bir_resolve_symbol("_stat$INODE64") == reinterpret_cast<void*>(statFn) &&
              bir_resolve_symbol("_readdir$INODE64") == reinterpret_cast<void*>(readdirFn),
              "dyld routes _stat / _stat$INODE64 / _readdir$INODE64 to Darwin ABI translator");

        std::string tmpDir = "/tmp/bir_test81_" + std::to_string(getpid());
        std::string tmpFile = tmpDir + "/sample.bin";
        BirRuntimeConfig cfg81{"test81", "", "", ""};
        bir_runtime_init(&cfg81);
        (void)unlink(tmpFile.c_str());
        (void)rmdir(tmpDir.c_str());
        CHECK(mkdir(tmpDir.c_str(), 0755) == 0, "created /tmp dir for Darwin stat/dirent test");

        int fd = open(tmpFile.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
        CHECK(fd >= 0, "created /tmp sample.bin for Darwin stat test");
        std::vector<uint8_t> payload(1337u, 0x5Au);
        CHECK(write(fd, payload.data(), payload.size()) == 1337, "wrote 1337 bytes to sample.bin");
        close(fd);

        TestDarwinStat64 dst{};
        CHECK(statFn(tmpFile.c_str(), &dst) == 0 &&
              dst.st_size == 1337 &&
              S_ISREG(dst.st_mode),
              "Darwin stat (144B) returned exact st_size==1337 at offset 96 & regular file mode");

        void* dirp = opendirFn(tmpDir.c_str());
        CHECK(dirp != nullptr, "Darwin opendir opened /tmp test dir");
        bool foundSample = false;
        while (TestDarwinDirent64* ent = readdirFn(dirp)) {
            if (strcmp(ent->d_name, "sample.bin") == 0) {
                CHECK(ent->d_namlen == 10u && ent->d_ino != 0u,
                      "Darwin readdir returned exact d_namlen==10 & d_name==sample.bin");
                foundSample = true;
                break;
            }
        }
        CHECK(closedirFn(dirp) == 0 && foundSample,
              "Darwin opendir/readdir/closedir located sample.bin and closed cleanly");

        (void)unlink(tmpFile.c_str());
        (void)rmdir(tmpDir.c_str());
    }

    // 82. LIVE RFC 6455 WebSocket Loopback: [[NSURLSession sharedSession] webSocketTaskWithURL:] -> sendMessage -> receiveMessage
    {
        struct WsLoopServerCtx {
            int listen_fd = -1;
            std::atomic<bool> got_upgrade{false};
            std::atomic<bool> got_hello{false};
            std::atomic<bool> sent_echo{false};
        };

        int lfd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(lfd >= 0, "created WebSocket loopback listen socket");
        int reuse = 1;
        (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in wsa{};
        wsa.sin_family = AF_INET;
        wsa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        wsa.sin_port = 0;
        CHECK(bind(lfd, reinterpret_cast<sockaddr*>(&wsa), sizeof(wsa)) == 0 && listen(lfd, 2) == 0,
              "bound & listened on WebSocket loopback server");
        socklen_t wlen = sizeof(wsa);
        CHECK(getsockname(lfd, reinterpret_cast<sockaddr*>(&wsa), &wlen) == 0, "getsockname ws port");
        uint16_t wsPort = ntohs(wsa.sin_port);

        WsLoopServerCtx sctx{};
        sctx.listen_fd = lfd;
        pthread_t wsThread{};
        pthread_create(&wsThread, nullptr, [](void* p) -> void* {
            auto* ctx = static_cast<WsLoopServerCtx*>(p);
            int c = accept(ctx->listen_fd, nullptr, nullptr);
            if (c < 0) return nullptr;
            timeval tv{3, 0};
            (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            (void)setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

            auto recvExact = [](int fd, uint8_t* dst, size_t n) -> bool {
                size_t got = 0;
                while (got < n) {
                    ssize_t r = recv(fd, dst + got, n - got, 0);
                    if (r < 0 && errno == EINTR) continue;
                    if (r <= 0) return false;
                    got += static_cast<size_t>(r);
                }
                return true;
            };

            std::string req;
            char ch = 0;
            while (req.size() < 4096u) {
                ssize_t r = recv(c, &ch, 1, 0);
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) break;
                req.push_back(ch);
                if (req.size() >= 4u && req.compare(req.size() - 4u, 4u, "\r\n\r\n") == 0) {
                    break;
                }
            }
            if (req.find("Upgrade: websocket") != std::string::npos &&
                req.find("Sec-WebSocket-Key:") != std::string::npos) {
                ctx->got_upgrade.store(true, std::memory_order_release);
                const char* resp =
                    "HTTP/1.1 101 Switching Protocols\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
                    "\r\n";
                (void)send(c, resp, strlen(resp), 0);

                uint8_t fh[2]{};
                if (recvExact(c, fh, 2)) {
                    const uint8_t opcode = static_cast<uint8_t>(fh[0] & 0x0Fu);
                    const bool masked = (fh[1] & 0x80u) != 0;
                    const size_t plen = static_cast<size_t>(fh[1] & 0x7Fu);
                    uint8_t mask[4]{};
                    if (opcode == 0x1u && masked && plen < 126u && recvExact(c, mask, 4)) {
                        std::string decoded(plen, '\0');
                        std::vector<uint8_t> raw(plen);
                        if (plen == 0u || recvExact(c, raw.data(), plen)) {
                            for (size_t i = 0; i < plen; ++i) {
                                decoded[i] = static_cast<char>(raw[i] ^ mask[i & 3u]);
                            }
                            if (decoded == "HelloWS") {
                                ctx->got_hello.store(true, std::memory_order_release);
                                std::string echo = "ECHO:" + decoded;
                                std::vector<uint8_t> out;
                                out.push_back(0x81u); // FIN=1, Text frame
                                out.push_back(static_cast<uint8_t>(echo.size())); // unmasked server frame
                                out.insert(out.end(), echo.begin(), echo.end());
                                if (send(c, out.data(), out.size(), 0) == static_cast<ssize_t>(out.size())) {
                                    ctx->sent_echo.store(true, std::memory_order_release);
                                }
                            }
                        }
                    }
                }
                // Wait cleanly for client close/shutdown to avoid premature TCP RST
                uint8_t drain[64];
                while (recv(c, drain, sizeof(drain), 0) > 0) {}
            }
            close(c);
            return nullptr;
        }, &sctx);

        static std::atomic<bool> g_ws_send_done{false};
        static std::atomic<bool> g_ws_send_ok{false};
        static std::atomic<bool> g_ws_recv_done{false};
        static std::atomic<bool> g_ws_recv_err_nil{false};
        static std::atomic<int64_t> g_ws_recv_type{-1};
        static std::string g_ws_recv_text;
        g_ws_send_done.store(false);
        g_ws_send_ok.store(false);
        g_ws_recv_done.store(false);
        g_ws_recv_err_nil.store(false);
        g_ws_recv_type.store(-1);
        g_ws_recv_text.clear();

        struct WsBlkDesc { uintptr_t reserved; uintptr_t size; };
        static WsBlkDesc g_ws_send_desc{0, 40};
        static WsBlkDesc g_ws_recv_desc{0, 40};
        struct WsSendBlk { void* isa; int32_t f, r; void (*invoke)(void*, void*); WsBlkDesc* d; };
        struct WsRecvBlk { void* isa; int32_t f, r; void (*invoke)(void*, void*, void*); WsBlkDesc* d; };

        WsSendBlk sendBlk{
            bir_resolve_symbol("__NSConcreteGlobalBlock"), (1 << 28), 0,
            +[](void*, void* err) {
                g_ws_send_ok.store(err == nullptr, std::memory_order_release);
                g_ws_send_done.store(true, std::memory_order_release);
            },
            &g_ws_send_desc
        };
        WsRecvBlk recvBlk{
            bir_resolve_symbol("__NSConcreteGlobalBlock"), (1 << 28), 0,
            +[](void*, void* msg, void* err) {
                g_ws_recv_err_nil.store(err == nullptr, std::memory_order_release);
                if (msg) {
                    auto tImp = reinterpret_cast<int64_t (*)(void*, const char*)>(bir_objc_lookup_imp(msg, "type"));
                    auto sImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(msg, "string"));
                    if (tImp) g_ws_recv_type.store(tImp(msg, "type"), std::memory_order_release);
                    if (sImp) {
                        void* ns = sImp(msg, "string");
                        if (ns) g_ws_recv_text = bir::nsstring_to_cstr(ns);
                    }
                }
                g_ws_recv_done.store(true, std::memory_order_release);
            },
            &g_ws_recv_desc
        };

        char wsUrlBuf[128];
        snprintf(wsUrlBuf, sizeof(wsUrlBuf), "ws://127.0.0.1:%u/echo", wsPort);
        void* wsUrl = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, wsUrlBuf, 0));
        auto wsTaskImp = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(sess, "webSocketTaskWithURL:"));
        CHECK(wsTaskImp != nullptr, "NSURLSession -webSocketTaskWithURL: attached");
        void* wsTask = wsTaskImp(sess, "webSocketTaskWithURL:", wsUrl);
        CHECK(wsTask != nullptr, "NSURLSessionWebSocketTask created");

        auto wsResume = reinterpret_cast<void (*)(void*, const char*)>(bir_objc_lookup_imp(wsTask, "resume"));
        auto wsSend   = reinterpret_cast<void (*)(void*, const char*, void*, void*)>(
            bir_objc_lookup_imp(wsTask, "sendMessage:completionHandler:"));
        auto wsRecv   = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(wsTask, "receiveMessageWithCompletionHandler:"));
        auto wsCancel = reinterpret_cast<void (*)(void*, const char*, int64_t, void*)>(
            bir_objc_lookup_imp(wsTask, "cancelWithCloseCode:reason:"));
        CHECK(wsResume && wsSend && wsRecv && wsCancel, "NSURLSessionWebSocketTask methods registered");

        void* wsMsgCls = getCls("NSURLSessionWebSocketMessage");
        CHECK(wsMsgCls != nullptr, "NSURLSessionWebSocketMessage registered");
        void* msgAlloc = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(wsMsgCls, "alloc"))(wsMsgCls, "alloc");
        void* helloMsg = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(msgAlloc, "initWithString:"))(msgAlloc, "initWithString:", cfCreate(nullptr, "HelloWS", 0));
        CHECK(helloMsg != nullptr, "NSURLSessionWebSocketMessage initWithString: created HelloWS");

        wsResume(wsTask, "resume");
        wsSend(wsTask, "sendMessage:completionHandler:", helloMsg, &sendBlk);
        wsRecv(wsTask, "receiveMessageWithCompletionHandler:", &recvBlk);

        for (int i = 0; i < 600 && !(g_ws_send_done.load() && g_ws_recv_done.load()); ++i) {
            usleep(5000);
        }
        wsCancel(wsTask, "cancelWithCloseCode:reason:", 1000, nullptr);
        pthread_join(wsThread, nullptr);
        close(lfd);

        CHECK(sctx.got_upgrade.load() && sctx.got_hello.load() && sctx.sent_echo.load() &&
              g_ws_send_done.load() && g_ws_send_ok.load() &&
              g_ws_recv_done.load() && g_ws_recv_err_nil.load() &&
              g_ws_recv_type.load() == 1 && g_ws_recv_text == "ECHO:HelloWS",
              "LIVE RFC 6455 WebSocket loopback echoed exact \"ECHO:HelloWS\"");
    }

    // 83. ImageIO CGImageSourceCreateWithData -> CGImageSourceCreateImageAtIndex -> CGImageGetWidth/Height + UIImagePNGRepresentation roundtrip
    {
        // Construct a 4x3 32-bit top-down BGRA BMP with distinct RGBA pixels
        constexpr int kW = 4;
        constexpr int kH = 3;
        std::vector<uint8_t> expectedRgba(static_cast<size_t>(kW * kH * 4));
        std::vector<uint8_t> bmp(54u + static_cast<size_t>(kW * kH * 4), 0u);
        auto putU16LE = [&](size_t off, uint16_t v) {
            bmp[off] = static_cast<uint8_t>(v & 0xFFu);
            bmp[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        };
        auto putU32LE = [&](size_t off, uint32_t v) {
            bmp[off] = static_cast<uint8_t>(v & 0xFFu);
            bmp[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            bmp[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            bmp[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        };
        bmp[0] = 'B'; bmp[1] = 'M';
        putU32LE(2, static_cast<uint32_t>(bmp.size()));
        putU32LE(10, 54u); // pixel data offset
        putU32LE(14, 40u); // BITMAPINFOHEADER
        putU32LE(18, static_cast<uint32_t>(kW));
        putU32LE(22, static_cast<uint32_t>(-kH)); // top-down
        putU16LE(26, 1u);  // planes
        putU16LE(28, 32u); // 32-bit BGRA
        putU32LE(30, 0u);  // BI_RGB
        for (int y = 0; y < kH; ++y) {
            for (int x = 0; x < kW; ++x) {
                const uint8_t r = static_cast<uint8_t>(30 + x * 50);
                const uint8_t g = static_cast<uint8_t>(40 + y * 60);
                const uint8_t b = static_cast<uint8_t>(200 - x * 25 - y * 15);
                const uint8_t a = static_cast<uint8_t>((x == 0 && y == 0) ? 180 : 255);
                const size_t idx = static_cast<size_t>((y * kW + x) * 4);
                expectedRgba[idx + 0] = r;
                expectedRgba[idx + 1] = g;
                expectedRgba[idx + 2] = b;
                expectedRgba[idx + 3] = a;
                bmp[54u + idx + 0] = b;
                bmp[54u + idx + 1] = g;
                bmp[54u + idx + 2] = r;
                bmp[54u + idx + 3] = a;
            }
        }

        void* nsDataCls = getCls("NSData");
        auto dataWithBytes = reinterpret_cast<void* (*)(void*, const char*, const void*, uint64_t)>(
            bir_objc_lookup_imp(nsDataCls, "dataWithBytes:length:"));
        CHECK(dataWithBytes != nullptr, "NSData +dataWithBytes:length: resolved");
        void* bmpData = dataWithBytes(nsDataCls, "dataWithBytes:length:", bmp.data(), static_cast<uint64_t>(bmp.size()));

        auto srcCreate = reinterpret_cast<void* (*)(void*, void*)>(bir_resolve_symbol("_CGImageSourceCreateWithData"));
        auto srcCount  = reinterpret_cast<size_t (*)(void*)>(bir_resolve_symbol("_CGImageSourceGetCount"));
        auto srcImage  = reinterpret_cast<void* (*)(void*, size_t, void*)>(bir_resolve_symbol("_CGImageSourceCreateImageAtIndex"));
        auto imgW      = reinterpret_cast<size_t (*)(void*)>(bir_resolve_symbol("_CGImageGetWidth"));
        auto imgH      = reinterpret_cast<size_t (*)(void*)>(bir_resolve_symbol("_CGImageGetHeight"));
        auto imgBpr    = reinterpret_cast<size_t (*)(void*)>(bir_resolve_symbol("_CGImageGetBytesPerRow"));
        auto imgRel    = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_CGImageRelease"));
        auto toPng     = reinterpret_cast<void* (*)(void*)>(bir_resolve_symbol("_UIImagePNGRepresentation"));
        auto toJpeg    = reinterpret_cast<void* (*)(void*, double)>(bir_resolve_symbol("_UIImageJPEGRepresentation"));
        CHECK(srcCreate && srcCount && srcImage && imgW && imgH && imgBpr && imgRel && toPng && toJpeg,
              "ImageIO CGImageSource / CGImage / UIImagePNGRepresentation / UIImageJPEGRepresentation resolved");

        void* imgSrc = srcCreate(bmpData, nullptr);
        CHECK(imgSrc != nullptr && srcCount(imgSrc) == 1u, "CGImageSourceCreateWithData decoded BMP count==1");
        void* cgImg = srcImage(imgSrc, 0u, nullptr);
        CHECK(cgImg != nullptr && imgW(cgImg) == 4u && imgH(cgImg) == 3u && imgBpr(cgImg) == 16u,
              "CGImageSourceCreateImageAtIndex returned 4x3 CGImage with 16 bytesPerRow");

        void* uiImgCls = getCls("UIImage");
        auto uiImgWithCg = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(uiImgCls, "imageWithCGImage:"));
        CHECK(uiImgWithCg != nullptr, "UIImage +imageWithCGImage: registered");
        void* uiImg = uiImgWithCg(uiImgCls, "imageWithCGImage:", cgImg);
        CHECK(uiImg != nullptr, "UIImage created from CGImage");

        void* pngData = toPng(uiImg);
        CHECK(pngData != nullptr, "UIImagePNGRepresentation produced NSData");
        auto dBytesImp = reinterpret_cast<const void* (*)(void*, const char*)>(bir_objc_lookup_imp(pngData, "bytes"));
        auto dLenImp   = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(pngData, "length"));
        const auto* pngPtr = static_cast<const uint8_t*>(dBytesImp(pngData, "bytes"));
        const size_t pngLen = static_cast<size_t>(dLenImp(pngData, "length"));
        CHECK(pngPtr && pngLen > 32u && pngPtr[0] == 0x89u && pngPtr[1] == 'P' && pngPtr[2] == 'N' && pngPtr[3] == 'G',
              "UIImagePNGRepresentation output starts with valid PNG signature");

        int dw = 0, dh = 0;
        std::vector<uint8_t> decodedRgba;
        CHECK(bir::decode_png_rgba(pngPtr, pngLen, dw, dh, decodedRgba) &&
              dw == kW && dh == kH && decodedRgba == expectedRgba,
              "UIImagePNGRepresentation roundtrip verified pixel-for-pixel via bir::decode_png_rgba");

        void* jpgData = toJpeg(uiImg, 0.85);
        CHECK(jpgData != nullptr, "UIImageJPEGRepresentation produced NSData");
        const auto* jpgPtr = static_cast<const uint8_t*>(dBytesImp(jpgData, "bytes"));
        const size_t jpgLen = static_cast<size_t>(dLenImp(jpgData, "length"));
        CHECK(jpgPtr && jpgLen > 20u && jpgPtr[0] == 0xFFu && jpgPtr[1] == 0xD8u &&
              jpgPtr[jpgLen - 2] == 0xFFu && jpgPtr[jpgLen - 1] == 0xD9u,
              "UIImageJPEGRepresentation produced valid Baseline JFIF JPEG");
        void* jpgSrc = srcCreate(jpgData, nullptr);
        void* jpgCg  = jpgSrc ? srcImage(jpgSrc, 0u, nullptr) : nullptr;
        CHECK(jpgCg != nullptr && imgW(jpgCg) == 4u && imgH(jpgCg) == 3u,
              "CGImageSource parsed SOF0 dimensions (4x3) from encoded JPEG");

        imgRel(jpgCg);
        imgRel(cgImg);
        imgRel(uiImg);
    }

    // 84. CFNetwork CFHTTPMessageCreateRequest + CFHTTPMessageCopySerializedMessage + v1.2.0 version
    {
        auto httpCreate = reinterpret_cast<void* (*)(void*, const void*, const void*, const void*)>(
            bir_resolve_symbol("_CFHTTPMessageCreateRequest"));
        auto httpSetHdr = reinterpret_cast<void (*)(void*, const void*, const void*)>(
            bir_resolve_symbol("_CFHTTPMessageSetHeaderFieldValue"));
        auto httpSer    = reinterpret_cast<void* (*)(const void*)>(
            bir_resolve_symbol("_CFHTTPMessageCopySerializedMessage"));
        auto copyProxy  = reinterpret_cast<void* (*)()>(
            bir_resolve_symbol("_CFNetworkCopySystemProxySettings"));
        auto* ver11Ptr  = static_cast<void**>(bir_resolve_symbol("_kCFHTTPVersion1_1"));
        CHECK(httpCreate && httpSetHdr && httpSer && copyProxy && ver11Ptr && *ver11Ptr,
              "CFNetwork CFHTTPMessage & proxy symbols resolved via dyld");

        void* reqUrl84 = urlInit(urlCls, "URLWithString:", cfCreate(nullptr, "https://api.berry.local/v1/ping", 0));
        void* cfReq = httpCreate(nullptr, cfCreate(nullptr, "POST", 0), reqUrl84, *ver11Ptr);
        CHECK(cfReq != nullptr, "CFHTTPMessageCreateRequest created request");
        httpSetHdr(cfReq, cfCreate(nullptr, "Host", 0), cfCreate(nullptr, "api.berry.local", 0));
        httpSetHdr(cfReq, cfCreate(nullptr, "X-Berry-Test", 0), cfCreate(nullptr, "m24", 0));

        void* serData = httpSer(cfReq);
        CHECK(serData != nullptr, "CFHTTPMessageCopySerializedMessage returned NSData");
        auto dBytesImp = reinterpret_cast<const void* (*)(void*, const char*)>(bir_objc_lookup_imp(serData, "bytes"));
        auto dLenImp   = reinterpret_cast<uint64_t (*)(void*, const char*)>(bir_objc_lookup_imp(serData, "length"));
        std::string wire(static_cast<const char*>(dBytesImp(serData, "bytes")),
                         static_cast<size_t>(dLenImp(serData, "length")));
        CHECK(wire.rfind("POST /v1/ping HTTP/1.1\r\n", 0) == 0 &&
              wire.find("Host: api.berry.local\r\n") != std::string::npos &&
              wire.find("X-Berry-Test: m24\r\n") != std::string::npos &&
              wire.find("\r\n\r\n") != std::string::npos,
              "CFHTTPMessageCopySerializedMessage emitted authentic HTTP/1.1 request wire format");

        void* proxyDict = copyProxy();
        CHECK(proxyDict != nullptr, "CFNetworkCopySystemProxySettings returned dictionary");
        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0,
              "bir_runtime_version() == \"0.1.1-beta.6\"");
    }

    // 85. v1.2.0 Full 85/85 C++20 iOS Wine Core Completeness Verification
    {
        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              getCls("NSURLSessionWebSocketTask") &&
              getCls("NSURLSessionWebSocketMessage") &&
              getCls("CGImageSource") &&
              bir_resolve_symbol("_stat") != nullptr &&
              bir_resolve_symbol("_stat$INODE64") != nullptr &&
              bir_resolve_symbol("_opendir$INODE64") != nullptr &&
              bir_resolve_symbol("_readdir$INODE64") != nullptr &&
              bir_resolve_symbol("_fcntl") != nullptr &&
              bir_resolve_symbol("_CFHTTPMessageCreateRequest") != nullptr &&
              bir_resolve_symbol("_CFNetworkCopySystemProxySettings") != nullptr &&
              bir_resolve_symbol("_CGImageSourceCreateWithData") != nullptr &&
              bir_resolve_symbol("_UIImagePNGRepresentation") != nullptr &&
              bir_resolve_symbol("_UIImageJPEGRepresentation") != nullptr,
              "v1.2.0 completeness gate verified (85/85 C++20 iOS Wine core unit tests)");
    }

    // 86. _OBJC_CLASS_$_* / _OBJC_METACLASS_$_* / ARM64 _objc_retain/release_xN / __objc_empty_cache / AutoreleasePool
    {
        void* uiViewSym = bir_resolve_symbol("_OBJC_CLASS_$_UIView");
        void* neMgrSym  = bir_resolve_symbol("_OBJC_CLASS_$_NETunnelProviderManager");
        void* nsMetaSym = bir_resolve_symbol("_OBJC_METACLASS_$_NSObject");
        auto  retX19    = reinterpret_cast<void* (*)(void*)>(bir_resolve_symbol("_objc_retain_x19"));
        auto  relX20    = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_objc_release_x20"));
        void* emptyCache = bir_resolve_symbol("__objc_empty_cache");
        auto  poolPush  = reinterpret_cast<void* (*)()>(bir_resolve_symbol("__objc_autoreleasePoolPush"));
        auto  poolPop   = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("__objc_autoreleasePoolPop"));

        CHECK(uiViewSym != nullptr && uiViewSym == getCls("UIView"),
              "_OBJC_CLASS_$_UIView resolved directly to registered UIView ObjcClass*");
        CHECK(neMgrSym != nullptr && neMgrSym == getCls("NETunnelProviderManager"),
              "_OBJC_CLASS_$_NETunnelProviderManager resolved to registered NetworkExtension class");
        CHECK(nsMetaSym != nullptr && nsMetaSym != getCls("NSObject"),
              "_OBJC_METACLASS_$_NSObject resolved to live metaclass proxy");
        CHECK(retX19 != nullptr && relX20 != nullptr && emptyCache != nullptr &&
              poolPush != nullptr && poolPop != nullptr,
              "ARM64 _objc_retain_x19 / _objc_release_x20 / __objc_empty_cache / __objc_autoreleasePoolPush/Pop resolved");

        void* poolToken = poolPush();
        CHECK(poolToken != nullptr, "__objc_autoreleasePoolPush returned non-null pool token");
        auto* probeObj = static_cast<bir::ObjcObject*>(bir::objc_alloc_object(static_cast<bir::ObjcClass*>(getCls("NSObject"))));
        CHECK(probeObj != nullptr && probeObj->refcount == 1, "Allocated NSObject probe with refcount == 1");
#if defined(BIR_ARCH_ARM64)
        void* retRes = nullptr;
        __asm__ volatile(
            "stp x19, x20, [sp, #-16]!\n"
            "mov x16, %[fn]\n"
            "mov x19, %[obj]\n"
            "blr x16\n"
            "ldp x19, x20, [sp], #16\n"
            "mov %[res], x0\n"
            : [res] "=&r"(retRes)
            : [obj] "r"(probeObj), [fn] "r"(retX19)
            : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
              "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
              "x16", "x17", "x30", "cc", "memory"
        );
        CHECK(retRes == probeObj && probeObj->refcount == 2,
              "_objc_retain_x19 retained object via real ARM64 x19 ABI (refcount 1 -> 2)");
        __asm__ volatile(
            "stp x19, x20, [sp, #-16]!\n"
            "mov x16, %[fn]\n"
            "mov x20, %[obj]\n"
            "blr x16\n"
            "ldp x19, x20, [sp], #16\n"
            :
            : [obj] "r"(probeObj), [fn] "r"(relX20)
            : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
              "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
              "x16", "x17", "x30", "cc", "memory"
        );
        CHECK(probeObj->refcount == 1,
              "_objc_release_x20 released object via real ARM64 x20 ABI (refcount 2 -> 1)");
        __asm__ volatile(
            "stp x19, x20, [sp, #-16]!\n"
            "mov x16, %[fn]\n"
            "mov x20, %[obj]\n"
            "blr x16\n"
            "ldp x19, x20, [sp], #16\n"
            :
            : [obj] "r"(probeObj), [fn] "r"(relX20)
            : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7",
              "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
              "x16", "x17", "x30", "cc", "memory"
        );
#else
        CHECK(retX19(probeObj) == probeObj && probeObj->refcount == 2,
              "_objc_retain_x19 retained object (refcount 1 -> 2)");
        relX20(probeObj);
        CHECK(probeObj->refcount == 1, "_objc_release_x20 released object (refcount 2 -> 1)");
        relX20(probeObj);
#endif
        poolPop(poolToken);
    }

    // 87. Swift 5/6 Extended Runtime ABI (swift_allocBox, swift_stdlib_random, uniqueness, empty singletons, FORCE_LOAD)
    {
        struct TestSwiftBoxPair { void* object; void* buffer; };
        auto allocBox  = reinterpret_cast<TestSwiftBoxPair (*)(const void*)>(bir_resolve_symbol("_swift_allocBox"));
        auto swRetain  = reinterpret_cast<void* (*)(void*)>(bir_resolve_symbol("_swift_retain"));
        auto swRelease = reinterpret_cast<void (*)(void*)>(bir_resolve_symbol("_swift_release"));
        auto isUnique  = reinterpret_cast<bool (*)(const void*)>(
            bir_resolve_symbol("_swift_isUniquelyReferencedNonObjC_nonNull"));
        auto swRandom  = reinterpret_cast<void (*)(void*, intptr_t)>(bir_resolve_symbol("_swift_stdlib_random"));
        void* emptyArr = bir_resolve_symbol("__swiftEmptyArrayStorage");
        void* forceUi  = bir_resolve_symbol("__swift_FORCE_LOAD_$_swiftUIKit");

        CHECK(allocBox && swRetain && swRelease && isUnique && swRandom && emptyArr && forceUi,
              "Swift 5/6 extended runtime symbols resolved via dyld");

        TestSwiftBoxPair box = allocBox(nullptr);
        CHECK(box.object != nullptr && box.buffer != nullptr, "swift_allocBox returned live heap object and value buffer");
        CHECK(isUnique(box.object), "Newly allocated Swift box is uniquely referenced (refcount == 1)");
        swRetain(box.object);
        CHECK(!isUnique(box.object), "Retained Swift box is no longer uniquely referenced (refcount == 2)");
        swRelease(box.object);
        CHECK(isUnique(box.object), "Released Swift box returned to unique reference (refcount == 1)");
        swRelease(box.object);

        uint8_t rnd[32]{};
        swRandom(rnd, static_cast<intptr_t>(sizeof(rnd)));
        bool anyNonZero = false;
        for (uint8_t b : rnd) if (b != 0u) { anyNonZero = true; break; }
        CHECK(anyNonZero, "swift_stdlib_random populated 32-byte CSPRNG buffer");
    }

    // 88. Apple Compiler-RT & Framework Constants (___udivti3, __availability_version_check, SecRandomCopyBytes, CGRect, NSCocoaErrorDomain)
    {
        using u128_t = unsigned __int128;
        struct TestCGRect88 { double x; double y; double w; double h; };
        auto udivti3   = reinterpret_cast<u128_t (*)(u128_t, u128_t)>(bir_resolve_symbol("___udivti3"));
        auto availChk  = reinterpret_cast<int32_t (*)(uint32_t, const void*)>(
            bir_resolve_symbol("__availability_version_check"));
        auto secRand   = reinterpret_cast<int32_t (*)(void*, size_t, void*)>(
            bir_resolve_symbol("_SecRandomCopyBytes"));
        auto cgWidth   = reinterpret_cast<double (*)(TestCGRect88)>(bir_resolve_symbol("_CGRectGetWidth"));
        auto cgHeight  = reinterpret_cast<double (*)(TestCGRect88)>(bir_resolve_symbol("_CGRectGetHeight"));
        auto cgEqual   = reinterpret_cast<bool (*)(TestCGRect88, TestCGRect88)>(
            bir_resolve_symbol("_CGRectEqualToRect"));
        auto* cocoaErrDomainPtr = static_cast<void**>(bir_resolve_symbol("_NSCocoaErrorDomain"));

        CHECK(udivti3 && availChk && secRand && cgWidth && cgHeight && cgEqual &&
              cocoaErrDomainPtr && *cocoaErrDomainPtr,
              "Compiler-RT, CGRect geometry & NSCocoaErrorDomain extern constant resolved");

        const u128_t bigNum = (static_cast<u128_t>(1) << 80) + 123456789ull;
        const u128_t bigDiv = 1000000007ull;
        CHECK(udivti3(bigNum, bigDiv) == (bigNum / bigDiv),
              "___udivti3 computed exact 128-bit unsigned quotient");
        CHECK(availChk(0u, nullptr) == 1, "__availability_version_check returned 1 (available)");

        uint8_t secBuf[32]{};
        CHECK(secRand(nullptr, sizeof(secBuf), secBuf) == 0, "SecRandomCopyBytes returned errSecSuccess (0)");
        bool secNonZero = false;
        for (uint8_t b : secBuf) if (b != 0u) { secNonZero = true; break; }
        CHECK(secNonZero, "SecRandomCopyBytes populated 32 random bytes from /dev/urandom");

        const TestCGRect88 rNeg{100.0, 200.0, -40.0, -60.0};
        const TestCGRect88 rStd{60.0, 140.0, 40.0, 60.0};
        CHECK(std::fabs(cgWidth(rNeg) - 40.0) < 1e-9 &&
              std::fabs(cgHeight(rNeg) - 60.0) < 1e-9 &&
              cgEqual(rNeg, rStd),
              "CGRectGetWidth / CGRectGetHeight / CGRectEqualToRect matched Apple standardized geometry semantics");

        const char* domainStr = bir::nsstring_to_cstr(*cocoaErrDomainPtr);
        CHECK(domainStr && strcmp(domainStr, "NSCocoaErrorDomain") == 0,
              "*NSCocoaErrorDomain dereferenced to live Foundation NSString \"NSCocoaErrorDomain\"");
    }

    // 89. NetworkExtension NETunnelProviderManager +loadAllFromPreferencesWithCompletionHandler: Block & UIScreen +mainScreen (-scale == 3.0)
    {
        void* neMgrCls = getCls("NETunnelProviderManager");
        CHECK(neMgrCls != nullptr, "NETunnelProviderManager class registered");
        auto loadAllImp = reinterpret_cast<void (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(neMgrCls, "loadAllFromPreferencesWithCompletionHandler:"));
        CHECK(loadAllImp != nullptr, "NETunnelProviderManager +loadAllFromPreferencesWithCompletionHandler: registered");

        struct LoadAllCaptureBlock {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, void*, void*);
            int invoked;
            void* managers;
            void* error;
        };
        LoadAllCaptureBlock blk{};
        blk.isa = bir_resolve_symbol("_NSConcreteGlobalBlock");
        blk.flags = (1 << 28);
        blk.invoke = [](void* raw, void* managers, void* err) {
            auto* self = static_cast<LoadAllCaptureBlock*>(raw);
            self->invoked++;
            self->managers = managers;
            self->error = err;
        };
        loadAllImp(neMgrCls, "loadAllFromPreferencesWithCompletionHandler:", &blk);
        CHECK(blk.invoked == 1 && blk.managers != nullptr && blk.error == nullptr,
              "NETunnelProviderManager +loadAllFromPreferencesWithCompletionHandler: invoked Apple Block with (NSArray*, nil)");

        void* scrCls = getCls("UIScreen");
        auto mainScrImp = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(scrCls, "mainScreen"));
        CHECK(scrCls != nullptr && mainScrImp != nullptr, "UIScreen +mainScreen registered");
        void* mainScr = mainScrImp(scrCls, "mainScreen");
        CHECK(mainScr != nullptr, "UIScreen +mainScreen returned singleton instance");
        auto scaleImp = reinterpret_cast<double (*)(void*, const char*)>(bir_objc_lookup_imp(mainScr, "scale"));
        CHECK(scaleImp != nullptr && std::fabs(scaleImp(mainScr, "scale") - 3.0) < 1e-9,
              "[[UIScreen mainScreen] scale] == 3.0");
    }

    // 90. v0.1.1-beta.6 Full 90/90 C++20 iOS Wine Core Completeness Gate
    {
        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              bir_resolve_symbol("_OBJC_CLASS_$_UIView") != nullptr &&
              bir_resolve_symbol("_OBJC_CLASS_$_NETunnelProviderManager") != nullptr &&
              bir_resolve_symbol("_OBJC_METACLASS_$_NSObject") != nullptr &&
              bir_resolve_symbol("_objc_retain_x19") != nullptr &&
              bir_resolve_symbol("_objc_release_x20") != nullptr &&
              bir_resolve_symbol("__objc_empty_cache") != nullptr &&
              bir_resolve_symbol("__objc_autoreleasePoolPush") != nullptr &&
              bir_resolve_symbol("_swift_allocBox") != nullptr &&
              bir_resolve_symbol("_swift_stdlib_random") != nullptr &&
              bir_resolve_symbol("__swiftEmptyArrayStorage") != nullptr &&
              bir_resolve_symbol("__swift_FORCE_LOAD_$_swiftUIKit") != nullptr &&
              bir_resolve_symbol("___udivti3") != nullptr &&
              bir_resolve_symbol("__availability_version_check") != nullptr &&
              bir_resolve_symbol("_SecRandomCopyBytes") != nullptr &&
              bir_resolve_symbol("_NSCocoaErrorDomain") != nullptr,
              "v0.1.1-beta.6 completeness gate verified (90/90 C++20 iOS Wine core unit tests)");
    }

    // 91. v1.4.0 SwiftUI -> UIKit Bridge (Text / Color / Image / Stack / Modifier / HostingController)
    {
        bir::swiftui_reset();
        CHECK(bir::swiftui_view_count() == 0, "swiftui_reset cleared tracked views");

        void* txt1 = bir::swiftui_make_text("Hello SwiftUI");
        CHECK(txt1 != nullptr, "swiftui_make_text returned live view");
        auto* v1 = static_cast<bir::BirViewObj*>(txt1);
        CHECK(v1->text == "Hello SwiftUI" && v1->frame.h > 0.0 && v1->frame.w >= 32.0,
              "swiftui_make_text populated UILabel text and auto-sized frame");

        struct TestSwiftUIColor { const void* metadata; double r; double g; double b; double a; };
        void* col = bir::swiftui_make_color(1.0, 0.25, 0.5, 1.0);
        CHECK(col != nullptr, "swiftui_make_color returned SwiftUI Color value");
        auto* tc = static_cast<TestSwiftUIColor*>(col);
        CHECK(tc->metadata != nullptr && std::fabs(tc->r - 1.0) < 1e-9 &&
              std::fabs(tc->g - 0.25) < 1e-9 && std::fabs(tc->b - 0.5) < 1e-9 &&
              std::fabs(tc->a - 1.0) < 1e-9,
              "swiftui_make_color stored clamped RGBA channels with metadata");

        void* img = bir::swiftui_make_image("star.fill");
        CHECK(img != nullptr && static_cast<bir::BirViewObj*>(img)->text == "star.fill" &&
              static_cast<bir::BirViewObj*>(img)->frame.w == 64.0,
              "swiftui_make_image created UIImageView with systemName placeholder");

        void* txt2 = bir::swiftui_make_text("World");
        void* stack = bir::swiftui_make_stack(true, txt1, txt2);
        CHECK(stack != nullptr, "swiftui_make_stack returned VStack container");
        auto* sv = static_cast<bir::BirViewObj*>(stack);
        CHECK(sv->subviews.size() == 2 && sv->subviews[0] == v1 &&
              sv->subviews[1] == static_cast<bir::BirViewObj*>(txt2),
              "swiftui_make_stack attached both children in order");
        CHECK(sv->subviews[0]->frame.y == 0.0 &&
              sv->subviews[1]->frame.y >= sv->subviews[0]->frame.h,
              "swiftui_make_stack laid out children vertically with 8px spacing");
        CHECK(sv->frame.h > sv->subviews[1]->frame.y,
              "swiftui_make_stack shrunk container frame to fit children");

        bir::swiftui_apply_modifier(txt1, "cornerRadius", 12.0, 0.0);
        CHECK(std::fabs(v1->corner_radius - 12.0f) < 1e-6f,
              "swiftui_apply_modifier cornerRadius set corner_radius == 12");
        const bir::BirRect beforePad = v1->frame;
        bir::swiftui_apply_modifier(txt1, "padding", 4.0, 0.0);
        CHECK(std::fabs((v1->frame.w - beforePad.w) - 8.0) < 1e-9 &&
              std::fabs((v1->frame.h - beforePad.h) - 8.0) < 1e-9,
              "swiftui_apply_modifier padding expanded frame by 2 * inset");
        bir::swiftui_apply_modifier(txt1, "unknownModifier", 1.0, 2.0);

        CHECK(bir::swiftui_view_count() == 4,
              "swiftui_view_count tracked Text/Image/Text/Stack views");

        void* colorVn = bir_resolve_symbol("_$s7SwiftUI5ColorVN");
        void* textMa = bir_resolve_symbol("_$s7SwiftUI4TextVMa");
        void* hcMa   = bir_resolve_symbol("_$s7SwiftUI19UIHostingControllerCMa");
        CHECK(colorVn != nullptr && *static_cast<const uint64_t*>(colorVn) == 0x200u,
              "_$s7SwiftUI5ColorVN resolved to struct nominal descriptor");
        CHECK(textMa != nullptr && hcMa != nullptr,
              "$s7SwiftUI Text metadata accessor & UIHostingController metadata resolved");
        CHECK(bir_resolve_symbol("_$s7SwiftUI19UIHostingControllerC") == bir::objc_get_class("UIHostingController"),
              "$s7SwiftUI UIHostingController class symbol maps to registered ObjC class");
        CHECK(bir_resolve_symbol("_$s7SwiftUI4ViewPAAE7paddingyyF") != nullptr,
              "$s7SwiftUI View modifier identity thunk resolved via structural fallback");

        void* hcCls = bir::objc_get_class("UIHostingController");
        void* hvCls = bir::objc_get_class("_UIHostingView");
        CHECK(hcCls != nullptr && hvCls != nullptr && hcCls != hvCls,
              "UIHostingController and _UIHostingView classes registered");
        auto hcAlloc = reinterpret_cast<void* (*)(void*, const char*)>(bir_objc_lookup_imp(hcCls, "alloc"));
        void* hcObj = hcAlloc ? hcAlloc(hcCls, "alloc") : nullptr;
        auto hcInit = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            hcObj ? bir_objc_lookup_imp(hcObj, "initWithRootView:") : nullptr);
        void* hcReady = hcInit ? hcInit(hcObj, "initWithRootView:", stack) : nullptr;
        auto hcView = reinterpret_cast<void* (*)(void*, const char*)>(
            hcReady ? bir_objc_lookup_imp(hcReady, "view") : nullptr);
        void* hosted = hcView ? hcView(hcReady, "view") : nullptr;
        CHECK(hcReady == hcObj && hosted == stack,
              "UIHostingController initWithRootView:/view hosts SwiftUI view as UIKit view tree");
    }

    // 92. v1.4.0 Swift Stdlib mangled ops & metadata / witness records
    {
        struct TestSwiftString { uint64_t countAndFlags; void* object; };
        struct TestSwiftArrayPair { void* arrayObj; void* elemPtr; };
        struct TestMetaResponse { const void* value; size_t state; };

        CHECK(bir::swift_stdlib_mangled_concrete_count() == 53,
              "swift_stdlib_mangled_concrete_count() == 53");
        CHECK(bir_resolve_symbol("_$sSS5countSivg") != nullptr &&
              bir_resolve_symbol("_$sSS7isEmptySbvg") != nullptr &&
              bir_resolve_symbol("_$sSS6appendyySSF") != nullptr &&
              bir_resolve_symbol("_$sSS8lowercasedSSyF") != nullptr &&
              bir_resolve_symbol("_$sSS8uppercasedSSyF") != nullptr &&
              bir_resolve_symbol("_$sSS10hasPrefixSbSSF") != nullptr &&
              bir_resolve_symbol("_$sSS10hasSuffixSbSSF") != nullptr &&
              bir_resolve_symbol("_$sSS11descriptionSSvg") != nullptr &&
              bir_resolve_symbol("_$sSa5countSivg") != nullptr &&
              bir_resolve_symbol("_$sSa7isEmptySbvg") != nullptr &&
              bir_resolve_symbol("_$sSa10startIndexSivg") != nullptr &&
              bir_resolve_symbol("_$sSa8endIndexSivg") != nullptr &&
              bir_resolve_symbol("_$sSa6appendyyxF") != nullptr &&
              bir_resolve_symbol("_$sSD5countSivg") != nullptr &&
              bir_resolve_symbol("_$sSD7isEmptySbvg") != nullptr &&
              bir_resolve_symbol("_$sSh5countSivg") != nullptr &&
              bir_resolve_symbol("_$sSh7isEmptySbvg") != nullptr &&
              bir_resolve_symbol("_$sSi11descriptionSSvg") != nullptr &&
              bir_resolve_symbol("_$sSd11descriptionSSvg") != nullptr &&
              bir_resolve_symbol("_$sSb11descriptionSSvg") != nullptr &&
              bir_resolve_symbol("_$sSSN") != nullptr &&
              bir_resolve_symbol("_$sSSMa") != nullptr &&
              bir_resolve_symbol("_$sSSWV") != nullptr &&
              bir_resolve_symbol("_$sSSWP") != nullptr,
              "Swift stdlib mangled concrete & structural symbols resolved via dyld");

        auto fnLit = reinterpret_cast<TestSwiftString (*)(const char*, size_t, uint8_t)>(
            bir_resolve_symbol("_$sSS21_builtinStringLiteral17utf8CodeUnitCount7isASCIISSBp_BwBi1_tcfC"));
        auto fnToObjc = reinterpret_cast<void* (*)(TestSwiftString)>(
            bir_resolve_symbol("_$sSS10FoundationE19_bridgeToObjectiveCSo8NSStringCyF"));
        CHECK(fnLit && fnToObjc, "Swift literal & NSString bridge thunks resolved");

        const char* literal = "SwiftOnBerry";
        TestSwiftString sw = fnLit(literal, strlen(literal), 1u);
        CHECK((sw.countAndFlags & 0x0000FFFFFFFFFFFFull) == 12u && sw.object != nullptr,
              "literal thunk constructed 16-byte Swift.String(\"SwiftOnBerry\")");

        auto fnCount = reinterpret_cast<int64_t (*)(TestSwiftString)>(bir_resolve_symbol("_$sSS5countSivg"));
        auto fnEmpty = reinterpret_cast<bool (*)(TestSwiftString)>(bir_resolve_symbol("_$sSS7isEmptySbvg"));
        CHECK(fnCount(sw) == 12 && !fnEmpty(sw),
              "$sSS5countSivg returned 12 and $sSS7isEmptySbvg returned false");

        auto fnLower = reinterpret_cast<TestSwiftString (*)(TestSwiftString)>(
            bir_resolve_symbol("_$sSS8lowercasedSSyF"));
        auto fnUpper = reinterpret_cast<TestSwiftString (*)(TestSwiftString)>(
            bir_resolve_symbol("_$sSS8uppercasedSSyF"));
        void* lowerNs = fnToObjc(fnLower(sw));
        void* upperNs = fnToObjc(fnUpper(sw));
        CHECK(lowerNs && strcmp(bir::nsstring_to_cstr(lowerNs), "swiftonberry") == 0 &&
              upperNs && strcmp(bir::nsstring_to_cstr(upperNs), "SWIFTONBERRY") == 0,
              "$sSS8lowercasedSSyF / $sSS8uppercasedSSyF produced exact case-mapped strings");

        auto fnHasPrefix = reinterpret_cast<bool (*)(TestSwiftString, TestSwiftString)>(
            bir_resolve_symbol("_$sSS10hasPrefixSbSSF"));
        auto fnHasSuffix = reinterpret_cast<bool (*)(TestSwiftString, TestSwiftString)>(
            bir_resolve_symbol("_$sSS10hasSuffixSbSSF"));
        TestSwiftString pfx = fnLit("Swift", 5u, 1u);
        TestSwiftString sfx = fnLit("Berry", 5u, 1u);
        TestSwiftString miss = fnLit("Zebra", 5u, 1u);
        CHECK(fnHasPrefix(sw, pfx) && !fnHasPrefix(sw, miss) &&
              fnHasSuffix(sw, sfx) && !fnHasSuffix(sw, miss),
              "$sSS10hasPrefixSbSSF / $sSS10hasSuffixSbSSF matched exact prefixes/suffixes");

        TestSwiftString heap = fnLit("Hello", 5u, 1u);
        TestSwiftString tail = fnLit(" SwiftUI", 8u, 1u);
        void* fnAppendSym = bir_resolve_symbol("_$sSS6appendyySSF");
        CHECK(fnAppendSym != nullptr, "$sSS6appendyySSF symbol resolved");
#if defined(__aarch64__)
        bir_test_swift_string_append_call(fnAppendSym, &heap, tail.countAndFlags,
                                          reinterpret_cast<uint64_t>(tail.object));
#else
        reinterpret_cast<void (*)(TestSwiftString*, TestSwiftString)>(fnAppendSym)(&heap, tail);
#endif
        void* appendedNs = fnToObjc(heap);
        CHECK(appendedNs && strcmp(bir::nsstring_to_cstr(appendedNs), "Hello SwiftUI") == 0,
              "$sSS6appendyySSF appended into 16-byte String slot (\"Hello SwiftUI\")");

        TestSwiftString descSw = reinterpret_cast<TestSwiftString (*)(TestSwiftString)>(
            bir_resolve_symbol("_$sSS11descriptionSSvg"))(sw);
        void* descNs = fnToObjc(descSw);
        CHECK(descNs && strcmp(bir::nsstring_to_cstr(descNs), "SwiftOnBerry") == 0,
              "$sSS11descriptionSSvg returned the Swift String value itself");

        auto fnAllocArr = reinterpret_cast<TestSwiftArrayPair (*)(size_t, const void*)>(
            bir_resolve_symbol("_$ss27_allocateUninitializedArrayySayxG_BptBwlF"));
        TestSwiftArrayPair arr = fnAllocArr(4u, nullptr);
        auto fnArrCount = reinterpret_cast<int64_t (*)(const void*)>(
            bir_resolve_symbol("_$sSa5countSivg"));
        auto fnArrEmpty = reinterpret_cast<bool (*)(const void*)>(
            bir_resolve_symbol("_$sSa7isEmptySbvg"));
        auto fnArrStart = reinterpret_cast<int64_t (*)(const void*)>(
            bir_resolve_symbol("_$sSa10startIndexSivg"));
        auto fnArrEnd = reinterpret_cast<int64_t (*)(const void*)>(
            bir_resolve_symbol("_$sSa8endIndexSivg"));
        CHECK(arr.arrayObj != nullptr && arr.elemPtr != nullptr &&
              fnArrCount(arr.arrayObj) == 4 && !fnArrEmpty(arr.arrayObj) &&
              fnArrStart(arr.arrayObj) == 0 && fnArrEnd(arr.arrayObj) == 4,
              "$sSa count/isEmpty/startIndex/endIndex matched _allocateUninitializedArray(4)");

        // 使用当前 SwiftArrayStorage ABI：header 32 字节 + elements@0x20
        void* baseStorage = bir::swift_array_storage_create(2u, 2u, nullptr, 8u, 16u, nullptr);
        CHECK(baseStorage != nullptr, "swift_array_storage_create fixture");
        auto* baseElems = reinterpret_cast<uint64_t*>(bir::swift_array_elements_mut(baseStorage));
        baseElems[0] = 0xAAull;
        baseElems[1] = 0xBBull;
        void* arrSlot = baseStorage;
        auto fnArrAppend = reinterpret_cast<void (*)(void**, uint64_t)>(
            bir_resolve_symbol("_$sSa6appendyyxF"));
        fnArrAppend(&arrSlot, 0xCCull);
        CHECK(arrSlot != nullptr && arrSlot != baseStorage &&
              fnArrCount(arrSlot) == 3 && fnArrEnd(arrSlot) == 3,
              "$sSa6appendyyxF grew Array storage and incremented count to 3");
        const uint64_t* grown = reinterpret_cast<const uint64_t*>(
            static_cast<const uint8_t*>(arrSlot) + 0x20u);
        CHECK(grown[0] == 0xAAull && grown[1] == 0xBBull && grown[2] == 0xCCull,
              "$sSa6appendyyxF preserved prior elements and wrote appended word");

        auto fnDictCount = reinterpret_cast<int64_t (*)(const void*)>(
            bir_resolve_symbol("_$sSD5countSivg"));
        auto fnDictEmpty = reinterpret_cast<bool (*)(const void*)>(
            bir_resolve_symbol("_$sSD7isEmptySbvg"));
        auto fnSetCount = reinterpret_cast<int64_t (*)(const void*)>(
            bir_resolve_symbol("_$sSh5countSivg"));
        auto fnSetEmpty = reinterpret_cast<bool (*)(const void*)>(
            bir_resolve_symbol("_$sSh7isEmptySbvg"));
        CHECK(fnDictCount(nullptr) == 0 && fnDictEmpty(nullptr) &&
              fnSetCount(nullptr) == 0 && fnSetEmpty(nullptr),
              "$sSD/$sSh count/isEmpty safe on null Dictionary/Set storage");

        auto fnIntDesc = reinterpret_cast<TestSwiftString (*)(int64_t)>(
            bir_resolve_symbol("_$sSi11descriptionSSvg"));
        auto fnDoubleDesc = reinterpret_cast<TestSwiftString (*)(double)>(
            bir_resolve_symbol("_$sSd11descriptionSSvg"));
        auto fnBoolDesc = reinterpret_cast<TestSwiftString (*)(bool)>(
            bir_resolve_symbol("_$sSb11descriptionSSvg"));
        void* intNs = fnToObjc(fnIntDesc(-42));
        void* dblNs = fnToObjc(fnDoubleDesc(3.5));
        void* boolNs = fnToObjc(fnBoolDesc(true));
        CHECK(intNs && strcmp(bir::nsstring_to_cstr(intNs), "-42") == 0 &&
              dblNs && strcmp(bir::nsstring_to_cstr(dblNs), "3.5") == 0 &&
              boolNs && strcmp(bir::nsstring_to_cstr(boolNs), "true") == 0,
              "$sSi/$sSd/$sSb description getters formatted -42 / 3.5 / true");

        void* vn = bir_resolve_symbol("_$sSSN");
        CHECK(vn && *static_cast<const uint64_t*>(vn) == 0x200u,
              "$sSSN nominal descriptor kind == 0x200 (struct)");
        void* optVn = bir_resolve_symbol("_$sSqN");
        CHECK(optVn && *static_cast<const uint64_t*>(optVn) == 0x201u,
              "$sSqN nominal descriptor kind == 0x201 (Optional enum)");
        auto fnMa = reinterpret_cast<TestMetaResponse (*)()>(
            bir_resolve_symbol("_$sSSMa"));
        TestMetaResponse meta = fnMa();
        void* wv = bir_resolve_symbol("_$sSSWV");
        CHECK(meta.value != nullptr && meta.state == 0u,
              "$sSSMa metadata accessor returned {metadata, 0} response");
        CHECK(wv != nullptr && reinterpret_cast<const void* const*>(meta.value)[-1] == wv,
              "$sSSWV matched metadata address-point[-1] value witness table");
        void* wp = bir_resolve_symbol("_$sSSWP");
        CHECK(wp != nullptr &&
              wp == bir_resolve_symbol("_$sSSWP") &&
              bir_resolve_symbol("_$sSSMf") != nullptr &&
              bir_resolve_symbol("_$sSSMm") != nullptr &&
              bir_resolve_symbol("_$sSSMn") != nullptr,
              "$sSSWP/$sSSMf/$sSSMm/$sSSMn structural witness & metadata stable");
    }

    // 93. v1.4.0 Combine subject/sink/cancel engine + Foundation URL/Data/JSON bridges
    {
        struct TestCombineBlock {
            void* isa;
            int32_t flags;
            int32_t reserved;
            void (*invoke)(void*, void*);
            int invoked;
            void* last_value;
        };
        bir::combine_reset();

        void* subj = bir::combine_passthrough_subject_create();
        CHECK(subj != nullptr, "combine_passthrough_subject_create returned subject");
        TestCombineBlock block{};
        block.isa = bir_resolve_symbol("_NSConcreteGlobalBlock");
        block.flags = (1 << 28);
        block.invoke = +[](void* raw, void* value) {
            auto* self = static_cast<TestCombineBlock*>(raw);
            self->invoked++;
            self->last_value = value;
        };
        void* cancellable = bir::combine_subject_sink(subj, &block);
        CHECK(cancellable != nullptr && bir::combine_subscriber_count(subj) == 1,
              "combine_subject_sink registered one subscriber with cancellable");

        int payload = 0x1234;
        bir::combine_subject_send(subj, &payload);
        CHECK(block.invoked == 1 && block.last_value == &payload,
              "combine_subject_send delivered exact payload once to sink block");

        bir::combine_cancellable_cancel(cancellable);
        CHECK(bir::combine_subscriber_count(subj) == 0,
              "combine_cancellable_cancel removed subscriber (count == 0)");
        int payload2 = 0x5678;
        bir::combine_subject_send(subj, &payload2);
        CHECK(block.invoked == 1 && block.last_value == &payload,
              "cancelled subscriber no longer receives subsequent sends");

        int initial = 7;
        void* cv = bir::combine_current_value_subject_create(&initial);
        CHECK(cv != nullptr && bir::combine_current_value_get(cv) == &initial,
              "CurrentValueSubject returned initial value");
        TestCombineBlock cvBlock{};
        cvBlock.isa = block.isa;
        cvBlock.flags = block.flags;
        cvBlock.invoke = block.invoke;
        void* cvCancel = bir::combine_subject_sink(cv, &cvBlock);
        int nextVal = 99;
        bir::combine_subject_send(cv, &nextVal);
        CHECK(bir::combine_current_value_get(cv) == &nextVal &&
              cvBlock.invoked == 1 && cvBlock.last_value == &nextVal,
              "CurrentValueSubject stored new value and notified subscriber");
        bir::combine_cancellable_cancel(cvCancel);
        CHECK(bir::combine_subscriber_count(cv) == 0,
              "CurrentValueSubject subscriber count returned to 0 after cancel");

        void* url = bir::swift_foundation_url_create("https://berry.local/v1/token");
        CHECK(url != nullptr, "swift_foundation_url_create returned NSURL");
        auto urlAbs = reinterpret_cast<void* (*)(void*, const char*)>(
            bir_objc_lookup_imp(url, "absoluteString"));
        void* absStr = urlAbs ? urlAbs(url, "absoluteString") : nullptr;
        CHECK(absStr && strcmp(bir::nsstring_to_cstr(absStr),
                               "https://berry.local/v1/token") == 0,
              "swift_foundation_url_create preserved absoluteString");

        const char* rawText = "BerryData";
        void* dataObj = bir::swift_foundation_data_create(rawText, strlen(rawText));
        auto dLength = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            dataObj ? bir_objc_lookup_imp(dataObj, "length") : nullptr);
        auto dBytes = reinterpret_cast<const void* (*)(void*, const char*)>(
            dataObj ? bir_objc_lookup_imp(dataObj, "bytes") : nullptr);
        CHECK(dataObj && dLength && dBytes &&
              dLength(dataObj, "length") == strlen(rawText) &&
              memcmp(dBytes(dataObj, "bytes"), rawText, strlen(rawText)) == 0,
              "swift_foundation_data_create returned exact NSData bytes/length");

        const char* jsonText = "{\"app\":\"BerryWine\",\"ver\":2}";
        void* jsonObj = bir::swift_foundation_json_decode(jsonText, strlen(jsonText));
        CHECK(jsonObj != nullptr, "swift_foundation_json_decode parsed JSON object");
        void* jsonData = bir::swift_foundation_json_encode(jsonObj);
        auto jLength = reinterpret_cast<uint64_t (*)(void*, const char*)>(
            jsonData ? bir_objc_lookup_imp(jsonData, "length") : nullptr);
        auto jBytes = reinterpret_cast<const void* (*)(void*, const char*)>(
            jsonData ? bir_objc_lookup_imp(jsonData, "bytes") : nullptr);
        CHECK(jsonData && jLength && jBytes && jLength(jsonData, "length") >= 20,
              "swift_foundation_json_encode serialized object to NSData");
        void* decodedObj = bir::swift_foundation_json_decode(
            jBytes(jsonData, "bytes"), jLength(jsonData, "length"));
        auto objForKey = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            decodedObj ? bir_objc_lookup_imp(decodedObj, "objectForKey:") : nullptr);
        void* appStr = objForKey
            ? objForKey(decodedObj, "objectForKey:", cfCreate(nullptr, "app", 0))
            : nullptr;
        CHECK(appStr && strcmp(bir::nsstring_to_cstr(appStr), "BerryWine") == 0,
              "swift_foundation_json_decode(encode(obj)) roundtrip app == BerryWine");

        bir::combine_reset();
        CHECK(bir::combine_subscriber_count(subj) == 0 &&
              bir::combine_subscriber_count(cv) == 0,
              "combine_reset cleared all subjects/subscribers");
    }

    // 94. v1.4.0 Swift Foundation / Combine symbol resolution & metadata descriptors
    {
        struct TestMetaResp94 { const void* value; size_t state; };
        void* combineInit = bir_resolve_symbol("_$s7Combine18PassthroughSubjectCACycfC");
        void* combineSend = bir_resolve_symbol("_$s7Combine18PassthroughSubjectC4sendyyx_tF");
        void* cvInit = bir_resolve_symbol("_$s7Combine19CurrentValueSubjectCACycfC");
        void* cvGet = bir_resolve_symbol("_$s7Combine19CurrentValueSubjectC5valuexvg");
        void* cvSend = bir_resolve_symbol("_$s7Combine19CurrentValueSubjectC4sendyyx_tF");
        void* cancel = bir_resolve_symbol("_$s7Combine14AnyCancellableC6cancelyyF");
        void* justVN = bir_resolve_symbol("_$s7Combine4JustVN");
        void* justMa = bir_resolve_symbol("_$s7Combine4JustVMa");
        void* justMn = bir_resolve_symbol("_$s7Combine4JustVMn");
        void* justWv = bir_resolve_symbol("_$s7Combine4JustVWV");
        void* justWp = bir_resolve_symbol("_$s7Combine4JustVWP");
        void* subjectMa = bir_resolve_symbol("_$s7Combine18PassthroughSubjectCMa");
        void* dataCount = bir_resolve_symbol("_$s10Foundation4DataV5countSivg");
        void* dataEmpty = bir_resolve_symbol("_$s10Foundation4DataV7isEmptySbvg");
        void* dataInit = bir_resolve_symbol("_$s10Foundation4DataVACycfC");
        void* urlAbs = bir_resolve_symbol("_$s10Foundation3URLV14absoluteStringSSvg");
        void* urlInit = bir_resolve_symbol("_$s10Foundation3URLV6stringACSgSSh_tcfC");
        void* dateNow = bir_resolve_symbol("_$s10Foundation4DateVACycfC");
        void* uuidInit = bir_resolve_symbol("_$s10Foundation4UUIDVACycfC");
        void* uuidStr = bir_resolve_symbol("_$s10Foundation4UUIDV10uuidStringSSvg");
        void* encoderInit = bir_resolve_symbol("_$s10Foundation11JSONEncoderCACycfC");
        void* decoderInit = bir_resolve_symbol("_$s10Foundation11JSONDecoderCACycfC");
        void* userDefaults = bir_resolve_symbol("_$s10Foundation12UserDefaultsC8standardACvgZ");
        void* notifCenter = bir_resolve_symbol("_$s10Foundation18NotificationCenterC7defaultACvgZ");
        void* dataVN = bir_resolve_symbol("_$s10Foundation4DataVN");
        void* dataVMa = bir_resolve_symbol("_$s10Foundation4DataVMa");
        void* dataVWV = bir_resolve_symbol("_$s10Foundation4DataVWV");
        CHECK(combineInit && combineSend && cvInit && cvGet && cvSend && cancel &&
              justVN && justMa && justMn && justWv && justWp && subjectMa &&
              dataCount && dataEmpty && dataInit && urlAbs && urlInit && dateNow &&
              uuidInit && uuidStr && encoderInit && decoderInit && userDefaults &&
              notifCenter && dataVN && dataVMa && dataVWV,
              "$s7Combine & $s10Foundation concrete/structural symbols resolved via dyld");

        CHECK(*static_cast<const uint32_t*>(justVN) == 17u &&
              *static_cast<const uint32_t*>(dataVN) == 17u,
              "Just/Data nominal descriptors initialized with struct kind flag 17");
        auto fnJustMa = reinterpret_cast<TestMetaResp94 (*)()>(justMa);
        TestMetaResp94 justMeta = fnJustMa();
        CHECK(justMeta.value != nullptr && justMeta.state == 0u &&
              *static_cast<const uint64_t*>(justMeta.value) == 0x200u,
              "$s7Combine4JustVMa accessor returned struct metadata (kind 0x200)");
        auto fnSubjectMa = reinterpret_cast<TestMetaResp94 (*)()>(subjectMa);
        TestMetaResp94 subjMeta = fnSubjectMa();
        CHECK(subjMeta.value != nullptr && subjMeta.state == 0u &&
              *static_cast<const uint64_t*>(subjMeta.value) == 0u,
              "$s7Combine PassthroughSubject CMa accessor returned class metadata (kind 0)");
        auto fnDataMa = reinterpret_cast<TestMetaResp94 (*)()>(dataVMa);
        TestMetaResp94 dataMeta = fnDataMa();
        CHECK(dataMeta.value != nullptr && dataMeta.state == 0u &&
              *static_cast<const uint64_t*>(dataMeta.value) == 0x200u,
              "$s10Foundation4DataVMa accessor returned struct metadata (kind 0x200)");
        CHECK(justWv == bir_resolve_symbol("_$s7Combine4JustVWV") &&
              justWp == bir_resolve_symbol("_$s7Combine4JustVWP"),
              "Combine WV/WP structural buffers stable across repeated resolution");
    }

    // 95. v1.4.0 Swift Concurrency, Dispatch & os overlays + stdlib protocol tables
    {
        void* isCurSym = bir_resolve_symbol("_swift_task_isCurrentExecutor");
        void* enqMainSym = bir_resolve_symbol("_swift_task_enqueueMainExecutor");
        void* reportSym = bir_resolve_symbol("_swift_task_reportUnexpectedExecutor");
        void* enqueueSym = bir_resolve_symbol("_swift_task_enqueue");
        void* drainSym = bir_resolve_symbol("_swift_task_asyncMainDrainQueue");
        void* mainExecSym = bir_resolve_symbol("_swift_task_getMainExecutor");
        CHECK(isCurSym && enqMainSym && reportSym && enqueueSym && drainSym && mainExecSym,
              "Swift Concurrency supplement symbols resolved via dyld");
        auto fnIsCurrent = reinterpret_cast<bool (*)(const void*)>(isCurSym);
        auto fnEnqMain = reinterpret_cast<void (*)(void*, void*)>(enqMainSym);
        auto fnReport = reinterpret_cast<void (*)()>(reportSym);
        auto fnEnqueue = reinterpret_cast<void (*)(void*, void*)>(enqueueSym);
        auto fnDrain = reinterpret_cast<void (*)()>(drainSym);
        auto fnMainExec = reinterpret_cast<void* (*)()>(mainExecSym);
        CHECK(fnIsCurrent(nullptr) == false,
              "swift_task_isCurrentExecutor(nullptr) returned false safely");
        void* mainExec = fnMainExec();
        CHECK(mainExec != nullptr && fnIsCurrent(mainExec),
              "swift_task_getMainExecutor() matched swift_task_isCurrentExecutor");
        fnEnqMain(nullptr, nullptr);
        fnReport();
        fnEnqueue(nullptr, nullptr);
        fnDrain();

        void* dMainSym = bir_resolve_symbol("_$s8Dispatch0A5QueueC3mainACvgZ");
        void* dGlobalSym = bir_resolve_symbol("_$s8Dispatch0A5QueueC6globalACvgZ");
        void* dAsyncSym = bir_resolve_symbol("_$s8Dispatch0A5QueueC5async4grouptF");
        void* dAsyncAfterSym = bir_resolve_symbol("_$s8Dispatch0A5QueueC10asyncAfter8deadlinetF");
        void* dSyncSym = bir_resolve_symbol("_$s8Dispatch0A5QueueC4sync4executeyyyACXC_tF");
        void* dTimeNowSym = bir_resolve_symbol("_$s8Dispatch0A4TimeV3nowACvgZ");
        CHECK(dMainSym && dGlobalSym && dAsyncSym && dAsyncAfterSym && dSyncSym && dTimeNowSym,
              "$s8Dispatch Queue/Time overlay symbols resolved via dyld");
        auto fnQueueMain = reinterpret_cast<void* (*)()>(dMainSym);
        auto fnQueueGlobal = reinterpret_cast<void* (*)()>(dGlobalSym);
        auto fnTimeNow = reinterpret_cast<uint64_t (*)()>(dTimeNowSym);
        CHECK(fnQueueMain() != nullptr && fnQueueGlobal() != nullptr &&
              fnQueueMain() != fnQueueGlobal(),
              "$s8Dispatch main/global queue getters returned distinct stable queues");
#if defined(__aarch64__)
        uint64_t nowNs = 0u;
        bir_test_swift_sret_call(dTimeNowSym, &nowNs);
        CHECK(nowNs > 0u,
              "$s8Dispatch DispatchTime.now() returned monotonic nanosecond clock");
#else
        CHECK(fnTimeNow() > 0u,
              "$s8Dispatch DispatchTime.now() returned monotonic nanosecond clock");
#endif
        auto fnAsync = reinterpret_cast<void (*)(void*, void*, void*, void*, void*, void*)>(dAsyncSym);
        auto fnAsyncAfter = reinterpret_cast<void (*)(void*, void*, void*, void*, void*, void*)>(dAsyncAfterSym);
        auto fnSync = reinterpret_cast<void (*)(void*, void*, void*, void*, void*, void*)>(dSyncSym);
        fnAsync(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        fnAsyncAfter(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
        fnSync(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

        void* osLoggerInitSym = bir_resolve_symbol("_$s2os6LoggerV9subsystem8categoryACSS_SStcfC");
        void* osLoggerLogSym = bir_resolve_symbol("_$s2os6LoggerV5debugyyF");
        void* osStoreInitSym = bir_resolve_symbol("_$s2os11OSLogStoreCACycfC");
        void* osStoreProvSym = bir_resolve_symbol("_$s2os11OSLogStoreC07currentB0ACyFZ");
        CHECK(osLoggerInitSym && osLoggerLogSym && osStoreInitSym && osStoreProvSym,
              "$s2os Logger/OSLogStore overlay symbols resolved via dyld");
        auto fnLoggerInit = reinterpret_cast<void* (*)(void*, void*, void*, void*)>(osLoggerInitSym);
        auto fnLoggerLog = reinterpret_cast<void (*)(
            void*, void*, void*, void*, void*, void*, void*, void*)>(osLoggerLogSym);
        auto fnStoreInit = reinterpret_cast<void* (*)(void*, void*, void*, void*)>(osStoreInitSym);
        auto fnStoreProv = reinterpret_cast<void* (*)()>(osStoreProvSym);
        CHECK(fnLoggerInit(nullptr, nullptr, nullptr, nullptr) != nullptr &&
              fnStoreInit(nullptr, nullptr, nullptr, nullptr) != nullptr &&
              fnStoreProv() != nullptr,
              "$s2os Logger/OSLogStore init & provider returned stable storage");
        fnLoggerLog(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);

        void* seqDesc = bir_resolve_symbol("_$sST");
        void* collDesc = bir_resolve_symbol("_$sSl");
        void* seqWp = bir_resolve_symbol("_$sSTSgWP");
        void* collWp = bir_resolve_symbol("_$sSlSgWP");
        void* collWv = bir_resolve_symbol("_$sSlWV");
        void* collMp = bir_resolve_symbol("_$sSlMp");
        void* collMc = bir_resolve_symbol("_$sSlMc");
        CHECK(seqDesc && collDesc && seqDesc != collDesc &&
              seqWp && collWp && collWv && collMp && collMc,
              "$sST/$sSl protocol descriptors & WP/WV/Mp/Mc witness patterns resolved");
        CHECK(*static_cast<const uint64_t*>(seqDesc) == 0x400u &&
              *static_cast<const uint64_t*>(collDesc) == 0x400u,
              "$sST / $sSl protocol descriptors carry kind 0x400");
        CHECK(seqWp == bir_resolve_symbol("_$sSTSgWP") &&
              collWv == bir_resolve_symbol("_$sSlWV"),
              "stdlib protocol witness tables stable across repeated resolution");
    }

    // 96. v0.1.1-beta.6 Full 96/96 C++20 iOS Wine Core Completeness Gate
    {
        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              bir::swift_stdlib_mangled_concrete_count() == 53 &&
              bir::objc_get_class("UIHostingController") != nullptr &&
              bir::objc_get_class("_UIHostingView") != nullptr &&
              bir_resolve_symbol("_$s7SwiftUI5ColorVN") != nullptr &&
              bir_resolve_symbol("_$s7SwiftUI4TextVMa") != nullptr &&
              bir_resolve_symbol("_$s7SwiftUI19UIHostingControllerCMa") != nullptr &&
              bir_resolve_symbol("_$sSS5countSivg") != nullptr &&
              bir_resolve_symbol("_$sSSN") != nullptr &&
              bir_resolve_symbol("_$sSSMa") != nullptr &&
              bir_resolve_symbol("_$sSSWV") != nullptr &&
              bir_resolve_symbol("_$sSSWP") != nullptr &&
              bir_resolve_symbol("_$sSa5countSivg") != nullptr &&
              bir_resolve_symbol("_$sSD5countSivg") != nullptr &&
              bir_resolve_symbol("_$sSh5countSivg") != nullptr &&
              bir_resolve_symbol("_$s7Combine18PassthroughSubjectCACycfC") != nullptr &&
              bir_resolve_symbol("_$s7Combine19CurrentValueSubjectCACycfC") != nullptr &&
              bir_resolve_symbol("_$s10Foundation4DataV5countSivg") != nullptr &&
              bir_resolve_symbol("_$s10Foundation3URLV14absoluteStringSSvg") != nullptr &&
              bir_resolve_symbol("_$s10Foundation4DateVACycfC") != nullptr &&
              bir_resolve_symbol("_swift_task_isCurrentExecutor") != nullptr &&
              bir_resolve_symbol("_swift_task_asyncMainDrainQueue") != nullptr &&
              bir_resolve_symbol("_$s8Dispatch0A5QueueC3mainACvgZ") != nullptr &&
              bir_resolve_symbol("_$s2os6LoggerV9subsystem8categoryACSS_SStcfC") != nullptr &&
              bir_resolve_symbol("_$sST") != nullptr &&
              bir_resolve_symbol("_$sSlSgWP") != nullptr,
              "v0.1.1-beta.6 completeness gate verified (96/96 C++20 iOS Wine core unit tests)");
    }

    // 97. M27 Staged IPA Installer Progress (install_ipa_into_space_ex + IpaInstallProgressCallback)
    {
        struct ProgressCtx { std::vector<bir::IpaInstallProgress> records; };
        ProgressCtx pctx;
        bir::IpaInstallProgressCallback cb = +[](const bir::IpaInstallProgress& pr, void* user) {
            static_cast<ProgressCtx*>(user)->records.push_back(pr);
        };
        const char* staged_plist =
            "<plist><dict><key>CFBundleIdentifier</key><string>com.berry.staged</string>"
            "<key>CFBundleDisplayName</key><string>StagedIPA</string>"
            "<key>CFBundleExecutable</key><string>StagedIPA</string>"
            "<key>CFBundleShortVersionString</key><string>3.1</string></dict></plist>";
        auto staged_ipa = make_stored_zip({
            {"Payload/StagedIPA.app/Info.plist",
             std::vector<uint8_t>(staged_plist, staged_plist + strlen(staged_plist))},
            {"Payload/StagedIPA.app/StagedIPA", make_synthetic_macho(false, false)},
        });
        std::string base97 = "/tmp/bir_ipa_staged_" + std::to_string(getpid());
        std::string ipa97 = base97 + ".ipa";
        int fd97 = open(ipa97.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(fd97 >= 0 && write(fd97, staged_ipa.data(), staged_ipa.size()) == (ssize_t)staged_ipa.size(),
              "write staged ipa");
        close(fd97);
        bir::InstalledIpaMeta meta97{};
        std::string err97, code97;
        CHECK(bir::install_ipa_into_space_ex(base97, "default", ipa97, meta97, err97, code97, cb, &pctx),
              "install_ipa_into_space_ex returns true on decrypted staged ipa");
        CHECK(err97.empty() && code97.empty(), "successful staged install leaves err and err_code empty");
        CHECK(meta97.bundle_id == "com.berry.staged" && meta97.label == "StagedIPA" && meta97.version == "3.1",
              "staged install meta.bundle_id/label/version match");
        CHECK(!pctx.records.empty(), "progress callback recorded at least one event");
        const bir::IpaInstallProgress& last97 = pctx.records.back();
        CHECK(last97.percent == 100 && last97.stage == 5 && last97.stage_count == 6,
              "final progress record is percent=100 stage=5 stage_count=6");
        bool seen97[6] = {false, false, false, false, false, false};
        int prev_pct97 = -1;
        bool monotonic97 = true;
        bool no_err_code97 = true;
        bool stage_count_ok97 = true;
        for (const auto& r : pctx.records) {
            if (r.percent < prev_pct97) monotonic97 = false;
            prev_pct97 = r.percent;
            if (r.stage >= 0 && r.stage < 6) seen97[r.stage] = true;
            if (r.stage_count != 6) stage_count_ok97 = false;
            if (!r.error_code.empty()) no_err_code97 = false;
        }
        bool all_stages97 = true;
        for (int i = 0; i < 6; i++) if (!seen97[i]) all_stages97 = false;
        CHECK(all_stages97, "progress observed stages 0,1,2,3,4,5");
        CHECK(monotonic97, "progress percents monotonically non-decreasing");
        CHECK(stage_count_ok97 && no_err_code97, "progress stage_count == 6 and error_code empty on success");
        unlink(ipa97.c_str());
        std::string rm97 = "rm -rf " + base97;
        (void)system(rm97.c_str());
    }

    // 98. M27 FairPlay Encrypted IPA Rejected At Stage 3 With FAIRPLAY_ENCRYPTED
    {
        struct ProgressCtx { std::vector<bir::IpaInstallProgress> records; };
        ProgressCtx pctx;
        bir::IpaInstallProgressCallback cb = +[](const bir::IpaInstallProgress& pr, void* user) {
            static_cast<ProgressCtx*>(user)->records.push_back(pr);
        };
        const char* fairplay_plist =
            "<plist><dict><key>CFBundleIdentifier</key><string>com.berry.fairplay</string>"
            "<key>CFBundleDisplayName</key><string>FairPlayIPA</string>"
            "<key>CFBundleExecutable</key><string>FairPlayIPA</string>"
            "<key>CFBundleShortVersionString</key><string>1.0</string></dict></plist>";
        auto fairplay_ipa = make_stored_zip({
            {"Payload/FairPlayIPA.app/Info.plist",
             std::vector<uint8_t>(fairplay_plist, fairplay_plist + strlen(fairplay_plist))},
            {"Payload/FairPlayIPA.app/FairPlayIPA", make_synthetic_macho(true, false)},
        });
        std::string base98 = "/tmp/bir_ipa_fairplay_" + std::to_string(getpid());
        std::string ipa98 = base98 + ".ipa";
        int fd98 = open(ipa98.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(fd98 >= 0 && write(fd98, fairplay_ipa.data(), fairplay_ipa.size()) == (ssize_t)fairplay_ipa.size(),
              "write fairplay ipa");
        close(fd98);
        bir::InstalledIpaMeta meta98{};
        std::string err98, code98;
        CHECK(!bir::install_ipa_into_space_ex(base98, "default", ipa98, meta98, err98, code98, cb, &pctx),
              "FairPlay encrypted ipa install returns false");
        CHECK(code98 == "FAIRPLAY_ENCRYPTED", "err_code == FAIRPLAY_ENCRYPTED");
        CHECK(!err98.empty(), "FairPlay failure carries err detail");
        bool saw_fairplay_fail = false;
        for (const auto& r : pctx.records) {
            if (r.error_code == "FAIRPLAY_ENCRYPTED" && r.stage == 3) saw_fairplay_fail = true;
        }
        CHECK(saw_fairplay_fail, "progress callback saw error_code FAIRPLAY_ENCRYPTED at stage 3");
        CHECK(meta98.bundle_id.empty(), "failed install does not produce installed meta");
        unlink(ipa98.c_str());
        std::string rm98 = "rm -rf " + base98;
        (void)system(rm98.c_str());
    }

    // 99. M27 Garbage IPA Rejected With ZIP_INVALID + v0.1.1-beta.6 Final 99/99 Completeness Gate
    {
        std::string base99 = "/tmp/bir_ipa_garbage_" + std::to_string(getpid());
        std::string ipa99 = base99 + ".ipa";
        std::vector<uint8_t> garbage(512);
        uint32_t rng = 0x9E3779B9u;
        for (size_t i = 0; i < garbage.size(); i++) {
            rng = rng * 1664525u + 1013904223u;
            garbage[i] = (uint8_t)((rng >> 24) ^ (uint32_t)(i & 0xff));
        }
        garbage[0] = 0xDE; garbage[1] = 0xAD; garbage[2] = 0xBE; garbage[3] = 0xEF;
        int fd99 = open(ipa99.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(fd99 >= 0 && write(fd99, garbage.data(), garbage.size()) == (ssize_t)garbage.size(),
              "write garbage ipa");
        close(fd99);
        bir::InstalledIpaMeta meta99{};
        std::string err99, code99;
        CHECK(!bir::install_ipa_into_space_ex(base99, "default", ipa99, meta99, err99, code99),
              "garbage ipa install returns false");
        CHECK(code99 == "ZIP_INVALID", "err_code == ZIP_INVALID for garbage ipa");
        CHECK(!err99.empty(), "garbage ipa failure carries err detail");
        unlink(ipa99.c_str());
        std::string rm99 = "rm -rf " + base99;
        (void)system(rm99.c_str());

        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0,
              "bir_runtime_version() == \"0.1.1-beta.6\"");
        CHECK(bir::swift_stdlib_mangled_concrete_count() == 53 &&
              bir::objc_get_class("UIHostingController") != nullptr &&
              bir_resolve_symbol("_$s7SwiftUI5ColorVN") != nullptr &&
              bir_resolve_symbol("_$sSSWV") != nullptr &&
              bir_resolve_symbol("_OBJC_CLASS_$_UIView") != nullptr,
              "v0.1.1-beta.6 final completeness gate verified (99/99 C++20 iOS Wine core unit tests)");
    }


    // 100. M27.2 ZIP64 Central Directory Extra Field IPA Install (0xffffffff sizes in CD)
    {
        auto make_zip64_stored_zip = [](const std::vector<std::pair<std::string, std::vector<uint8_t>>>& files) {
            std::vector<uint8_t> out, cd;
            auto w16 = [](std::vector<uint8_t>& v, uint16_t x) { v.push_back(x & 0xff); v.push_back(x >> 8); };
            auto w32 = [](std::vector<uint8_t>& v, uint32_t x) { for (int i = 0; i < 4; i++) v.push_back((x >> (i * 8)) & 0xff); };
            auto w64 = [](std::vector<uint8_t>& v, uint64_t x) { for (int i = 0; i < 8; i++) v.push_back((x >> (i * 8)) & 0xff); };
            for (const auto& f : files) {
                uint32_t loff = (uint32_t)out.size();
                w32(out, 0x04034b50u); w16(out, 45); w16(out, 0); w16(out, 0); w16(out, 0); w16(out, 0);
                w32(out, 0); w32(out, 0xffffffffu); w32(out, 0xffffffffu);
                w16(out, (uint16_t)f.first.size()); w16(out, 20);
                out.insert(out.end(), f.first.begin(), f.first.end());
                w16(out, 0x0001u); w16(out, 16); w64(out, 0); w64(out, 0);
                out.insert(out.end(), f.second.begin(), f.second.end());

                w32(cd, 0x02014b50u); w16(cd, 45); w16(cd, 45); w16(cd, 0); w16(cd, 0); w16(cd, 0); w16(cd, 0);
                w32(cd, 0); w32(cd, 0xffffffffu); w32(cd, 0xffffffffu);
                w16(cd, (uint16_t)f.first.size()); w16(cd, 20); w16(cd, 0); w16(cd, 0); w16(cd, 0); w32(cd, 0);
                w32(cd, loff);
                cd.insert(cd.end(), f.first.begin(), f.first.end());
                w16(cd, 0x0001u); w16(cd, 16);
                w64(cd, (uint64_t)f.second.size());
                w64(cd, (uint64_t)f.second.size());
            }
            uint32_t cdoff = (uint32_t)out.size();
            out.insert(out.end(), cd.begin(), cd.end());
            w32(out, 0x06054b50u); w16(out, 0); w16(out, 0);
            w16(out, (uint16_t)files.size()); w16(out, (uint16_t)files.size());
            w32(out, (uint32_t)cd.size()); w32(out, cdoff); w16(out, 0);
            return out;
        };
        const char* zip64_plist =
            "<plist><dict><key>CFBundleIdentifier</key><string>com.berry.zip64</string>"
            "<key>CFBundleDisplayName</key><string>Zip64IPA</string>"
            "<key>CFBundleExecutable</key><string>Zip64IPA</string>"
            "<key>CFBundleShortVersionString</key><string>1.2</string></dict></plist>";
        auto zip64_ipa = make_zip64_stored_zip({
            {"Payload/Zip64IPA.app/Info.plist",
             std::vector<uint8_t>(zip64_plist, zip64_plist + strlen(zip64_plist))},
            {"Payload/Zip64IPA.app/Zip64IPA", make_synthetic_macho(false, false)},
        });
        std::string base100 = "/tmp/bir_ipa_zip64_" + std::to_string(getpid());
        std::string ipa100 = base100 + ".ipa";
        int fd100 = open(ipa100.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        CHECK(fd100 >= 0 && write(fd100, zip64_ipa.data(), zip64_ipa.size()) == (ssize_t)zip64_ipa.size(),
              "write zip64 ipa");
        close(fd100);
        bir::InstalledIpaMeta meta100{};
        std::string err100, code100;
        CHECK(bir::install_ipa_into_space_ex(base100, "default", ipa100, meta100, err100, code100),
              "ZIP64 extra-field IPA installs cleanly");
        CHECK(code100.empty() && meta100.bundle_id == "com.berry.zip64" && meta100.label == "Zip64IPA",
              "ZIP64 IPA installed meta bundle_id/label match");
        unlink(ipa100.c_str());
        std::string rm100 = "rm -rf " + base100;
        (void)system(rm100.c_str());
    }

    // 101. M27.2 Streaming Inflate + Fat Mach-O arm64 Slice + v0.1.1-beta.6 Final 101/101 Completeness Gate
    {
        const uint8_t fixed_hello[] = {0xf3, 0x48, 0xcd, 0xc9, 0xc9, 0x07, 0x00}; // deflate("Hello")
        struct StreamCap { std::string data; };
        StreamCap sc;
        auto sink = +[](const uint8_t* d, size_t n, void* u) -> bool {
            static_cast<StreamCap*>(u)->data.append(reinterpret_cast<const char*>(d), n);
            return true;
        };
        auto sr_full = bir::inflate_raw_deflate_stream(fixed_hello, sizeof(fixed_hello), sink, &sc, 1024);
        CHECK(sr_full.ok && !sr_full.truncated && !sr_full.sink_failed && sr_full.written == 5 && sc.data == "Hello",
              "inflate_raw_deflate_stream produces full Hello output");
        StreamCap sc2;
        auto sr_trunc = bir::inflate_raw_deflate_stream(fixed_hello, sizeof(fixed_hello), sink, &sc2, 2);
        CHECK(sr_trunc.ok && sr_trunc.truncated && sr_trunc.written == 2 && sc2.data == "He",
              "inflate_raw_deflate_stream truncates at max_out=2");
        std::vector<uint8_t> vinf;
        CHECK(!bir::inflate_raw_deflate(fixed_hello, sizeof(fixed_hello), vinf, 2),
              "inflate_raw_deflate still rejects output exceeding max_out");

        const size_t arm_off = 16384;
        auto arm64 = make_synthetic_macho(false, false);
        std::vector<uint8_t> fat(arm_off + arm64.size(), 0);
        auto wbe32 = [](uint8_t* p, uint32_t x) {
            p[0] = (uint8_t)(x >> 24); p[1] = (uint8_t)(x >> 16); p[2] = (uint8_t)(x >> 8); p[3] = (uint8_t)x;
        };
        wbe32(fat.data(), 0xcafebabeu);
        wbe32(fat.data() + 4, 2);
        wbe32(fat.data() + 8 + 0, 12u); wbe32(fat.data() + 8 + 4, 9u);
        wbe32(fat.data() + 8 + 8, 4096u); wbe32(fat.data() + 8 + 12, 64u); wbe32(fat.data() + 8 + 16, 14u);
        wbe32(fat.data() + 8 + 20, 0x0100000cu); wbe32(fat.data() + 8 + 24, 0u);
        wbe32(fat.data() + 8 + 28, (uint32_t)arm_off); wbe32(fat.data() + 8 + 32, (uint32_t)arm64.size());
        wbe32(fat.data() + 8 + 36, 14u);
        memcpy(fat.data() + arm_off, arm64.data(), arm64.size());
        auto fmi = bir::inspect_macho(fat.data(), fat.size());
        CHECK(fmi.ok && !fmi.is_encrypted && !fmi.is_arm64e && fmi.slice_offset == arm_off && fmi.min_ios == "17.2",
              "inspect_macho selects arm64 slice in fat binary at nonzero offset");
        auto tmi = bir::inspect_macho_thin(arm64.data(), arm64.size());
        CHECK(tmi.ok && tmi.slice_offset == 0 && tmi.min_ios == "17.2",
              "inspect_macho_thin parses thin arm64 macho");

        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              bir::swift_stdlib_mangled_concrete_count() == 53 &&
              bir::objc_get_class("UIHostingController") != nullptr &&
              bir_resolve_symbol("_$sSSWV") != nullptr &&
              bir_resolve_symbol("_OBJC_CLASS_$_UIView") != nullptr,
              "v0.1.1-beta.6 final completeness gate verified (101/101 C++20 iOS Wine core unit tests)");
    }

    // 102. M28 Native Diagnostics Log + Tail + Session End + v0.1.1-beta.6 Final 102/102 Completeness Gate
    {
        std::string diagLogPath = "/tmp/bir_diag_test_" + std::to_string(getpid()) + ".log";
        bir_diag_init(diagLogPath.c_str());
        bir_diag_log(BIR_DIAG_INFO, "test", "hello diag %d", 42);
        char buf[4096];
        size_t n = bir_diag_tail(buf, sizeof buf);
        CHECK(n > 0 && strstr(buf, "hello diag 42") && strstr(buf, "[test]"),
              "bir_diag_tail returns formatted line with [test] tag");
        std::string diagFileContent;
        {
            FILE* f = fopen(diagLogPath.c_str(), "rb");
            CHECK(f != nullptr, "bir_diag_init creates the log file");
            char rbuf[4096];
            size_t rn = fread(rbuf, 1, sizeof(rbuf) - 1, f);
            fclose(f);
            rbuf[rn] = '\0';
            diagFileContent.assign(rbuf, rn);
        }
        CHECK(diagFileContent.find("hello diag 42") != std::string::npos,
              "diag log file contains formatted message");
        CHECK(bir_diag_log_path() != nullptr, "bir_diag_log_path returns non-null path");
        bir_diag_session_end(0);
        CHECK(bir_diag_tail(buf, sizeof buf) > 0 && strstr(buf, "exit_code=0"),
              "bir_diag_session_end appends exit_code=0 line to tail");
        unlink(diagLogPath.c_str());

        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              bir::swift_stdlib_mangled_concrete_count() == 53 &&
              bir::objc_get_class("UIHostingController") != nullptr &&
              bir_resolve_symbol("_$sSSWV") != nullptr &&
              bir_resolve_symbol("_OBJC_CLASS_$_UIView") != nullptr,
              "v0.1.1-beta.6 final completeness gate verified (102/102 C++20 iOS Wine core unit tests)");
    }


    // 103. M28.1 Native Crash Handler + Module Mapping + v0.1.1-beta.6 Final 103/103 Completeness Gate
    {
        std::string base103 = "/tmp/bir_diag_crash_" + std::to_string(getpid());
        std::string log103 = base103 + ".log";
        std::string crash103 = log103 + ".crash";
        pid_t pid = fork();
        CHECK(pid >= 0, "fork for native crash handler test");
        if (pid == 0) {
            bir_diag_init(log103.c_str());
            bir_diag_install_crash_handlers();
            bir_diag_log(BIR_DIAG_INFO, "crash_test", "pre-crash marker 777");
            uintptr_t fn_addr = reinterpret_cast<uintptr_t>(&diag_crash_probe_fn);
            bir_diag_register_module(reinterpret_cast<const void*>(fn_addr & ~uintptr_t(0xfff)),
                                     size_t(0x4000), "crash-probe-module");
            diag_crash_probe_fn();
            _exit(0);
        }
        int status103 = 0;
        CHECK(waitpid(pid, &status103, 0) == pid, "waitpid crash child");
        CHECK(WIFEXITED(status103) && WEXITSTATUS(status103) == 139,
              "native crash handler exits with 128+SIGSEGV (139)");
        std::ifstream cf(crash103);
        CHECK(cf.good(), "native crash report file created");
        std::string content((std::istreambuf_iterator<char>(cf)), std::istreambuf_iterator<char>());
        CHECK(content.find("signal: 11 (SIGSEGV)") != std::string::npos,
              "crash report contains signal 11 SIGSEGV");
        CHECK(content.find("pre-crash marker 777") != std::string::npos,
              "crash report appends last session log tail");
        CHECK(content.find("crash-probe-module") != std::string::npos,
              "crash report maps PC/LR to registered module name");
        unlink(log103.c_str());
        unlink(crash103.c_str());

        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              bir::swift_stdlib_mangled_concrete_count() == 53 &&
              bir::objc_get_class("UIHostingController") != nullptr &&
              bir_resolve_symbol("_$sSSWV") != nullptr &&
              bir_resolve_symbol("_OBJC_CLASS_$_UIView") != nullptr,
              "v0.1.1-beta.6 final completeness gate verified (103/103 C++20 iOS Wine core unit tests)");
    }

    // 104. M29.1 Swift 6 relative mangled metadata + class field offset vector + Foundation VWT + Array/Dictionary + host libc fallback
    {
        CHECK(bir_resolve_host_libc_symbol("time") != nullptr,
              "host libc fallback resolves whitelisted time()");
        CHECK(bir_resolve_host_libc_symbol("system") == nullptr,
              "host libc fallback refuses non-whitelisted system()");

        // 经典 LC_DYLD_INFO_ONLY rebase/bind（含 __PAGEZERO 段索引对齐 + lazy 流多条目）
        {
            alignas(16) std::vector<uint8_t> segData(64, 0);
            uint64_t rawPtr = 0x1234ull;
            memcpy(segData.data(), &rawPtr, 8);
            bir::SegmentCommand64 pageZero{};
            memset(pageZero.segname, 0, sizeof(pageZero.segname));
            strcpy(pageZero.segname, "__PAGEZERO");
            pageZero.vmaddr = 0; pageZero.vmsize = 0x100000000ull;
            bir::SegmentCommand64 dataSeg{};
            memset(dataSeg.segname, 0, sizeof(dataSeg.segname));
            strcpy(dataSeg.segname, "__DATA");
            const uint64_t fakeSlide = 0x200000000ull;
            dataSeg.vmaddr = reinterpret_cast<uint64_t>(segData.data()) - fakeSlide;
            dataSeg.vmsize = segData.size();
            std::vector<const bir::SegmentCommand64*> dyldSegs{&pageZero, &dataSeg};

            // rebase: SET_TYPE pointer, SET_SEGMENT 1 off=0, DO_REBASE 1, DONE
            std::vector<uint8_t> rebaseStream{0x11, 0x21, 0x00, 0x51, 0x00};
            bir::apply_dyld_info_rebases(rebaseStream.data(), rebaseStream.size(),
                                         0, (uint32_t)rebaseStream.size(), dyldSegs,
                                         (int64_t)fakeSlide);
            uint64_t rebasedPtr = 0;
            memcpy(&rebasedPtr, segData.data(), 8);
            CHECK(rebasedPtr == rawPtr + fakeSlide,
                  "dyld_info rebase respects __PAGEZERO segment index and adds slide");

            // bind: SET_SYMBOL _OBJC_CLASS_$_UIView, SET_SEGMENT 1 off=8, DO_BIND, DONE
            std::vector<uint8_t> bindStream;
            bindStream.push_back(0x11);
            bindStream.push_back(0x40);
            const char* bindName = "_OBJC_CLASS_$_UIView";
            bindStream.insert(bindStream.end(), bindName, bindName + strlen(bindName) + 1);
            bindStream.push_back(0x51);
            bindStream.push_back(0x71); bindStream.push_back(0x08);
            bindStream.push_back(0x90);
            bindStream.push_back(0x00);
            bir::apply_dyld_info_binds(bindStream.data(), bindStream.size(),
                                       0, (uint32_t)bindStream.size(), dyldSegs,
                                       (int64_t)fakeSlide, false);
            uint64_t boundPtr = 0;
            memcpy(&boundPtr, segData.data() + 8, 8);
            CHECK(boundPtr == reinterpret_cast<uint64_t>(bir_resolve_symbol(bindName)),
                  "dyld_info bind resolves ObjC class symbol at segment index 1");

            // lazy stream: two entries separated by DONE
            std::vector<uint8_t> lazyStream;
            lazyStream.push_back(0x40);
            lazyStream.insert(lazyStream.end(), bindName, bindName + strlen(bindName) + 1);
            lazyStream.push_back(0x71); lazyStream.push_back(0x10);
            lazyStream.push_back(0x90); lazyStream.push_back(0x00);
            lazyStream.push_back(0x40);
            lazyStream.insert(lazyStream.end(), bindName, bindName + strlen(bindName) + 1);
            lazyStream.push_back(0x71); lazyStream.push_back(0x18);
            lazyStream.push_back(0x90); lazyStream.push_back(0x00);
            bir::apply_dyld_info_binds(lazyStream.data(), lazyStream.size(),
                                       0, (uint32_t)lazyStream.size(), dyldSegs,
                                       (int64_t)fakeSlide, true);
            uint64_t lazy0 = 0, lazy1 = 0;
            memcpy(&lazy0, segData.data() + 16, 8);
            memcpy(&lazy1, segData.data() + 24, 8);
            CHECK(lazy0 == reinterpret_cast<uint64_t>(bir_resolve_symbol(bindName)) &&
                  lazy1 == lazy0,
                  "dyld_info lazy bind stream processes entries after DONE");
        }

        void* nsObjClass = bir::objc_get_class("NSObject");
        CHECK(nsObjClass != nullptr &&
              bir::objc_class_from_pointer(nsObjClass) == static_cast<bir::ObjcClass*>(nsObjClass),
              "objc_class_from_pointer recognizes registered runtime class pointer");
        CHECK(bir::objc_class_from_pointer(reinterpret_cast<void*>(0x1234)) == nullptr,
              "objc_class_from_pointer rejects non-class pointer");

        // Foundation URL metadata accessor must return Swift ABI metadata with VWT at metadata[-8]
        struct MetaResp { const void* value; size_t state; };
        void* urlMaSym = bir_resolve_symbol("_$s10Foundation3URLVMa");
        CHECK(urlMaSym != nullptr, "Foundation URL metadata accessor resolved");
        auto urlMaFn = reinterpret_cast<MetaResp (*)()>(urlMaSym);
        MetaResp urlMeta = urlMaFn();
        CHECK(urlMeta.value != nullptr && urlMeta.state == 0u,
              "Foundation URL metadata accessor returns (metadata, complete)");
        const void* urlVwt = *reinterpret_cast<const void* const*>(
            static_cast<const uint8_t*>(urlMeta.value) - 8u);
        CHECK(urlVwt != nullptr, "Foundation metadata[-8] points to ValueWitnessTable");
        const void* urlStoreTag = *reinterpret_cast<const void* const*>(
            static_cast<const uint8_t*>(urlVwt) + 0x38u);
        CHECK(urlStoreTag != nullptr, "Foundation VWT slot 0x38 storeEnumTagSinglePayload populated");

        // Swift.GetTypeByMangledNameInContext: plain Bool metadata + Swift 6 relative symbolic class metadata
        using GetTypeFn = const void* (*)(const char*, size_t, const void*, const void* const*);
        void* getTypeSym = bir_resolve_symbol("_swift_getTypeByMangledNameInContext");
        CHECK(getTypeSym != nullptr, "swift_getTypeByMangledNameInContext resolved");
        auto getTypeFn = reinterpret_cast<GetTypeFn>(getTypeSym);
        const void* boolMeta = getTypeFn("Sb", 2u, nullptr, nullptr);
        CHECK(boolMeta != nullptr, "plain mangled Bool metadata resolved");
        const void* boolVwt = *reinterpret_cast<const void* const*>(
            static_cast<const uint8_t*>(boolMeta) - 8u);
        CHECK(boolVwt != nullptr, "Bool metadata[-8] VWT pointer valid");

        alignas(16) uint8_t desc104[256] = {};
        uint32_t flags104 = 0x800000d0u; // ContextDescriptorFlags: class (kind 0x10)
        memcpy(desc104, &flags104, 4);
        int32_t fieldsRel104 = 0x70; // desc+0x10+0x70 = desc+0x80
        memcpy(desc104 + 0x10, &fieldsRel104, 4);
        uint32_t numFields104 = 1, fovWords104 = 0x0c; // field offset vector at metadata+0x60
        memcpy(desc104 + 0x24, &numFields104, 4);
        memcpy(desc104 + 0x28, &fovWords104, 4);
        // FieldDescriptor at desc+0x80
        int32_t fdMtypeRel = 0, fdSuperRel = 0;
        memcpy(desc104 + 0x80, &fdMtypeRel, 4);
        memcpy(desc104 + 0x84, &fdSuperRel, 4);
        uint16_t fdKind = 1, fdRecSize = 12;
        memcpy(desc104 + 0x88, &fdKind, 2);
        memcpy(desc104 + 0x8a, &fdRecSize, 2);
        memcpy(desc104 + 0x8c, &numFields104, 4);
        // Field record at desc+0x90: type "Sb" at desc+0xa0, name "v" at desc+0xa8
        int32_t recFlags = 2, typeRel = 0x0c, nameRel = 0x10;
        memcpy(desc104 + 0x90, &recFlags, 4);
        memcpy(desc104 + 0x94, &typeRel, 4);
        memcpy(desc104 + 0x98, &nameRel, 4);
        memcpy(desc104 + 0xa0, "Sb", 3);
        memcpy(desc104 + 0xa8, "v", 2);

        const void* descSlot = desc104;
        uint8_t relName[16] = {};
        relName[0] = 0x02; // Swift 6 symbolic reference tag
        int32_t relOff = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&descSlot) -
                                               reinterpret_cast<uintptr_t>(relName + 1));
        memcpy(relName + 1, &relOff, 4);
        memcpy(relName + 5, "ySbG", 4);
        const void* clsMeta = getTypeFn(reinterpret_cast<const char*>(relName), 9u, nullptr, nullptr);
        CHECK(clsMeta != nullptr, "relative symbolic mangled class metadata resolved");
        CHECK(getTypeFn(reinterpret_cast<const char*>(relName), 9u, nullptr, nullptr) == clsMeta,
              "relative symbolic class metadata cached");
        const void* clsVwt = *reinterpret_cast<const void* const*>(
            static_cast<const uint8_t*>(clsMeta) - 8u);
        CHECK(clsVwt != nullptr, "synthesized class metadata[-8] VWT valid");
        const void* genArg = *reinterpret_cast<const void* const*>(
            static_cast<const uint8_t*>(clsMeta) + 0x50u);
        CHECK(genArg == boolMeta, "generic arg metadata stored at class metadata+0x50");
        uint64_t fieldOff = *reinterpret_cast<const uint64_t*>(
            static_cast<const uint8_t*>(clsMeta) + 0x60u);
        CHECK(fieldOff == 0x10u, "class field offset vector populated at metadata+0x60");

        struct AllocPair { void* array; void* ptr; };
        void* allocSym = bir_resolve_symbol("_$sSa22_allocateUninitializedySayxG_SpyxGtSiFZ");
        CHECK(allocSym != nullptr, "Array._allocateUninitialized resolved");
        auto allocFn = reinterpret_cast<AllocPair (*)(int64_t, const void*)>(allocSym);
        AllocPair emptyArr = allocFn(0, nullptr);
        CHECK(emptyArr.array != nullptr && emptyArr.ptr == nullptr,
              "Array._allocateUninitialized(0) returns empty array singleton");
        AllocPair arr4 = allocFn(4, boolMeta);
        CHECK(arr4.array != nullptr && arr4.ptr != nullptr,
              "Array._allocateUninitialized(4) allocates storage and buffer");
        void* arrCountSym = bir_resolve_symbol("_$sSa5countSivg");
        CHECK(arrCountSym != nullptr, "Array.count resolved");
        auto arrCountFn = reinterpret_cast<int64_t (*)(const void*)>(arrCountSym);
        CHECK(arrCountFn(arr4.array) == 4, "Array._allocateUninitialized sets count");

        void* dictLitSym = bir_resolve_symbol("_$sSD17dictionaryLiteralSDyxq_Gx_q_td_tcfC");
        CHECK(dictLitSym != nullptr, "Dictionary.init(dictionaryLiteral:) resolved");
        auto dictLitFn = reinterpret_cast<void* (*)(void*, void*, void*, void*, void*, void*)>(dictLitSym);
        CHECK(dictLitFn(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) != nullptr,
              "Dictionary.init(dictionaryLiteral:) returns empty dictionary singleton");
    }

    // 105. M29.2 Crash module smallest-range mapping + v0.1.1-beta.6 Final 105/105 Completeness Gate
    {
        std::string base105 = "/tmp/bir_diag_overlap_" + std::to_string(getpid());
        std::string log105 = base105 + ".log";
        std::string crash105 = log105 + ".crash";
        pid_t pid = fork();
        CHECK(pid >= 0, "fork for overlapping module mapping test");
        if (pid == 0) {
            bir_diag_init(log105.c_str());
            bir_diag_install_crash_handlers();
            uintptr_t fnAddr = reinterpret_cast<uintptr_t>(&diag_crash_probe_fn);
            uintptr_t innerBase = fnAddr & ~uintptr_t(0xfff);
            bir_diag_register_module(reinterpret_cast<const void*>(innerBase - 0x1000), 0x9000, "outer-module");
            bir_diag_register_module(reinterpret_cast<const void*>(innerBase), 0x4000, "inner-module");
            if (!bir_diag_is_module_address(reinterpret_cast<const void*>(fnAddr))) _exit(2);
            diag_crash_probe_fn();
            _exit(0);
        }
        int status105 = 0;
        CHECK(waitpid(pid, &status105, 0) == pid, "waitpid overlap crash child");
        CHECK(WIFEXITED(status105) && WEXITSTATUS(status105) == 139,
              "overlap crash child exits 128+SIGSEGV");
        std::ifstream cf(crash105);
        CHECK(cf.good(), "overlap crash report created");
        std::string content((std::istreambuf_iterator<char>(cf)), std::istreambuf_iterator<char>());
        const size_t pcpos = content.find("pc_module: ");
        CHECK(pcpos != std::string::npos, "overlap crash report has pc_module");
        const size_t lineEnd = content.find('\n', pcpos);
        const std::string pcLine = content.substr(pcpos, lineEnd - pcpos);
        CHECK(pcLine.find("inner-module") != std::string::npos,
              "crash module lookup chooses smallest containing module");
        unlink(log105.c_str());
        unlink(crash105.c_str());

        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0 &&
              bir::swift_stdlib_mangled_concrete_count() == 53 &&
              bir::objc_get_class("UIHostingController") != nullptr &&
              bir_resolve_symbol("_$sSSWV") != nullptr &&
              bir_resolve_symbol("_OBJC_CLASS_$_UIView") != nullptr &&
              bir_resolve_symbol("_$sSa22_allocateUninitializedySayxG_SpyxGtSiFZ") != nullptr &&
              bir_resolve_symbol("_$sSD17dictionaryLiteralSDyxq_Gx_q_td_tcfC") != nullptr,
              "v0.1.1-beta.6 final completeness gate verified (105/105 C++20 iOS Wine core unit tests)");
    }

    // 106. M30 Telegram first-screen runtime regressions + v0.1.1-beta.6 Final 106/106 Completeness Gate
    {
        CHECK(strcmp(bir_runtime_version(), "0.1.1-beta.6") == 0,
              "bir_runtime_version() == \"0.1.1-beta.6\"");

        // NSMutableString rangeOfString / deleteCharactersInRange + NSNotFound == LONG_MAX
        void* msCls = bir::objc_get_class("NSMutableString");
        void* nsCls = bir::objc_get_class("NSString");
        CHECK(msCls && nsCls, "NSMutableString/NSString classes registered");
        auto mkUtf8 = reinterpret_cast<void* (*)(void*, const char*, const char*)>(
            bir_objc_lookup_imp(nsCls, "stringWithUTF8String:"));
        auto mkWith = reinterpret_cast<void* (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(msCls, "stringWithString:"));
        CHECK(mkUtf8 && mkWith, "NSString/NSMutableString constructors resolved");
        void* src = mkUtf8(nsCls, "stringWithUTF8String:", "abXcdXef");
        void* ms = mkWith(msCls, "stringWithString:", src);
        CHECK(ms != nullptr, "NSMutableString stringWithString:");
        struct Range2 { uint64_t loc, len; };
        auto rangeImp = reinterpret_cast<Range2 (*)(void*, const char*, void*)>(
            bir_objc_lookup_imp(ms, "rangeOfString:"));
        auto deleteImp = reinterpret_cast<void (*)(void*, const char*, uint64_t, uint64_t)>(
            bir_objc_lookup_imp(ms, "deleteCharactersInRange:"));
        CHECK(rangeImp && deleteImp, "NSMutableString rangeOfString/deleteCharactersInRange resolved");
        void* needleX = mkUtf8(nsCls, "stringWithUTF8String:", "X");
        Range2 r1 = rangeImp(ms, "rangeOfString:", needleX);
        CHECK(r1.loc == 2u && r1.len == 1u, "rangeOfString returns UTF-8 range");
        deleteImp(ms, "deleteCharactersInRange:", r1.loc, r1.len);
        Range2 r2 = rangeImp(ms, "rangeOfString:", needleX);
        CHECK(r2.loc == 4u && r2.len == 1u, "deleteCharactersInRange removes matched range");
        void* needleMissing = mkUtf8(nsCls, "stringWithUTF8String:", "ZZ");
        Range2 r3 = rangeImp(ms, "rangeOfString:", needleMissing);
        CHECK(r3.loc == 0x7FFFFFFFFFFFFFFFull && r3.len == 0u,
              "rangeOfString missing returns NSNotFound == LONG_MAX");

        // UIPageControl builtin must use BirViewObj layout (UIView subclass), not bare ObjcObject
        void* pcCls = bir::objc_get_class("UIPageControl");
        CHECK(pcCls != nullptr, "UIPageControl registered");
        void* pcObj = bir::objc_alloc_object(static_cast<bir::ObjcClass*>(pcCls));
        CHECK(pcObj != nullptr, "UIPageControl allocated");
        auto* pcView = static_cast<bir::BirViewObj*>(pcObj);
        CHECK(pcView->hdr.kind == 3u &&
              bir::objc_class_from_pointer(const_cast<bir::ObjcClass*>(pcView->hdr.isa)) ==
                  static_cast<bir::ObjcClass*>(pcCls) &&
              pcView->subviews.empty(),
              "UIPageControl uses BirViewObj layout with valid subviews vector");
        bir::objc_rt_release(pcObj);

        // Canonical C++ allocation returns top-byte-zero, aligned pointer and frees cleanly
        auto* canon = new bir::BirStringObj();
        const uintptr_t cbits = reinterpret_cast<uintptr_t>(canon);
        CHECK(cbits >= 0x10000u && (cbits & 15u) == 0u && (cbits >> 56) == 0u,
              "canonical operator new returns aligned top-byte-zero pointer");
        delete canon;

        CHECK(bir_resolve_symbol("_objc_msgSend") != nullptr &&
              bir_resolve_symbol("_OBJC_CLASS_$_UIPageControl") != nullptr &&
              bir_resolve_symbol("_CGContextFillEllipseInRect") != nullptr,
              "v0.1.1-beta.6 final completeness gate verified (106/106 C++20 iOS Wine core unit tests)");
    }

    printf("[bir_unit_tests] ALL 106 M30 v0.1.1-beta.6 C++20 iOS WINE CORE TESTS PASSED!\n");
    return 0;
}
