/*
 * OpenSpeedy - Open Source Game Speed Controller
 * Copyright (C) 2025 Game1024
 *
 * This program is free software: you can redistribute it
 * and/or modify it under the terms of the GNU General
 * Public License as published by the Free Software
 * Foundation, either version 3 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be
 * useful, but WITHOUT ANY WARRANTY; without even the
 * implied warranty of MERCHANTABILITY or FITNESS FOR A
 * PARTICULAR PURPOSE.  See the GNU General Public License
 * for more details.
 *
 * You should have received a copy of the GNU General Public
 * License along with this program.  If not, see
 * <https://www.gnu.org/licenses/>.
 */
#include <windows.h>
#include <winternl.h>
#include <tlhelp32.h>
#include "Minhook.h"
#include "speedpatch.h"
#include <atomic>
#include <mmsystem.h>
#include <shared_mutex>
#pragma comment(lib, "winmm.lib")
#pragma data_seg("shared")
static std::atomic<double> factor = 1.0;
// 安装失败的 hook 数。放在共享段里 —— 注入到游戏里的那份 DLL 记录到的失败
// 也能被 bridge 进程读到（两者映射同一个 DLL 镜像），从而写进 bridge 的日志。
static std::atomic<unsigned> hookFailures = 0;
#pragma data_seg()
#pragma comment(linker, "/section:shared,RWS")

static std::shared_mutex mutex;
static std::atomic<double> pre_factor = 1.0;
static HANDLE hFileMap;
static bool*  pEnabled;

// Every hooked clock shares an anchor: (base real time, base virtual time,
// factor). Rebasing that anchor must be atomic with respect to every reader.
// Otherwise one call can pair the new factor with the old anchor and make a
// clock jump backwards. Readers take the shared lock; the rare rebase takes
// it exclusively.
static std::shared_mutex timeMutex;

// A real clock implementation may call another hooked time API (for example
// 32-bit kernel32!GetTickCount calls kernelbase!GetTickCount, and 32-bit
// kernelbase!GetSystemTimePreciseAsFileTime reaches ntdll!RtlQueryPerformanceCounter
// through RtlGetSystemTimePrecise). While a clock detour is running, a nested
// clock call on the same thread returns the raw clock to the outer detour,
// which scales it exactly once. This also prevents re-entering timeMutex while
// ensureClockBase holds it exclusively.
static thread_local bool inClockHook = false;

struct HookReentryGuard
{
    bool& flag;
    explicit HookReentryGuard(bool& flag_) : flag(flag_) { flag = true; }
    ~HookReentryGuard() { flag = false; }
};

template <typename T>
struct ClockBase
{
    double factor = 1.0;
    T real = 0;
    T virt = 0;
};

template <typename T>
inline T mapClock(const ClockBase<T>& base, T now)
{
    return base.virt + static_cast<T>(base.factor * (now - base.real));
}

// Rebuild the anchor under the exclusive lock. The sample is taken while the
// lock is held, so no reader can observe a mix of old and new generations.
template <typename T, typename Sample>
inline void ensureClockBase(std::shared_lock<std::shared_mutex>& lock, ClockBase<T>& base, Sample sample)
{
    if (base.factor == SpeedFactor())
    {
        return;
    }
    lock.unlock();
    std::unique_lock<std::shared_mutex> update(timeMutex);
    if (base.factor != SpeedFactor())
    {
        T now = sample();
        base.virt = base.virt + static_cast<T>(base.factor * (now - base.real));
        base.real = now;
        base.factor = SpeedFactor();
    }
    update.unlock();
    lock.lock();
}

SPEEDPATCH_API void SP_SetSpeed(double factor_)
{
    factor.store(factor_);
}

SPEEDPATCH_API double SP_GetSpeed()
{
    return factor.load();
}

SPEEDPATCH_API unsigned SP_GetHookFailures()
{
    return hookFailures.load();
}

void SP_Install()
{
    DWORD processId = GetCurrentProcessId();
    WCHAR filemapName[64];
    GetProcessFileMapName(processId, filemapName, 64);
    hFileMap = CreateFileMapping(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof (bool), filemapName);
    if (hFileMap == NULL)
    {
        return;
    }
    pEnabled = (bool*) MapViewOfFile(hFileMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof (bool));
    if (pEnabled == NULL)
    {
        CloseHandle(hFileMap);
        hFileMap = NULL;
        return;
    }
    *pEnabled = true;
}

void SP_Uninstall()
{
    if (hFileMap != NULL)
    {
        UnmapViewOfFile(pEnabled);
        CloseHandle(hFileMap);
    }
}

BOOL SP_IsEnabled()
{
    return pEnabled ? *pEnabled : FALSE;
}

SPEEDPATCH_API BOOL SP_IsEnabledById(DWORD processId)
{
    WCHAR filemapName[64];
    GetProcessFileMapName(processId, filemapName, 64);
    HANDLE hFileMap_ = OpenFileMapping(FILE_MAP_READ, FALSE, filemapName);
    if (hFileMap_ == NULL)
    {
        return FALSE;
    }
    bool* pStatus = (bool*) MapViewOfFile(hFileMap_, FILE_MAP_READ, 0, 0, sizeof (bool));
    if (pStatus == NULL)
    {
        CloseHandle(hFileMap_);
        return FALSE;
    }
    BOOL enabled = (*pStatus) ? TRUE : FALSE;
    UnmapViewOfFile(pStatus);
    CloseHandle(hFileMap_);
    return enabled;
}

void SP_Enable(DWORD processId)
{
    WCHAR filemapName[64];
    GetProcessFileMapName(processId, filemapName, 64);
    HANDLE hFileMap_ = OpenFileMapping(FILE_MAP_ALL_ACCESS, FALSE, filemapName);
    if (hFileMap_ == NULL)
    {
        return;
    }
    bool* pStatus = (bool*) MapViewOfFile(hFileMap_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof (bool));
    if (pStatus == NULL)
    {
        CloseHandle(hFileMap_);
        return;
    }
    *pStatus = true;
    UnmapViewOfFile(pStatus);
    CloseHandle(hFileMap_);
}

void SP_Disable(DWORD processId)
{
    WCHAR filemapName[64];
    GetProcessFileMapName(processId, filemapName, 64);
    HANDLE hFileMap_ = OpenFileMapping(FILE_MAP_ALL_ACCESS, FALSE, filemapName);
    if (hFileMap_ == NULL)
    {
        return;
    }
    bool* pStatus = (bool*) MapViewOfFile(hFileMap_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof (bool));
    if (pStatus == NULL)
    {
        CloseHandle(hFileMap_);
        return;
    }
    *pStatus = false;
    UnmapViewOfFile(pStatus);
    CloseHandle(hFileMap_);
}

