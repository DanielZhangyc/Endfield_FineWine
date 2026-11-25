/* SPDX-License-Identifier: MIT */
/* Isolated-prefix fixture. Never run against a game prefix: this deliberately
 * owns the real display_device_init name until a separate release command.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#define WIN32_NO_STATUS
#include <windows.h>
#include <winternl.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

NTSYSAPI NTSTATUS NTAPI NtCreateMutant(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, BOOLEAN);
NTSYSAPI NTSTATUS NTAPI NtReleaseMutant(HANDLE, PLONG);

static void require(BOOL condition, const char *operation)
{
    if (!condition) {
        fprintf(stderr, "FAIL %s win32=%lu\n", operation, (unsigned long)GetLastError());
        ExitProcess(1);
    }
}

static void event_name(wchar_t *name, size_t size, DWORD pid)
{
    int length = swprintf(name, size, L"Local\\GryphDisplayOwnerRelease-%lu", (unsigned long)pid);
    require(length > 0 && (size_t)length < size, "release event name");
}

int wmain(int argc, wchar_t **argv)
{
    wchar_t name[128], debug[128];
    HANDLE event, mutant;
    DWORD pid = GetCurrentProcessId(), session, wait_result;
    UNICODE_STRING native_name;
    OBJECT_ATTRIBUTES attributes = {.Length = sizeof(attributes)};
    NTSTATUS status;
    int length;

    require(!setvbuf(stdout, NULL, _IONBF, 0), "unbuffered stdout");
    if (argc == 3 && !wcscmp(argv[1], L"--release")) {
        wchar_t *end;
        unsigned long value;
        errno = 0;
        value = wcstoul(argv[2], &end, 10);
        require(!errno && end != argv[2] && !*end && value, "holder Windows PID");
        event_name(name, sizeof(name) / sizeof(name[0]), value);
        event = OpenEventW(EVENT_MODIFY_STATE, FALSE, name);
        require(event != NULL, "open existing release event");
        require(SetEvent(event), "signal holder release");
        require(CloseHandle(event), "close release event");
        puts("PASS release sent");
        return 0;
    }
    require(argc == 2 && !wcscmp(argv[1], L"--hold"), "usage: --hold | --release WINDOWS_PID");
    require(GetEnvironmentVariableW(L"WINEDEBUG", debug, sizeof(debug) / sizeof(debug[0])) == 4 &&
            !wcscmp(debug, L"-all"), "holder TRACE disabled");
    require(ProcessIdToSessionId(pid, &session), "holder session");
    event_name(name, sizeof(name) / sizeof(name[0]), pid);
    event = CreateEventW(NULL, TRUE, FALSE, name);
    require(event && GetLastError() != ERROR_ALREADY_EXISTS, "new release event");
    length = swprintf(name, sizeof(name) / sizeof(name[0]),
                     L"\\Sessions\\%lu\\BaseNamedObjects\\display_device_init", (unsigned long)session);
    require(length > 0 && (size_t)length < sizeof(name) / sizeof(name[0]), "native mutant name");
    native_name.Buffer = name;
    native_name.Length = (USHORT)(length * sizeof(wchar_t));
    native_name.MaximumLength = native_name.Length + sizeof(wchar_t);
    attributes.ObjectName = &native_name;
    status = NtCreateMutant(&mutant, STANDARD_RIGHTS_REQUIRED | SYNCHRONIZE | 1, &attributes, TRUE);
    require(status == STATUS_SUCCESS, "create new initially owned display mutex");
    printf("READY snapshot holder_pid=%lu holder_tid=%lu session=%lu wine_debug=-all\n",
           (unsigned long)pid, (unsigned long)GetCurrentThreadId(), (unsigned long)session);
    wait_result = WaitForSingleObject(event, 90000);
    status = NtReleaseMutant(mutant, NULL);
    require(status == STATUS_SUCCESS, "release display mutex");
    require(CloseHandle(mutant) && CloseHandle(event), "close fixture handles");
    require(wait_result == WAIT_OBJECT_0, "release command within 90 seconds");
    puts("PASS holder released and exiting naturally");
    return 0;
}
