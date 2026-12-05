// CameraFilters - standalone ASI entry point + OptiScaler plugin entry point.
//
// Two supported ways to load it:
//   1. OptiScaler plugins folder (OptiScaler.ini [Plugins] LoadAsiPlugins=true).
//      OptiPluginInit registers a "Camera Filters" tab in OptiScaler's own
//      in-game menu (Insert by default) and the standalone F12 overlay is
//      disabled, so only OptiScaler owns the UI and the window proc.
//   2. Any classic ASI loader (Ultimate ASI Loader, ...). The plugin keeps its
//      own ImGui menu (F12) and stores settings in CameraFilters.ini.
//
// Hook installation is always deferred to a worker thread: doing MinHook /
// LdrRegisterDllNotification work inside DllMain (loader lock) is a well known
// crash source when another injector such as OptiScaler is loading us.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <atomic>
#include <cstring>
#include <windows.h>

#include "optiscaler_plugin.h"
#include "filter.h"
#include "hooks.h"
#include "logg.h"
#include "opti_menu.h"
#include "settings.h"
#include "version.h"

namespace {

volatile LONG g_settingsLoaded = 0;
volatile LONG g_installScheduled = 0;
volatile LONG g_initDone = 0;
volatile LONG g_detaching = 0;
// Set by the install worker as its very first instruction, so the entry
// points can tell "the worker is running" from "the worker is still blocked
// because the caller holds the loader lock" (OptiScaler loads ASI plugins
// inside its own DllMain).
volatile LONG g_workerStarted = 0;
// Manual-reset event signalled when the install worker has finished.
HANDLE g_installDoneEvent = nullptr;
// Set when a second copy of the .asi is loaded into the same process (for
// example one in the game folder and one in OptiScaler's plugins folder).
// Two copies would install two Present hooks and two filters, which crashes.
volatile LONG g_duplicate = 0;
HANDLE g_instanceMutex = nullptr;
volatile LONG g_hintLogged = 0;
// Entry point name for the "loaded" log. Written before the worker can run
// (the worker is blocked by the loader lock in the OptiScaler proxy case).
std::atomic<const char*> g_initSource{ "DllMain" };
// 0 = no OptiPluginInit call, 1 = tab registered, 2 = tab registration failed.
std::atomic<int> g_optiInitResult{ 0 };

bool Duplicate()
{
    return InterlockedCompareExchange(&g_duplicate, 0, 0) != 0;
}

// Reads CameraFilters.ini exactly once. Must not run under the loader lock,
// so only the worker thread calls it.
void LoadSettingsOnce(const char* source)
{
    if (InterlockedCompareExchange(&g_settingsLoaded, 1, 0) != 0)
        return;
    cfx::logg::Write("CameraFilters %s loaded (init source: %s)", CFX_VERSION, source);
    cfx::settings::Load();
    // Load the persisted values here instead of in menu::Init: when the
    // OptiScaler tab is used the standalone menu is never initialized, but the
    // filter still has to start with the user's settings.
    cfx::filter::LoadSettingsFromIni();
    const int optiResult = g_optiInitResult.load(std::memory_order_relaxed);
    if (optiResult == 1)
        cfx::logg::Write("opti_menu: OptiPluginInit done");
    else if (optiResult == 2)
        cfx::logg::Write("opti_menu: OptiPluginInit done (tab registration failed)");
    if (InterlockedCompareExchange(&g_hintLogged, 1, 0) == 0)
        cfx::logg::Write("note: the OptiScaler menu tab requires OptiScaler v0.9.5+ (or a nightly built after "
                         "2026-11-03, when its plugin API landed). F12 always opens the standalone menu.");
}

DWORD WINAPI InstallThread(void*)
{
    // Let the entry points know the thread actually started (it cannot start
    // while another thread holds the loader lock).
    InterlockedExchange(&g_workerStarted, 1);
    LoadSettingsOnce(g_initSource.load(std::memory_order_relaxed));
    if (InterlockedCompareExchange(&g_detaching, 0, 0) == 0) {
        // Pin this module in memory once hooks are installed so FreeLibrary
        // cannot unmap code while inline hooks, detours, or WndProc remain live.
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                           reinterpret_cast<LPCWSTR>(&InstallThread), &pinned);
        cfx::hooks::Install(false);
        InterlockedExchange(&g_initDone, 1);
    }
    if (g_installDoneEvent)
        SetEvent(g_installDoneEvent);
    return 0;
}