VOID GetProcessFileMapName(DWORD processId, WCHAR* buf, DWORD bufSize)
{
    wsprintfW(buf, L"OpenSpeedy.%lu", processId);
}

// Set when the Unity path below drives the game speed via Time.timeScale.
// The OS time hooks must then stay at 1x or the game clock would be scaled
// twice (Time.timeScale multiplies Unity's already-scaled time).
static std::atomic<bool> unityTimeScaleActive(false);

double RawSpeedFactor()
{
    if (SP_IsEnabled())
    {
        return factor.load();
    }
    else
    {
        return 1.0;
    }
}

double SpeedFactor()
{
    if (unityTimeScaleActive.load(std::memory_order_relaxed))
    {
        return 1.0;
    }
    return RawSpeedFactor();
}

typedef DWORD (WINAPI* SLEEPEX) (DWORD, BOOL);

static SLEEPEX Real_SleepEx = NULL;

DWORD WINAPI Hook_SleepEx(DWORD dwMilliseconds, BOOL bAlertable)
{

    return Real_SleepEx(dwMilliseconds / SpeedFactor(), bAlertable);
}

typedef DWORD (WINAPI* WAITFORSINGLEOBJECTEX) (HANDLE, DWORD, BOOL);

static WAITFORSINGLEOBJECTEX Real_WaitForSingleObjectEx = NULL;

DWORD WINAPI Hook_WaitForSingleObjectEx(HANDLE hHandle, DWORD dwMilliseconds, BOOL bAlertable)
{
    if (dwMilliseconds == 0 || dwMilliseconds == INFINITE) {
        return Real_WaitForSingleObjectEx(hHandle, dwMilliseconds, bAlertable);
    }
    return Real_WaitForSingleObjectEx(hHandle, (DWORD)(dwMilliseconds / SpeedFactor()), bAlertable);
}

typedef DWORD (WINAPI* WAITFORMULTIPLEOBJECTSEX) (DWORD, const HANDLE*, BOOL, DWORD, BOOL);

static WAITFORMULTIPLEOBJECTSEX Real_WaitForMultipleObjectsEx = NULL;

DWORD WINAPI Hook_WaitForMultipleObjectsEx(DWORD nCount, const HANDLE* lpHandles, BOOL bWaitAll, DWORD dwMilliseconds, BOOL bAlertable)
{
    if (dwMilliseconds == 0 || dwMilliseconds == INFINITE) {
        return Real_WaitForMultipleObjectsEx(nCount, lpHandles, bWaitAll, dwMilliseconds, bAlertable);
    }
    return Real_WaitForMultipleObjectsEx(nCount, lpHandles, bWaitAll, (DWORD)(dwMilliseconds / SpeedFactor()), bAlertable);
}

typedef UINT_PTR (WINAPI* SETTIMER) (HWND, UINT_PTR, UINT, TIMERPROC);

static SETTIMER Real_SetTimer = NULL;

UINT_PTR WINAPI Hook_SetTimer(HWND hWnd, UINT_PTR nIDEvent, UINT uElapse, TIMERPROC lpTimerFunc)
{

    return Real_SetTimer(hWnd, nIDEvent, uElapse / SpeedFactor(), lpTimerFunc);
}

static ClockBase<DWORD> clock_TimeGetTime;

typedef DWORD (WINAPI* TIMEGETTIME) (VOID);

static TIMEGETTIME Real_TimeGetTime = NULL;

DWORD WINAPI Hook_TimeGetTime(VOID)
{
    if (inClockHook)
    {
        return Real_TimeGetTime();
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_TimeGetTime, [] { return Real_TimeGetTime(); });
    return mapClock(clock_TimeGetTime, Real_TimeGetTime());
}

typedef MMRESULT (WINAPI* TIMESETEVENT) (UINT, UINT, LPTIMECALLBACK, DWORD_PTR, UINT);

static TIMESETEVENT Real_TimeSetEvent = NULL;

MMRESULT WINAPI Hook_TimeSetEvent(UINT uDelay, UINT uResolution, LPTIMECALLBACK lpTimeProc, DWORD_PTR dwUser, UINT fuEvent)
{
    return Real_TimeSetEvent(uDelay / SpeedFactor(), uResolution, lpTimeProc, dwUser, fuEvent);
}

static std::atomic<LONG> baseReal_GetMessageTime = 0;
static std::atomic<LONG> baseHook_GetMessageTime = 0;
static std::atomic<LONG> lastReal_GetMessageTime = 0;
static std::atomic<LONG> lastHook_GetMessageTime = 0;
static std::atomic<bool> shouldUpdateGetMessageTime = false;

typedef LONG (WINAPI* GETMESSAGETIME) (VOID);

static GETMESSAGETIME Real_GetMessageTime = NULL;

LONG WINAPI Hook_GetMessageTime(VOID)
{

    if (pre_factor != SpeedFactor())
    {
        pre_factor = SpeedFactor();
        shouldUpdateGetMessageTime = true;
    }
    bool expected = true;
    if (shouldUpdateGetMessageTime.compare_exchange_weak(expected, false))
    {
        baseReal_GetMessageTime.store(lastReal_GetMessageTime.load());
        baseHook_GetMessageTime.store(lastHook_GetMessageTime.load());
    }
    LONG now = Real_GetMessageTime();
    lastReal_GetMessageTime.store(now);
    LONG baseReal = baseReal_GetMessageTime.load();
    DWORD delta = SpeedFactor() * (now - baseReal);
    LONG baseHook = baseHook_GetMessageTime.load();
    lastHook_GetMessageTime.store(baseHook + delta);
    return baseHook + delta;
}

static ClockBase<DWORD> clock_GetTickCount;

typedef DWORD (WINAPI* GETTICKCOUNT) (VOID);

static GETTICKCOUNT Real_GetTickCount = NULL;

// kernel32 and kernelbase each carry a GetTickCount implementation (on 32-bit
// Windows the kernel32 export is a wrapper that calls the kernelbase one).
// Both are hooked and share clock_GetTickCount so callers of either see
// consistent time.
DWORD WINAPI Hook_GetTickCount(VOID)
{
    if (inClockHook)
    {
        return Real_GetTickCount();
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_GetTickCount, [] { return Real_GetTickCount(); });
    return mapClock(clock_GetTickCount, Real_GetTickCount());
}

static GETTICKCOUNT Real_GetTickCountKernelBase = NULL;

