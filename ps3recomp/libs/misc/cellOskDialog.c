/*
 * ps3recomp - cellOskDialog HLE implementation
 *
 * The on-screen keyboard.  When a game requests text input the prompt is
 * logged and, on Windows, a small text box of our own asks the user (see
 * "Host text box" below).  OSK_TEXT=<text> (or SetDefaultResponse) answers
 * at once instead, and elsewhere the initial text is returned immediately.
 */

#include "cellOskDialog.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>   /* getenv */
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */
#include "../guest_struct.h"   /* GUEST_EA, vm_read/vm_write: guest EA -> host */

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static int  s_osk_initialized = 0;
static int  s_osk_loaded = 0;
static char s_default_response[CELL_OSK_MAX_TEXT_LENGTH + 1] = "";

/* Stored input result (UTF-16) */
static CellOskDialogChar s_result_text[CELL_OSK_MAX_TEXT_LENGTH + 1];
static u32               s_result_length = 0;

/* Convert narrow string to UTF-16LE (simple ASCII subset) */
static void osk_ascii_to_utf16(const char* src, CellOskDialogChar* dst,
                                u32 maxChars)
{
    u32 i;
    for (i = 0; i < maxChars && src[i] != '\0'; i++)
        dst[i] = (CellOskDialogChar)src[i];
    dst[i] = 0;
}

/* Convert UTF-16LE to narrow string for logging (ASCII subset) */
static void osk_utf16_to_ascii(const CellOskDialogChar* src, char* dst,
                                u32 maxChars)
{
    u32 i;
    for (i = 0; i < maxChars && src[i] != 0; i++)
        dst[i] = (src[i] < 128) ? (char)src[i] : '?';
    dst[i] = '\0';
}

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/

/* ---------------------------------------------------------------------------
 * Guest struct access
 *
 * CellOskDialogInputFieldInfo is { CellOskDialogChar* message;
 * CellOskDialogChar* init_text; u32 limit_length; } and
 * CellOskDialogCallbackReturnParam is { s32 result; u32 numCharsResultString;
 * CellOskDialogChar* pResultString; }. Both lead with (or contain) pointers,
 * which the guest stores in four bytes and we in eight, so a cast misplaces
 * every field after the first. The strings are UTF-16 and big-endian, so the
 * code units come across one at a time too.
 * -----------------------------------------------------------------------*/
enum {
    OSKIF_O_MESSAGE = 0, OSKIF_O_INIT_TEXT = 4, OSKIF_O_LIMIT_LENGTH = 8,
    OSKRET_O_RESULT = 0, OSKRET_O_NUMCHARS = 4, OSKRET_O_PRESULTSTRING = 8
};

/* Copy a NUL-terminated big-endian UTF-16 string out of guest memory. */
static u32 osk_guest_utf16(u32 ea, CellOskDialogChar* dst, u32 max)
{
    u32 n = 0;
    if (!ea)
        return 0;
    while (n < max) {
        u16 c = vm_read16(ea + n * 2);
        if (!c)
            break;
        dst[n++] = c;
    }
    dst[n] = 0;
    return n;
}

void cellOskDialogSetDefaultResponse(const char* text)
{
    if (text) {
        strncpy(s_default_response, GUEST_PTR(text, const char*),
                CELL_OSK_MAX_TEXT_LENGTH);
        s_default_response[CELL_OSK_MAX_TEXT_LENGTH] = '\0';
    }
}

/* The OSK reports its progress through the sysutil callback: LOADED when it
 * appears, FINISHED when the user confirms, UNLOADED after UnloadAsync. A title
 * that waits for FINISHED before it reads the text otherwise waits forever (the
 * name entry of Demon's Souls' Create Profile screen). The callback may sit in
 * any slot, so every slot is told, as cellNetCtl's start dialog does. */
