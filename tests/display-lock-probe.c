/* SPDX-License-Identifier: MIT */
/* Read-only snapshot of the CURRENT Wine prefix. Windows IDs, not macOS PIDs.
 *
 * Build (from the repository root):
 * x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode \
 *   tests/display-lock-probe.c -o /tmp/gryph-display-lock-probe.exe -lntdll
 *
 * Run only when evidence collection is intended, with the matching runtime and
 * WINEPREFIX already selected:
 * "$RUNTIME/bin/wine" /tmp/gryph-display-lock-probe.exe [WINDOWS_PID [INITIAL_TID]]
 *
 * No target process/thread is created, suspended, resumed, terminated or written.
 * The existing named mutant is opened for query; it is never acquired or waited
 * on. Do not replace NtOpenMutant with a create/open-if-missing operation.
 * Process/thread enumeration and subsequent reads are not an atomic snapshot.
 * A disappearing target or any failed read makes the probe exit nonzero.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#define WIN32_NO_STATUS
#include <windows.h>
#include <winternl.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <tlhelp32.h>
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* Wine's include/winternl.h and dlls/ntdll/unix/{sync,thread}.c define these
 * native interfaces. MinGW's public winternl.h omits the mutant declarations.
 * Wine supports only mutant information class 0, not an owner information class.
 */
typedef struct {
    LONG CurrentCount;
    BOOLEAN OwnedByCaller;
    BOOLEAN AbandonedState;
} PROBE_MUTANT_BASIC_INFORMATION;

NTSYSAPI NTSTATUS NTAPI NtOpenMutant(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES);
NTSYSAPI NTSTATUS NTAPI NtQueryMutant(HANDLE, ULONG, PVOID, ULONG, PULONG);

enum { PROBE_MUTANT_QUERY_STATE = 1, PROBE_THREAD_SUSPEND_COUNT = 35 };

_Static_assert(sizeof(void *) == 8, "Build this probe for x86_64 Windows");
_Static_assert(offsetof(PEB, Ldr) == 0x18, "Unexpected x64 PEB layout");
_Static_assert(sizeof(PROBE_MUTANT_BASIC_INFORMATION) == 8, "Unexpected mutant layout");

static int fail_win32(const char *operation, DWORD error)
{
    fprintf(stderr, "FAIL %s win32=%lu\n", operation, (unsigned long)error);
    return 1;
}

static int fail_nt(const char *operation, NTSTATUS status)
{
    fprintf(stderr, "FAIL %s ntstatus=0x%08lx\n", operation, (unsigned long)status);
    return 1;
}

static int close_handle(HANDLE handle)
{
    if (handle && handle != INVALID_HANDLE_VALUE && !CloseHandle(handle))
        return fail_win32("CloseHandle", GetLastError());
    return 0;
}

static int parse_id(const wchar_t *text, DWORD *id)
{
    wchar_t *end;
    unsigned long value;
    const wchar_t *digit;

    if (!*text) return 1;
    for (digit = text; *digit; ++digit)
        if (*digit < L'0' || *digit > L'9') return 1;
    errno = 0;
    value = wcstoul(text, &end, 10);
    if (errno || *end || !value || value > MAXDWORD) return 1;
    *id = (DWORD)value;
    return 0;
}

static int inspect_process(DWORD pid)
{
    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    PROCESS_BASIC_INFORMATION basic;
    PPEB_LDR_DATA ldr;
    ULONG returned = 0;
    SIZE_T bytes = 0;
    NTSTATUS status;
    BOOL wow64;
    int result = 1;

    if (!process) return fail_win32("OpenProcess(target)", GetLastError());
    if (!IsWow64Process(process, &wow64)) {
        fail_win32("IsWow64Process(target)", GetLastError());
        goto done;
    }
    if (wow64) {
        fputs("FAIL target is WOW64; this probe reads only the x64 PEB\n", stderr);
        goto done;
    }
    status = NtQueryInformationProcess(process, ProcessBasicInformation,
                                      &basic, sizeof(basic), &returned);
    if (status) { fail_nt("NtQueryInformationProcess(target)", status); goto done; }
    if (returned != sizeof(basic) || !basic.PebBaseAddress || basic.UniqueProcessId != pid) {
        fputs("FAIL target basic information has an unexpected size, PEB or PID\n", stderr);
        goto done;
    }
    if (!ReadProcessMemory(process, (const BYTE *)basic.PebBaseAddress + offsetof(PEB, Ldr),
                           &ldr, sizeof(ldr), &bytes)) {
        fail_win32("ReadProcessMemory(target PEB.Ldr)", GetLastError());
        goto done;
    }
    if (bytes != sizeof(ldr)) {
        fputs("FAIL incomplete target PEB.Ldr read\n", stderr);
        goto done;
    }
    printf("target pid=%lu peb=%p peb_ldr=%p loader_entered=%s\n",
           (unsigned long)pid, (void *)basic.PebBaseAddress, (void *)ldr,
           ldr ? "yes" : "not_observed");
    result = 0;
done:
    return close_handle(process) | result;
}

