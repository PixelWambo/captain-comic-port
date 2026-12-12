/* Windows frontend for the Captain Comic port: Win32 + GDI + waveOut.
 * No external libraries; builds to a single self-contained .exe. */
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0601
#include <windows.h>
#include <mmsystem.h>
#include <xinput.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform.h"
#include "synth.h"

#define WM_APP_GAMEOVER (WM_APP + 1)
#define WM_APP_FULLSCREEN (WM_APP + 2)

static HWND             g_hwnd;
static CRITICAL_SECTION g_lock;
static uint32_t         g_frame[320 * 200];
static PlatEvent        g_evq[512];
static int              g_eh, g_et;
static LARGE_INTEGER    g_freq;
static volatile LONG    g_quit;
static char             g_userdir[MAX_PATH];
typedef HRESULT (WINAPI *DwmFlushFn)(void);
static DwmFlushFn       g_dwmflush;
static void paint_dc(HDC dc);
static void toggle_fullscreen(HWND h);
static void pad_poll(void);
typedef DWORD (WINAPI *XInputGetStateFn)(DWORD, XINPUT_STATE *);
static XInputGetStateFn g_xget;
static HANDLE           g_game_thread, g_audio_thread;
static int              g_fullscreen;
static WINDOWPLACEMENT  g_wp;
static unsigned char    g_down[128];
static char             g_gamedir[MAX_PATH];

/* ---------------- platform interface ---------------- */
uint64_t plat_time_us(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1000000.0 / (double)g_freq.QuadPart);
}

void plat_sleep_ms(int ms) { Sleep((DWORD)ms); }

static void push_event(int type, int scan, int down, int ascii)
{
    int nt;
    EnterCriticalSection(&g_lock);
    nt = (g_et + 1) % 512;
    if (nt != g_eh) {
        g_evq[g_et].type = type; g_evq[g_et].scan = scan;
        g_evq[g_et].down = down; g_evq[g_et].ascii = ascii;
        g_et = nt;
    }
    LeaveCriticalSection(&g_lock);
}

int plat_poll_event(PlatEvent *ev)
{
    int r = 0;
    if (g_quit) { ev->type = EV_QUIT; return 1; }
    pad_poll();
    EnterCriticalSection(&g_lock);
    if (g_eh != g_et) { *ev = g_evq[g_eh]; g_eh = (g_eh + 1) % 512; r = 1; }
    LeaveCriticalSection(&g_lock);
    return r;
}

void plat_set_fullscreen(int on) { if ((on != 0) != (g_fullscreen != 0)) PostMessage(g_hwnd, WM_APP_FULLSCREEN, 0, 0); }
int  plat_get_fullscreen(void) { return g_fullscreen; }

/* ---------------- gamepad (XInput) ---------------- */
static void push_event(int type, int scan, int down, int ascii);
static int    g_pad = -1;
static WORD   g_padbtn;
static uint64_t g_padpoll, g_padscan;

static void pad_bios(WORD now, WORD prev, WORD bit, int scan, int ascii)
{
    if ((now & bit) && !(prev & bit)) push_event(EV_BIOS, scan, 0, ascii);
}

static void pad_poll(void)
{
    XINPUT_STATE st;
    uint64_t t = plat_time_us();
    WORD b = 0;
    int i;
    if (!g_xget || t - g_padpoll < 8000) return;
    g_padpoll = t;
    if (g_pad < 0) {                         /* look for a controller now and then */
        if (t - g_padscan < 1500000) return;
        g_padscan = t;
        for (i = 0; i < 4; i++) if (g_xget((DWORD)i, &st) == ERROR_SUCCESS) { g_pad = i; break; }
        if (g_pad < 0) return;
    }
    memset(&st, 0, sizeof st);
    if (g_xget((DWORD)g_pad, &st) != ERROR_SUCCESS) { g_pad = -1; memset(&st, 0, sizeof st); }
    b = st.Gamepad.wButtons;
    /* left stick as d-pad */
    if (st.Gamepad.sThumbLX < -16000) b |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (st.Gamepad.sThumbLX >  16000) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
    if (st.Gamepad.sThumbLY >  20000) b |= XINPUT_GAMEPAD_DPAD_UP;
    if (st.Gamepad.sThumbLY < -20000) b |= XINPUT_GAMEPAD_DPAD_DOWN;
    /* triggers as buttons 10 (LT) and 11 (RT); XInput leaves these bits unused */
    if (st.Gamepad.bLeftTrigger > 100) b |= 0x0400;
    if (st.Gamepad.bRightTrigger > 100) b |= 0x0800;
    for (i = 0; i < 16; i++)       /* raw buttons: the engine maps them to actions */
        if (((b ^ g_padbtn) >> i) & 1) push_event(EV_PAD, i, (b >> i) & 1, 0);
    /* menus, title screens and name entry read the "BIOS" key buffer */
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_DPAD_UP, 0x48, 0);
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_DPAD_DOWN, 0x50, 0);
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_DPAD_LEFT, 0x4b, 0);
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_DPAD_RIGHT, 0x4d, 0);
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_A, 0x1c, 13);
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_B, 0x01, 27);
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_START, 0x01, 27);
    pad_bios(b, g_padbtn, XINPUT_GAMEPAD_BACK, 0x01, 27);
    g_padbtn = b;
}

