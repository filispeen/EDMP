#include "version_proxy.h"

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <atomic>
#include <cstddef>

namespace {

struct VersionProxyTable {
    HMODULE real_dll = nullptr;

    BOOL(WINAPI* pGetFileVersionInfoA)(LPCSTR, DWORD, DWORD, LPVOID) = nullptr;
    int(WINAPI* pGetFileVersionInfoByHandle)(int, HANDLE, void*, DWORD*) = nullptr;
    BOOL(WINAPI* pGetFileVersionInfoExA)(DWORD, LPCSTR, DWORD, DWORD, LPVOID) = nullptr;
    BOOL(WINAPI* pGetFileVersionInfoExW)(DWORD, LPCWSTR, DWORD, DWORD, LPVOID) = nullptr;
    DWORD(WINAPI* pGetFileVersionInfoSizeA)(LPCSTR, LPDWORD) = nullptr;
    DWORD(WINAPI* pGetFileVersionInfoSizeExA)(DWORD, LPCSTR, LPDWORD) = nullptr;
    DWORD(WINAPI* pGetFileVersionInfoSizeExW)(DWORD, LPCWSTR, LPDWORD) = nullptr;
    DWORD(WINAPI* pGetFileVersionInfoSizeW)(LPCWSTR, LPDWORD) = nullptr;
    BOOL(WINAPI* pGetFileVersionInfoW)(LPCWSTR, DWORD, DWORD, LPVOID) = nullptr;
    DWORD(WINAPI* pVerFindFileA)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPSTR, PUINT, LPSTR, PUINT) = nullptr;
    DWORD(WINAPI* pVerFindFileW)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR, PUINT, LPWSTR,
                                 PUINT) = nullptr;
    DWORD(WINAPI* pVerInstallFileA)(DWORD, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPCSTR, LPSTR,
                                    PUINT) = nullptr;
    DWORD(WINAPI* pVerInstallFileW)(DWORD, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPWSTR,
                                    PUINT) = nullptr;
    DWORD(WINAPI* pVerLanguageNameA)(DWORD, LPSTR, DWORD) = nullptr;
    DWORD(WINAPI* pVerLanguageNameW)(DWORD, LPWSTR, DWORD) = nullptr;
    BOOL(WINAPI* pVerQueryValueA)(LPCVOID, LPCSTR, LPVOID*, PUINT) = nullptr;
    BOOL(WINAPI* pVerQueryValueW)(LPCVOID, LPCWSTR, LPVOID*, PUINT) = nullptr;
};

INIT_ONCE g_version_init_once = INIT_ONCE_STATIC_INIT;
VersionProxyTable g_table{};
std::atomic<bool> g_loaded{false};
std::atomic<bool> g_all_resolved{false};

template <typename FnPtr>
bool ResolveProc(HMODULE mod, const char* name, FnPtr& out) noexcept {
    out = reinterpret_cast<FnPtr>(::GetProcAddress(mod, name));
    return out != nullptr;
}

BOOL CALLBACK InitVersionProxyOnce(PINIT_ONCE, PVOID, PVOID*) noexcept {
    wchar_t sys_dir[MAX_PATH]{};
    const UINT len = ::GetSystemDirectoryW(sys_dir, MAX_PATH);
    if (len == 0u || len >= MAX_PATH - 16u) {
        return TRUE;
    }

    wchar_t dll_path[MAX_PATH]{};
    const int n = ::wsprintfW(dll_path, L"%ls\\version.dll", sys_dir);
    if (n <= 0) {
        return TRUE;
    }

    HMODULE mod = ::LoadLibraryW(dll_path);
    if (!mod) {
        return TRUE;
    }

    VersionProxyTable tmp{};
    tmp.real_dll = mod;
    bool all_ok = true;
    all_ok &= ResolveProc(mod, "GetFileVersionInfoA", tmp.pGetFileVersionInfoA);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoByHandle", tmp.pGetFileVersionInfoByHandle);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoExA", tmp.pGetFileVersionInfoExA);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoExW", tmp.pGetFileVersionInfoExW);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoSizeA", tmp.pGetFileVersionInfoSizeA);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoSizeExA", tmp.pGetFileVersionInfoSizeExA);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoSizeExW", tmp.pGetFileVersionInfoSizeExW);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoSizeW", tmp.pGetFileVersionInfoSizeW);
    all_ok &= ResolveProc(mod, "GetFileVersionInfoW", tmp.pGetFileVersionInfoW);
    all_ok &= ResolveProc(mod, "VerFindFileA", tmp.pVerFindFileA);
    all_ok &= ResolveProc(mod, "VerFindFileW", tmp.pVerFindFileW);
    all_ok &= ResolveProc(mod, "VerInstallFileA", tmp.pVerInstallFileA);
    all_ok &= ResolveProc(mod, "VerInstallFileW", tmp.pVerInstallFileW);
    all_ok &= ResolveProc(mod, "VerLanguageNameA", tmp.pVerLanguageNameA);
    all_ok &= ResolveProc(mod, "VerLanguageNameW", tmp.pVerLanguageNameW);
    all_ok &= ResolveProc(mod, "VerQueryValueA", tmp.pVerQueryValueA);
    all_ok &= ResolveProc(mod, "VerQueryValueW", tmp.pVerQueryValueW);

    g_table = tmp;
    g_all_resolved.store(all_ok, std::memory_order_release);
    g_loaded.store(true, std::memory_order_release);
    return TRUE;
}

