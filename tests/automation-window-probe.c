/* SPDX-License-Identifier: MIT */
/* Real Win32 GUI + RawInput probe for FineWine winemac.drv automation IPC tests.
 * Build with:
 *   x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -Werror -municode \
 *     tests/automation-window-probe.c -o automation-window-probe.exe -luser32 -lgdi32
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <process.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#define WM_PROBE_CMD (WM_APP + 1)

enum probe_cmd_type {
    CMD_QUERY = 1,
    CMD_SETCURSOR = 2,
    CMD_CLIP_CLIENT = 3,
    CMD_UNCLIP = 4,
    CMD_SETFG = 5,
    CMD_QUIT = 6,
};

struct probe_cmd {
    int type;
    int a, b, c, d;
};

static HWND g_hwnd = NULL;

static void print_state(HWND hwnd)
{
    POINT pt = {0, 0}, cpt = {0, 0};
    RECT rc = {0};
    GetCursorPos(&pt);
    cpt = pt;
    ScreenToClient(hwnd, &cpt);
    GetClientRect(hwnd, &rc);

    printf("{\"event\":\"state\",\"fg\":%d,\"active\":%d,"
           "\"cursor_x\":%ld,\"cursor_y\":%ld,"
           "\"screen_cursor_x\":%ld,\"screen_cursor_y\":%ld,"
           "\"client_w\":%ld,\"client_h\":%ld,"
           "\"vk_w\":%d,\"vk_lshift\":%d,\"vk_shift\":%d,"
           "\"vk_lctrl\":%d,\"vk_rctrl\":%d,\"vk_lmenu\":%d,"
           "\"vk_left\":%d,\"vk_esc\":%d,\"lbutton\":%d}\n",
           GetForegroundWindow() == hwnd ? 1 : 0,
           GetActiveWindow() == hwnd ? 1 : 0,
           (long)cpt.x, (long)cpt.y,
           (long)pt.x, (long)pt.y,
           (long)(rc.right - rc.left), (long)(rc.bottom - rc.top),
           (GetAsyncKeyState('W') & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_LSHIFT) & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_LCONTROL) & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_RCONTROL) & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_LMENU) & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_LEFT) & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_ESCAPE) & 0x8000) ? 1 : 0,
           (GetAsyncKeyState(VK_LBUTTON) & 0x8000) ? 1 : 0);
    fflush(stdout);
}

static unsigned __stdcall stdin_thread(void *arg)
{
    (void)arg;
    char line[256];
    while (fgets(line, sizeof(line), stdin))
    {
        struct probe_cmd *cmd = calloc(1, sizeof(*cmd));
        if (!cmd)
            continue;
        if (strncmp(line, "QUERY", 5) == 0)
            cmd->type = CMD_QUERY;
        else if (sscanf(line, "SETCURSOR %d %d", &cmd->a, &cmd->b) == 2)
            cmd->type = CMD_SETCURSOR;
        else if (strncmp(line, "CLIP_CLIENT", 11) == 0)
            cmd->type = CMD_CLIP_CLIENT;
        else if (strncmp(line, "UNCLIP", 6) == 0)
            cmd->type = CMD_UNCLIP;
        else if (strncmp(line, "SETFG", 5) == 0)
            cmd->type = CMD_SETFG;
        else if (strncmp(line, "QUIT", 4) == 0)
            cmd->type = CMD_QUIT;
        else
        {
            free(cmd);
            continue;
        }
        if (!PostMessageW(g_hwnd, WM_PROBE_CMD, 0, (LPARAM)cmd))
            free(cmd);
    }
    return 0;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        HBRUSH br = CreateSolidBrush(RGB(32, 64, 96));
        FillRect(hdc, &rc, br);
        DeleteObject(br);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ACTIVATE:
        printf("{\"event\":\"focus_msg\",\"msg\":\"WM_ACTIVATE\",\"wparam\":%lu}\n",
               (unsigned long)wParam);
        fflush(stdout);
        break;
    case WM_SETFOCUS:
        printf("{\"event\":\"focus_msg\",\"msg\":\"WM_SETFOCUS\"}\n");
        fflush(stdout);
        break;
    case WM_KILLFOCUS:
        printf("{\"event\":\"focus_msg\",\"msg\":\"WM_KILLFOCUS\"}\n");
        fflush(stdout);
        break;
    case WM_MOUSEMOVE:
        printf("{\"event\":\"mouse\",\"msg\":\"WM_MOUSEMOVE\",\"x\":%d,\"y\":%d,\"wparam\":%lu}\n",
               GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), (unsigned long)wParam);
        fflush(stdout);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    {
        const char *name = "WM_MOUSE";
        if (msg == WM_LBUTTONDOWN) name = "WM_LBUTTONDOWN";
        else if (msg == WM_LBUTTONUP) name = "WM_LBUTTONUP";
        else if (msg == WM_RBUTTONDOWN) name = "WM_RBUTTONDOWN";
        else if (msg == WM_RBUTTONUP) name = "WM_RBUTTONUP";
        else if (msg == WM_MBUTTONDOWN) name = "WM_MBUTTONDOWN";
        else if (msg == WM_MBUTTONUP) name = "WM_MBUTTONUP";
        printf("{\"event\":\"mouse\",\"msg\":\"%s\",\"x\":%d,\"y\":%d,\"wparam\":%lu}\n",
               name, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), (unsigned long)wParam);
        fflush(stdout);
        return 0;
    }
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
    {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd, &pt);
        printf("{\"event\":\"wheel\",\"msg\":\"%s\",\"delta\":%d,\"x\":%ld,\"y\":%ld}\n",
               msg == WM_MOUSEWHEEL ? "WM_MOUSEWHEEL" : "WM_MOUSEHWHEEL",
               (int)GET_WHEEL_DELTA_WPARAM(wParam), (long)pt.x, (long)pt.y);
        fflush(stdout);
        return 0;
    }
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
    {
        const char *name = (msg == WM_KEYDOWN) ? "WM_KEYDOWN" :
                           (msg == WM_KEYUP) ? "WM_KEYUP" :
                           (msg == WM_SYSKEYDOWN) ? "WM_SYSKEYDOWN" : "WM_SYSKEYUP";
        printf("{\"event\":\"key\",\"msg\":\"%s\",\"vk\":%lu,\"scan\":%lu,\"ext\":%lu}\n",
               name, (unsigned long)wParam, (unsigned long)((lParam >> 16) & 0xff),
               (unsigned long)((lParam >> 24) & 1));
        fflush(stdout);
        return 0;
    }
    case WM_INPUT:
    {
        UINT size = 0;
        if (GetRawInputData((HRAWINPUT)lParam, RID_INPUT, NULL, &size, sizeof(RAWINPUTHEADER)) == 0 && size > 0)
        {
            BYTE stack_buf[256];
            BYTE *buf = size <= sizeof(stack_buf) ? stack_buf : malloc(size);
            if (buf)
            {
                if (GetRawInputData((HRAWINPUT)lParam, RID_INPUT, buf, &size, sizeof(RAWINPUTHEADER)) == size)
                {
                    RAWINPUT *raw = (RAWINPUT *)buf;
                    if (raw->header.dwType == RIM_TYPEMOUSE)
                    {
                        printf("{\"event\":\"raw_mouse\",\"flags\":%u,\"dx\":%ld,\"dy\":%ld,\"btn_flags\":%u}\n",
                               (unsigned)raw->data.mouse.usFlags,
                               (long)raw->data.mouse.lLastX,
                               (long)raw->data.mouse.lLastY,
                               (unsigned)raw->data.mouse.usButtonFlags);
                        fflush(stdout);
                    }
                    else if (raw->header.dwType == RIM_TYPEKEYBOARD)
                    {
                        printf("{\"event\":\"raw_key\",\"vk\":%u,\"make\":%u,\"flags\":%u,\"msg\":%u}\n",
                               (unsigned)raw->data.keyboard.VKey,
                               (unsigned)raw->data.keyboard.MakeCode,
                               (unsigned)raw->data.keyboard.Flags,
                               (unsigned)raw->data.keyboard.Message);
                        fflush(stdout);
                    }
                }
                if (buf != stack_buf)
                    free(buf);
            }
        }
        break;
    }
    case WM_PROBE_CMD:
    {
        struct probe_cmd *cmd = (struct probe_cmd *)lParam;
        if (cmd)
        {
            if (cmd->type == CMD_QUERY)
            {
                print_state(hwnd);
            }
            else if (cmd->type == CMD_SETCURSOR)
            {
                BOOL ok = SetCursorPos(cmd->a, cmd->b);
                printf("{\"event\":\"setcursor\",\"ok\":%d,\"sx\":%d,\"sy\":%d}\n",
                       ok ? 1 : 0, cmd->a, cmd->b);
                fflush(stdout);
            }
            else if (cmd->type == CMD_CLIP_CLIENT)
            {
                RECT rc;
                GetClientRect(hwnd, &rc);
                MapWindowPoints(hwnd, NULL, (POINT *)&rc, 2);
                BOOL ok = ClipCursor(&rc);
                printf("{\"event\":\"clip\",\"ok\":%d,\"l\":%ld,\"t\":%ld,\"r\":%ld,\"b\":%ld}\n",
                       ok ? 1 : 0, (long)rc.left, (long)rc.top, (long)rc.right, (long)rc.bottom);
                fflush(stdout);
            }
            else if (cmd->type == CMD_UNCLIP)
            {
                BOOL ok = ClipCursor(NULL);
                printf("{\"event\":\"unclip\",\"ok\":%d}\n", ok ? 1 : 0);
                fflush(stdout);
            }
            else if (cmd->type == CMD_SETFG)
            {
                BOOL ok = SetForegroundWindow(hwnd);
                printf("{\"event\":\"setfg\",\"ok\":%d,\"fg\":%d}\n",
                       ok ? 1 : 0, GetForegroundWindow() == hwnd ? 1 : 0);
                fflush(stdout);
            }
            else if (cmd->type == CMD_QUIT)
            {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            free(cmd);
        }
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int wmain(int argc, wchar_t **argv)
{
    const wchar_t *title = L"FineWine Automation Probe";
    int req_w = 1280, req_h = 720;
    WNDCLASSEXW wc = {0};
    RECT rc = {0, 0, req_w, req_h};
    DWORD style = WS_OVERLAPPEDWINDOW;
    RAWINPUTDEVICE rids[2];
    MSG msg;
    uintptr_t th;

    for (int i = 1; i < argc; i++)
    {
        if (!wcscmp(argv[i], L"--title") && i + 1 < argc)
            title = argv[++i];
        else if (!wcscmp(argv[i], L"--width") && i + 1 < argc)
            req_w = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--height") && i + 1 < argc)
            req_h = _wtoi(argv[++i]);
    }

    rc.right = req_w;
    rc.bottom = req_h;
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.lpszClassName = L"FineWineAutomationProbeClass";
    if (!RegisterClassExW(&wc))
        return 1;

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, title, style,
                             100, 100, rc.right - rc.left, rc.bottom - rc.top,
                             NULL, NULL, wc.hInstance, NULL);
    if (!g_hwnd)
        return 1;

    rids[0].usUsagePage = 0x01;
    rids[0].usUsage = 0x02; /* Mouse */
    rids[0].dwFlags = RIDEV_INPUTSINK;
    rids[0].hwndTarget = g_hwnd;

    rids[1].usUsagePage = 0x01;
    rids[1].usUsage = 0x06; /* Keyboard */
    rids[1].dwFlags = RIDEV_INPUTSINK;
    rids[1].hwndTarget = g_hwnd;

    if (!RegisterRawInputDevices(rids, 2, sizeof(RAWINPUTDEVICE)))
    {
        fprintf(stderr, "RegisterRawInputDevices failed: %lu\n", (unsigned long)GetLastError());
        return 1;
    }

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    GetClientRect(g_hwnd, &rc);
    printf("{\"event\":\"ready\",\"pid\":%lu,\"hwnd\":\"0x%p\",\"client_w\":%ld,\"client_h\":%ld,\"fg\":%d}\n",
           (unsigned long)GetCurrentProcessId(), g_hwnd,
           (long)(rc.right - rc.left), (long)(rc.bottom - rc.top),
           GetForegroundWindow() == g_hwnd ? 1 : 0);
    fflush(stdout);

    th = _beginthreadex(NULL, 0, stdin_thread, NULL, 0, NULL);
    if (th)
        CloseHandle((HANDLE)th);

    while (GetMessageW(&msg, NULL, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return 0;
}