// Gives the install worker a chance to finish before the caller continues.
//
// This must stay short. OptiScaler calls InitializeASI while it is still
// inside its own DllMain (the loader lock is held); a thread created there
// cannot even run its entry point until DllMain returns, so waiting for it
// there just freezes OptiScaler for the whole timeout - with the previous
// 10 second timeout that was a visible 10 second hang at startup.
//
// So: poll briefly for the worker to *start*. Outside the loader lock it
// starts immediately and we wait (bounded) for it to finish, which is what
// closes the "game creates its device right after loading us" race. Under
// the loader lock it never starts, we stop after ~50 ms, and the worker
// installs as soon as the lock is released.
void WaitForInstallBrief()
{
    if (!g_installDoneEvent || InterlockedCompareExchange(&g_initDone, 0, 0) != 0)
        return;

    for (int i = 0; i < 50; ++i) {
        if (InterlockedCompareExchange(&g_workerStarted, 0, 0) != 0)
            break;
        if (WaitForSingleObject(g_installDoneEvent, 1) == WAIT_OBJECT_0)
            return;
        Sleep(1);
    }
    if (InterlockedCompareExchange(&g_workerStarted, 0, 0) != 0)
        WaitForSingleObject(g_installDoneEvent, 3000);
}

// Installs the hooks exactly once, always from a worker thread. Called from
// DllMain (which may not do the work itself) and from the entry points.
// Never blocks: OptiScaler calls InitializeASI while it holds the loader lock,
// and waiting there froze its plugin loop for the whole timeout.
void ScheduleInstall()
{
    if (Duplicate())
        return;
    if (InterlockedCompareExchange(&g_installScheduled, 1, 0) != 0)
        return;
    HANDLE thread = CreateThread(nullptr, 0, &InstallThread, nullptr, 0, nullptr);
    if (thread) {
        CloseHandle(thread);
        return;
    }
    // CreateThread failed (extremely unlikely): install here so the filter
    // still works.
    cfx::hooks::Install(false);
    InterlockedExchange(&g_initDone, 1);
    if (g_installDoneEvent)
        SetEvent(g_installDoneEvent);
}

void EnsureInit(const char* source)
{
    if (Duplicate()) {
        static volatile LONG logged = 0;
        if (InterlockedCompareExchange(&logged, 1, 0) == 0)
            cfx::logg::Write("CameraFilters: duplicate copy detected (init source: %s); the first copy keeps the "
                             "hooks and the menu tab, this one stays inert",
                             source);
        return;
    }
    // No INI I/O here: InitializeASI may run inside OptiScaler's DllMain while
    // the loader lock is held. The worker loads the settings instead.
    g_initSource.store(source, std::memory_order_relaxed);
    ScheduleInstall();
    WaitForInstallBrief();
}

} // namespace

// Classic ASI loader entry point (Ultimate ASI Loader, dinput8 loaders, ...).
extern "C" __declspec(dllexport) void InitializeASI()
{
    EnsureInit("InitializeASI");
}