DWORD WINAPI Hook_GetTickCountKernelBase(VOID)
{
    if (inClockHook)
    {
        return Real_GetTickCountKernelBase();
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_GetTickCount, [] { return Real_GetTickCountKernelBase(); });
    return mapClock(clock_GetTickCount, Real_GetTickCountKernelBase());
}

static ClockBase<ULONGLONG> clock_GetTickCount64;

typedef ULONGLONG (WINAPI* GETTICKCOUNT64) (VOID);

static GETTICKCOUNT64 Real_GetTickCount64 = NULL;

ULONGLONG WINAPI Hook_GetTickCount64(VOID)
{
    if (inClockHook)
    {
        return Real_GetTickCount64();
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_GetTickCount64, [] { return Real_GetTickCount64(); });
    return mapClock(clock_GetTickCount64, Real_GetTickCount64());
}

static GETTICKCOUNT64 Real_GetTickCount64KernelBase = NULL;

ULONGLONG WINAPI Hook_GetTickCount64KernelBase(VOID)
{
    if (inClockHook)
    {
        return Real_GetTickCount64KernelBase();
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_GetTickCount64, [] { return Real_GetTickCount64KernelBase(); });
    return mapClock(clock_GetTickCount64, Real_GetTickCount64KernelBase());
}

static ClockBase<LONGLONG> clock_QueryPerformanceCounter;

typedef BOOL (WINAPI* QUERYPERFORMANCECOUNTER) (LARGE_INTEGER*);

static QUERYPERFORMANCECOUNTER Real_QueryPerformanceCounter = NULL;

BOOL WINAPI Hook_QueryPerformanceCounter(LARGE_INTEGER* lpPerformanceCount)
{
    if (lpPerformanceCount == NULL)
    {
        return FALSE;
    }
    if (inClockHook)
    {
        return Real_QueryPerformanceCounter(lpPerformanceCount);
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_QueryPerformanceCounter, [] {
        LARGE_INTEGER now;
        Real_QueryPerformanceCounter(&now);
        return now.QuadPart;
    });
    LARGE_INTEGER now;
    BOOL rtncode = Real_QueryPerformanceCounter(&now);
    LARGE_INTEGER result;
    result.QuadPart = mapClock(clock_QueryPerformanceCounter, now.QuadPart);
    *lpPerformanceCount = result;
    return rtncode;
}

static ClockBase<ULONGLONG> clock_GetSystemTimeAsFileTime;

typedef VOID (WINAPI* GETSYSTEMTIMEASFILETIME) (LPFILETIME);

static GETSYSTEMTIMEASFILETIME Real_GetSystemTimeAsFileTime = NULL;

VOID WINAPI Hook_GetSystemTimeAsFileTime(LPFILETIME lpSystemTimeAsFileTime)
{
    if (lpSystemTimeAsFileTime == NULL)
    {
        return;
    }
    if (inClockHook)
    {
        Real_GetSystemTimeAsFileTime(lpSystemTimeAsFileTime);
        return;
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_GetSystemTimeAsFileTime, [] {
        FILETIME now = { 0 };
        Real_GetSystemTimeAsFileTime(&now);
        ULARGE_INTEGER value = { now.dwLowDateTime, now.dwHighDateTime };
        return value.QuadPart;
    });
    FILETIME ftNow = { 0 };
    Real_GetSystemTimeAsFileTime(&ftNow);
    ULARGE_INTEGER ulNow = { ftNow.dwLowDateTime, ftNow.dwHighDateTime };
    ULARGE_INTEGER ulRtn = { 0 };
    ulRtn.QuadPart = mapClock(clock_GetSystemTimeAsFileTime, ulNow.QuadPart);
    (*lpSystemTimeAsFileTime) = { ulRtn.LowPart, ulRtn.HighPart };
}

static ClockBase<ULONGLONG> clock_GetSystemTimePreciseAsFileTime;

typedef VOID (WINAPI* GETSYSTEMTIMEPRECISEASFILETIME) (LPFILETIME);

static GETSYSTEMTIMEPRECISEASFILETIME Real_GetSystemTimePreciseAsFileTime = NULL;

VOID WINAPI Hook_GetSystemTimePreciseAsFileTime(LPFILETIME lpSystemTimeAsFileTime)
{
    if (lpSystemTimeAsFileTime == NULL)
    {
        return;
    }
    if (inClockHook)
    {
        Real_GetSystemTimePreciseAsFileTime(lpSystemTimeAsFileTime);
        return;
    }
    HookReentryGuard active(inClockHook);
    std::shared_lock<std::shared_mutex> guard(timeMutex);
    ensureClockBase(guard, clock_GetSystemTimePreciseAsFileTime, [] {
        FILETIME now = { 0 };
        Real_GetSystemTimePreciseAsFileTime(&now);
        ULARGE_INTEGER value = { now.dwLowDateTime, now.dwHighDateTime };
        return value.QuadPart;
    });
    FILETIME ftNow = { 0 };
    Real_GetSystemTimePreciseAsFileTime(&ftNow);
    ULARGE_INTEGER ulNow = { ftNow.dwLowDateTime, ftNow.dwHighDateTime };
    ULARGE_INTEGER ulRtn = { 0 };
    ulRtn.QuadPart = mapClock(clock_GetSystemTimePreciseAsFileTime, ulNow.QuadPart);
    (*lpSystemTimeAsFileTime) = { ulRtn.LowPart, ulRtn.HighPart };
}

typedef BOOL (WINAPI* SETWAITABLETIMER) (HANDLE, const LARGE_INTEGER*, LONG, PTIMERAPCROUTINE, LPVOID, BOOL);

static SETWAITABLETIMER Real_SetWaitableTimer = NULL;

BOOL WINAPI Hook_SetWaitableTimer(HANDLE hTimer, const LARGE_INTEGER* lpDueTime, LONG lPeriod, PTIMERAPCROUTINE pfnCompletionRoutine, LPVOID lpArgToCompletionRoutine, BOOL fResume)
{
    if (lpDueTime == NULL)
    {
        return FALSE;
    }
    LARGE_INTEGER dueTime = {0};
    dueTime.QuadPart = lpDueTime->QuadPart / SpeedFactor();
    return Real_SetWaitableTimer(hTimer, &dueTime, lPeriod, pfnCompletionRoutine, lpArgToCompletionRoutine, fResume);
}

typedef BOOL (WINAPI* SETWAITABLETIMEREX) (HANDLE, const LARGE_INTEGER*, LONG, PTIMERAPCROUTINE, LPVOID, PREASON_CONTEXT, ULONG);

static SETWAITABLETIMEREX Real_SetWaitableTimerEx = NULL;

