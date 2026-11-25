/* SPDX-License-Identifier: MIT */
/* Compile only unless a separate, fresh Wine prefix and native display guard
 * have been selected. Real GUI-thread mode calls; no display mutex injection.
 */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0603
#include <windows.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

enum { START_ID = 100, STOP_ID, LIMITS_ID, MAXIMIZE_ID, RESTORE_ID,
       TIMER_ID = 1, INTERVAL_MS = 100, ATTEMPTS = 300,
       QUERY_FAILURE_MESSAGE = WM_APP + 1 };
static HANDLE log_file = INVALID_HANDLE_VALUE;
static DWORD gui_tid;
static DEVMODEW original_mode;
static WCHAR device[CCHDEVICENAME], status_text[256];
static unsigned int iteration;
static BOOL running, in_call, stop_requested;
static BOOL tight_limits, sizing_monitor_query, in_size_move, outer_known, client_known;
static LONG outer_width, outer_height;
static UINT client_width, client_height, message_sequence;
static int result;

static void record(const char *format, ...)
{
    char line[1024];
    DWORD written;
    va_list args;
    int length;
    va_start(args, format);
    length = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (length < 0 || (size_t)length >= sizeof(line) ||
        !WriteFile(log_file, line, (DWORD)length, &written, NULL) || written != (DWORD)length)
        ExitProcess(3);
}

static BOOL same_mode(const DEVMODEW *a, const DEVMODEW *b)
{
    return a->dmPosition.x == b->dmPosition.x && a->dmPosition.y == b->dmPosition.y &&
        a->dmPelsWidth == b->dmPelsWidth && a->dmPelsHeight == b->dmPelsHeight &&
        a->dmBitsPerPel == b->dmBitsPerPel && a->dmDisplayFrequency == b->dmDisplayFrequency &&
        a->dmDisplayFlags == b->dmDisplayFlags &&
        a->dmDisplayOrientation == b->dmDisplayOrientation &&
        a->dmDisplayFixedOutput == b->dmDisplayFixedOutput;
}

/* Geometry is observed from delivered messages, never by adding monitor/DPI
 * lookups to the default query handlers. That preserves the original experiment
 * when the independent --sizing-monitor-query option is absent. */
static DWORD window_style(HWND hwnd)
{
    LONG style;
    DWORD error;
    SetLastError(ERROR_SUCCESS);
    style = GetWindowLongW(hwnd, GWL_STYLE);
    error = GetLastError();
    if (!style && error) {
        record("FAIL GetWindowLongW(GWL_STYLE) error=%lu\n", (unsigned long)error);
        ExitProcess(1);
    }
    return (DWORD)style;
}

static void record_window_state(HWND hwnd, const char *event)
{
    DWORD style = window_style(hwnd);
    record("MESSAGE %s seq=%u tick_ms=%llu gui_tid=%lu iteration=%u in_call=%u size_move=%u "
           "limits=%s min_outer=%ux%u max_outer=%s outer_known=%u actual_outer=%ldx%ld "
           "client_known=%u actual_client=%ux%u sizing_monitor_query=%u style=0x%08lx win32_maximized=%u\n",
           event, ++message_sequence, (unsigned long long)GetTickCount64(),
           (unsigned long)GetCurrentThreadId(), iteration, in_call, in_size_move,
           tight_limits ? "tight" : "baseline", tight_limits ? 800u : 640u,
           tight_limits ? 480u : 360u, tight_limits ? "1000x700" : "system",
           outer_known, (long)outer_width, (long)outer_height, client_known,
           client_width, client_height, sizing_monitor_query,
           (unsigned long)style, (style & WS_MAXIMIZE) != 0);
}

static void toggle_limits(HWND hwnd)
{
    tight_limits = !tight_limits;
    record_window_state(hwnd, "LIMITS_CHANGED applied_on_next_GETMINMAXINFO=yes");
    /* Do not force a resize or prime Cocoa's cache here: the following native
     * resize / zoom / fullscreen must obtain fresh WM_GETMINMAXINFO data. */
    InvalidateRect(hwnd, NULL, TRUE);
}