void plat_present(const uint32_t *rgb)
{
    HDC dc;
    EnterCriticalSection(&g_lock);
    memcpy(g_frame, rgb, sizeof g_frame);
    LeaveCriticalSection(&g_lock);
    if (IsIconic(g_hwnd)) return;
    dc = GetDC(g_hwnd);        /* draw right away, so frames line up with the refresh */
    if (dc) { paint_dc(dc); ReleaseDC(g_hwnd, dc); }
}

void plat_set_volume(int vol) { synth_set_volume((vol < 0 ? 0 : (vol > 10 ? 10 : vol)) / 10.0); }

void plat_wait_vblank(void)
{
    uint64_t t0 = plat_time_us();
    if (!IsIconic(g_hwnd) && g_dwmflush && SUCCEEDED(g_dwmflush()) && plat_time_us() - t0 > 2000) return;
    /* no compositor timing available: approximate 60 Hz */
    {
        uint64_t el = plat_time_us() - t0;
        if (el < 16000) Sleep((DWORD)((16000 - el) / 1000));
    }
}

const char *plat_user_dir(void) { return g_userdir; }

/* settings and save games go next to the game if that folder is writable,
 * otherwise to %APPDATA%\CaptainComic */
static void init_user_dir(void)
{
    char test[MAX_PATH + 32];
    FILE *f;
    const char *ad;
    snprintf(test, sizeof test, "%s\\comicport.cfg", g_gamedir);
    if ((f = fopen(test, "a"))) { fclose(f); lstrcpynA(g_userdir, g_gamedir, MAX_PATH); return; }
    ad = getenv("APPDATA");
    if (ad) {
        snprintf(g_userdir, MAX_PATH, "%s\\CaptainComic", ad);
        CreateDirectoryA(g_userdir, NULL);
    } else lstrcpynA(g_userdir, g_gamedir, MAX_PATH);
}

void plat_speaker(int on, int div, int kind, uint64_t t_us) { synth_event(on, div, kind, t_us); }
void plat_set_sound_style(int modern) { synth_set_modern(modern); }

/* ---------------- audio: PC speaker square wave ---------------- */
#define SR      44100
#define NBUF    8      /* 8 x 10 ms queued: no dropouts while the game is busy */
#define BUFLEN  441