BOOL WINAPI Hook_SetWaitableTimerEx(HANDLE hTimer, const LARGE_INTEGER* lpDueTime, LONG lPeriod, PTIMERAPCROUTINE pfnCompletionRoutine, LPVOID lpArgToCompletionRoutine, PREASON_CONTEXT WakeContext, ULONG TolerableDelay)
{
    if (lpDueTime == NULL)
    {
        return FALSE;
    }
    LARGE_INTEGER dueTime = {0};
    dueTime.QuadPart = lpDueTime->QuadPart / SpeedFactor();
    return Real_SetWaitableTimerEx(hTimer, &dueTime, lPeriod, pfnCompletionRoutine, lpArgToCompletionRoutine, WakeContext, TolerableDelay);
}

// 记录 hook 安装失败。DllMain 运行在加载器锁里：既不能弹 MessageBox（模态框会把
// 目标进程和 bridge 一起卡死），也不能写文件（同样在加载器锁里）。输出到调试器，
// 并累加到共享计数器，由 bridge 读出来写进自己的日志。
static void ReportHookFailure(const char* stage, MH_STATUS status)
{
    char buf[160];
    wsprintfA(buf, "[speedpatch] %s failed (status %d) — hook skipped\n", stage, (int)status);
    OutputDebugStringA(buf);
    hookFailures.fetch_add(1);
}

template <typename S, typename T>
inline BOOL MH_HOOK(S* pTarget, S* pDetour, T** ppOriginal)
{
    MH_STATUS status = MH_CreateHook(reinterpret_cast<LPVOID> (pTarget), reinterpret_cast<LPVOID> (pDetour), reinterpret_cast<LPVOID*> (ppOriginal));
    if (status != MH_OK)
    {
        // 这一步失败时目标函数一个字节都没动，detour 不可能被调用，
        // ppOriginal 也保持 MinHook 写下的值 —— 不要去改它。
        ReportHookFailure("MH_CreateHook", status);
        return FALSE;
    }

    status = MH_EnableHook(reinterpret_cast<LPVOID> (pTarget));
    if (status != MH_OK)
    {
        // MinHook 在写入前会先 VirtualProtect 校验，失败时目标函数保持原样。
        // 所以这里故意不删 hook：留着已建好的 trampoline 比删掉更安全 ——
        // 即使目标真被改了一半，trampoline 仍指向正确的原始代码。
        ReportHookFailure("MH_EnableHook", status);
        return FALSE;
    }

    return TRUE;
}

template <typename T>
VOID MH_UNHOOK(T* pTarget)
{
    MH_RemoveHook(reinterpret_cast<LPVOID> (pTarget));
}

// Resolve an export from a module that is already loaded (kernelbase/ntdll are
// mapped into every process). DllMain runs under the loader lock, so we must
// not call LoadLibrary here; GetModuleHandle/GetProcAddress only touch modules
// that are already mapped. Falls back to `fallback` if the module or export is
// unavailable.
template <typename T>
static T ResolveSystemProc(const wchar_t* moduleName, const char* procName, T fallback)
{
    HMODULE module = GetModuleHandleW(moduleName);
    if (module != NULL)
    {
        FARPROC proc = GetProcAddress(module, procName);
        if (proc != NULL)
        {
            return reinterpret_cast<T>(proc);
        }
    }
    return fallback;
}

// ---------------------------------------------------------------------------
// Unity support (Mono and IL2CPP)
//
// Unity 2020.2+ on D3D11/D3D12 with a working V-Sync derives Time.deltaTime
// from DXGI frame presentation timestamps, bypassing the OS time APIs above.
// Like Cheat Engine's Unity speedhack, scale UnityEngine.Time.timeScale
// instead: hook Time.set_timeScale so the game's own values (including 0 while
// paused) are multiplied by our factor, and update it through the runtime when
// the factor changes.
// ---------------------------------------------------------------------------

typedef void* MonoDomain;
typedef void* MonoAssembly;
typedef void* MonoImage;
typedef void* MonoClass;
typedef void* MonoMethod;
typedef void* MonoObject;

typedef MonoDomain* (*MonoGetRootDomainFn)(void);
typedef void* (*MonoThreadAttachFn)(MonoDomain*);
typedef void (*MonoAssemblyForeachCallback)(MonoAssembly*, void*);
typedef void (*MonoAssemblyForeachFn)(MonoAssemblyForeachCallback, void*);
typedef MonoImage* (*MonoAssemblyGetImageFn)(MonoAssembly*);
typedef MonoClass* (*MonoClassFromNameFn)(MonoImage*, const char*, const char*);
typedef MonoMethod* (*MonoClassGetMethodFromNameFn)(MonoClass*, const char*, int);
typedef void* (*MonoCompileMethodFn)(MonoMethod*);
typedef MonoObject* (*MonoRuntimeInvokeFn)(MonoMethod*, void*, void**, MonoObject**);
typedef void* (*MonoObjectUnboxFn)(MonoObject*);

typedef void* (*UnityRuntimeInvokeFn)(void*, void*, void**, void**);

struct MonoApi
{
    MonoGetRootDomainFn getRootDomain = NULL;
    MonoThreadAttachFn threadAttach = NULL;
    MonoAssemblyForeachFn assemblyForeach = NULL;
    MonoAssemblyGetImageFn assemblyGetImage = NULL;
    MonoClassFromNameFn classFromName = NULL;
    MonoClassGetMethodFromNameFn classGetMethodFromName = NULL;
    MonoCompileMethodFn compileMethod = NULL;
    MonoRuntimeInvokeFn runtimeInvoke = NULL;
    MonoObjectUnboxFn objectUnbox = NULL;
};

typedef void* (*Il2CppThreadAttachFn)(void*);
typedef void* (*Il2CppDomainGetFn)(void);
typedef void** (*Il2CppDomainGetAssembliesFn)(void*, size_t*);
typedef void* (*Il2CppAssemblyGetImageFn)(void*);
typedef void* (*Il2CppClassFromNameFn)(void*, const char*, const char*);
typedef void* (*Il2CppClassGetMethodFromNameFn)(void*, const char*, int);
typedef void* (*Il2CppRuntimeInvokeFn)(void*, void*, void**, void**);
typedef void* (*Il2CppObjectUnboxFn)(void*);

struct Il2CppApi
{
    Il2CppThreadAttachFn threadAttach = NULL;
    Il2CppDomainGetFn domainGet = NULL;
    Il2CppDomainGetAssembliesFn domainGetAssemblies = NULL;
    Il2CppAssemblyGetImageFn assemblyGetImage = NULL;
    Il2CppClassFromNameFn classFromName = NULL;
    Il2CppClassGetMethodFromNameFn classGetMethodFromName = NULL;
    Il2CppRuntimeInvokeFn runtimeInvoke = NULL;
    Il2CppObjectUnboxFn objectUnbox = NULL;
};