static BOOL query_sizing_monitor(HWND hwnd, UINT sequence)
{
    MONITORINFOEXW info = {.cbSize = sizeof(info)};
    ULONGLONG begin = GetTickCount64();
    HMONITOR monitor;
    UINT dpi_x = 0, dpi_y = 0;
    HRESULT status;

    record("SIZING_QUERY_BEGIN seq=%u tick_ms=%llu in_call=%u size_move=%u\n",
           sequence, (unsigned long long)begin, in_call, in_size_move);
    if (!FlushFileBuffers(log_file)) ExitProcess(3);
    monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!monitor) { record("FAIL MonitorFromWindow in WM_SIZING\n"); return FALSE; }
    if (!GetMonitorInfoW(monitor, (MONITORINFO *)&info)) {
        record("FAIL GetMonitorInfoW in WM_SIZING error=%lu\n", (unsigned long)GetLastError());
        return FALSE;
    }
    status = GetDpiForMonitor(monitor, MDT_RAW_DPI, &dpi_x, &dpi_y);
    if (FAILED(status) || !dpi_x || !dpi_y) {
        record("FAIL GetDpiForMonitor in WM_SIZING hresult=0x%08lx dpi=%u,%u\n",
               (unsigned long)status, dpi_x, dpi_y);
        return FALSE;
    }
    record("SIZING_QUERY_END seq=%u tick_ms=%llu elapsed_ms=%llu monitor=%p dpi_raw=%u,%u "
           "monitor_rect=%ld,%ld,%ld,%ld work_rect=%ld,%ld,%ld,%ld\n",
           sequence, (unsigned long long)GetTickCount64(),
           (unsigned long long)(GetTickCount64() - begin), (void *)monitor, dpi_x, dpi_y,
           (long)info.rcMonitor.left, (long)info.rcMonitor.top,
           (long)info.rcMonitor.right, (long)info.rcMonitor.bottom,
           (long)info.rcWork.left, (long)info.rcWork.top,
           (long)info.rcWork.right, (long)info.rcWork.bottom);
    return TRUE;
}

static void finish(HWND hwnd, int code, const WCHAR *text)
{
    if (code) result = code;
    code = result;
    if (in_call) {
        stop_requested = TRUE;
        record("STOP deferred until current mode call returns gui_tid=%lu\n", (unsigned long)GetCurrentThreadId());
        return;
    }
    KillTimer(hwnd, TIMER_ID);
    running = FALSE;
    result = code;
    swprintf(status_text, sizeof(status_text) / sizeof(status_text[0]), L"%ls", text);
    record("FINISH code=%d completed=%u gui_tid=%lu tick_ms=%llu\n", code, iteration,
           (unsigned long)gui_tid, (unsigned long long)GetTickCount64());
    /* Native restoration belongs to the supervisor after this prefix exits.
     * Another Win32 modeset here could hang in the very path being tested. */
    DestroyWindow(hwnd);
}

static void show_win32_state(HWND hwnd, int command)
{
    BOOL maximizing = command == SW_MAXIMIZE, previously_visible;
    ULONGLONG begin = GetTickCount64();
    DWORD style;
    record_window_state(hwnd, maximizing ? "SHOW_MAXIMIZE_BEGIN" : "SHOW_RESTORE_BEGIN");
    previously_visible = ShowWindow(hwnd, command);
    /* ShowWindow returns the previous visibility, not an operation status.
     * Read the actual WS_MAXIMIZE flag to establish this test's precondition. */
    style = window_style(hwnd);
    record("SHOW_RESULT tick_ms=%llu command=%d elapsed_ms=%llu previously_visible=%u "
           "style=0x%08lx win32_maximized=%u\n", (unsigned long long)GetTickCount64(), command,
           (unsigned long long)(GetTickCount64() - begin), previously_visible,
           (unsigned long)style, (style & WS_MAXIMIZE) != 0);
    record_window_state(hwnd, maximizing ? "SHOW_MAXIMIZE_END" : "SHOW_RESTORE_END");
    if (((style & WS_MAXIMIZE) != 0) != maximizing) {
        record("FAIL ShowWindow did not establish requested WS_MAXIMIZE state command=%d\n", command);
        finish(hwnd, 1, L"Win32 maximize/restore state mismatch; inspect log");
    }
}