static int inspect_thread(DWORD tid, DWORD pid, ULONGLONG *creation)
{
    HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid);
    ULONG suspend_count;
    FILETIME created, exited, kernel, user;
    DWORD owner;
    NTSTATUS status;
    int result = 1;

    if (!thread) return fail_win32("OpenThread(target)", GetLastError());
    owner = GetProcessIdOfThread(thread);
    if (!owner) {
        fail_win32("GetProcessIdOfThread(target)", GetLastError());
        goto done;
    }
    if (owner != pid) {
        fputs("FAIL target thread owner changed after enumeration\n", stderr);
        goto done;
    }
    status = NtQueryInformationThread(thread, (THREADINFOCLASS)PROBE_THREAD_SUSPEND_COUNT,
                                     &suspend_count, sizeof(suspend_count), NULL);
    if (status) { fail_nt("NtQueryInformationThread(ThreadSuspendCount)", status); goto done; }
    if (!GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
        fail_win32("GetThreadTimes(target)", GetLastError());
        goto done;
    }
    if (exited.dwHighDateTime || exited.dwLowDateTime) {
        fputs("FAIL target thread exited after enumeration\n", stderr);
        goto done;
    }
    *creation = ((ULONGLONG)created.dwHighDateTime << 32) | created.dwLowDateTime;
    printf("target_thread pid=%lu tid=%lu suspend_count=%lu created_filetime=%llu\n",
           (unsigned long)pid, (unsigned long)tid, (unsigned long)suspend_count,
           (unsigned long long)*creation);
    result = 0;
done:
    return close_handle(thread) | result;
}

static int inventory(DWORD target_pid, DWORD initial_tid)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD, 0);
    PROCESSENTRY32W process = {.dwSize = sizeof(process)};
    THREADENTRY32 thread = {.dwSize = sizeof(thread)};
    DWORD candidate = 0, candidates_at_time = 0, error;
    ULONGLONG earliest = ~0ULL, created;
    BOOL target_found = !target_pid, initial_found = !initial_tid;
    int result = 1;

    if (snapshot == INVALID_HANDLE_VALUE)
        return fail_win32("CreateToolhelp32Snapshot", GetLastError());
    if (!Process32FirstW(snapshot, &process)) {
        fail_win32("Process32FirstW", GetLastError());
        goto done;
    }
    do {
        char name[4 * MAX_PATH];
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, process.szExeFile, -1,
                                 name, sizeof(name), NULL, NULL)) {
            fail_win32("WideCharToMultiByte(process name)", GetLastError());
            goto done;
        }
        printf("process pid=%lu ppid=%lu threads=%lu exe=%s\n",
               (unsigned long)process.th32ProcessID, (unsigned long)process.th32ParentProcessID,
               (unsigned long)process.cntThreads, name);
        if (process.th32ProcessID == target_pid) target_found = TRUE;
    } while (Process32NextW(snapshot, &process));
    error = GetLastError();
    if (error != ERROR_NO_MORE_FILES) { fail_win32("Process32NextW", error); goto done; }
    if (!target_found) { fputs("FAIL target PID absent from snapshot\n", stderr); goto done; }
    if (!Thread32First(snapshot, &thread)) {
        fail_win32("Thread32First", GetLastError());
        goto done;
    }
    do {
        printf("thread pid=%lu tid=%lu\n", (unsigned long)thread.th32OwnerProcessID,
               (unsigned long)thread.th32ThreadID);
        if (target_pid && thread.th32OwnerProcessID == target_pid) {
            if (inspect_thread(thread.th32ThreadID, target_pid, &created)) goto done;
            if (thread.th32ThreadID == initial_tid) initial_found = TRUE;
            if (created < earliest) {
                earliest = created;
                candidate = thread.th32ThreadID;
                candidates_at_time = 1;
            } else if (created == earliest) ++candidates_at_time;
        }
    } while (Thread32Next(snapshot, &thread));
    error = GetLastError();
    if (error != ERROR_NO_MORE_FILES) { fail_win32("Thread32Next", error); goto done; }
    if (!initial_found) { fputs("FAIL caller-supplied INITIAL_TID absent from target\n", stderr); goto done; }
    if (target_pid) {
        if (!candidate) { fputs("FAIL target has no live threads in snapshot\n", stderr); goto done; }
        printf("earliest_live_thread_candidate tid=%lu equal_time_candidates=%lu initial_identity=unverified\n",
               (unsigned long)candidate, (unsigned long)candidates_at_time);
        if (initial_tid)
            printf("initial_tid=%lu identity_source=caller_supplied\n", (unsigned long)initial_tid);
        if (inspect_process(target_pid)) goto done;
    }
    result = 0;
