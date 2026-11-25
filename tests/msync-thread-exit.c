/* SPDX-License-Identifier: MIT */
/* Real thread-exit abandonment control; run only in an isolated test prefix.
 * No display APIs, display changes, process attachment or production objects.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <stdio.h>

enum { DEADLINE_MS = 10000, ROUNDS = 16 };
static HANDLE mutex, ready, finish;

static void require(BOOL condition, const char *operation)
{
    if (!condition) {
        fprintf(stderr, "FAIL %s win32=%lu\n", operation, (unsigned long)GetLastError());
        ExitProcess(1);
    }
}

static void wait_for(HANDLE handle, DWORD expected, const char *operation)
{
    DWORD result = WaitForSingleObject(handle, DEADLINE_MS);
    if (result != expected) {
        fprintf(stderr, "FAIL %s result=0x%08lx expected=0x%08lx\n",
                operation, (unsigned long)result, (unsigned long)expected);
        ExitProcess(1);
    }
}

static DWORD WINAPI holder(void *mode)
{
    wait_for(mutex, WAIT_OBJECT_0, "worker acquires");
    require(SetEvent(ready), "worker ready");
    wait_for(finish, WAIT_OBJECT_0, "worker finish command");
    /* The mutex deliberately stays owned in all three exit modes. */
    if ((ULONG_PTR)mode == 1) ExitThread(0);
    return 0;
}

int wmain(void)
{
    wchar_t name[128];
    DWORD mode, round;
    require(!setvbuf(stdout, NULL, _IONBF, 0), "unbuffered output");
    require(swprintf(name, sizeof(name) / sizeof(name[0]), L"Local\\GryphThreadExit-%lu",
                     (unsigned long)GetCurrentProcessId()) > 0, "unique mutex name");
    mutex = CreateMutexW(NULL, FALSE, name);
    require(mutex && GetLastError() != ERROR_ALREADY_EXISTS, "new isolated mutex");
    ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    finish = CreateEventW(NULL, TRUE, FALSE, NULL);
    require(ready && finish, "control events");
    for (mode = 0; mode < 3; ++mode) {
        for (round = 0; round < ROUNDS; ++round) {
            DWORD tid, code;
            HANDLE thread;
            require(ResetEvent(ready) && ResetEvent(finish), "reset control events");
            thread = CreateThread(NULL, 0, holder, (void *)(ULONG_PTR)mode, 0, &tid);
            require(thread != NULL, "real holder thread");
            wait_for(ready, WAIT_OBJECT_0, "holder ready");
            require(WaitForSingleObject(mutex, 0) == WAIT_TIMEOUT, "mutex truly held by another thread");
            if (mode == 2) require(TerminateThread(thread, 7), "terminate only isolated fixture thread");
            else require(SetEvent(finish), "allow owner exit");
            wait_for(thread, WAIT_OBJECT_0, "holder thread termination");
            require(GetExitCodeThread(thread, &code) && code == (mode == 2 ? 7 : 0), "real holder exit code");
            wait_for(mutex, WAIT_ABANDONED_0, "abandoned ownership transfers");
            require(ReleaseMutex(mutex), "release transferred ownership");
            wait_for(mutex, WAIT_OBJECT_0, "normal ownership after release");
            require(ReleaseMutex(mutex), "release normal ownership");
            require(CloseHandle(thread), "close thread");
        }
        printf("PASS snapshot mode=%s rounds=%u abandoned_transfer_and_release=yes\n",
               mode == 0 ? "return" : mode == 1 ? "ExitThread" : "TerminateThread", ROUNDS);
    }
    require(CloseHandle(finish) && CloseHandle(ready) && CloseHandle(mutex), "close fixture handles");
    puts("PASS all thread-exit controls; no display-lock root cause established");
    return 0;
}
