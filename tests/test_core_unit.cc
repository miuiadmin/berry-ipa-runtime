// 纯 C++20 单元测试（零 JVM）：覆盖 bplist00 / XML Plist、CgBI PNG、ARM64 Mach-O & FairPlay、
// dyld_shared_cache 校验、Darwin sysctl / Mach / GCD、ObjC 2.0、Metal 与 CoreGraphics 2D 绘制。
#include "bir/cgbi.h"
#include "bir/macho.h"
#include "bir/objc.h"
#include "bir/plist.h"
#include "bir/runtime.h"

#include <stdio.h>
#include <string.h>
#include <vector>

#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "UNIT FAIL: %s\n", m); return 1; } } while (0)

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

    printf("[bir_unit_tests] ALL C++20 iOS WINE CORE TESTS PASSED!\n");
    return 0;
}