#define OSK_SYSUTIL_LOADED   0x0502u
#define OSK_SYSUTIL_FINISHED 0x0503u
#define OSK_SYSUTIL_UNLOADED 0x0504u
#define OSK_SYSUTIL_SLOTS    4      /* CELL_SYSUTIL_MAX_CALLBACKS */
extern void cellSysutilQueueEvent(int slot, uint32_t status, uint32_t param);
static void osk_broadcast(uint32_t status)
{
    for (int slot = 0; slot < OSK_SYSUTIL_SLOTS; ++slot)
        cellSysutilQueueEvent(slot, status, 0);
}

/* Result code UnloadAsync reports (OK, or CANCELED when the text box was closed). */
static s32 s_result_code = CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK;

/* ---------------------------------------------------------------------------
 * Host text box (Windows)
 *
 * The PS3 draws its keyboard over the game; here a small window of our own
 * takes the text instead: the prompt, an edit box holding the initial text,
 * OK / Cancel (Enter / Esc). It runs on its own thread, so the game keeps
 * polling its sysutil callback, and FINISHED is posted when the user is done.
 * While it is up cellPad ignores the keyboard and mouse (g_osk_host_window_open),
 * or typing a name would also walk the menu. OSK_TEXT=<text> skips it and
 * answers at once (scripted test runs).
 * -----------------------------------------------------------------------*/
/* UWP: the on-screen keyboard is a desktop Win32 dialog (CreateWindowExW,
 * DefWindowProcW, a message loop). An AppContainer process cannot import those,
 * and the Xbox title is controller-driven, so under PS3RECOMP_UWP the host
 * window helpers take their non-Win32 no-op form (osk_open_host_window returns
 * 0, so the OSK reports "unavailable" rather than presenting a desktop window). */
#if defined(_WIN32) && !defined(PS3RECOMP_UWP)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

volatile long g_osk_host_window_open = 0;

#define OSK_ID_EDIT 100
static WCHAR s_osk_prompt[CELL_OSK_MAX_TEXT_LENGTH + 1];
static WCHAR s_osk_init[CELL_OSK_MAX_TEXT_LENGTH + 1];
static u32   s_osk_limit;
static HWND  s_osk_hwnd;
static HFONT s_osk_font;

static void osk_window_done(HWND hwnd, int ok)
{
    if (ok) {
        WCHAR buf[CELL_OSK_MAX_TEXT_LENGTH + 1];
        int n = GetDlgItemTextW(hwnd, OSK_ID_EDIT, buf, CELL_OSK_MAX_TEXT_LENGTH + 1);
        if (n < 0) n = 0;
        if (s_osk_limit && (u32)n > s_osk_limit) n = (int)s_osk_limit;
        for (int i = 0; i < n; i++) s_result_text[i] = (CellOskDialogChar)buf[i];
        s_result_text[n] = 0;
        s_result_length = (u32)n;
        s_result_code = CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK;
        char narrow[CELL_OSK_MAX_TEXT_LENGTH + 1];
        osk_utf16_to_ascii(s_result_text, narrow, CELL_OSK_MAX_TEXT_LENGTH);
        printf("[cellOskDialog] typed \"%s\" (%d chars)\n", narrow, n);
    } else {
        s_result_code = CELL_OSK_DIALOG_INPUT_FIELD_RESULT_CANCELED;
        printf("[cellOskDialog] text box cancelled\n");
    }
    fflush(stdout);
    DestroyWindow(hwnd);
}

