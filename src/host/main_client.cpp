// Standalone multi-client test launcher.
// Dynamically loads CSPPaleteaPlugin.dll (the exact same DLL installed into CSP)
// so you can launch 2+ windows locally to test Create Room, Join Room, and mutual layer drawing.
//
// CLI flags:
//   --name <nickname>
//   --host <ip>
//   --port <port>
//   --create   (auto-create room on launch)
//   --join     (auto-join room on launch)

#include <windows.h>
#include <shellapi.h>
#include <cstdint>
#include <string>

typedef int (__cdecl *RunStandaloneFn)(const wchar_t*, const wchar_t*, uint16_t, int, int);

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    std::wstring nickname = L"画师A";
    std::wstring host     = L"127.0.0.1";
    uint16_t     port     = 27750;
    int          autoCreate = 0;
    int          autoJoin   = 0;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            std::wstring arg = argv[i];
            if (arg == L"--name" && i + 1 < argc) {
                nickname = argv[++i];
            } else if (arg == L"--host" && i + 1 < argc) {
                host = argv[++i];
            } else if (arg == L"--port" && i + 1 < argc) {
                port = static_cast<uint16_t>(_wtoi(argv[++i]));
            } else if (arg == L"--create") {
                autoCreate = 1;
            } else if (arg == L"--join") {
                autoJoin = 1;
            }
        }
        LocalFree(argv);
    }

    HMODULE dll = LoadLibraryW(L"CSPPaleteaPlugin.dll");
    if (!dll) {
        MessageBoxW(nullptr, L"无法加载 CSPPaleteaPlugin.dll，请确认它与本程序在同一目录下。",
                    L"CSP茶绘", MB_ICONERROR);
        return 1;
    }

    auto fn = reinterpret_cast<RunStandaloneFn>(GetProcAddress(dll, "CSPPaletea_RunStandalone"));
    if (!fn) {
        FreeLibrary(dll);
        MessageBoxW(nullptr, L"CSPPaleteaPlugin.dll 缺少导出函数 CSPPaletea_RunStandalone。",
                    L"CSP茶绘", MB_ICONERROR);
        return 2;
    }

    int rc = fn(nickname.c_str(), host.c_str(), port, autoCreate, autoJoin);
    FreeLibrary(dll);
    return rc;
}