// OptiScaler plugin entry point. Called once by OptiScaler right after it
// loaded this ASI. We register a tab in its menu (PLUGINS group) and turn off
// our own overlay; the filter hooks stay active either way.
extern "C" __declspec(dllexport) bool OptiPluginInit(const OptiPluginApi* api, OptiPlugin* plugin)
{
    // Keep this loader-lock safe. With the dxgi/winmm proxy, OptiScaler loads
    // ASI plugins from its own DllMain; file I/O, waiting for the hook worker or
    // installing hooks here can deadlock/crash, and OptiScaler then discards the
    // pending tab (its log says "Crashed in OptiPluginInit, its tabs are
    // removed"). Only schedule the worker and register the tab here; every INI
    // read and log write happens later on the worker or render thread.
    g_initSource.store("OptiPluginInit", std::memory_order_relaxed);
    ScheduleInstall();

    if (!api || !plugin) {
        g_optiInitResult.store(2, std::memory_order_relaxed);
        return false;
    }

    if (Duplicate()) {
        g_optiInitResult.store(2, std::memory_order_relaxed);
        if (api->Log)
            api->Log(plugin, OptiLog_Warn,
                     "Camera Filters is already loaded from another path. Remove the extra CameraFilters.asi "
                     "(keep only the one in OptiScaler's plugins folder) and restart the game.");
        return false;
    }

    if (cfx::opti_menu::Register(api, plugin)) {
        g_optiInitResult.store(1, std::memory_order_relaxed);
        // Default: the OptiScaler path uses the tab only. StandaloneMenu=1 keeps
        // our own F12 overlay as a fallback; LoadSettingsFromIni applies it on
        // the worker after the INI is safely readable.
        cfx::menu::SetStandaloneEnabled(false, false);
        if (api->Log)
            api->Log(plugin, OptiLog_Info,
                     "Camera Filters registered in the OptiScaler menu (PLUGINS -> Camera Filters, Insert key).");
        return true;
    }

    g_optiInitResult.store(2, std::memory_order_relaxed);
    cfx::menu::SetStandaloneEnabled(true, false);
    if (api->Log)
        api->Log(plugin, OptiLog_Warn,
                 "Camera Filters could not register a menu tab (OptiScaler Plugin API too old); "
                 "keeping the standalone F12 overlay.");
    return true;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpvReserved)
{
    switch (reason) {
    case DLL_PROCESS_ATTACH: {
        // Single instance per process: one copy may live in OptiScaler's
        // plugins folder while another sits in the game folder (ASI loader).
        wchar_t mutexName[80] = {};
        wsprintfW(mutexName, L"Local\\CameraFilters.Asi.%lu", (unsigned long)GetCurrentProcessId());
        g_instanceMutex = CreateMutexW(nullptr, FALSE, mutexName);
        if (g_instanceMutex && GetLastError() == ERROR_ALREADY_EXISTS)
            InterlockedExchange(&g_duplicate, 1);

        DisableThreadLibraryCalls(hModule);
        // Manual-reset event the entry points wait on briefly; created before
        // the worker is scheduled so there is no window where it is null.
        g_installDoneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // Only scheduling happens here: no file I/O and no MinHook work under
        // the loader lock. The worker thread does the real install.
        ScheduleInstall();
        break;
    }
    case DLL_PROCESS_DETACH:
        InterlockedExchange(&g_detaching, 1);
        // When lpvReserved != nullptr the process is terminating and other
        // threads may already be frozen/killed holding locks. Only run full
        // teardown on explicit FreeLibrary (lpvReserved == nullptr).
        if (!lpvReserved && InterlockedCompareExchange(&g_initDone, 0, 0) != 0) {
            // Explicit unload is a clean shutdown, not a crash.
            cfx::settings::SetInt("FilterGuard", 0);
            cfx::hooks::Shutdown();
            cfx::settings::Shutdown();
            cfx::logg::Shutdown();
        }
        if (g_instanceMutex) {
            CloseHandle(g_instanceMutex);
            g_instanceMutex = nullptr;
        }
        if (g_installDoneEvent) {
            CloseHandle(g_installDoneEvent);
            g_installDoneEvent = nullptr;
        }
        break;
    default:
        break;
    }
    return TRUE;
}