static void attempt(HWND hwnd)
{
    DEVMODEW request = original_mode, observed = {.dmSize = sizeof(observed)};
    ULONGLONG begin;
    LONG change;
    if (!running || in_call) return;
    if (GetCurrentThreadId() != gui_tid || GetWindowThreadProcessId(hwnd, NULL) != gui_tid) {
        record("FAIL GUI thread identity changed\n");
        finish(hwnd, 1, L"GUI identity failed");
        return;
    }
    ++iteration;
    swprintf(status_text, sizeof(status_text) / sizeof(status_text[0]),
             L"Request %u/%u; native zoom/fullscreen may now be used. Esc stops.", iteration, ATTEMPTS);
    SetWindowTextW(hwnd, status_text);
    InvalidateRect(hwnd, NULL, TRUE);
    UpdateWindow(hwnd);
    begin = GetTickCount64();
    record("BEGIN iteration=%u gui_tid=%lu tick_ms=%llu\n", iteration, (unsigned long)gui_tid,
           (unsigned long long)begin);
    FlushFileBuffers(log_file);
    in_call = TRUE;
    change = ChangeDisplaySettingsExW(device, &request, NULL, 0, NULL);
    in_call = FALSE;
    record("END iteration=%u return=%ld elapsed_ms=%llu gui_tid=%lu\n", iteration, (long)change,
           (unsigned long long)(GetTickCount64() - begin), (unsigned long)GetCurrentThreadId());
    if (stop_requested) { finish(hwnd, result, L"Stopped after current request"); return; }
    if (change != DISP_CHANGE_SUCCESSFUL) {
        finish(hwnd, 1, L"Mode request failed; inspect log");
        return;
    }
    if (!EnumDisplaySettingsExW(device, ENUM_CURRENT_SETTINGS, &observed, 0)) {
        record("FAIL EnumDisplaySettingsEx(after) error=%lu\n", (unsigned long)GetLastError());
        finish(hwnd, 1, L"Mode readback failed");
        return;
    }
    if (!same_mode(&original_mode, &observed)) {
        record("FAIL Windows mode readback changed width=%lu height=%lu frequency=%lu\n",
               (unsigned long)observed.dmPelsWidth, (unsigned long)observed.dmPelsHeight,
               (unsigned long)observed.dmDisplayFrequency);
        finish(hwnd, 1, L"Mode readback changed; native guard will restore");
        return;
    }
    if (iteration == ATTEMPTS) finish(hwnd, 0, L"Completed; no hang observed");
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    switch (message) {
    case WM_CREATE:
        if (!CreateWindowW(L"BUTTON", L"Start 300 current-mode requests", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                           24, 160, 320, 36, hwnd, (HMENU)(INT_PTR)START_ID, NULL, NULL) ||
            !CreateWindowW(L"BUTTON", L"Stop / close", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                           360, 160, 160, 36, hwnd, (HMENU)(INT_PTR)STOP_ID, NULL, NULL) ||
            !CreateWindowW(L"BUTTON", L"Toggle window min/max constraints (F2)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                           24, 212, 496, 36, hwnd, (HMENU)(INT_PTR)LIMITS_ID, NULL, NULL) ||
            !CreateWindowW(L"BUTTON", L"Win32 maximize (F3)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                           24, 264, 240, 36, hwnd, (HMENU)(INT_PTR)MAXIMIZE_ID, NULL, NULL) ||
            !CreateWindowW(L"BUTTON", L"Win32 restore (F4)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                           280, 264, 240, 36, hwnd, (HMENU)(INT_PTR)RESTORE_ID, NULL, NULL)) return -1;
        return 0;
    case WM_COMMAND:
        if (LOWORD(wparam) == START_ID && !running && !iteration) {
            running = TRUE;
            record("START gui_tid=%lu attempts=%u interval_ms=%u\n", (unsigned long)gui_tid, ATTEMPTS, INTERVAL_MS);
            if (!SetTimer(hwnd, TIMER_ID, INTERVAL_MS, NULL)) finish(hwnd, 1, L"Timer creation failed");
        } else if (LOWORD(wparam) == STOP_ID) finish(hwnd, 0, L"Stopped by operator");
        else if (LOWORD(wparam) == LIMITS_ID) toggle_limits(hwnd);
        else if (LOWORD(wparam) == MAXIMIZE_ID) show_win32_state(hwnd, SW_MAXIMIZE);
        else if (LOWORD(wparam) == RESTORE_ID) show_win32_state(hwnd, SW_RESTORE);
        return 0;
    case WM_TIMER:
        if (wparam == TIMER_ID) attempt(hwnd);
        return 0;
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) finish(hwnd, 0, L"Stopped by Esc");
        else if (wparam == VK_F2) toggle_limits(hwnd);
        else if (wparam == VK_F3) show_win32_state(hwnd, SW_MAXIMIZE);
        else if (wparam == VK_F4) show_win32_state(hwnd, SW_RESTORE);
        return 0;
    case WM_ENTERSIZEMOVE:
        record_window_state(hwnd, "WM_ENTERSIZEMOVE");
        in_size_move = TRUE;
        break;
    case WM_SIZING: {
        const RECT *rect = (const RECT *)lparam;
        UINT sequence;
        record_window_state(hwnd, "WM_SIZING");
        sequence = message_sequence;
        record("SIZING_RECT seq=%u tick_ms=%llu edge=%llu proposed_outer=%ld,%ld,%ld,%ld size=%ldx%ld\n",
               sequence, (unsigned long long)GetTickCount64(), (unsigned long long)wparam,
               (long)rect->left, (long)rect->top, (long)rect->right, (long)rect->bottom,
               (long)(rect->right - rect->left), (long)(rect->bottom - rect->top));
        if (sizing_monitor_query && !query_sizing_monitor(hwnd, sequence)) {
            result = 1;
            stop_requested = TRUE;
            if (!PostMessageW(hwnd, QUERY_FAILURE_MESSAGE, 0, 0)) {
                record("FAIL PostMessageW(query failure) error=%lu\n", (unsigned long)GetLastError());
                ExitProcess(1);
            }
        }
        break;
    }
    case WM_EXITSIZEMOVE:
        record_window_state(hwnd, "WM_EXITSIZEMOVE");
        in_size_move = FALSE;
        break;
    case WM_SIZE:
        client_known = TRUE;
        client_width = LOWORD(lparam);
        client_height = HIWORD(lparam);
        record_window_state(hwnd, "WM_SIZE");
        record("SIZE_KIND seq=%u tick_ms=%llu kind=%llu\n", message_sequence,
               (unsigned long long)GetTickCount64(), (unsigned long long)wparam);
        break;
    case WM_WINDOWPOSCHANGED: {
        const WINDOWPOS *position = (const WINDOWPOS *)lparam;
        if (!(position->flags & SWP_NOSIZE)) {
            outer_known = TRUE;
            outer_width = position->cx;
            outer_height = position->cy;
        }
        record_window_state(hwnd, "WM_WINDOWPOSCHANGED");
        record("WINDOWPOS seq=%u tick_ms=%llu x=%d y=%d width=%d height=%d flags=0x%08x\n",
               message_sequence, (unsigned long long)GetTickCount64(), position->x, position->y,
               position->cx, position->cy, position->flags);
        break; /* DefWindowProc must still deliver WM_SIZE / WM_MOVE. */
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO *limits = (MINMAXINFO *)lparam;
        record_window_state(hwnd, "WM_GETMINMAXINFO");
        record("MINMAX_INPUT seq=%u min_track=%ld,%ld max_track=%ld,%ld max_size=%ld,%ld\n",
               message_sequence, (long)limits->ptMinTrackSize.x, (long)limits->ptMinTrackSize.y,
               (long)limits->ptMaxTrackSize.x, (long)limits->ptMaxTrackSize.y,
               (long)limits->ptMaxSize.x, (long)limits->ptMaxSize.y);
        limits->ptMinTrackSize.x = tight_limits ? 800 : 640;
        limits->ptMinTrackSize.y = tight_limits ? 480 : 360;
        if (tight_limits) {
            limits->ptMaxTrackSize.x = 1000;
            limits->ptMaxTrackSize.y = 700;
            if (limits->ptMaxSize.x > 1000) limits->ptMaxSize.x = 1000;
            if (limits->ptMaxSize.y > 700) limits->ptMaxSize.y = 700;
        }
        record("MINMAX_OUTPUT seq=%u tick_ms=%llu min_track=%ld,%ld max_track=%ld,%ld max_size=%ld,%ld\n",
               message_sequence, (unsigned long long)GetTickCount64(),
               (long)limits->ptMinTrackSize.x, (long)limits->ptMinTrackSize.y,
               (long)limits->ptMaxTrackSize.x, (long)limits->ptMaxTrackSize.y,
               (long)limits->ptMaxSize.x, (long)limits->ptMaxSize.y);
        return 0;
    }
    case QUERY_FAILURE_MESSAGE:
        finish(hwnd, 1, L"WM_SIZING monitor/DPI query failed; inspect log");
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint;
        RECT rect = {24, 24, 720, 112};
        WCHAR contract[256];
        HDC dc = BeginPaint(hwnd, &paint);
        DrawTextW(dc, L"Real GUI-thread modeset / window contract experiment\n"
                  L"Start runs 300 current-mode requests. Keep the native display guard.\n"
                  L"F2 toggles limits. F3 Win32 maximizes; drag an edge to test restore. F4 restores.\n"
                  L"A frozen window alone is NOT proof; inspect the GUI thread stack.",
                  -1, &rect, DT_LEFT | DT_WORDBREAK);
        swprintf(contract, sizeof(contract) / sizeof(contract[0]),
                 L"Outer limits: min %ux%u, max %ls. WM_SIZING monitor/DPI query: %ls.",
                 tight_limits ? 800u : 640u, tight_limits ? 480u : 360u,
                 tight_limits ? L"1000x700" : L"system", sizing_monitor_query ? L"ON" : L"OFF");
        rect.top = 118;
        rect.bottom = 152;
        DrawTextW(dc, contract, -1, &rect, DT_LEFT | DT_WORDBREAK);
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_CLOSE:
        finish(hwnd, 0, L"Closed by operator");
        return 0;
    case WM_DESTROY:
        PostQuitMessage(result);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE previous, PWSTR command, int show)
{
    int argc;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    DISPLAY_DEVICEW display = {.cb = sizeof(display)};
    DWORD index, pid;
    WNDCLASSW cls = {.lpfnWndProc = window_proc, .hInstance = instance,
                    .lpszClassName = L"GryphDisplayQueryReentry", .hbrBackground = (HBRUSH)(COLOR_WINDOW + 1)};
    HWND hwnd;
    MSG message;
    BOOL got;
    (void)previous; (void)command;
    if (!argv) return 2;
    if (argc != 2 && (argc != 3 || wcscmp(argv[2], L"--sizing-monitor-query"))) {
        LocalFree(argv);
        return 2;
    }
    sizing_monitor_query = argc == 3;
    log_file = CreateFileW(argv[1], GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    LocalFree(argv);
    if (log_file == INVALID_HANDLE_VALUE) return 2;
    gui_tid = GetCurrentThreadId();
    for (index = 0; EnumDisplayDevicesW(NULL, index, &display, 0); ++index) {
        if (display.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) break;
        display.cb = sizeof(display);
    }
    if (!(display.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) {
        record("FAIL no primary Windows display\n");
        return 1;
    }
    wcscpy(device, display.DeviceName);
    original_mode.dmSize = sizeof(original_mode);
    if (!EnumDisplaySettingsExW(device, ENUM_CURRENT_SETTINGS, &original_mode, 0) || original_mode.dmDriverExtra) {
        record("FAIL capture current mode or unsupported driver-extra data error=%lu\n", (unsigned long)GetLastError());
        return 1;
    }
    record("BASELINE pid=%lu gui_tid=%lu width=%lu height=%lu bits=%lu frequency=%lu fields=%08lx "
           "position=%ld,%ld orientation=%lu fixed_output=%lu flags=%lu\n",
           (unsigned long)GetCurrentProcessId(), (unsigned long)gui_tid,
           (unsigned long)original_mode.dmPelsWidth, (unsigned long)original_mode.dmPelsHeight,
           (unsigned long)original_mode.dmBitsPerPel, (unsigned long)original_mode.dmDisplayFrequency,
           (unsigned long)original_mode.dmFields, (long)original_mode.dmPosition.x, (long)original_mode.dmPosition.y,
           (unsigned long)original_mode.dmDisplayOrientation, (unsigned long)original_mode.dmDisplayFixedOutput,
           (unsigned long)original_mode.dmDisplayFlags);
    record("CONFIG tick_ms=%llu limits=baseline min_outer=640x360 max_outer=system sizing_monitor_query=%u\n",
           (unsigned long long)GetTickCount64(), sizing_monitor_query);
    cls.hCursor = LoadCursorW(NULL, IDC_ARROW);
    if (!RegisterClassW(&cls)) { record("FAIL RegisterClass error=%lu\n", (unsigned long)GetLastError()); return 1; }
    hwnd = CreateWindowW(cls.lpszClassName, L"Gryph QUERY reentry - ready; click Start",
                          WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 780, 400,
                          NULL, NULL, instance, NULL);
    if (!hwnd) { record("FAIL CreateWindow error=%lu\n", (unsigned long)GetLastError()); return 1; }
    if (GetWindowThreadProcessId(hwnd, &pid) != gui_tid || pid != GetCurrentProcessId()) {
        record("FAIL window/thread owner mismatch\n"); return 1;
    }
    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);
    record("READY pid=%lu gui_tid=%lu hwnd=%p awaiting_operator=yes\n",
           (unsigned long)pid, (unsigned long)gui_tid, (void *)hwnd);
    while ((got = GetMessageW(&message, NULL, 0, 0)) > 0) {
        if (message.message == WM_KEYDOWN &&
            (message.wParam == VK_ESCAPE || message.wParam == VK_F2 ||
             message.wParam == VK_F3 || message.wParam == VK_F4)) {
            if (message.wParam == VK_ESCAPE) finish(hwnd, 0, L"Stopped by Esc");
            else if (message.wParam == VK_F2) toggle_limits(hwnd);
            else show_win32_state(hwnd, message.wParam == VK_F3 ? SW_MAXIMIZE : SW_RESTORE);
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (got == -1) result = 1;
    record("EXIT code=%d completed=%u\n", result, iteration);
    FlushFileBuffers(log_file);
    CloseHandle(log_file);
    return result;
}
