// 独立原生命令行入口 `bir`（零 Android / 零 Java 依赖，Linux ARM64 / Docker / Android 共用）
#include "bir/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Berry IPA Runtime (%s)\nusage: bir <macho-executable> [--space <id>] [--data <dir>]\n",
                bir_runtime_version());
        return 2;
    }
    BirRuntimeConfig cfg{};
    cfg.space_id = getenv("BIR_SPACE_ID");
    cfg.data_dir = getenv("BIR_DATA_DIR");
    cfg.bundle_dir = argv[1];
    for (int i = 2; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--space") == 0) cfg.space_id = argv[++i];
        else if (strcmp(argv[i], "--data") == 0) cfg.data_dir = argv[++i];
        else if (strcmp(argv[i], "--base") == 0) cfg.optional_base_dir = argv[++i];
    }
    bir_runtime_init(&cfg);
    return bir_runtime_exec_macho(argv[1], 1, argv + 1);
}