bool EnsureLoaded() noexcept {
    if (g_loaded.load(std::memory_order_acquire)) {
        return true;
    }
    ::InitOnceExecuteOnce(&g_version_init_once, &InitVersionProxyOnce, nullptr, nullptr);
    return g_loaded.load(std::memory_order_acquire);
}

}  // namespace

namespace edmp {

bool VersionProxyResolveAll() noexcept {
    return EnsureLoaded() && g_all_resolved.load(std::memory_order_acquire);
}

void VersionProxyUnload() noexcept {
    HMODULE mod = g_table.real_dll;
    g_loaded.store(false, std::memory_order_release);
    g_all_resolved.store(false, std::memory_order_release);
    g_table = VersionProxyTable{};
    g_version_init_once = INIT_ONCE_STATIC_INIT;
    if (mod) {
        ::FreeLibrary(mod);
    }
}

}  // namespace edmp

extern "C" {

BOOL WINAPI EdmpProxy_GetFileVersionInfoA(LPCSTR lptstrFilename, DWORD dwHandle, DWORD dwLen,
                                          LPVOID lpData) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoA) {
        return g_table.pGetFileVersionInfoA(lptstrFilename, dwHandle, dwLen, lpData);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return FALSE;
}

int WINAPI EdmpProxy_GetFileVersionInfoByHandle(int dwFlags, HANDLE hFile, void* ppData,
                                                DWORD* pdwSize) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoByHandle) {
        return g_table.pGetFileVersionInfoByHandle(dwFlags, hFile, ppData, pdwSize);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0;
}

BOOL WINAPI EdmpProxy_GetFileVersionInfoExA(DWORD dwFlags, LPCSTR lpwstrFilename, DWORD dwHandle,
                                            DWORD dwLen, LPVOID lpData) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoExA) {
        return g_table.pGetFileVersionInfoExA(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return FALSE;
}

BOOL WINAPI EdmpProxy_GetFileVersionInfoExW(DWORD dwFlags, LPCWSTR lpwstrFilename, DWORD dwHandle,
                                            DWORD dwLen, LPVOID lpData) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoExW) {
        return g_table.pGetFileVersionInfoExW(dwFlags, lpwstrFilename, dwHandle, dwLen, lpData);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return FALSE;
}