static DWORD WINAPI audio_thread(LPVOID p)
{
    HWAVEOUT wo;
    WAVEFORMATEX wf;
    WAVEHDR hdr[NBUF];
    static short data[NBUF][BUFLEN * 2];
    HANDLE ev = CreateEvent(NULL, FALSE, FALSE, NULL);
    int i;
    (void)p;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    synth_init(SR);
    memset(&wf, 0, sizeof wf);
    wf.wFormatTag = WAVE_FORMAT_PCM; wf.nChannels = 2; wf.nSamplesPerSec = SR;
    wf.wBitsPerSample = 16; wf.nBlockAlign = 4; wf.nAvgBytesPerSec = SR * 4;
    if (waveOutOpen(&wo, WAVE_MAPPER, &wf, (DWORD_PTR)ev, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) return 0;
    memset(hdr, 0, sizeof hdr);
    for (i = 0; i < NBUF; i++) {
        hdr[i].lpData = (LPSTR)data[i]; hdr[i].dwBufferLength = BUFLEN * 4;
        waveOutPrepareHeader(wo, &hdr[i], sizeof(WAVEHDR));
        hdr[i].dwFlags |= WHDR_DONE;
    }
    while (!g_quit) {
        for (i = 0; i < NBUF; i++) {
            if (hdr[i].dwFlags & WHDR_DONE) {
                synth_render(data[i], BUFLEN, plat_time_us());
                waveOutWrite(wo, &hdr[i], sizeof(WAVEHDR));
            }
        }
        WaitForSingleObject(ev, 10);
    }
    waveOutReset(wo);
    for (i = 0; i < NBUF; i++) waveOutUnprepareHeader(wo, &hdr[i], sizeof(WAVEHDR));
    waveOutClose(wo);
    return 0;
}

/* ---------------- game thread ---------------- */
static DWORD WINAPI game_thread(LPVOID p)
{
    (void)p;
    comic_run();
    PostMessage(g_hwnd, WM_APP_GAMEOVER, 0, 0);
    return 0;
}

/* ---------------- window ---------------- */
static void toggle_fullscreen(HWND h)
{
    DWORD style = (DWORD)GetWindowLong(h, GWL_STYLE);
    if (!g_fullscreen) {
        MONITORINFO mi;
        memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi;
        g_wp.length = sizeof g_wp;
        if (GetWindowPlacement(h, &g_wp) && GetMonitorInfo(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi)) {
            SetWindowLong(h, GWL_STYLE, (LONG)(style & ~WS_OVERLAPPEDWINDOW));
            SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            g_fullscreen = 1;
            ShowCursor(FALSE);
        }
    } else {
        SetWindowLong(h, GWL_STYLE, (LONG)(style | WS_OVERLAPPEDWINDOW));
        SetWindowPlacement(h, &g_wp);
        SetWindowPos(h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        g_fullscreen = 0;
        ShowCursor(TRUE);
    }
}

static void paint_dc(HDC dc)
{
    RECT rc;
    BITMAPINFO bi;
    int cw, ch, w, hgt, x, y;
    GetClientRect(g_hwnd, &rc);
    cw = rc.right; ch = rc.bottom;
    /* the game was drawn for a 4:3 monitor: 320x200 shown at 4:3 */
    w = cw; hgt = cw * 3 / 4;
    if (hgt > ch) { hgt = ch; w = ch * 4 / 3; }
    x = (cw - w) / 2; y = (ch - hgt) / 2;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(dc, COLORONCOLOR);
    EnterCriticalSection(&g_lock);
    bi.bmiHeader.biWidth = 320; bi.bmiHeader.biHeight = -200;
    StretchDIBits(dc, x, y, w, hgt, 0, 0, 320, 200, g_frame, &bi, DIB_RGB_COLORS, SRCCOPY);
    LeaveCriticalSection(&g_lock);
    {
        HBRUSH b = (HBRUSH)GetStockObject(BLACK_BRUSH);
        RECT r;
        SetRect(&r, 0, 0, cw, y); FillRect(dc, &r, b);
        SetRect(&r, 0, y + hgt, cw, ch); FillRect(dc, &r, b);
        SetRect(&r, 0, y, x, y + hgt); FillRect(dc, &r, b);
        SetRect(&r, x + w, y, cw, y + hgt); FillRect(dc, &r, b);
    }
}

static void paint(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    paint_dc(dc);
    EndPaint(h, &ps);
}

static int is_modifier(WPARAM vk)
{
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_CAPITAL ||
           vk == VK_LSHIFT || vk == VK_RSHIFT || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_LMENU || vk == VK_RMENU || vk == VK_NUMLOCK || vk == VK_SCROLL ||
           vk == VK_LWIN || vk == VK_RWIN;
}

static void release_all(void)
{
    int i;
    for (i = 1; i < 128; i++) if (g_down[i]) { g_down[i] = 0; push_event(EV_SCAN, i, 0, 0); }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        int scan = (int)((lp >> 16) & 0xff), rep = (int)((lp >> 30) & 1);
        if (wp == VK_F11 || (wp == VK_RETURN && (lp & (1 << 29)))) { if (!rep) toggle_fullscreen(h); return 0; }
        if (wp == VK_F4 && (lp & (1 << 29))) break;  /* Alt+F4 closes */
        if (scan > 0 && scan < 128) {
            if (!rep) { g_down[scan] = 1; push_event(EV_SCAN, scan, 1, 0); }
            if (!is_modifier(wp) && MapVirtualKey((UINT)wp, 2 /*MAPVK_VK_TO_CHAR*/) == 0)
                push_event(EV_BIOS, scan, 0, 0);
        }
        if (m == WM_SYSKEYDOWN) return 0;
        break;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP: {
        int scan = (int)((lp >> 16) & 0xff);
        if (scan > 0 && scan < 128) { g_down[scan] = 0; push_event(EV_SCAN, scan, 0, 0); }
        if (m == WM_SYSKEYUP) return 0;
        break;
    }
    case WM_CHAR:
        push_event(EV_BIOS, (int)((lp >> 16) & 0xff), 0, wp < 128 ? (int)wp : 0);
        return 0;
    case WM_SYSCHAR:
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_KILLFOCUS:
        release_all();
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paint(h);
        return 0;
    case WM_CLOSE:
        InterlockedExchange(&g_quit, 1);
        if (g_game_thread) WaitForSingleObject(g_game_thread, 3000);
        DestroyWindow(h);
        return 0;
    case WM_APP_FULLSCREEN:
        toggle_fullscreen(h);
        return 0;
    case WM_APP_GAMEOVER:
        InterlockedExchange(&g_quit, 1);
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProc(h, m, wp, lp);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    WNDCLASSA wc;
    RECT r;
    MSG msg;
    char err[1024], *p;
    int sw, sh, cw = 960, ch = 720;
    (void)prev;

    SetProcessDPIAware();
    QueryPerformanceFrequency(&g_freq);
    InitializeCriticalSection(&g_lock);
    timeBeginPeriod(1);

    /* game data folder: command line argument, else the folder of this .exe */
    if (cmd && *cmd) {
        lstrcpynA(g_gamedir, cmd, MAX_PATH);
        if (g_gamedir[0] == '"') { memmove(g_gamedir, g_gamedir + 1, strlen(g_gamedir)); if ((p = strchr(g_gamedir, '"'))) *p = 0; }
    } else {
        GetModuleFileNameA(NULL, g_gamedir, MAX_PATH);
        if ((p = strrchr(g_gamedir, '\\'))) *p = 0;
    }
    {
        HMODULE dwm = LoadLibraryA("dwmapi.dll");
        if (dwm) g_dwmflush = (DwmFlushFn)(void *)GetProcAddress(dwm, "DwmFlush");
    }
    {
        static const char *const xl[3] = { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" };
        int i;
        for (i = 0; i < 3 && !g_xget; i++) {
            HMODULE m = LoadLibraryA(xl[i]);
            if (m) g_xget = (XInputGetStateFn)(void *)GetProcAddress(m, "XInputGetState");
        }
    }
    if (!comic_init(g_gamedir, err, sizeof err)) {
        MessageBoxA(NULL, err, "Captain Comic", MB_ICONERROR | MB_OK);
        return 1;
    }

    init_user_dir();
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIcon(GetModuleHandle(NULL), MAKEINTRESOURCE(1));   /* icon.rc */
    if (!wc.hIcon) wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    wc.lpszClassName = "CaptainComicPort";
    RegisterClassA(&wc);

    sw = GetSystemMetrics(SM_CXSCREEN); sh = GetSystemMetrics(SM_CYSCREEN);
    {   /* largest whole multiple of 320x240 that fits comfortably on screen */
        int k = 1;
        while ((k + 1) * 240 <= sh * 80 / 100 && (k + 1) * 320 <= sw * 90 / 100) k++;
        cw = 320 * k; ch = 240 * k;
    }
    SetRect(&r, 0, 0, cw, ch);
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    g_hwnd = CreateWindowA("CaptainComicPort", "Captain Comic", WS_OVERLAPPEDWINDOW,
                           (sw - (r.right - r.left)) / 2, (sh - (r.bottom - r.top)) / 2,
                           r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    ShowWindow(g_hwnd, show);
    UpdateWindow(g_hwnd);

    g_audio_thread = CreateThread(NULL, 0, audio_thread, NULL, 0, NULL);
    g_game_thread = CreateThread(NULL, 0, game_thread, NULL, 0, NULL);

    while (GetMessage(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    InterlockedExchange(&g_quit, 1);
    if (g_audio_thread) WaitForSingleObject(g_audio_thread, 1000);
    timeEndPeriod(1);
    return 0;
}
