/* SPDX-License-Identifier: MIT */
/* Real cross-process mutex ownership and BasicInformation checks.
 * Build: x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode
 * tests/msync-owner-snapshot.c -o msync-owner-snapshot.exe -lntdll
 * Run in a new isolated prefix through the launcher's runtime probe.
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
#include <string.h>
#include <wchar.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
enum { QUERY_STATE = 1, DEADLINE_MS = 10000 };

typedef struct {
    LONG CurrentCount;
    BOOLEAN OwnedByCaller;
    BOOLEAN AbandonedState;
} BASIC_INFO;

typedef struct {
    DWORD pid, tid, count;
} HOLDER_REPORT;

NTSYSAPI NTSTATUS NTAPI NtQueryMutant(HANDLE, ULONG, PVOID, ULONG, PULONG);
_Static_assert(sizeof(void *) == 8, "This probe tests the native x64 runtime");
_Static_assert(sizeof(BASIC_INFO) == 8, "Unexpected mutant basic layout");

static void fail(const char *operation)
{
    fprintf(stderr, "FAIL %s win32=%lu\n", operation, (unsigned long)GetLastError());
    ExitProcess(1);
}

static void require(BOOL condition, const char *operation)
{
    if (!condition) {
        fprintf(stderr, "FAIL %s\n", operation);
        ExitProcess(1);
    }
}

static void close_checked(HANDLE handle)
{
    if (!CloseHandle(handle)) fail("CloseHandle");
}

static void wait_checked(HANDLE handle, DWORD expected, const char *operation)
{
    DWORD result = WaitForSingleObject(handle, DEADLINE_MS);
    if (result != expected) {
        fprintf(stderr, "FAIL %s result=0x%08lx expected=0x%08lx\n",
                operation, (unsigned long)result, (unsigned long)expected);
        ExitProcess(1);
    }
}

static void read_exact(HANDLE pipe, void *buffer, DWORD length)
{
    ULONGLONG deadline = GetTickCount64() + DEADLINE_MS;
    DWORD available, received;
    for (;;) {
        if (!PeekNamedPipe(pipe, NULL, 0, NULL, &available, NULL)) fail("PeekNamedPipe");
        if (available >= length) break;
        require(GetTickCount64() < deadline, "pipe report deadline");
        Sleep(10);
    }
    if (!ReadFile(pipe, buffer, length, &received, NULL)) fail("ReadFile");
    require(received == length, "complete pipe report");
}

static void write_exact(HANDLE pipe, const void *buffer, DWORD length)
{
    DWORD written;
    if (!WriteFile(pipe, buffer, length, &written, NULL)) fail("WriteFile");
    require(written == length, "complete pipe command");
}

static HANDLE parse_handle(const wchar_t *text)
{
    wchar_t *end;
    unsigned long long value;
    errno = 0;
    value = wcstoull(text, &end, 10);
    require(!errno && text != end && !*end && value, "valid inherited pipe handle");
    return (HANDLE)(ULONG_PTR)value;
}

static int holder(const wchar_t *name, HANDLE commands, HANDLE reports)
{
    HANDLE mutex = OpenMutexW(MUTEX_ALL_ACCESS, FALSE, name);
    HOLDER_REPORT report = {GetCurrentProcessId(), GetCurrentThreadId(), 0};
    unsigned char command;
    if (!mutex) fail("OpenMutexW(holder)");
    write_exact(reports, &report, sizeof(report));
    for (;;) {
        read_exact(commands, &command, sizeof(command));
        switch (command) {
        case 'H':
        case 'R':
            wait_checked(mutex, WAIT_OBJECT_0, "holder acquire");
            ++report.count;
            break;
        case 'U':
            require(report.count > 0, "holder has ownership to release");
            if (!ReleaseMutex(mutex)) fail("ReleaseMutex(holder)");
            --report.count;
            break;
        case 'X':
            require(report.count == 1, "holder exits while owning once");
            /* A real process exit abandons the mutex; do not release it. */
            close_checked(commands);
            close_checked(reports);
            close_checked(mutex);
            return 0;
        default:
            require(FALSE, "known holder command");
        }
        write_exact(reports, &report, sizeof(report));
    }
}

static HOLDER_REPORT command_holder(HANDLE commands, HANDLE reports, unsigned char command,
                                   DWORD expected_pid, DWORD expected_tid, DWORD count)
{
    HOLDER_REPORT report;
    write_exact(commands, &command, sizeof(command));
    read_exact(reports, &report, sizeof(report));
    require(report.pid == expected_pid && report.tid == expected_tid && report.count == count,
            "holder identity and recursion count");
    return report;
}