DWORD WINAPI EdmpProxy_GetFileVersionInfoSizeA(LPCSTR lptstrFilename, LPDWORD lpdwHandle) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoSizeA) {
        return g_table.pGetFileVersionInfoSizeA(lptstrFilename, lpdwHandle);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_GetFileVersionInfoSizeExA(DWORD dwFlags, LPCSTR lpwstrFilename,
                                                 LPDWORD lpdwHandle) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoSizeExA) {
        return g_table.pGetFileVersionInfoSizeExA(dwFlags, lpwstrFilename, lpdwHandle);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_GetFileVersionInfoSizeExW(DWORD dwFlags, LPCWSTR lpwstrFilename,
                                                 LPDWORD lpdwHandle) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoSizeExW) {
        return g_table.pGetFileVersionInfoSizeExW(dwFlags, lpwstrFilename, lpdwHandle);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_GetFileVersionInfoSizeW(LPCWSTR lptstrFilename, LPDWORD lpdwHandle) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoSizeW) {
        return g_table.pGetFileVersionInfoSizeW(lptstrFilename, lpdwHandle);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

BOOL WINAPI EdmpProxy_GetFileVersionInfoW(LPCWSTR lptstrFilename, DWORD dwHandle, DWORD dwLen,
                                          LPVOID lpData) {
    if (EnsureLoaded() && g_table.pGetFileVersionInfoW) {
        return g_table.pGetFileVersionInfoW(lptstrFilename, dwHandle, dwLen, lpData);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return FALSE;
}

DWORD WINAPI EdmpProxy_VerFindFileA(DWORD uFlags, LPCSTR szFileName, LPCSTR szWinDir,
                                    LPCSTR szAppDir, LPSTR szCurDir, PUINT puCurDirLen,
                                    LPSTR szDestDir, PUINT puDestDirLen) {
    if (EnsureLoaded() && g_table.pVerFindFileA) {
        return g_table.pVerFindFileA(uFlags, szFileName, szWinDir, szAppDir, szCurDir, puCurDirLen,
                                     szDestDir, puDestDirLen);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_VerFindFileW(DWORD uFlags, LPCWSTR szFileName, LPCWSTR szWinDir,
                                    LPCWSTR szAppDir, LPWSTR szCurDir, PUINT puCurDirLen,
                                    LPWSTR szDestDir, PUINT puDestDirLen) {
    if (EnsureLoaded() && g_table.pVerFindFileW) {
        return g_table.pVerFindFileW(uFlags, szFileName, szWinDir, szAppDir, szCurDir, puCurDirLen,
                                     szDestDir, puDestDirLen);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_VerInstallFileA(DWORD uFlags, LPCSTR szSrcFileName, LPCSTR szDestFileName,
                                       LPCSTR szSrcDir, LPCSTR szDestDir, LPCSTR szCurDir,
                                       LPSTR szTmpFile, PUINT puTmpFileLen) {
    if (EnsureLoaded() && g_table.pVerInstallFileA) {
        return g_table.pVerInstallFileA(uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir,
                                        szCurDir, szTmpFile, puTmpFileLen);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_VerInstallFileW(DWORD uFlags, LPCWSTR szSrcFileName, LPCWSTR szDestFileName,
                                       LPCWSTR szSrcDir, LPCWSTR szDestDir, LPCWSTR szCurDir,
                                       LPWSTR szTmpFile, PUINT puTmpFileLen) {
    if (EnsureLoaded() && g_table.pVerInstallFileW) {
        return g_table.pVerInstallFileW(uFlags, szSrcFileName, szDestFileName, szSrcDir, szDestDir,
                                        szCurDir, szTmpFile, puTmpFileLen);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_VerLanguageNameA(DWORD wLang, LPSTR szLang, DWORD cchLang) {
    if (EnsureLoaded() && g_table.pVerLanguageNameA) {
        return g_table.pVerLanguageNameA(wLang, szLang, cchLang);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

DWORD WINAPI EdmpProxy_VerLanguageNameW(DWORD wLang, LPWSTR szLang, DWORD cchLang) {
    if (EnsureLoaded() && g_table.pVerLanguageNameW) {
        return g_table.pVerLanguageNameW(wLang, szLang, cchLang);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return 0u;
}

BOOL WINAPI EdmpProxy_VerQueryValueA(LPCVOID pBlock, LPCSTR lpSubBlock, LPVOID* lplpBuffer,
                                     PUINT puLen) {
    if (EnsureLoaded() && g_table.pVerQueryValueA) {
        return g_table.pVerQueryValueA(pBlock, lpSubBlock, lplpBuffer, puLen);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return FALSE;
}

BOOL WINAPI EdmpProxy_VerQueryValueW(LPCVOID pBlock, LPCWSTR lpSubBlock, LPVOID* lplpBuffer,
                                     PUINT puLen) {
    if (EnsureLoaded() && g_table.pVerQueryValueW) {
        return g_table.pVerQueryValueW(pBlock, lpSubBlock, lplpBuffer, puLen);
    }
    ::SetLastError(ERROR_PROC_NOT_FOUND);
    return FALSE;
}

}  // extern "C"

#else

namespace edmp {

bool VersionProxyResolveAll() noexcept { return false; }
void VersionProxyUnload() noexcept {}

}  // namespace edmp

#endif
