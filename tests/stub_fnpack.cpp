// 测试替身：模拟官方 fnpack.exe 的行为，仅用于验证外壳的调用与判定逻辑。
// 不参与交付的打包功能，真实打包始终由官方 fnpack.exe 完成。

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <windows.h>

int main(int argc, char** argv)
{
    const char* version = std::getenv("STUB_VERSION");
    if (!version) {
        version = "1.2.3";
    }

    // 真实差异：1.2.3 没有签名相关参数与 cert 子命令，1.3.x 才有
    const bool modern = std::strncmp(version, "1.3.", 4) == 0 || std::strncmp(version, "1.4.", 4) == 0;

    if (argc > 1 && std::strcmp(argv[1], "--help") == 0) {
        std::printf("fnpack version %s\n", version);
        std::printf("Available Commands:\n  build\n");
        if (modern) {
            std::printf("  cert        Manage the local developer certificate.\n");
        }
        // GBK 编码的“用法：打包”，用于验证外壳的本地编码解码
        std::printf("\xd3\xc3\xb7\xa8\xa3\xba\xb4\xf2\xb0\xfc\n");
        return 0;
    }

    if (argc > 2 && std::strcmp(argv[1], "build") == 0 && std::strcmp(argv[2], "--help") == 0) {
        std::printf("Flags:\n  -d, --directory string\n");
        if (modern) {
            std::printf("      --nosign\n      --key string\n      --cert string\n");
        }
        return 0;
    }

    if (argc > 1 && std::strcmp(argv[1], "build") == 0) {
        // GBK 编码的“打包中”
        std::printf("\xb4\xf2\xb0\xfc\xd6\xd0\n");
        const char* sleepMs = std::getenv("STUB_SLEEP_MS");
        if (sleepMs) {
            Sleep(std::atoi(sleepMs));
        }
        if (std::getenv("STUB_ERROR")) {
            // 模拟真实失败：输出 Error 行并以非 0 退出、无产物
            std::printf("Error: Packing failed. Invalid certificate.\n");
            return 1;
        }
        if (std::getenv("STUB_NO_PRODUCT")) {
            std::printf("done\n");
            return 0; // 退出码 0 但不生成产物
        }
        FILE* file = std::fopen("stub_output.fpk", "wb");
        if (file) {
            std::fputs("FPK-STUB-CONTENT", file);
            std::fclose(file);
        }
        std::printf("output: stub_output.fpk\n");
        return 0;
    }

    if (argc > 1 && std::strcmp(argv[1], "cert") == 0) {
        std::printf("cert imported\n");
        return 0;
    }

    return 0;
}