done:
    return close_handle(snapshot) | result;
}

static int inspect_mutant(void)
{
    wchar_t buffer[128];
    DWORD session;
    int length, result = 1;
    HANDLE mutant = NULL;
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES attributes = {.Length = sizeof(attributes)};
    PROBE_MUTANT_BASIC_INFORMATION info;
    ULONG returned = 0;
    NTSTATUS status;

    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session))
        return fail_win32("ProcessIdToSessionId(self)", GetLastError());
    length = swprintf(buffer, COUNT(buffer), L"\\Sessions\\%lu\\BaseNamedObjects\\display_device_init",
                      (unsigned long)session);
    if (length < 0 || (size_t)length >= COUNT(buffer)) {
        fputs("FAIL mutant name exceeds buffer\n", stderr);
        return 1;
    }
    name.Buffer = buffer;
    name.Length = (USHORT)(length * sizeof(wchar_t));
    name.MaximumLength = name.Length + sizeof(wchar_t);
    attributes.ObjectName = &name;
    status = NtOpenMutant(&mutant, PROBE_MUTANT_QUERY_STATE, &attributes);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND) {
        /* Wine closes the last reference after use; an idle prefix need not
         * retain this temporary object. Absence is a successful observation. */
        printf("mutant session=%lu name=display_device_init present=no\n", (unsigned long)session);
        return 0;
    }
    if (status) return fail_nt("NtOpenMutant(existing display_device_init)", status);
    status = NtQueryMutant(mutant, 0, &info, sizeof(info), &returned);
    if (status) { fail_nt("NtQueryMutant(MutantBasicInformation)", status); goto done; }
    if (returned != sizeof(info)) {
        fputs("FAIL mutant basic information has unexpected size\n", stderr);
        goto done;
    }
    printf("mutant session=%lu name=display_device_init present=yes current_count=%ld owned_by_probe=%u "
           "abandoned=%u owner_pid_tid=unavailable_in_wine_basic_query\n",
           (unsigned long)session, (long)info.CurrentCount,
           (unsigned int)info.OwnedByCaller, (unsigned int)info.AbandonedState);
    result = 0;
done:
    return close_handle(mutant) | result;
}

int wmain(int argc, wchar_t **argv)
{
    DWORD pid = 0, initial_tid = 0;
    SYSTEMTIME now;
    int result;

    if (setvbuf(stdout, NULL, _IONBF, 0)) {
        fputs("FAIL configuring unbuffered probe output\n", stderr);
        return 1;
    }
    if (argc > 3 || (argc >= 2 && parse_id(argv[1], &pid)) ||
        (argc == 3 && parse_id(argv[2], &initial_tid))) {
        fputs("Usage: display-lock-probe.exe [WINDOWS_PID [INITIAL_TID]] (decimal Windows IDs)\n", stderr);
        return 2;
    }
    GetSystemTime(&now);
    printf("display_lock_probe utc=%04u-%02u-%02uT%02u:%02u:%02u.%03uZ "
           "self_pid=%lu scope=current_wineserver ids=windows atomic_snapshot=no\n",
           now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond,
           now.wMilliseconds, (unsigned long)GetCurrentProcessId());
    result = inventory(pid, initial_tid);
    if (!result) result = inspect_mutant();
    if (fflush(stdout) == EOF || ferror(stdout)) {
        fputs("FAIL writing probe output\n", stderr);
        return 1;
    }
    return result;
}