static LRESULT CALLBACK osk_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK)     { osk_window_done(hwnd, 1); return 0; }
        if (LOWORD(wp) == IDCANCEL) { osk_window_done(hwnd, 0); return 0; }
        if (LOWORD(wp) == OSK_ID_EDIT && HIWORD(wp) == EN_CHANGE)   /* no empty names */
            EnableWindow(GetDlgItem(hwnd, IDOK),
                         GetWindowTextLengthW(GetDlgItem(hwnd, OSK_ID_EDIT)) > 0);
        break;
    case WM_TIMER: {   /* OSK_BOX_AUTO=<text>[|<shot.bmp>]: TEST -- type <text> and press OK */
        KillTimer(hwnd, 1);
        const char* e = getenv("OSK_BOX_AUTO");
        if (!e) break;
        char txt[CELL_OSK_MAX_TEXT_LENGTH + 1]; const char* bar = strchr(e, '|');
        size_t n = bar ? (size_t)(bar - e) : strlen(e);
        if (n > CELL_OSK_MAX_TEXT_LENGTH) n = CELL_OSK_MAX_TEXT_LENGTH;
        memcpy(txt, e, n); txt[n] = 0;
        SetDlgItemTextA(hwnd, OSK_ID_EDIT, txt);
        if (bar && bar[1]) {   /* a picture of the box, as a 32-bit BMP */
            RECT r; GetWindowRect(hwnd, &r);
            const int w = r.right - r.left, h = r.bottom - r.top;
            HDC sdc = GetDC(hwnd), mdc = CreateCompatibleDC(sdc);
            BITMAPINFO bi = {0}; bi.bmiHeader.biSize = sizeof bi.bmiHeader;
            bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = h; bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
            void* bits = NULL;
            HBITMAP bmp = CreateDIBSection(mdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
            if (bmp && bits) {
                HGDIOBJ old = SelectObject(mdc, bmp);
                PrintWindow(hwnd, mdc, 2 /* PW_RENDERFULLCONTENT */);
                GdiFlush();
                FILE* f = fopen(bar + 1, "wb");
                if (f) {
                    BITMAPFILEHEADER fh = {0};
                    fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof bi.bmiHeader;
                    fh.bfSize = fh.bfOffBits + (DWORD)(w * h * 4);
                    fwrite(&fh, sizeof fh, 1, f); fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f);
                    fwrite(bits, 4, (size_t)w * h, f); fclose(f);
                }
                SelectObject(mdc, old);
            }
            if (bmp) DeleteObject(bmp);
            DeleteDC(mdc); ReleaseDC(hwnd, sdc);
        }
        PostMessageW(hwnd, WM_COMMAND, IDOK, 0);
        return 0;
    }
    case WM_CLOSE:
        osk_window_done(hwnd, 0);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI osk_window_thread(LPVOID arg)
{
    (void)arg;
    /* The box is laid out in fixed 96-DPI pixels: when the game is DPI aware (fix 135, default)
     * this thread stays DPI unaware, so Windows still scales it up as before instead of halving it. */
    { typedef HANDLE (WINAPI *set_thread_ctx_fn)(HANDLE);
      HMODULE user = GetModuleHandleW(L"user32.dll");
      set_thread_ctx_fn set_ctx = user ? (set_thread_ctx_fn)(void*)GetProcAddress(user, "SetThreadDpiAwarenessContext") : NULL;
      if (set_ctx) set_ctx((HANDLE)(INT_PTR)-1); }   /* DPI_AWARENESS_CONTEXT_UNAWARE */
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = osk_wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"ps3recomp_osk";
    RegisterClassW(&wc);   /* fails harmlessly when already registered */

    if (!s_osk_font) {
        NONCLIENTMETRICSW ncm = { sizeof ncm };
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
        ncm.lfMessageFont.lfHeight = -18;
        s_osk_font = CreateFontIndirectW(&ncm.lfMessageFont);
    }

    /* Centred over the game window when it is in front, else on the screen. */
    const int W = 440, H = 170;
    RECT area; SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0);
    HWND fg = GetForegroundWindow(); DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (fg && pid == GetCurrentProcessId()) GetWindowRect(fg, &area);
    const int x = area.left + ((area.right - area.left) - W) / 2;
    const int y = area.top + ((area.bottom - area.top) - H) / 2;

    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, L"ps3recomp_osk",
                                L"Enter text", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                                x, y, W, H, NULL, NULL, inst, NULL);
    if (!hwnd) {   /* no window: answer with the initial text, as before */
        printf("[cellOskDialog] text box failed (error %lu)\n", (unsigned long)GetLastError());
        fflush(stdout);
        s_result_code = CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK;
        InterlockedExchange(&g_osk_host_window_open, 0);
        osk_broadcast(OSK_SYSUTIL_FINISHED);
        return 0;
    }
    s_osk_hwnd = hwnd;
    RECT cr; GetClientRect(hwnd, &cr);
    const int cw = cr.right - cr.left;
    HWND hp = CreateWindowExW(0, L"STATIC", s_osk_prompt[0] ? s_osk_prompt : L"Enter text:",
                              WS_CHILD | WS_VISIBLE, 16, 14, cw - 32, 24, hwnd, NULL, inst, NULL);
    HWND he = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", s_osk_init,
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                              16, 44, cw - 32, 30, hwnd, (HMENU)(INT_PTR)OSK_ID_EDIT, inst, NULL);
    HWND ho = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                              cw - 16 - 2 * 96 - 8, 88, 96, 30, hwnd, (HMENU)(INT_PTR)IDOK, inst, NULL);
    HWND hc = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                              cw - 16 - 96, 88, 96, 30, hwnd, (HMENU)(INT_PTR)IDCANCEL, inst, NULL);
    HWND ctl[4] = { hp, he, ho, hc };
    for (int i = 0; i < 4; i++) SendMessageW(ctl[i], WM_SETFONT, (WPARAM)s_osk_font, TRUE);
    SendMessageW(he, EM_LIMITTEXT, s_osk_limit ? s_osk_limit : CELL_OSK_MAX_TEXT_LENGTH, 0);
    SendMessageW(he, EM_SETSEL, 0, -1);
    EnableWindow(ho, GetWindowTextLengthW(he) > 0);

    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    SetFocus(he);
    printf("[cellOskDialog] text box open (limit %u chars)\n", s_osk_limit);
    fflush(stdout);
    if (getenv("OSK_BOX_AUTO")) SetTimer(hwnd, 1, 1500, NULL);

    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (IsDialogMessageW(hwnd, &m)) continue;   /* Enter = OK, Esc = Cancel, Tab */
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    s_osk_hwnd = NULL;
    InterlockedExchange(&g_osk_host_window_open, 0);
    osk_broadcast(OSK_SYSUTIL_FINISHED);
    return 0;
}

