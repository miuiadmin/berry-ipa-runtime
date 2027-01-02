cmake_minimum_required(VERSION 3.22)
project(berry_ipa_runtime LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BIR_BUILD_CLI "Build standalone bir CLI executable" ON)
option(BIR_BUILD_TESTS "Build native C++20 unit tests" ON)
option(BIR_BUILD_ANDROID_JNI "Build Android NDK JNI bridge library" OFF)

set(BIR_CORE_SOURCES
    core/ipa/zip_reader.cc
    core/ipa/deflate_min.cc
    core/ipa/plist.cc
    core/ipa/cgbi.cc
    core/ipa/macho_inspect.cc
    core/ipa/ipa_bundle.cc
    core/ipa/ipa_installer.cc
    core/loader/macho_loader.cc
    core/loader/chained_fixups.cc
    core/loader/dylib_loader.cc
    core/loader/dyld_cache.cc
    core/loader/dyld_resolver.cc
    core/loader/macho_stubs_arm64.cc
    core/loader/macho_tlv_arm64.cc
    core/diag/diag.cc
    core/kernel/darwin_bsd.cc
    core/kernel/darwin_syscalls.cc
    core/kernel/darwin_signal_trap.cc
    core/kernel/darwin_libc_ext.cc
    core/kernel/darwin_libc_fallback.cc
    core/kernel/darwin_stdio_stat.cc
    core/kernel/darwin_cxx_xml_iconv.cc
    core/kernel/darwin_net_kqueue.cc
    core/kernel/darwin_compilerrt_consts.cc
    core/kernel/mach_ipc.cc
    core/kernel/dispatch.cc
    core/objc/objc_runtime.cc
    core/objc/objc_runtime_ext.cc
    core/objc/objc_arc_regs.cc
    core/objc/objc_exceptions.cc
    core/objc/objc_sections.cc
    core/objc/blocks.cc
    core/swift/low_alloc.cc
    core/swift/swift_array_abi.cc
    core/swift/swift_runtime.cc
    core/swift/swift_stdlib_ext.cc
    core/swift/swift_collections_bridge.cc
    core/swift/swift_runtime_full.cc
    core/swift/swiftui_bridge.cc
    core/swift/swift_stdlib_mangled.cc
    core/swift/swift_foundation_combine.cc
    core/swift/swift_concurrency_dispatch.cc
    core/frameworks/corefoundation.cc
    core/frameworks/cf_ext_transforms.cc
    core/frameworks/foundation.cc
    core/frameworks/foundation_ext.cc
    core/frameworks/foundation_collections.cc
    core/frameworks/foundation_kvc.cc
    core/frameworks/foundation_archiver.cc
    core/frameworks/foundation_formatters.cc
    core/frameworks/coredata.cc
    core/frameworks/network_runloop.cc
    core/frameworks/websocket_cfnet.cc
    core/frameworks/coregraphics.cc
    core/frameworks/coregraphics_paths.cc
    core/frameworks/coretext_ttf.cc
    core/frameworks/imageio_jpeg.cc
    core/frameworks/uikit.cc
    core/frameworks/uikit_automation.cc
    core/frameworks/uikit_controls.cc
    core/frameworks/uikit_table.cc
    core/frameworks/uikit_containers.cc
    core/frameworks/uikit_autolayout.cc
    core/frameworks/uikit_gestures.cc
    core/frameworks/quartzcore_anim.cc
    core/frameworks/metal_vk.cc
    core/frameworks/opengles_eagl.cc
    core/frameworks/coreaudio.cc
    core/frameworks/media_coreimage.cc
    core/frameworks/security_crypto.cc
    core/frameworks/compression_crypto.cc
    core/frameworks/platform_services.cc
    core/frameworks/sqlite3_shim.cc
    core/frameworks/sensors_haptics.cc
    core/frameworks/system_config_pasteboard.cc
    core/frameworks/commercial_kits.cc
    core/cli/ipa_audit.cc
)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND NOT APPLE)
    list(APPEND BIR_CORE_SOURCES core/objc/objc_msg_arm64.S)
    add_compile_definitions(BIR_ARCH_ARM64=1)
endif()

add_library(bir_core STATIC ${BIR_CORE_SOURCES})
target_include_directories(bir_core PUBLIC core/include)
target_compile_options(bir_core PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)

if(ANDROID)
    target_link_libraries(bir_core PUBLIC aaudio m)
    target_link_options(bir_core INTERFACE -Wl,-z,max-page-size=16384)
else()
    target_link_libraries(bir_core PUBLIC m)
endif()

if(BIR_BUILD_CLI)
    add_executable(bir core/cli/main.cc)
    if(ANDROID)
        target_link_libraries(bir PRIVATE bir_core dl)
        target_link_options(bir PRIVATE -static-libstdc++ -Wl,-z,max-page-size=16384)
    else()
        target_link_libraries(bir PRIVATE bir_core pthread dl)
    endif()
endif()

if(BIR_BUILD_ANDROID_JNI AND ANDROID)
    add_library(bir_android SHARED android/jni/bir_android_jni.cc)
    target_link_libraries(bir_android PRIVATE bir_core android aaudio log)
    target_link_options(bir_android PRIVATE -static-libstdc++ -Wl,-z,max-page-size=16384)
endif()

if(BIR_BUILD_TESTS)
    enable_testing()
    add_executable(bir_unit_tests tests/test_core_unit.cc)
    target_link_libraries(bir_unit_tests PRIVATE bir_core pthread dl)
    add_test(NAME bir_unit_tests COMMAND bir_unit_tests)

    if(NOT ANDROID)
        add_executable(bir_metal_vulkan_live tests/test_metal_vulkan_live.cc)
        target_link_libraries(bir_metal_vulkan_live PRIVATE bir_core pthread dl)
        add_test(NAME bir_metal_vulkan_live COMMAND bir_metal_vulkan_live)
    endif()

    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" AND NOT APPLE AND NOT ANDROID)
        add_executable(bir_uikit_e2e tests/test_uikit_host_loopback.cc)
        target_link_libraries(bir_uikit_e2e PRIVATE bir_core pthread dl)
    endif()
endif()
