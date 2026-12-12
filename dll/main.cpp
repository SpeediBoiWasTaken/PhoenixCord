#include <thread>

#include "core.h"
#include "red_text.h"
#include "settings_native.h"
#include "plugins/message_logger.h"

extern "C" __declspec(dllexport) void PhoenixCordInit() {}

namespace pc { void installMessageMenu(); }

namespace {
void boot() {
    using namespace pc;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    logf("PhoenixCord starting (pid %lu)", GetCurrentProcessId());
    settings::load();
    beginHookBatch();
    installGatewayHook();
    installRedText();
    installMessageMenu();
    installSettingsPages();
    installFastCommandBar();
    startEnabledPlugins();
    endHookBatch();
    QueryPerformanceCounter(&t1);
    logf("PhoenixCord hooks live in %lld ms", (long long)((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart));
    ml::purgeStoredViews();
    startUi();
    logf("PhoenixCord ready: %zu plugins; Ctrl+Shift+P opens settings", plugins().size());
}

bool isMainProcess() {
    const wchar_t* cmd = GetCommandLineW();
    return !wcsstr(cmd, L"--type=") && !wcsstr(cmd, L"--crash-handler");
}
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        if (isMainProcess()) pc::installNativeSettings();
        if (isMainProcess())
            if (HANDLE t = CreateThread(nullptr, 0, [](LPVOID) -> DWORD { boot(); return 0; }, nullptr, 0, nullptr))
                CloseHandle(t);
    }
    return TRUE;
}