static void query_snapshot(HANDLE mutex, const char *phase, DWORD owner_tid, DWORD count,
                           LONG current, BOOLEAN owned, BOOLEAN abandoned)
{
    BASIC_INFO info;
    ULONG returned = 0;
    NTSTATUS status;
    memset(&info, 0xcc, sizeof(info));
    printf("EXPECT snapshot phase=%s owner_tid=%lu count=%lu type=4 query_pid=%lu query_tid=%lu\n",
           phase, (unsigned long)owner_tid, (unsigned long)count,
           (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    status = NtQueryMutant(mutex, 0, &info, sizeof(info), &returned);
    if (status || returned != sizeof(info) || info.CurrentCount != current ||
        info.OwnedByCaller != owned || info.AbandonedState != abandoned) {
        fprintf(stderr, "FAIL snapshot phase=%s status=0x%08lx length=%lu basic=%ld/%u/%u expected=%ld/%u/%u\n",
                phase, (unsigned long)status, (unsigned long)returned, (long)info.CurrentCount,
                info.OwnedByCaller, info.AbandonedState, (long)current, owned, abandoned);
        ExitProcess(1);
    }
    printf("PASS snapshot phase=%s basic_current_count=%ld basic_owned=%u basic_abandoned=%u\n",
           phase, (long)info.CurrentCount, info.OwnedByCaller, info.AbandonedState);
}

static int controller(void)
{
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), NULL, TRUE};
    HANDLE commands_read, commands_write, reports_read, reports_write;
    HANDLE created, query, acquire;
    wchar_t name[128], executable[32768], command_line[33024];
    STARTUPINFOW startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION child;
    HOLDER_REPORT report;
    DWORD length, exit_code;
    int formatted;
    unsigned char exit_command = 'X';

    formatted = swprintf(name, COUNT(name), L"Local\\GryphOwnerSnapshot-%lu-%llu",
                         (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    require(formatted > 0 && (size_t)formatted < COUNT(name), "unique test mutex name");
    created = CreateMutexW(NULL, FALSE, name);
    if (!created) fail("CreateMutexW(test)");
    require(GetLastError() != ERROR_ALREADY_EXISTS, "test mutex is new");
    query = OpenMutexW(QUERY_STATE, FALSE, name);
    if (!query) fail("OpenMutexW(query only)");
    acquire = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, name);
    if (!acquire) fail("OpenMutexW(acquire)");
    close_checked(created);

    query_snapshot(query, "unowned", 0, 0, 1, FALSE, FALSE);
    if (!CreatePipe(&commands_read, &commands_write, &inherit, 0) ||
        !CreatePipe(&reports_read, &reports_write, &inherit, 0)) fail("CreatePipe");
    if (!SetHandleInformation(commands_write, HANDLE_FLAG_INHERIT, 0) ||
        !SetHandleInformation(reports_read, HANDLE_FLAG_INHERIT, 0)) fail("SetHandleInformation");
    length = GetModuleFileNameW(NULL, executable, COUNT(executable));
    require(length > 0 && length < COUNT(executable), "complete executable path");
    formatted = swprintf(command_line, COUNT(command_line), L"\"%ls\" --holder \"%ls\" %llu %llu",
                         executable, name, (unsigned long long)(ULONG_PTR)commands_read,
                         (unsigned long long)(ULONG_PTR)reports_write);
    require(formatted > 0 && (size_t)formatted < COUNT(command_line), "complete child command");
    if (!CreateProcessW(executable, command_line, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &child))
        fail("CreateProcessW(holder)");
    close_checked(commands_read);
    close_checked(reports_write);
    read_exact(reports_read, &report, sizeof(report));
    require(report.pid == child.dwProcessId && report.tid == child.dwThreadId && !report.count,
            "real child reports its process and holding thread IDs");
    printf("HOLDER snapshot owner_pid=%lu owner_tid=%lu controller_pid=%lu\n",
           (unsigned long)report.pid, (unsigned long)report.tid, (unsigned long)GetCurrentProcessId());

    command_holder(commands_write, reports_read, 'H', report.pid, report.tid, 1);
    query_snapshot(query, "held", report.tid, 1, 0, FALSE, FALSE);
    query_snapshot(query, "held_repeat", report.tid, 1, 0, FALSE, FALSE);
    command_holder(commands_write, reports_read, 'R', report.pid, report.tid, 2);
    query_snapshot(query, "recursive", report.tid, 2, -1, FALSE, FALSE);
    command_holder(commands_write, reports_read, 'U', report.pid, report.tid, 1);
    query_snapshot(query, "released_once", report.tid, 1, 0, FALSE, FALSE);
    command_holder(commands_write, reports_read, 'U', report.pid, report.tid, 0);
    query_snapshot(query, "released_all", 0, 0, 1, FALSE, FALSE);
    command_holder(commands_write, reports_read, 'H', report.pid, report.tid, 1);
    query_snapshot(query, "before_owner_exit", report.tid, 1, 0, FALSE, FALSE);
    write_exact(commands_write, &exit_command, sizeof(exit_command));
    wait_checked(child.hProcess, WAIT_OBJECT_0, "holder process exit");
    if (!GetExitCodeProcess(child.hProcess, &exit_code)) fail("GetExitCodeProcess");
    require(exit_code == 0, "holder exits successfully");
    query_snapshot(query, "owner_exited", MAXDWORD, 0, 1, FALSE, TRUE);
    wait_checked(acquire, WAIT_ABANDONED_0, "controller acquires abandoned mutex");
    query_snapshot(query, "new_owner", GetCurrentThreadId(), 1, 0, TRUE, FALSE);
    if (!ReleaseMutex(acquire)) fail("ReleaseMutex(controller)");
    query_snapshot(query, "final_unowned", 0, 0, 1, FALSE, FALSE);

    close_checked(child.hThread);
    close_checked(child.hProcess);
    close_checked(commands_write);
    close_checked(reports_read);
    close_checked(query);
    close_checked(acquire);
    puts("PASS snapshot cross_process_mutex phases=10 basic_queries_read_only=yes");
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    if (setvbuf(stdout, NULL, _IONBF, 0)) fail("setvbuf");
    if (argc == 5 && !wcscmp(argv[1], L"--holder"))
        return holder(argv[2], parse_handle(argv[3]), parse_handle(argv[4]));
    require(argc == 1, "no arguments or internal holder invocation");
    return controller();
}