/* Bring the text box up; 0 if it cannot be shown (the caller answers at once). */
static int osk_open_host_window(const CellOskDialogChar* prompt, const CellOskDialogChar* init,
                                u32 limit)
{
    u32 i;
    for (i = 0; i < CELL_OSK_MAX_TEXT_LENGTH && prompt && prompt[i]; i++) s_osk_prompt[i] = prompt[i];
    s_osk_prompt[i] = 0;
    for (i = 0; i < CELL_OSK_MAX_TEXT_LENGTH && init && init[i]; i++) s_osk_init[i] = init[i];
    s_osk_init[i] = 0;
    s_osk_limit = limit;
    InterlockedExchange(&g_osk_host_window_open, 1);
    HANDLE t = CreateThread(NULL, 0, osk_window_thread, NULL, 0, NULL);
    if (!t) { InterlockedExchange(&g_osk_host_window_open, 0); return 0; }
    CloseHandle(t);
    return 1;
}

static void osk_close_host_window(void)
{
    HWND h = s_osk_hwnd;
    if (h) PostMessageW(h, WM_CLOSE, 0, 0);
}
#else
static int osk_open_host_window(const CellOskDialogChar* prompt, const CellOskDialogChar* init,
                                u32 limit)
{ (void)prompt; (void)init; (void)limit; return 0; }
static void osk_close_host_window(void) {}
#endif

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellOskDialogInit(u32 container)
{
    (void)container;
    printf("[cellOskDialog] Init()\n");

    if (s_osk_initialized)
        return CELL_OSK_ERROR_ALREADY_INITIALIZED;

    s_osk_initialized = 1;
    s_osk_loaded = 0;
    return CELL_OK;
}

