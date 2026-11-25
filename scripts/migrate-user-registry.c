/* SPDX-License-Identifier: MIT */
/* Wine registry migration using Windows APIs; never parses or edits the source file.
 * Build: x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode
 *        scripts/migrate-user-registry.c -o migrate-user-registry.exe -ladvapi32
 * Usage: migrate-user-registry.exe <old user.reg Windows path> <HKCU subkey>...
 * A failed copy can leave an incomplete new target; existing targets are never merged.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

static void fail(const wchar_t *operation, const wchar_t *key, LSTATUS status)
{
    fwprintf(stderr, L"FAIL %ls [%ls] error=%ld\n", operation, key, (long)status);
}

static int close_key(HKEY *key, const wchar_t *name)
{
    LSTATUS status;
    if (!*key) return 0;
    status = RegCloseKey(*key);
    *key = NULL;
    if (status == ERROR_SUCCESS) return 0;
    fail(L"RegCloseKey", name, status);
    return 1;
}

int wmain(int argc, wchar_t **argv)
{
    TOKEN_PRIVILEGES privileges = {0};
    HANDLE token = NULL;
    HKEY mount = NULL, source = NULL, target = NULL;
    wchar_t mount_name[96];
    const wchar_t *active_key = L"temporary HKU mount";
    DWORD disposition, error;
    LSTATUS status;
    int i, loaded = 0, result = 1;

    if (argc < 3) {
        fputws(L"Usage: migrate-user-registry.exe <old user.reg Windows path> <HKCU subkey>...\n", stderr);
        return 2;
    }
    for (i = 2; i < argc; ++i) {
        if (!argv[i][0] || argv[i][0] == L'\\' || argv[i][wcslen(argv[i]) - 1] == L'\\') {
            fail(L"expected nonempty HKCU-relative subkey", argv[i], ERROR_INVALID_PARAMETER);
            return 2;
        }
    }

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) {
        fail(L"OpenProcessToken", L"SeRestorePrivilege", GetLastError());
        goto done;
    }
    privileges.PrivilegeCount = 1;
    privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (!LookupPrivilegeValueW(NULL, SE_RESTORE_NAME, &privileges.Privileges[0].Luid)) {
        fail(L"LookupPrivilegeValueW", L"SeRestorePrivilege", GetLastError());
        goto done;
    }
    SetLastError(ERROR_SUCCESS);
    if (!AdjustTokenPrivileges(token, FALSE, &privileges, 0, NULL, NULL)) {
        fail(L"AdjustTokenPrivileges", L"SeRestorePrivilege", GetLastError());
        goto done;
    }
    error = GetLastError();
    if (error != ERROR_SUCCESS) {
        fail(L"AdjustTokenPrivileges", L"SeRestorePrivilege", error);
        goto done;
    }

    if (swprintf(mount_name, sizeof(mount_name) / sizeof(mount_name[0]),
                 L"GryphRegistryMigration-%lu-%llu", (unsigned long)GetCurrentProcessId(),
                 (unsigned long long)GetTickCount64()) < 0) {
        fail(L"temporary HKU key name", active_key, ERROR_INSUFFICIENT_BUFFER);
        goto done;
    }
    status = RegOpenKeyExW(HKEY_USERS, mount_name, 0, KEY_READ, &target);
    if (status == ERROR_SUCCESS) {
        fail(L"temporary HKU key already exists", mount_name, ERROR_ALREADY_EXISTS);
        goto done;
    }
    if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) {
        fail(L"RegOpenKeyExW", mount_name, status);
        goto done;
    }
    status = RegLoadKeyW(HKEY_USERS, mount_name, argv[1]);
    if (status != ERROR_SUCCESS) {
        fail(L"RegLoadKeyW", mount_name, status);
        goto done;
    }
    loaded = 1;
    status = RegOpenKeyExW(HKEY_USERS, mount_name, 0, KEY_READ, &mount);
    if (status != ERROR_SUCCESS) {
        fail(L"RegOpenKeyExW", mount_name, status);
        goto done;
    }

    /* Reject missing sources and existing targets before creating any destination. */
    for (i = 2; i < argc; ++i) {
        active_key = argv[i];
        status = RegOpenKeyExW(mount, active_key, 0, KEY_READ, &source);
        if (status != ERROR_SUCCESS) {
            fail(L"open source", active_key, status);
            goto done;
        }
        if (close_key(&source, active_key)) goto done;
        status = RegOpenKeyExW(HKEY_CURRENT_USER, active_key, 0, KEY_READ, &target);
        if (status == ERROR_SUCCESS) {
            fail(L"refusing existing HKCU target", active_key, ERROR_ALREADY_EXISTS);
            goto done;
        }
        if (status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND) {
            fail(L"check HKCU target", active_key, status);
            goto done;
        }
    }

    for (i = 2; i < argc; ++i) {
        active_key = argv[i];
        status = RegOpenKeyExW(mount, active_key, 0, KEY_READ, &source);
        if (status != ERROR_SUCCESS) {
            fail(L"open source", active_key, status);
            goto done;
        }
        status = RegCreateKeyExW(HKEY_CURRENT_USER, active_key, 0, NULL,
                                 REG_OPTION_NON_VOLATILE, KEY_ALL_ACCESS, NULL, &target, &disposition);
        if (status != ERROR_SUCCESS) {
            fail(L"RegCreateKeyExW", active_key, status);
            goto done;
        }
        if (disposition != REG_CREATED_NEW_KEY) {
            fail(L"refusing existing HKCU target", active_key, ERROR_ALREADY_EXISTS);
            goto done;
        }
        status = RegCopyTreeW(source, NULL, target);
        if (status != ERROR_SUCCESS) {
            fail(L"RegCopyTreeW; new target may be incomplete", active_key, status);
            goto done;
        }
        status = RegFlushKey(target);
        if (status != ERROR_SUCCESS) {
            fail(L"RegFlushKey", active_key, status);
            goto done;
        }
        if (close_key(&source, active_key)) goto done;
        if (close_key(&target, active_key)) goto done;
        fwprintf(stdout, L"OK copied and flushed HKCU\\%ls\n", active_key);
    }
    result = 0;

done:
    if (close_key(&source, active_key)) result = 1;
    if (close_key(&target, active_key)) result = 1;
    if (close_key(&mount, L"temporary HKU mount")) result = 1;
    if (loaded) {
        status = RegUnLoadKeyW(HKEY_USERS, mount_name);
        if (status != ERROR_SUCCESS) {
            fail(L"RegUnLoadKeyW", mount_name, status);
            result = 1;
        } else {
            fwprintf(stdout, L"OK unloaded HKU\\%ls\n", mount_name);
        }
    }
    if (token && !CloseHandle(token)) {
        fail(L"CloseHandle", L"process token", GetLastError());
        result = 1;
    }
    return result;
}