static MonoApi s_monoApi;
static Il2CppApi s_il2CppApi;
static void* s_unitySetTimeScaleMethod = NULL;
static void* s_unityGetTimeScaleMethod = NULL;
static UnityRuntimeInvokeFn s_unityRuntimeInvoke = NULL;

typedef void (WINAPI* UNITYSETTIMESCALE) (float);
typedef void (WINAPI* UNITYIL2CPPSETTIMESCALE) (float, void*);

static UNITYSETTIMESCALE Real_UnitySetTimeScale = NULL;
static UNITYIL2CPPSETTIMESCALE Real_UnityIl2CppSetTimeScale = NULL;
static std::atomic<float> unityBaseTimeScale(1.0f);
static std::atomic<float> unityLastAppliedTimeScale(1.0f);
static thread_local bool unityInternalSetTimeScale = false;

static void WINAPI Hook_UnitySetTimeScale(float value)
{
    if (Real_UnitySetTimeScale == NULL)
    {
        return;
    }
    if (unityInternalSetTimeScale)
    {
        Real_UnitySetTimeScale(value);
        return;
    }
    unityBaseTimeScale.store(value);
    float scaled = static_cast<float>(value * RawSpeedFactor());
    unityLastAppliedTimeScale.store(scaled);
    Real_UnitySetTimeScale(scaled);
}

// IL2CPP-generated methods carry an extra hidden MethodInfo* parameter after
// the declared arguments; forward it unchanged to the original function.
static void WINAPI Hook_UnityIl2CppSetTimeScale(float value, void* method)
{
    if (Real_UnityIl2CppSetTimeScale == NULL)
    {
        return;
    }
    if (unityInternalSetTimeScale)
    {
        Real_UnityIl2CppSetTimeScale(value, method);
        return;
    }
    unityBaseTimeScale.store(value);
    float scaled = static_cast<float>(value * RawSpeedFactor());
    unityLastAppliedTimeScale.store(scaled);
    Real_UnityIl2CppSetTimeScale(scaled, method);
}

static bool ModuleHasExports(HMODULE module, const char* const* names, int count)
{
    for (int i = 0; i < count; ++i)
    {
        if (GetProcAddress(module, names[i]) == NULL)
        {
            return false;
        }
    }
    return true;
}