s32 cellOskDialogEnd(void)
{
    printf("[cellOskDialog] End()\n");

    if (!s_osk_initialized)
        return CELL_OSK_ERROR_NOT_INITIALIZED;

    s_osk_initialized = 0;
    s_osk_loaded = 0;
    return CELL_OK;
}

s32 cellOskDialogLoadAsync(u32 container,
                           const CellOskDialogParam* dialogParam,
                           const CellOskDialogInputFieldInfo* inputFieldInfo)
{
    (void)container; (void)dialogParam;

    /* Older titles never call cellOskDialogInit (Demon's Souls does not even
     * import it): LoadAsync alone brings the dialog up on hardware. */
    s_osk_initialized = 1;

    /* OSK_TEXT=<ascii>: what the "user" types. Unset keeps the old answer
     * (the initial text, or nothing). */
    { const char* t = getenv("OSK_TEXT");
      if (t && *t && !s_default_response[0]) {
          strncpy(s_default_response, t, CELL_OSK_MAX_TEXT_LENGTH);
          s_default_response[CELL_OSK_MAX_TEXT_LENGTH] = '\0';
      } }

    if (s_osk_loaded)
        return CELL_OSK_ERROR_DIALOG_ALREADY_LOADED;

    s_osk_loaded = 1;

    u32 info_ea    = GUEST_EA(inputFieldInfo);
    u32 message_ea = info_ea ? vm_read32(info_ea + OSKIF_O_MESSAGE)   : 0;
    u32 init_ea    = info_ea ? vm_read32(info_ea + OSKIF_O_INIT_TEXT) : 0;

    static CellOskDialogChar host_init[CELL_OSK_MAX_TEXT_LENGTH + 1];
    u32 init_len = osk_guest_utf16(init_ea, host_init, CELL_OSK_MAX_TEXT_LENGTH);

    /* Log the prompt if available */
    static CellOskDialogChar host_msg[CELL_OSK_MAX_TEXT_LENGTH + 1];
    host_msg[0] = 0;
    if (message_ea) {
        osk_guest_utf16(message_ea, host_msg, CELL_OSK_MAX_TEXT_LENGTH);
        char prompt[256];
        osk_utf16_to_ascii(host_msg, prompt, sizeof(prompt) - 1);
        printf("[cellOskDialog] LoadAsync - Prompt: \"%s\"\n", prompt);
    } else {
        printf("[cellOskDialog] LoadAsync - (no prompt)\n");
    }

    if (init_ea) {
        char init[256];
        osk_utf16_to_ascii(host_init, init, sizeof(init) - 1);
        printf("[cellOskDialog] Initial text: \"%s\"\n", init);
    }

    /* Prepare the result: use default response or empty string */
    memset(s_result_text, 0, sizeof(s_result_text));
    if (s_default_response[0] != '\0') {
        osk_ascii_to_utf16(s_default_response, s_result_text,
                           CELL_OSK_MAX_TEXT_LENGTH);
        s_result_length = (u32)strlen(s_default_response);
        printf("[cellOskDialog] Returning default response: \"%s\"\n",
               s_default_response);
    } else if (init_ea) {
        /* Copy initial text as the response */
        memcpy(s_result_text, host_init,
               (init_len + 1) * sizeof(CellOskDialogChar));
        s_result_length = init_len;
    } else {
        s_result_length = 0;
    }
    /* Honour the field's length limit, as the real keyboard does. */
    const u32 limit = info_ea ? vm_read32(info_ea + OSKIF_O_LIMIT_LENGTH) : 0;
    if (limit && s_result_length > limit) {
        s_result_length = limit;
        s_result_text[limit] = 0;
    }
    s_result_code = CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK;

    osk_broadcast(OSK_SYSUTIL_LOADED);
    /* No scripted answer: let the user type it (FINISHED comes when they close the box). */
    if (s_default_response[0] == '\0' &&
        osk_open_host_window(host_msg, s_result_text, limit))
        return CELL_OK;
    /* Nothing is shown, so the user has already finished typing. */
    osk_broadcast(OSK_SYSUTIL_FINISHED);
    return CELL_OK;
}

s32 cellOskDialogUnloadAsync(CellOskDialogCallbackReturnParam* result)
{
    if (!s_osk_initialized)
        return CELL_OSK_ERROR_NOT_INITIALIZED;

    if (!s_osk_loaded)
        return CELL_OSK_ERROR_DIALOG_NOT_LOADED;

    printf("[cellOskDialog] UnloadAsync()\n");
    osk_close_host_window();   /* unloaded while still up: cancel it */

    if (result) {
        u32 res_ea = GUEST_EA(result);
        vm_write32(res_ea + OSKRET_O_RESULT, (u32)s_result_code);
        vm_write32(res_ea + OSKRET_O_NUMCHARS, s_result_length);
        u32 str_ea = vm_read32(res_ea + OSKRET_O_PRESULTSTRING);
        if (str_ea && s_result_length > 0) {
            /* UTF-16, big-endian in guest memory: one unit at a time. */
            for (u32 i = 0; i <= s_result_length; i++)
                vm_write16(str_ea + i * 2, s_result_text[i]);
        }
    }

    s_osk_loaded = 0;
    osk_broadcast(OSK_SYSUTIL_UNLOADED);
    return CELL_OK;
}

s32 cellOskDialogGetSize(u32* width, u32* height)
{
    if (!width || !height)
        return CELL_OSK_ERROR_INVALID_PARAMETER;

    /* Standard PS3 OSK dimensions */
    vm_write32((u32)(uintptr_t)width, (u32)640);
    vm_write32((u32)(uintptr_t)height, (u32)240);
    return CELL_OK;
}

s32 cellOskDialogAbort(void)
{
    printf("[cellOskDialog] Abort()\n");
    osk_close_host_window();

    if (!s_osk_loaded)
        return CELL_OSK_ERROR_DIALOG_NOT_LOADED;

    s_osk_loaded = 0;
    return CELL_OK;
}

s32 cellOskDialogSetInitialInputDevice(u32 device)
{
    (void)device;
    return CELL_OK;
}

s32 cellOskDialogSetInitialKeyLayout(u32 layout)
{
    (void)layout;
    printf("[cellOskDialog] SetInitialKeyLayout(%u)\n", layout);
    return CELL_OK;
}

s32 cellOskDialogSetLayoutMode(u32 mode)
{
    (void)mode;
    printf("[cellOskDialog] SetLayoutMode(%u)\n", mode);
    return CELL_OK;
}

s32 cellOskDialogSetSeparateWindowOption(u32 option)
{
    (void)option;
    return CELL_OK;
}

s32 cellOskDialogGetInputText(CellOskDialogCallbackReturnParam* result)
{
    if (!s_osk_initialized)
        return CELL_OSK_ERROR_NOT_INITIALIZED;

    if (!result)
        return CELL_OSK_ERROR_INVALID_PARAMETER;

    u32 res_ea = GUEST_EA(result);
    vm_write32(res_ea + OSKRET_O_RESULT, (s_result_length > 0)
               ? CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK
               : CELL_OSK_DIALOG_INPUT_FIELD_RESULT_NO_INPUT_TEXT);
    vm_write32(res_ea + OSKRET_O_NUMCHARS, s_result_length);

    u32 str_ea = vm_read32(res_ea + OSKRET_O_PRESULTSTRING);
    if (str_ea && s_result_length > 0) {
        /* UTF-16, big-endian in guest memory: one unit at a time. */
        for (u32 i = 0; i <= s_result_length; i++)
            vm_write16(str_ea + i * 2, s_result_text[i]);
    }

    return CELL_OK;
}