static HMODULE FindModuleWithExports(const char* const* names, int count)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE)
    {
        return NULL;
    }
    HMODULE result = NULL;
    MODULEENTRY32W entry;
    entry.dwSize = sizeof(entry);
    if (Module32FirstW(snapshot, &entry))
    {
        do
        {
            HMODULE module = reinterpret_cast<HMODULE>(entry.modBaseAddr);
            if (ModuleHasExports(module, names, count))
            {
                result = module;
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

static HMODULE FindMonoModule()
{
    static const char* const required[] = {
        "mono_thread_attach",
        "mono_get_root_domain",
        "mono_assembly_foreach",
        "mono_class_from_name",
        "mono_class_get_method_from_name",
        "mono_compile_method",
        "mono_runtime_invoke",
        "mono_object_unbox",
    };
    static const wchar_t* const names[] = {
        L"mono-2.0-bdwgc.dll",
        L"mono-2.0-boehm.dll",
        L"mono-2.0-sgen.dll",
        L"mono.dll",
        L"monosgen-2.0.dll",
    };
    for (const wchar_t* name : names)
    {
        HMODULE module = GetModuleHandleW(name);
        if (module != NULL && ModuleHasExports(module, required, 8))
        {
            return module;
        }
    }
    return FindModuleWithExports(required, 8);
}

static HMODULE FindIl2CppModule()
{
    static const char* const required[] = {
        "il2cpp_thread_attach",
        "il2cpp_domain_get",
        "il2cpp_domain_get_assemblies",
        "il2cpp_assembly_get_image",
        "il2cpp_class_from_name",
        "il2cpp_class_get_method_from_name",
        "il2cpp_runtime_invoke",
    };
    HMODULE module = GetModuleHandleW(L"GameAssembly.dll");
    if (module != NULL && ModuleHasExports(module, required, 7))
    {
        return module;
    }
    return FindModuleWithExports(required, 7);
}

static bool ResolveIl2CppApi(HMODULE module)
{
    s_il2CppApi.threadAttach = reinterpret_cast<Il2CppThreadAttachFn>(GetProcAddress(module, "il2cpp_thread_attach"));
    s_il2CppApi.domainGet = reinterpret_cast<Il2CppDomainGetFn>(GetProcAddress(module, "il2cpp_domain_get"));
    s_il2CppApi.domainGetAssemblies = reinterpret_cast<Il2CppDomainGetAssembliesFn>(GetProcAddress(module, "il2cpp_domain_get_assemblies"));
    s_il2CppApi.assemblyGetImage = reinterpret_cast<Il2CppAssemblyGetImageFn>(GetProcAddress(module, "il2cpp_assembly_get_image"));
    s_il2CppApi.classFromName = reinterpret_cast<Il2CppClassFromNameFn>(GetProcAddress(module, "il2cpp_class_from_name"));
    s_il2CppApi.classGetMethodFromName = reinterpret_cast<Il2CppClassGetMethodFromNameFn>(GetProcAddress(module, "il2cpp_class_get_method_from_name"));
    s_il2CppApi.runtimeInvoke = reinterpret_cast<Il2CppRuntimeInvokeFn>(GetProcAddress(module, "il2cpp_runtime_invoke"));
    s_il2CppApi.objectUnbox = reinterpret_cast<Il2CppObjectUnboxFn>(GetProcAddress(module, "il2cpp_object_unbox"));
    return s_il2CppApi.threadAttach != NULL &&
           s_il2CppApi.domainGet != NULL &&
           s_il2CppApi.domainGetAssemblies != NULL &&
           s_il2CppApi.assemblyGetImage != NULL &&
           s_il2CppApi.classFromName != NULL &&
           s_il2CppApi.classGetMethodFromName != NULL &&
           s_il2CppApi.runtimeInvoke != NULL;
}

static bool ResolveMonoApi(HMODULE module)
{
    s_monoApi.getRootDomain = reinterpret_cast<MonoGetRootDomainFn>(GetProcAddress(module, "mono_get_root_domain"));
    s_monoApi.threadAttach = reinterpret_cast<MonoThreadAttachFn>(GetProcAddress(module, "mono_thread_attach"));
    s_monoApi.assemblyForeach = reinterpret_cast<MonoAssemblyForeachFn>(GetProcAddress(module, "mono_assembly_foreach"));
    s_monoApi.assemblyGetImage = reinterpret_cast<MonoAssemblyGetImageFn>(GetProcAddress(module, "mono_assembly_get_image"));
    s_monoApi.classFromName = reinterpret_cast<MonoClassFromNameFn>(GetProcAddress(module, "mono_class_from_name"));
    s_monoApi.classGetMethodFromName = reinterpret_cast<MonoClassGetMethodFromNameFn>(GetProcAddress(module, "mono_class_get_method_from_name"));
    s_monoApi.compileMethod = reinterpret_cast<MonoCompileMethodFn>(GetProcAddress(module, "mono_compile_method"));
    s_monoApi.runtimeInvoke = reinterpret_cast<MonoRuntimeInvokeFn>(GetProcAddress(module, "mono_runtime_invoke"));
    s_monoApi.objectUnbox = reinterpret_cast<MonoObjectUnboxFn>(GetProcAddress(module, "mono_object_unbox"));
    return s_monoApi.getRootDomain != NULL &&
           s_monoApi.threadAttach != NULL &&
           s_monoApi.assemblyForeach != NULL &&
           s_monoApi.assemblyGetImage != NULL &&
           s_monoApi.classFromName != NULL &&
           s_monoApi.classGetMethodFromName != NULL &&
           s_monoApi.compileMethod != NULL &&
           s_monoApi.runtimeInvoke != NULL &&
           s_monoApi.objectUnbox != NULL;
}

struct TimeClassSearch
{
    MonoClass* timeClass;
};

static void FindTimeClassCallback(MonoAssembly* assembly, void* userData)
{
    TimeClassSearch* search = reinterpret_cast<TimeClassSearch*>(userData);
    if (search->timeClass != NULL)
    {
        return;
    }
    MonoImage* image = s_monoApi.assemblyGetImage(assembly);
    if (image == NULL)
    {
        return;
    }
    MonoClass* klass = s_monoApi.classFromName(image, "UnityEngine", "Time");
    if (klass != NULL)
    {
        search->timeClass = klass;
    }
}

static void ApplyUnityTimeScale(float target)
{
    if (s_unitySetTimeScaleMethod == NULL || s_unityRuntimeInvoke == NULL)
    {
        return;
    }
    unityInternalSetTimeScale = true;
    float value = target;
    void* args[1] = { &value };
    void* exc = NULL;
    s_unityRuntimeInvoke(s_unitySetTimeScaleMethod, NULL, args, &exc);
    unityInternalSetTimeScale = false;
    unityLastAppliedTimeScale.store(target);
}

static BOOL InstallUnityHook(LPVOID target, LPVOID detour, LPVOID* original)
{
    MH_STATUS status = MH_CreateHook(target, detour, original);
    if (status != MH_OK)
    {
        char buf[160];
        wsprintfA(buf, "[speedpatch] Unity set_timeScale MH_CreateHook failed (status %d)\n", (int)status);
        OutputDebugStringA(buf);
        return FALSE;
    }
    status = MH_EnableHook(target);
    if (status != MH_OK)
    {
        char buf[160];
        wsprintfA(buf, "[speedpatch] Unity set_timeScale MH_EnableHook failed (status %d)\n", (int)status);
        OutputDebugStringA(buf);
        return FALSE;
    }
    return TRUE;
}

static bool TryInitUnityMono()
{
    HMODULE mono = FindMonoModule();
    if (mono == NULL)
    {
        return false;
    }
    if (!ResolveMonoApi(mono))
    {
        return false;
    }
    MonoDomain* root = s_monoApi.getRootDomain();
    if (root == NULL)
    {
        return false;
    }
    s_monoApi.threadAttach(root);

    TimeClassSearch search = { NULL };
    s_monoApi.assemblyForeach(&FindTimeClassCallback, &search);
    if (search.timeClass == NULL)
    {
        return false;
    }

    MonoMethod* getMethod = s_monoApi.classGetMethodFromName(search.timeClass, "get_timeScale", 0);
    MonoMethod* setMethod = s_monoApi.classGetMethodFromName(search.timeClass, "set_timeScale", 1);
    if (setMethod == NULL)
    {
        return false;
    }

    void* code = s_monoApi.compileMethod(setMethod);
    if (code == NULL)
    {
        return false;
    }

    float base = 1.0f;
    if (getMethod != NULL)
    {
        MonoObject* exc = NULL;
        MonoObject* result = s_monoApi.runtimeInvoke(getMethod, NULL, NULL, &exc);
        if (result != NULL && exc == NULL)
        {
            float* value = reinterpret_cast<float*>(s_monoApi.objectUnbox(result));
            if (value != NULL)
            {
                base = *value;
            }
        }
    }
    unityBaseTimeScale.store(base);
    unityLastAppliedTimeScale.store(base);

    if (!InstallUnityHook(reinterpret_cast<LPVOID>(code),
                          reinterpret_cast<LPVOID>(&Hook_UnitySetTimeScale),
                          reinterpret_cast<LPVOID*>(&Real_UnitySetTimeScale)))
    {
        return false;
    }
    s_unityRuntimeInvoke = reinterpret_cast<UnityRuntimeInvokeFn>(s_monoApi.runtimeInvoke);
    s_unitySetTimeScaleMethod = setMethod;
    s_unityGetTimeScaleMethod = getMethod;

    float target = static_cast<float>(base * RawSpeedFactor());
    if (target != base)
    {
        ApplyUnityTimeScale(target);
    }
    unityTimeScaleActive.store(true);
    return true;
}

static bool TryInitUnityIl2Cpp()
{
    HMODULE gameAssembly = FindIl2CppModule();
    if (gameAssembly == NULL)
    {
        return false;
    }
    if (!ResolveIl2CppApi(gameAssembly))
    {
        return false;
    }
    void* domain = s_il2CppApi.domainGet();
    if (domain == NULL)
    {
        return false;
    }
    s_il2CppApi.threadAttach(domain);

    size_t count = 0;
    void** assemblies = s_il2CppApi.domainGetAssemblies(domain, &count);
    if (assemblies == NULL)
    {
        return false;
    }

    void* timeClass = NULL;
    for (size_t i = 0; i < count && timeClass == NULL; ++i)
    {
        void* image = s_il2CppApi.assemblyGetImage(assemblies[i]);
        if (image == NULL)
        {
            continue;
        }
        timeClass = s_il2CppApi.classFromName(image, "UnityEngine", "Time");
    }
    if (timeClass == NULL)
    {
        return false;
    }

    void* getMethod = s_il2CppApi.classGetMethodFromName(timeClass, "get_timeScale", 0);
    void* setMethod = s_il2CppApi.classGetMethodFromName(timeClass, "set_timeScale", 1);
    if (setMethod == NULL)
    {
        return false;
    }

    // IL2CPP's MethodInfo starts with the compiled native code pointer.
    void* code = *reinterpret_cast<void**>(setMethod);
    if (code == NULL)
    {
        return false;
    }

    float base = 1.0f;
    if (getMethod != NULL && s_il2CppApi.objectUnbox != NULL)
    {
        void* exc = NULL;
        void* result = s_il2CppApi.runtimeInvoke(getMethod, NULL, NULL, &exc);
        if (result != NULL && exc == NULL)
        {
            float* value = reinterpret_cast<float*>(s_il2CppApi.objectUnbox(result));
            if (value != NULL)
            {
                base = *value;
            }
        }
    }
    unityBaseTimeScale.store(base);
    unityLastAppliedTimeScale.store(base);

    if (!InstallUnityHook(reinterpret_cast<LPVOID>(code),
                          reinterpret_cast<LPVOID>(&Hook_UnityIl2CppSetTimeScale),
                          reinterpret_cast<LPVOID*>(&Real_UnityIl2CppSetTimeScale)))
    {
        return false;
    }
    s_unityRuntimeInvoke = reinterpret_cast<UnityRuntimeInvokeFn>(s_il2CppApi.runtimeInvoke);
    s_unitySetTimeScaleMethod = setMethod;
    s_unityGetTimeScaleMethod = getMethod;

    float target = static_cast<float>(base * RawSpeedFactor());
    if (target != base)
    {
        ApplyUnityTimeScale(target);
    }
    unityTimeScaleActive.store(true);
    return true;
}

static bool TryInitUnity()
{
#if defined(_M_IX86) || defined(__i386__)
    // 32-bit Mono/IL2CPP use a different argument passing convention; keep
    // the Unity timeScale path for 64-bit targets only.
    return false;
#else
    if (TryInitUnityMono())
    {
        return true;
    }
    return TryInitUnityIl2Cpp();
#endif
}

static DWORD WINAPI UnityTimeScaleThread(LPVOID)
{
    bool ready = false;
    for (int attempt = 0; attempt < 30 && !ready; ++attempt)
    {
        // Before the Unity path takes over, the Sleep hook divides this
        // timeout by the active factor; scale it back so the retry window
        // stays about 3 seconds of real time even at high multipliers.
        double f = RawSpeedFactor();
        if (f < 0.1) f = 0.1;
        if (f > 100.0) f = 100.0;
        Sleep(static_cast<DWORD>(100.0 * f));
        ready = TryInitUnity();
    }
    if (!ready)
    {
        return 0;
    }
    for (;;)
    {
        Sleep(20);
        float target = unityBaseTimeScale.load() * static_cast<float>(RawSpeedFactor());
        if (target != unityLastAppliedTimeScale.load())
        {
            ApplyUnityTimeScale(target);
        }
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
    FILETIME now = { 0 };
    GETTICKCOUNT pGetTickCountKernelBase = NULL;
    GETTICKCOUNT64 pGetTickCount64KernelBase = NULL;
    switch (ul_reason_for_call)
    {
    case DLL_PROCESS_ATTACH:

        if (MH_Initialize() != MH_OK)
        {
            // 不能弹 MessageBox —— DllMain 持有加载器锁。返回 FALSE 让这次加载干净失败。
            OutputDebugStringA("[speedpatch] MH_Initialize failed — DLL not loaded\n");
            return FALSE;
        }
        SP_Install();
        {
            /* Seed every anchor at 1x. If a factor is already set, the first
               call to each hook rebases against the real clock before it
               returns a value. GetMessageTime keeps its own per-thread path. */
            DWORD tgt = timeGetTime();
            clock_TimeGetTime = { 1.0, tgt, tgt };

            LONG gmt = GetMessageTime();
            baseReal_GetMessageTime.store(gmt);
            lastReal_GetMessageTime.store(gmt);
            baseHook_GetMessageTime.store(gmt);
            lastHook_GetMessageTime.store(gmt);

            DWORD tck = GetTickCount();
            clock_GetTickCount = { 1.0, tck, tck };

            ULONGLONG tck64 = GetTickCount64();
            clock_GetTickCount64 = { 1.0, tck64, tck64 };

            LARGE_INTEGER qpc;
            QueryPerformanceCounter(&qpc);
            clock_QueryPerformanceCounter = { 1.0, qpc.QuadPart, qpc.QuadPart };

            GetSystemTimeAsFileTime(&now);
            ULARGE_INTEGER ftNow = { now.dwLowDateTime, now.dwHighDateTime };
            clock_GetSystemTimeAsFileTime = { 1.0, ftNow.QuadPart, ftNow.QuadPart };

            GetSystemTimePreciseAsFileTime(&now);
            ULARGE_INTEGER ftPrecise = { now.dwLowDateTime, now.dwHighDateTime };
            clock_GetSystemTimePreciseAsFileTime = { 1.0, ftPrecise.QuadPart, ftPrecise.QuadPart };
        }

        // Hook the deepest implementation of each API so callers going through
        // kernelbase / API-set imports are covered too:
        //  - QueryPerformanceCounter: kernel32's export is a jmp stub into
        //    ntdll.RtlQueryPerformanceCounter, and kernelbase forwards there
        //    as well. Hooking ntdll covers kernel32, kernelbase and direct
        //    callers with a single hook.
        //  - Sleep / WaitForSingleObject / WaitForMultipleObjects and the
        //    GetSystemTime* functions: kernel32's exports are jmp stubs into
        //    kernelbase. Hook kernelbase so both call paths are covered.
        //  - kernelbase folds Sleep into SleepEx, WaitForSingleObject into
        //    WaitForSingleObjectEx and WaitForMultipleObjects into
        //    WaitForMultipleObjectsEx, so only the *Ex entries are hooked —
        //    hooking both levels would divide the timeout twice.
        //  - GetTickCount / GetTickCount64 have separate implementations in
        //    kernel32 and kernelbase, so both copies are hooked and share an
        //    anchor.
        MH_HOOK(ResolveSystemProc<QUERYPERFORMANCECOUNTER>(
                    L"ntdll.dll", "RtlQueryPerformanceCounter", &QueryPerformanceCounter),
                &Hook_QueryPerformanceCounter,
                reinterpret_cast<LPVOID*> (&Real_QueryPerformanceCounter));
        MH_HOOK(ResolveSystemProc<SLEEPEX>(
                    L"kernelbase.dll", "SleepEx", &SleepEx),
                &Hook_SleepEx, reinterpret_cast<LPVOID*>(&Real_SleepEx));
        MH_HOOK(ResolveSystemProc<WAITFORSINGLEOBJECTEX>(
                    L"kernelbase.dll", "WaitForSingleObjectEx", &WaitForSingleObjectEx),
                &Hook_WaitForSingleObjectEx, reinterpret_cast<LPVOID*>(&Real_WaitForSingleObjectEx));
        MH_HOOK(ResolveSystemProc<WAITFORMULTIPLEOBJECTSEX>(
                    L"kernelbase.dll", "WaitForMultipleObjectsEx", &WaitForMultipleObjectsEx),
                &Hook_WaitForMultipleObjectsEx, reinterpret_cast<LPVOID*>(&Real_WaitForMultipleObjectsEx));
        MH_HOOK(ResolveSystemProc<SETWAITABLETIMER>(
                    L"kernelbase.dll", "SetWaitableTimer", &SetWaitableTimer),
                &Hook_SetWaitableTimer, reinterpret_cast<LPVOID*>(&Real_SetWaitableTimer));
        MH_HOOK(ResolveSystemProc<SETWAITABLETIMEREX>(
                    L"kernelbase.dll", "SetWaitableTimerEx", &SetWaitableTimerEx),
                &Hook_SetWaitableTimerEx, reinterpret_cast<LPVOID*>(&Real_SetWaitableTimerEx));
        MH_HOOK(&SetTimer, &Hook_SetTimer, reinterpret_cast<LPVOID*> (&Real_SetTimer));
        MH_HOOK(&timeGetTime, &Hook_TimeGetTime, reinterpret_cast<LPVOID*> (&Real_TimeGetTime));
        MH_HOOK(&timeSetEvent, &Hook_TimeSetEvent, reinterpret_cast<LPVOID*>(&Real_TimeSetEvent));
        MH_HOOK(&GetMessageTime, &Hook_GetMessageTime, reinterpret_cast<LPVOID*>(&Real_GetMessageTime));
        MH_HOOK(&GetTickCount, &Hook_GetTickCount, reinterpret_cast<LPVOID*> (&Real_GetTickCount));
        MH_HOOK(&GetTickCount64, &Hook_GetTickCount64, reinterpret_cast<LPVOID*> (&Real_GetTickCount64));
        pGetTickCountKernelBase =
            ResolveSystemProc<GETTICKCOUNT>(L"kernelbase.dll", "GetTickCount", NULL);
        if (pGetTickCountKernelBase != NULL && pGetTickCountKernelBase != &GetTickCount)
        {
            MH_HOOK(pGetTickCountKernelBase, &Hook_GetTickCountKernelBase,
                    reinterpret_cast<LPVOID*>(&Real_GetTickCountKernelBase));
        }
        pGetTickCount64KernelBase =
            ResolveSystemProc<GETTICKCOUNT64>(L"kernelbase.dll", "GetTickCount64", NULL);
        if (pGetTickCount64KernelBase != NULL && pGetTickCount64KernelBase != &GetTickCount64)
        {
            MH_HOOK(pGetTickCount64KernelBase, &Hook_GetTickCount64KernelBase,
                    reinterpret_cast<LPVOID*>(&Real_GetTickCount64KernelBase));
        }
        MH_HOOK(ResolveSystemProc<GETSYSTEMTIMEASFILETIME>(
                    L"kernelbase.dll", "GetSystemTimeAsFileTime", &GetSystemTimeAsFileTime),
                &Hook_GetSystemTimeAsFileTime, reinterpret_cast<LPVOID*> (&Real_GetSystemTimeAsFileTime));
        MH_HOOK(ResolveSystemProc<GETSYSTEMTIMEPRECISEASFILETIME>(
                    L"kernelbase.dll", "GetSystemTimePreciseAsFileTime", &GetSystemTimePreciseAsFileTime),
                &Hook_GetSystemTimePreciseAsFileTime, reinterpret_cast<LPVOID*> (&Real_GetSystemTimePreciseAsFileTime));

        // Unity games with a working V-Sync take Time.deltaTime from DXGI
        // presentation timestamps. Mono runtime calls are not safe under the
        // loader lock, so look for UnityEngine.Time on a worker thread.
        {
            HANDLE unityThread = CreateThread(NULL, 0, UnityTimeScaleThread, NULL, 0, NULL);
            if (unityThread != NULL)
            {
                CloseHandle(unityThread);
            }
        }

        break;
    case DLL_THREAD_ATTACH:
        break;
    case DLL_THREAD_DETACH:
        break;
    case DLL_PROCESS_DETACH:
    {
        {
            std::unique_lock<std::shared_mutex> lock(mutex);
            MH_DisableHook(MH_ALL_HOOKS);
        }
        {
            std::unique_lock<std::shared_mutex> lock(mutex);
            MH_UNHOOK(Real_SleepEx);
            MH_UNHOOK(Real_WaitForSingleObjectEx);
            MH_UNHOOK(Real_WaitForMultipleObjectsEx);
            MH_UNHOOK(Real_SetWaitableTimer);
            MH_UNHOOK(Real_SetWaitableTimerEx);
            MH_UNHOOK(Real_SetTimer);
            MH_UNHOOK(Real_TimeGetTime);
            MH_UNHOOK(Real_TimeSetEvent);
            MH_UNHOOK(Real_GetTickCount);
            MH_UNHOOK(Real_GetTickCount64);
            MH_UNHOOK(Real_GetTickCountKernelBase);
            MH_UNHOOK(Real_GetTickCount64KernelBase);
            MH_UNHOOK(Real_QueryPerformanceCounter);
            MH_UNHOOK(Real_GetSystemTimeAsFileTime);
            MH_UNHOOK(Real_GetSystemTimePreciseAsFileTime);
            MH_UNHOOK(Real_UnitySetTimeScale);
            MH_UNHOOK(Real_UnityIl2CppSetTimeScale);
        }
        // Wait for All threads to finish detour api
        Sleep(1000);
        {
            std::unique_lock<std::shared_mutex> lock(mutex);
            if (MH_Uninitialize() != MH_OK)
            {
                // 进程正在退出，同样不能弹模态框；DllMain 在 DETACH 下的返回值无意义，
                // 所以这里也不能 return —— 下面的 SP_Uninstall() 必须照常执行。
                OutputDebugStringA("[speedpatch] MH_Uninitialize failed\n");
            }
        }
        SP_Uninstall();
        break;
    }
    }
    return TRUE;
}
