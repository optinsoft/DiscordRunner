// DiscordRunner - launches Discord with its traffic routed through a SOCKS5 proxy via Wintun.
//
// Problem: the desktop Discord client has no proxy support and ignores environment
// variables. Solution: a redirector
// (Wintun backend, src/redirector_wintun.c) routes the TCP/UDP connections of
// Discord.exe processes into a local relay (proxy.cpp), which sends them
// through the SOCKS5 proxy.
//
// Usage:
//   DiscordRunner.exe socks5://[user:pass@]host[:port] [--no-udp] [--listen N]
//
// Requires administrator privileges (Wintun + route management).
// Runs in the tray until explicitly exited (right-click -> Exit); when launched with its
// own console window the console is hidden and the log goes to
// %LOCALAPPDATA%\DiscordRunner\DiscordRunner.log (--console disables that).
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <dbghelp.h>
#include <taskschd.h>
#include <tlhelp32.h>

#include <stdio.h>
#include <share.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include <csignal>
#include <crtdbg.h>
#include <exception>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <atomic>

#define REDIR_EXPORTS       /* the redirector is compiled directly into the exe */
#include "redirector.h"
#include "proxy.h"
#include "i18n.h"

static std::atomic<bool> g_stop{ false };
static bool g_notify = true;   /* "Discord closed" tray notification (notify / --no-notify) */
static bool g_verbose = false; /* verbose log (target processes, classification) - --verbose */
static bool g_tunnel_up = false;      /* whether the tunnel is up after startup */

/* Menu status indicator line (owner-draw: colored circle + text) */
enum { TUN_GREEN = 1, TUN_RED = 2 };
struct MenuStatus { int kind; const wchar_t* text; };
static MenuStatus g_status = { TUN_RED, L"Туннель не запущен" };
#define IDM_STATUS  3
#define IDM_EDIT    4
#define IDM_ABOUT   5
#define WM_ALREADY_RUNNING (WM_APP + 2)   /* second instance -> balloon in the first */   /* owner-draw item: tunnel status indicator (not clickable) */

/* Tray (declared here because ctrl_handler needs them) */
static HANDLE g_single_mutex = NULL;
static HWND g_tray_wnd = NULL;
static std::wstring g_exe_path_w;   /* own exe path: version info for the About box */
static FILE* g_logfile = NULL;
static std::wstring g_cfg_path;   /* DiscordRunner.json next to the exe */
static ProxyConfig g_cfg;         /* snapshot of the effective settings */

/* Abnormal termination diagnostics: ordinary crashes are caught by
   SetUnhandledExceptionFilter, but CRT abort/fast-fail bypass it - hook them too. */
static void die_note(const char* what) {
    char msg[256];
    sprintf_s(msg, "Process death: %s (thread %lu)\n", what, GetCurrentThreadId());
    fputs(msg, stderr);
    if (g_logfile) { fputs(msg, g_logfile); fflush(g_logfile); }
}

static void __cdecl invalid_param_handler(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    die_note("invalid parameter (CRT)");
    ExitProcess(3);
}
static void on_std_terminate() { die_note("std::terminate"); ExitProcess(3); }
static void on_sigabrt(int) { die_note("abort()"); ExitProcess(3); }
static void on_purecall() { die_note("pure virtual call"); ExitProcess(3); }
static void install_crash_hooks() {
    _set_invalid_parameter_handler(invalid_param_handler);
    std::set_terminate(on_std_terminate);
    signal(SIGABRT, on_sigabrt);
    _set_purecall_handler(on_purecall);
}

/* Discord install directory (lowercase, with a trailing "\\").
   Every process of the launch chain - Update.exe, child Update.exe processes,
   app-1.0.9212\\Discord.exe, crashpad_handler.exe, etc. - lives in this folder,
   so the target process is identified by the image location, not just the name. */
static std::wstring g_target_dir;

static void lowercase(std::wstring& s) {
    for (auto& c : s) c = (wchar_t)towlower((wint_t)c);
}

static bool init_target_dir() {
    wchar_t dir[MAX_PATH];
    if (!ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Discord\\", dir, MAX_PATH)) return false;
    if (GetFileAttributesW(dir) == INVALID_FILE_ATTRIBUTES) return false;
    g_target_dir = dir;
    lowercase(g_target_dir);
    return true;
}

static bool path_under_target(const wchar_t* image) {
    std::wstring p = image;
    lowercase(p);
    return p.rfind(g_target_dir, 0) == 0;   /* path starts with g_target_dir */
}

/* Usage: printed on any argument error. */
static void print_usage() {
    fprintf(stderr, "%s\n", utf8(S(STR_USAGE)).c_str());
}

static bool console_solo() {
    DWORD ids[8] = { 0 };
    return GetConsoleProcessList(ids, 8) <= 1;
}

/* If the process owns the only console window (double-click launch or UAC elevation
   from another console), the window closes instantly and the message will never be
   read. In that case wait for Enter. If the console is shared (cmd/PowerShell) - do not. */
static void pause_if_solo_console() {
    if (!console_solo()) return;
    printf("\n%ls", S(STR_PAUSE));
    int c;
    do { c = getchar(); } while (c != '\n' && c != EOF);
}

/* Input error: message + usage + (maybe) wait for Enter. */
static void fail_usage(const wchar_t* msg) {
    fprintf(stderr, "%s\n\n", utf8(msg).c_str());
    print_usage();
    pause_if_solo_console();
}

static BOOL WINAPI ctrl_handler(DWORD type) {
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
        g_stop = true;
        if (g_tray_wnd) PostMessageW(g_tray_wnd, WM_CLOSE, 0, 0);
        return TRUE;
    }
    return FALSE;
}

static bool is_admin() {
    HANDLE t;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    TOKEN_ELEVATION e{}; DWORD n = 0;
    BOOL ok = GetTokenInformation(t, TokenElevation, &e, sizeof e, &n);
    CloseHandle(t);
    return ok && e.TokenIsElevated;
}

/* Target processes: everything executed from the Discord install directory
   (Update.exe of the launch chain, Discord.exe from app-*, and other exes of
   this folder). Called by the redirector for every new connection. */
static std::mutex g_seen_m;
static std::map<uint32_t, int> g_seen;   /* pid -> decision (one log line per process) */

static int __stdcall target_cb(uint32_t pid) {
    if (!pid) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;
    wchar_t path[MAX_PATH]; DWORD n = MAX_PATH;
    int r = 0;
    if (QueryFullProcessImageNameW(h, 0, path, &n))
        r = path_under_target(path);
    CloseHandle(h);

    {   /* once per process: which image and how it was classified (log - verbose only) */
        bool first_seen;
        {
            std::lock_guard<std::mutex> lock(g_seen_m);
            first_seen = g_seen.insert({ pid, r }).second;
        }
        if (first_seen && g_verbose)
            proxy_logw(S(STR_LOG_TARGET), pid, path, S(r ? STR_VIA_SOCKS5 : STR_VIA_DIRECT));
    }
    return r;
}

/* List of live processes of the Discord chain (Update.exe / Discord.exe from the
   install directory). seen = the redirector has already seen tunneled connections
   of this process (checkmark in the menu). */
struct ChainProc {
    DWORD pid = 0;
    std::wstring name;
    bool seen = false;
};

static std::vector<ChainProc> list_chain() {
    std::vector<ChainProc> out;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return out;
    PROCESSENTRY32W pe{}; pe.dwSize = sizeof pe;
    if (Process32FirstW(s, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"discord.exe") != 0 &&
                _wcsicmp(pe.szExeFile, L"update.exe") != 0)
                continue;                              /* interesting name - verify the path */
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (h) {
                wchar_t path[MAX_PATH]; DWORD n = MAX_PATH;
                if (QueryFullProcessImageNameW(h, 0, path, &n) && path_under_target(path)) {
                    ChainProc cp;
                    cp.pid = pe.th32ProcessID;
                    cp.name = pe.szExeFile;
                    {
                        std::lock_guard<std::mutex> l(g_seen_m);
                        cp.seen = g_seen.count(cp.pid) > 0;
                    }
                    out.push_back(cp);
                }
                CloseHandle(h);
            }
        } while (Process32NextW(s, &pe));
    }
    CloseHandle(s);
    return out;
}

static bool chain_running() {
    return !list_chain().empty();
}

static bool launch_discord() {
    wchar_t exe[MAX_PATH];
    if (!ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Discord\\Update.exe", exe, MAX_PATH))
        return false;
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) return false;
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --processStart Discord.exe";
    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof pi);
    if (!CreateProcessW(NULL, cmd.data(), NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
        return false;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
}

/* ---------- tray icon ---------- */

/* Per-user data directory: %LOCALAPPDATA%\DiscordRunner (config + log).
   Deliberately not next to the exe: the install directory (Program Files) is
   write-protected, and the app may run non-elevated (e.g. after a declined UAC). */
static std::wstring appdata_dir();

#define WM_TRAYICON (WM_APP + 1)
#define IDM_LAUNCH  1
#define IDM_EXIT    2

static NOTIFYICONDATAW g_nid;
static UINT g_wm_taskbar_created = 0;

/* Log to file (when the console is hidden). */
static void open_logfile() {
    std::wstring path = appdata_dir() + L"\\DiscordRunner.log";
    /* full sharing: the log can be read/tailed while the program runs */
    FILE* f = _wfsopen(path.c_str(), L"ab", _SH_DENYNO);
    if (!f) return;   /* our strings are already UTF-8 */
    g_logfile = f;
    proxy_log_set_file(g_logfile);
}

static bool save_config_file(const std::wstring& path, const ProxyConfig& cfg); /* fwd: config section is below */

/* Open DiscordRunner.json in Notepad; create it first if it does not exist yet. */
static void edit_config() {
    proxy_logw(L"%ls", S(STR_LOG_MENU_EDIT));
    if (GetFileAttributesW(g_cfg_path.c_str()) == INVALID_FILE_ATTRIBUTES)
        save_config_file(g_cfg_path, g_cfg);
    SHELLEXECUTEINFOW sei; memset(&sei, 0, sizeof sei);
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = L"notepad.exe";
    sei.lpParameters = g_cfg_path.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei))
        proxy_log("failed to open Notepad for DiscordRunner.json (error %lu)\n", GetLastError());
}

static void tray_balloon(const wchar_t* text);   /* fwd: определена ниже */

/* The About dialog: name + version (from the exe resources) + author + URL.
   The version string comes from VERSIONINFO (app.rc), so it stays in sync. */
#define ABOUT_URL L"https://github.com/optinsoft/DiscordRunner"

/* TaskDialog callback: opens the hyperlink (the GitHub URL) on click */
static HRESULT CALLBACK AboutTaskDialogCallback(HWND hwnd, UINT msg,
                                                WPARAM wParam, LPARAM lParam,
                                                LONG_PTR lpRefData) {
    if (msg == TDN_HYPERLINK_CLICKED) {
        const wchar_t* url = (const wchar_t*)lpRefData;
        ShellExecuteW(hwnd, L"open", url, NULL, NULL, SW_SHOWNORMAL);
    }
    return S_OK;
}

static void show_about() {
    wchar_t ver[64] = L"1.0.0";

    HMODULE hModule = GetModuleHandleW(NULL);
    HRSRC hRes = FindResourceW(
        hModule,
        MAKEINTRESOURCEW(VS_VERSION_INFO),
        MAKEINTRESOURCEW(16) // RT_VERSION
    );

    if (hRes) {
        DWORD len = SizeofResource(hModule, hRes);
        HGLOBAL hData = LoadResource(hModule, hRes);
        void* data = hData ? LockResource(hData) : NULL;

        if (data && len) {
            wchar_t* value = NULL;
            UINT vlen = 0;

            VS_FIXEDFILEINFO* fixedInfo = nullptr;
            UINT fixedInfoLen = 0;

            if (VerQueryValueW(data, L"\\",
                (void**)&fixedInfo, &fixedInfoLen) &&
                fixedInfo && fixedInfoLen >= sizeof(VS_FIXEDFILEINFO))
            {
                DWORD ms = fixedInfo->dwProductVersionMS;
                DWORD ls = fixedInfo->dwProductVersionLS;

                swprintf_s(ver, L"%u.%u.%u.%u",
                    HIWORD(ms), LOWORD(ms),
                    HIWORD(ls), LOWORD(ls));
            }

            /* resource strings often look like "1, 0, 0, 0":
               commas -> dots, then trim trailing zero components:
               "1.0.0.0" -> "1.0.0" (keep at least major.minor) */

            for (wchar_t* c = ver; *c; ++c)
                if (*c == L',') *c = L'.';

            for (;;) {
                size_t n = wcslen(ver);
                if (n >= 4 && wcscmp(ver + n - 2, L".0") == 0) {
                    wchar_t tmp[64];
                    wcsncpy_s(tmp, ver, _TRUNCATE);
                    tmp[n - 2] = 0;

                    int dots = 0;
                    for (const wchar_t* c = tmp; *c; ++c)
                        if (*c == L'.') dots++;

                    if (dots >= 2) {
                        wcscpy_s(ver, 64, tmp);
                        continue;
                    }
                }
                break;
            }
        }
    }

    std::wstring body;
    {
        wchar_t buf[512];
        swprintf(buf, 512, S(STR_ABOUT_BODY), ver, ABOUT_URL, ABOUT_URL);
        body = buf;
    }

    /* TaskDialog makes the URL clickable (opened on click) via TDF_ENABLE_HYPERLINKS
       + the callback; MessageBox has no hyperlink support, so there the URL is
       plain text (selectable, but not clickable - it is only a fallback path). */
    TASKDIALOGCONFIG cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.cbSize = sizeof cfg;
    cfg.hwndParent = g_tray_wnd;
    cfg.hInstance = GetModuleHandleW(NULL);
    cfg.dwFlags = TDF_ENABLE_HYPERLINKS | TDF_ALLOW_DIALOG_CANCELLATION;
    cfg.pszWindowTitle = S(STR_ABOUT_TITLE);
    cfg.pszMainInstruction = L"DiscordRunner";
    cfg.pszContent = body.c_str();
    cfg.dwCommonButtons = TDCBF_OK_BUTTON;
    cfg.pszMainIcon = TD_INFORMATION_ICON;
    /* required for clickable hyperlinks: opens the URL on click */
    cfg.pfCallback = AboutTaskDialogCallback;
    cfg.lpCallbackData = (LONG_PTR)ABOUT_URL;
    int choice = 0;
    HRESULT hr = TaskDialogIndirect(&cfg, &choice, NULL, NULL);
    if (FAILED(hr)) {
        /* fallback (ancient systems without comctl32 v6): plain MessageBox */
        MessageBoxW(g_tray_wnd, body.c_str(), S(STR_ABOUT_TITLE),
                    MB_OK | MB_ICONINFORMATION);
    }
    (void)choice;
}

static LRESULT CALLBACK tray_wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == g_wm_taskbar_created) {            /* explorer restarted - restore the icon */
        if (g_nid.cbSize) Shell_NotifyIconW(NIM_ADD, &g_nid);
        return 0;
    }
    if (m == WM_TRAYICON) {
        if (lp == WM_LBUTTONUP || lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            POINT pt; GetCursorPos(&pt);
            HMENU menu = CreatePopupMenu();
            HMENU sub = CreatePopupMenu();           /* "Processes" -> submenu with the list */
            std::vector<ChainProc> procs = list_chain();
            if (procs.empty()) {
                AppendMenuW(sub, MF_STRING | MF_DISABLED, 0, S(STR_MENU_NO_PROCESSES));
            } else {
                for (const ChainProc& p : procs) {
                    std::wstring t = p.name + L" (PID " + std::to_wstring(p.pid) + L")";
                    AppendMenuW(sub, MF_STRING | MF_DISABLED | (p.seen ? MF_CHECKED : 0), 0, t.c_str());
                }
            }
            AppendMenuW(menu, MF_POPUP | MF_STRING, (UINT_PTR)sub, S(STR_MENU_PROCESSES));
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(menu, MF_OWNERDRAW | MF_DISABLED, IDM_STATUS, (LPCWSTR)&g_status);
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
            /* launching makes sense only when the tunnel is up and nothing is running yet */
            AppendMenuW(menu, MF_STRING | ((g_tunnel_up && procs.empty()) ? 0 : MF_GRAYED),
                        IDM_LAUNCH, S(STR_MENU_START));
            AppendMenuW(menu, MF_STRING, IDM_EDIT, S(STR_MENU_EDIT_CONFIG));
            AppendMenuW(menu, MF_STRING, IDM_ABOUT, S(STR_MENU_ABOUT));
            AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
            AppendMenuW(menu, MF_STRING, IDM_EXIT,  S(STR_MENU_EXIT));
            SetForegroundWindow(w);                 /* so the menu closes on a click elsewhere */
            int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                     pt.x, pt.y, 0, w, NULL);
            DestroyMenu(menu);
            if (cmd == IDM_EXIT) {
                proxy_log("Exit via tray menu\n");
                PostQuitMessage(0);
            }
            else if (cmd == IDM_LAUNCH) {
                proxy_log("Menu: launching Discord\n");
                launch_discord();
            }
            else if (cmd == IDM_EDIT) {
                edit_config();
            }
            else if (cmd == IDM_ABOUT) {
                show_about();
            }            
        }
        return 0;
    }
    if (m == WM_ALREADY_RUNNING) {   /* a second instance tried to start */
        tray_balloon(S(STR_BALLOON_ALREADY_RUNNING));
        return 0;
    }
    if (m == WM_MEASUREITEM) {
        MEASUREITEMSTRUCT* mi = (MEASUREITEMSTRUCT*)lp;
        if (mi && mi->CtlType == ODT_MENU) {
            mi->itemWidth = 260;
            mi->itemHeight = GetSystemMetrics(SM_CYMENU);
            return TRUE;
        }
    }
    if (m == WM_DRAWITEM) {
        DRAWITEMSTRUCT* di = (DRAWITEMSTRUCT*)lp;
        if (di && di->CtlType == ODT_MENU && di->itemData == (ULONG_PTR)&g_status) {
            HDC dc = di->hDC;
            FillRect(dc, &di->rcItem, (HBRUSH)GetSysColorBrush(COLOR_MENU));
            HBRUSH brush = CreateSolidBrush(g_status.kind == TUN_GREEN ? RGB(46, 160, 67) : RGB(218, 54, 51));
            HBRUSH old = (HBRUSH)SelectObject(dc, brush);
            HPEN pen = CreatePen(PS_NULL, 0, 0), open = (HPEN)SelectObject(dc, pen);
            int r = di->rcItem.bottom - di->rcItem.top - 10;
            Ellipse(dc, di->rcItem.left + 8, di->rcItem.top + 5,
                        di->rcItem.left + 8 + r, di->rcItem.top + 5 + r);
            SelectObject(dc, open); SelectObject(dc, old);
            DeleteObject(pen); DeleteObject(brush);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, GetSysColor(COLOR_MENUTEXT));
            RECT tr = di->rcItem; tr.left += 10 + r + 6;
            HFONT f = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
            HFONT of = (HFONT)SelectObject(dc, f);
            DrawTextW(dc, g_status.text, -1, &tr, DT_SINGLELINE | DT_VCENTER);
            SelectObject(dc, of);
            return TRUE;
        }
    }
    if (m == WM_CLOSE) {
        proxy_log("WM_CLOSE received (Ctrl+C or console closed)\n");
        DestroyWindow(w);
        return 0;
    }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(w, m, wp, lp);
}

static bool tray_init() {
    WNDCLASSW wc; memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = tray_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"DiscordRunnerTray";
    if (!RegisterClassW(&wc)) return false;
    g_tray_wnd = CreateWindowExW(0, wc.lpszClassName, L"DiscordRunner", 0,
                                 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);
    if (!g_tray_wnd) return false;
    memset(&g_nid, 0, sizeof g_nid);
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_tray_wnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    /* our icon from resources (app.rc -> app.ico); fall back to the system one */
    g_nid.hIcon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1));
    if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    wcscpy_s(g_nid.szTip, S(STR_TRAY_TIP));
    if (!Shell_NotifyIconW(NIM_ADD, &g_nid)) return false;
    g_wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    return true;
}

static void tray_balloon(const wchar_t* text) {
    if (!g_tray_wnd) return;
    g_nid.uFlags = NIF_INFO;
    wcsncpy_s(g_nid.szInfo, text, _TRUNCATE);
    wcscpy_s(g_nid.szInfoTitle, L"DiscordRunner");
    g_nid.dwInfoFlags = NIIF_INFO;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;   /* restore the regular flag set */
    g_nid.dwInfoFlags = 0;
}

/* Watching the Discord chain: notifications only, the tunnel is not torn down -
   the app stays in the tray until an explicit "Exit". */
static DWORD WINAPI monitor_thread(LPVOID) {
    bool seen = false, notified = false;
    int beats = 0;
    while (!g_stop) {
        bool run = chain_running();
        if (run && !seen) proxy_logw(L"%ls", S(STR_LOG_CHAIN_STARTED));
        if (!run && seen && !notified) {
            notified = true;
            proxy_logw(L"%ls", S(STR_LOG_CHAIN_GONE));
            if (g_notify)
                tray_balloon(S(STR_BALLOON_DISCORD_CLOSED));
        }
        if (run) notified = false;
        if (!run && seen) { std::lock_guard<std::mutex> l(g_seen_m); g_seen.clear(); }   /* no processes - the seen registry is not needed */
        seen = run;
        if (++beats >= 30) { proxy_logw(L"%ls", S(STR_LOG_HEARTBEAT)); beats = 0; }
        Sleep(2000);
    }
    return 0;
}

/* Fallback mode when the tray icon could not be created: console loop with auto-exit. */
static void fallback_wait() {
    const int miss_limit = 8;                    /* 8 polls x 2 s = 16 s */
    int misses = 0;
    uint64_t t0 = GetTickCount64();
    bool seen = false;
    while (!g_stop) {
        bool run = chain_running();
        if (run) {
            if (!seen) proxy_logw(L"%ls", S(STR_LOG_CHAIN_STARTED));
            seen = true; misses = 0;
        } else if (seen) {
            if (++misses >= miss_limit) {
                proxy_logw(L"%ls", S(STR_LOG_CHAIN_GONE));
                break;
            }
        } else if (GetTickCount64() - t0 > 120000) {
            proxy_logw(L"%ls", S(STR_LOG_CHAIN_GONE));
            break;
        }
        Sleep(2000);
    }
}

static void shutdown_all() {
    proxy_logw(L"\n%ls", S(STR_LOG_STOPPING));
    redir_stop();
    proxy_stop();
    if (g_single_mutex) CloseHandle(g_single_mutex);
    g_single_mutex = NULL;
    if (g_logfile) fclose(g_logfile);
    g_logfile = NULL;
}

/* Abnormal termination diagnostics: resolve symbols via the MS symbol server and write a minidump. */

struct crash_info {
    DWORD code;
    DWORD64 addr;
    DWORD tid;
    EXCEPTION_POINTERS ep;
};

static void crash_line(const char* msg) {
    fputs(msg, stderr);
    if (g_logfile) { fputs(msg, g_logfile); fflush(g_logfile); }
}

static DWORD WINAPI crash_reporter(LPVOID p) {
    crash_info* ci = (crash_info*)p;
    char line[512];
    sprintf_s(line, "CRASH: exception 0x%08lX at 0x%016llX (thread %lu)\n",
              (unsigned long)ci->code, (unsigned long long)ci->addr, (unsigned long)ci->tid);
    crash_line(line);

    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    if (SymInitializeW(proc, L"srv*C:\\symcache*https://msdl.microsoft.com/download/symbols", TRUE)) {
        SYMBOL_INFOW* si = (SYMBOL_INFOW*)calloc(1, sizeof(SYMBOL_INFOW) + 512 * sizeof(wchar_t));
        if (si) {
            si->SizeOfStruct = sizeof(SYMBOL_INFOW);
            si->MaxNameLen = 511;
            DWORD64 disp = 0;
            if (SymFromAddrW(proc, ci->addr, &disp, si)) {
                sprintf_s(line, "       function: %ls (+0x%llx)\n", si->Name,
                          (unsigned long long)disp);
            } else {
                IMAGEHLP_MODULEW64 m; memset(&m, 0, sizeof m);
                m.SizeOfStruct = sizeof m;
                if (SymGetModuleInfoW64(proc, ci->addr, &m))
                    sprintf_s(line, "       module: %ls (base 0x%llX, offset 0x%llX)\n",
                              m.ModuleName, (unsigned long long)m.BaseOfImage,
                              (unsigned long long)(ci->addr - m.BaseOfImage));
                else
                    strcpy_s(line, "       module: not found\n");
            }
            crash_line(line);
            free(si);
        }
        SymCleanup(proc);
    }

    /* minidump next to the exe (for WinDbg/Event Viewer - in addition to the text) */
    wchar_t dmp[MAX_PATH];
    if (GetModuleFileNameW(NULL, dmp, MAX_PATH)) {
        wchar_t* s = wcsrchr(dmp, L'\\');
        if (s) *s = 0;
        if (wcscat_s(dmp, L"\\DiscordRunner.dmp") == 0) {
            HANDLE f = CreateFileW(dmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
            if (f != INVALID_HANDLE_VALUE) {
                MINIDUMP_EXCEPTION_INFORMATION mei{};
                mei.ThreadId = ci->tid;
                mei.ExceptionPointers = &ci->ep;
                mei.ClientPointers = FALSE;
                MiniDumpWriteDump(proc, GetCurrentProcessId(), f, MiniDumpNormal, &mei, NULL, NULL);
                CloseHandle(f);
                crash_line("       minidump: DiscordRunner.dmp\n");
            }
        }
    }
    return 0;
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS* e) {
    crash_info ci{};
    ci.code = e->ExceptionRecord->ExceptionCode;
    ci.addr = (DWORD64)e->ExceptionRecord->ExceptionAddress;
    ci.tid = GetCurrentThreadId();
    ci.ep = *e;
    /* analyze on a separate thread: the crashing thread may lack stack */
    HANDLE t = CreateThread(NULL, 0x10000, crash_reporter, &ci, 0, NULL);
    if (t) { WaitForSingleObject(t, 15000); CloseHandle(t); }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---------- argument parsing: socks5://[user:pass@]host[:port] | host:port ---------- */

/* strict port validation: digits only, 1-65535 */
static bool parse_port(const char* text, uint16_t& out) {
    if (!*text) return false;
    for (const char* c = text; *c; c++)
        if (!isdigit((unsigned char)*c)) return false;
    long v = strtol(text, nullptr, 10);
    if (v < 1 || v > 65535) return false;
    out = (uint16_t)v;
    return true;
}

/* Parse the SOCKS5 proxy spec. Strict: digits-only port in 1-65535.
   The port omitted in the spec defaults to 1080. */
static bool parse_proxy(const char* spec, ProxyConfig& cfg, std::wstring& err) {
    std::string s = spec;
    cfg.proxy_port = 1080;   /* port omitted in the spec -> default (CLI fully replaces the config) */

    size_t sc = s.find("://");
    if (sc != std::string::npos) {
        std::string sch = s.substr(0, sc);
        for (auto& c : sch) c = (char)tolower((unsigned char)c);
        if (sch != "socks5" && sch != "socks5h") {
            err = S(STR_ERR_ONLY_SOCKS5);
            return false;
        }
        s.erase(0, sc + 3);
    }

    size_t at = s.rfind('@');
    if (at != std::string::npos) {
        std::string up = s.substr(0, at);
        s.erase(0, at + 1);
        size_t colon = up.find(':');
        if (colon == std::string::npos) cfg.proxy_user = up;
        else {
            cfg.proxy_user = up.substr(0, colon);
            cfg.proxy_pass = up.substr(colon + 1);
        }
    }

    if (!s.empty() && s[0] == '[') {
        size_t close = s.find(']');
        if (close == std::string::npos) { err = S(STR_ERR_UNCLOSED_BRACKET); return false; }
        cfg.proxy_host = s.substr(1, close - 1);
        if (close + 1 < s.size()) {
            if (s[close + 1] != ':') { err = S(STR_ERR_EXPECTED_PORT); return false; }
            if (!parse_port(s.c_str() + close + 2, cfg.proxy_port)) {
                wchar_t b[256];
                swprintf(b, 256, S(STR_ERR_PORT_INVALID), s.c_str() + close + 2);
                err = b;
                return false;
            }
        }
    } else {
        size_t colon = s.rfind(':');
        if (colon == std::string::npos) cfg.proxy_host = s;
        else {
            cfg.proxy_host = s.substr(0, colon);
            if (!parse_port(s.c_str() + colon + 1, cfg.proxy_port)) {
                wchar_t b[256];
                swprintf(b, 256, S(STR_ERR_PORT_INVALID), s.c_str() + colon + 1);
                err = b;
                return false;
            }
        }
    }

    if (cfg.proxy_host.empty()) { err = S(STR_ERR_NO_HOST); return false; }
    return true;
}

static bool resolve_proxy(ProxyConfig& cfg) {
    char port[8];
    sprintf_s(port, "%u", cfg.proxy_port);
    addrinfo hints; memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = NULL;
    if (getaddrinfo(cfg.proxy_host.c_str(), port, &hints, &res) != 0 || !res)
        return false;
    memcpy(&cfg.proxy_addr, res->ai_addr, res->ai_addrlen < sizeof(sockaddr_storage)
                                              ? res->ai_addrlen : sizeof(sockaddr_storage));
    cfg.proxy_addrlen = (int)res->ai_addrlen;
    freeaddrinfo(res);
    return true;
}

/* ---------- DiscordRunner.json ----------
   The file lives next to the exe:
   {
     "proxy": "socks5://127.0.0.1:1080",
     "listen": 7800,
     "no_udp": false,
     "notify": true,
     "launch": true,
     "lang": "en"
   }
   Priority: command line > config > built-in defaults.
   On first run (no file) it is created automatically.
---------------------------------------------- */

struct JsonSettings {
    std::string proxy;
    std::string lang;
    int  listen  = 0;
    bool no_udp  = false;
    bool notify  = true;
    bool launch  = true;
    bool has_proxy = false, has_listen = false, has_no_udp = false, has_notify = false, has_launch = false, has_lang = false;
};

static void json_skip_ws(const std::string& s, size_t& i) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) i++;
}

static bool json_string(const std::string& s, size_t& i, std::string& out) {
    if (i >= s.size() || s[i] != '"') return false;
    i++; out.clear();
    while (i < s.size()) {
        char c = s[i++];
        if (c == '"') return true;
        if (c != '\\') { out += c; continue; }
        if (i >= s.size()) return false;
        char e = s[i++];
        switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
            if (i + 4 > s.size()) return false;
            unsigned cp = (unsigned)strtoul(s.c_str() + i, nullptr, 16);
            i += 4;
            if (cp < 0x80) out += (char)cp;
            else if (cp < 0x800) {
                out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 0x3F));
            } else {
                out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 0x3F));
                out += (char)(0x80 | (cp & 0x3F));
            }
            break;
        }
        default: return false;
        }
    }
    return false;
}

static void json_skip_value(const std::string& s, size_t& i) {
    json_skip_ws(s, i);
    if (i >= s.size()) return;
    if (s[i] == '"') { std::string t; json_string(s, i, t); return; }
    if (s[i] == '{' || s[i] == '[') {
        int depth = 0;
        while (i < s.size()) {
            char c = s[i];
            if (c == '"') { std::string t; json_string(s, i, t); continue; }
            if (c == '{' || c == '[') depth++;
            else if (c == '}' || c == ']') { depth--; i++; if (depth <= 0) return; continue; }
            i++;
        }
        return;
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']') i++;
}

static bool json_load(const std::string& text, JsonSettings& out) {
    size_t i = 0;
    json_skip_ws(text, i);
    if (i >= text.size() || text[i] != '{') return false;
    i++;
    for (;;) {
        json_skip_ws(text, i);
        if (i < text.size() && text[i] == '}') return true;
        std::string key;
        if (!json_string(text, i, key)) return false;
        bool is_lang_key = key == "lang";
        json_skip_ws(text, i);
        if (i >= text.size() || text[i] != ':') return false;
        i++;
        json_skip_ws(text, i);
        if (key == "proxy") {
            out.has_proxy = json_string(text, i, out.proxy);
            if (!out.has_proxy) json_skip_value(text, i);
        } else if (key == "listen") {
            size_t b = i;
            while (i < text.size() && (isdigit((unsigned char)text[i]) || text[i] == '-')) i++;
            if (i > b) { out.listen = atoi(text.c_str() + b); out.has_listen = true; }
            else json_skip_value(text, i);
        } else if (key == "no_udp") {
            if (text.compare(i, 4, "true") == 0)  { out.no_udp = true;  out.has_no_udp = true; i += 4; }
            else if (text.compare(i, 5, "false") == 0) { out.no_udp = false; out.has_no_udp = true; i += 5; }
            else json_skip_value(text, i);
        } else if (key == "notify") {
            if (text.compare(i, 4, "true") == 0)  { out.notify = true;  out.has_notify = true; i += 4; }
            else if (text.compare(i, 5, "false") == 0) { out.notify = false; out.has_notify = true; i += 5; }
            else json_skip_value(text, i);
        } else if (is_lang_key) {
            out.has_lang = json_string(text, i, out.lang) || (json_skip_value(text, i), false);
        } else if (key == "launch") {
            if (text.compare(i, 4, "true") == 0)  { out.launch = true;  out.has_launch = true; i += 4; }
            else if (text.compare(i, 5, "false") == 0) { out.launch = false; out.has_launch = true; i += 5; }
            else json_skip_value(text, i);
        } else {
            json_skip_value(text, i);
        }
        json_skip_ws(text, i);
        if (i < text.size() && text[i] == ',') { i++; continue; }
        if (i < text.size() && text[i] == '}') return true;
        return false;
    }
}

/* Per-user data directory: %LOCALAPPDATA%\\DiscordRunner (config + log).
   Deliberately not next to the exe: the install directory (Program Files) is
   write-protected, and the app may run non-elevated (e.g. after a declined UAC). */
static std::wstring appdata_dir() {
    wchar_t p[MAX_PATH];
    if (!ExpandEnvironmentStringsW(L"%LOCALAPPDATA%", p, MAX_PATH)) return L".";
    std::wstring dir = p;
    dir += L"\\DiscordRunner";
    CreateDirectoryW(dir.c_str(), NULL);   /* no-op if it already exists */
    return dir;
}

static bool load_config_file(const std::wstring& path, JsonSettings& st) {
    FILE* f = NULL;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    std::string text;
    char buf[4096]; size_t k;
    while ((k = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, k);
    fclose(f);
    return json_load(text, st);
}

static std::string json_escape(const std::string& s) {
    std::string o;
    char b[8];
    for (char c : s) {
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if ((unsigned char)c < 0x20) { sprintf_s(b, "\\u%04X", (unsigned)(unsigned char)c); o += b; }
            else o += c;
        }
    }
    return o;
}

static std::string proxy_to_string(const ProxyConfig& cfg) {
    std::string s = "socks5://";
    if (!cfg.proxy_user.empty()) s += cfg.proxy_user + ":" + cfg.proxy_pass + "@";
    if (cfg.proxy_host.find(':') != std::string::npos) s += "[" + cfg.proxy_host + "]";
    else s += cfg.proxy_host;
    s += ":" + std::to_string(cfg.proxy_port);
    return s;
}

static bool save_config_file(const std::wstring& path, const ProxyConfig& cfg) {
    std::string proxy_val = cfg.proxy_host.empty()
        ? "\"\""
        : "\"" + json_escape(proxy_to_string(cfg)) + "\"";
    std::string j = "{\n"
        "  \"proxy\": " + proxy_val + ",\n"
        "  \"listen\": " + std::to_string(cfg.tcp_port) + ",\n"
        "  \"no_udp\": " + (cfg.no_udp ? "true" : "false") + ",\n"
        "  \"notify\": " + (cfg.notify ? "true" : "false") + ",\n"
        "  \"launch\": " + (cfg.launch ? "true" : "false") + ",\n"
        "  \"lang\": \"" + lang_get() + "\"\n"
        "}\n";
    FILE* f = NULL;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    size_t n = fwrite(j.data(), 1, j.size(), f);
    fclose(f);
    return n == j.size();
}

/* ---------- main ---------- */

/* ---------- single instance ---------- */

/* A named mutex in the global namespace: the tunnel state (adapter + routes) is
   machine-wide, so two simultaneous instances make no sense. */
static bool acquire_single_instance() {
    g_single_mutex = CreateMutexW(NULL, FALSE, L"Global\\DiscordRunner.SingleInstance");
    if (g_single_mutex)
        return GetLastError() != ERROR_ALREADY_EXISTS;
    /* cannot create the mutex (e.g. access denied) - someone else owns it */
    return GetLastError() != ERROR_ACCESS_DENIED;
}

/* Released before handing the session over to the elevated copy: the child must
   be able to acquire the mutex, otherwise it would see "already running" and exit
   while the parent is still winding down. */
static void release_single_instance_mutex() {
    if (g_single_mutex) {
        CloseHandle(g_single_mutex);
        g_single_mutex = NULL;
    }
}

/* Taken back when the elevation was declined and this instance keeps running. */
static void reacquire_single_instance_mutex() {
    if (!g_single_mutex)
        g_single_mutex = CreateMutexW(NULL, FALSE, L"Global\\DiscordRunner.SingleInstance");
}

/* ---------- scheduled task: launch without the UAC prompt ---------- */

/* Create/update the scheduled task via the Task Scheduler 2.0 COM API:
   RunLevel=HIGHEST, LogonType=INTERACTIVE_TOKEN (no UAC, no stored password).
   at_logon=false creates a demand-only task (no trigger at all). */
static bool com_create_task(const wchar_t* exe, bool at_logon, long* err) {
    bool ok = false;
    long hr = 0;
    ITaskService* svc = NULL;
    ITaskFolder* root = NULL;
    ITaskDefinition* def = NULL;
    ITaskSettings* set = NULL;
    IPrincipal* pr = NULL;
    IActionCollection* acts = NULL;
    IAction* act = NULL;
    IExecAction* ex = NULL;
    ITriggerCollection* trigs = NULL;
    ITrigger* tr = NULL;
    IRegisteredTask* reg = NULL;

    HRESULT h = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    bool coInit = SUCCEEDED(h) && h != RPC_E_CHANGED_MODE;

    do {
        hr = CoCreateInstance(CLSID_TaskScheduler, NULL, CLSCTX_INPROC_SERVER,
                              IID_ITaskService, (void**)&svc);
        if (FAILED(hr)) break;
        VARIANT vEmpty; VariantInit(&vEmpty);
        hr = svc->Connect(vEmpty, vEmpty, vEmpty, vEmpty);
        if (FAILED(hr)) break;
        BSTR bRoot = SysAllocString(L"\\");
        hr = svc->GetFolder(bRoot, &root);
        SysFreeString(bRoot);
        if (FAILED(hr)) break;
        hr = svc->NewTask(0, &def);   /* flags: 0 = default */
        if (FAILED(hr)) break;
        hr = def->get_Settings(&set);
        if (FAILED(hr)) break;
        set->put_Enabled(VARIANT_TRUE);
        set->put_AllowDemandStart(VARIANT_TRUE);          /* startable on demand */
        set->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
        set->put_StopIfGoingOnBatteries(VARIANT_FALSE);
        BSTR bLim = SysAllocString(L"PT0S");              /* no execution time limit */
        set->put_ExecutionTimeLimit(bLim);
        SysFreeString(bLim);
        hr = def->get_Principal(&pr);
        if (FAILED(hr)) break;
        pr->put_RunLevel(TASK_RUNLEVEL_HIGHEST);          /* elevated, no UAC */
        pr->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);  /* current user token */
        hr = def->get_Actions(&acts);
        if (FAILED(hr)) break;
        hr = acts->Create(TASK_ACTION_EXEC, &act);
        if (FAILED(hr)) break;
        hr = act->QueryInterface(IID_IExecAction, (void**)&ex);
        if (FAILED(hr)) break;
        BSTR bExe = SysAllocString(exe);
        hr = ex->put_Path(bExe);
        SysFreeString(bExe);
        if (FAILED(hr)) break;
        if (at_logon) {                                   /* logon trigger (optional) */
            hr = def->get_Triggers(&trigs);
            if (FAILED(hr)) break;
            hr = trigs->Create(TASK_TRIGGER_LOGON, &tr);
            if (FAILED(hr)) break;
        }
        BSTR bName = SysAllocString(L"DiscordRunner");
        VARIANT vUser, vPass, vSddl; VariantInit(&vUser); VariantInit(&vPass); VariantInit(&vSddl);
        hr = root->RegisterTaskDefinition(bName, def, TASK_CREATE_OR_UPDATE,
                                          vUser, vPass, TASK_LOGON_INTERACTIVE_TOKEN,
                                          vSddl, &reg);
        SysFreeString(bName);
        if (FAILED(hr)) break;
        ok = true;
    } while (0);

    if (reg) reg->Release();
    if (tr) tr->Release();
    if (trigs) trigs->Release();
    if (ex) ex->Release();
    if (act) act->Release();
    if (acts) acts->Release();
    if (pr) pr->Release();
    if (set) set->Release();
    if (def) def->Release();
    if (root) root->Release();
    if (svc) svc->Release();
    if (coInit) CoUninitialize();
    if (err) *err = hr;
    return ok;
}

static int run_cmd(const wchar_t* exe, const std::wstring& args) {
    STARTUPINFOW si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof pi);
    std::wstring cmdline = L"\"" + std::wstring(exe) + L"\"" + args;
    if (!CreateProcessW(exe, (LPWSTR)cmdline.c_str(), NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}


/* Re-launch self elevated (runas). Used on demand: only when the tunnel (Wintun
   adapter + routes) or the task management actually needs administrator rights.
   Returns true if the elevated copy was started (this instance should exit). */
static bool self_relaunch_elevated(int argc, char** argv, bool wait_child) {
    (void)argv;
    /* take the command line via GetCommandLineW/CommandLineToArgvW - it is the
       Unicode original, argv is only its narrow (codepage) projection */
    int wargc = 0;
    LPWSTR* wargs = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargs || wargc < 1) return false;
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) { LocalFree(wargs); return false; }
    std::wstring params;
    for (int i = 1; i < wargc; i++) {
        std::wstring a = wargs[i];
        if (!params.empty()) params += L" ";
        if (a.find_first_of(L" \t\"") == std::wstring::npos) params += a;
        else { params += L"\"" + a + L"\""; }
    }
    LocalFree(wargs);
    SHELLEXECUTEINFOW sei; memset(&sei, 0, sizeof sei);
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;   /* we need hProcess to learn the outcome */
    sei.lpVerb = L"runas";          /* triggers the UAC prompt right here */
    sei.lpFile = exe;
    sei.lpParameters = params.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) return false;   /* declined / failed */
    /* Wait for the elevated copy only when the caller needs the result
       (e.g. the NSIS uninstaller passes --no-wait). In the interactive case we
       must NOT wait: the child lives for the whole app session, and this parent
       console would stay open until it exits. */
    if (wait_child && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(sei.hProcess, &code);
        CloseHandle(sei.hProcess);
        return code == 0;
    }
    return true;
}

/* Handles --install-task / --remove-task. Returns -1 if this is not such a run. */
static int handle_task_cmd(int argc, char** argv) {
    bool install = false, remove = false, manual = false, no_wait = false;
    for (int i = 1; i < argc; i++) {
        if (!_stricmp(argv[i], "--install-task")) install = true;
        else if (!_stricmp(argv[i], "--remove-task")) remove = true;
        else if (!_stricmp(argv[i], "--task-manual")) manual = true;
        /* internal: the caller (NSIS uninstaller) waits on this process,
           so an interactive pause would hang it */
        else if (!_stricmp(argv[i], "--no-wait")) no_wait = true;
    }
    if (!install && !remove) return -1;
    open_logfile();   /* the console of a task operation may be invisible: log to file */
    if (!is_admin()) {
        /* elevate on demand: the UAC prompt appears only now.
           --no-wait (installer context): wait for the child to know the result;
           interactive launch: fire-and-forget, this console closes at once. */
        if (self_relaunch_elevated(argc, argv, no_wait)) return 0;
        fprintf(stderr, "%s\n", utf8(S(STR_TASK_NEED_ADMIN)).c_str());
        if (!no_wait) pause_if_solo_console();
        return 1;
    }
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return 1;
    if (install) {
        long hr = 0;
        if (com_create_task(exe, /*at_logon=*/!manual, &hr))
            proxy_logw(L"%ls", manual ? S(STR_TASK_INSTALLED_MANUAL)
                                      : S(STR_TASK_INSTALLED_LOGON));
        else {
            proxy_logw(L"%ls (hr 0x%08lX)", S(STR_TASK_INSTALL_FAILED), (unsigned)hr);
            return 1;
        }
    } else {
        int rc = run_cmd(L"C:\\Windows\\System32\\schtasks.exe", L" /Delete /TN DiscordRunner /F");
        if (rc == 0) proxy_logw(L"%ls", S(STR_TASK_REMOVED));
        else {
            proxy_logw(L"%ls (schtasks exit %d)", S(STR_TASK_REMOVE_FAILED), rc);
            return 1;
        }
    }
    if (!no_wait) pause_if_solo_console();
    return 0;
}

int main(int argc, char** argv) {
    install_crash_hooks();
    SetUnhandledExceptionFilter(crash_filter);
    SetConsoleOutputCP(CP_UTF8);

    /* service-like launch mode: register/unregister a scheduled task */
    int trc = handle_task_cmd(argc, argv);
    if (trc >= 0) return trc;

    ProxyConfig cfg;
    uint16_t listen_base = 7800;
    bool cli_proxy = false, keep_console = false, save_flag = false;

    /* Config (DiscordRunner.json next to the exe) - baseline values, the CLI overrides them */
    std::wstring cfg_path = appdata_dir() + L"\\DiscordRunner.json";
    bool cfg_exists = GetFileAttributesW(cfg_path.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (cfg_exists) {
        JsonSettings fs;
        if (load_config_file(cfg_path, fs)) {
            if (fs.has_proxy && !fs.proxy.empty()) {
                std::wstring err;
                if (!parse_proxy(fs.proxy.c_str(), cfg, err))
                    proxy_logw(S(STR_LOG_BAD_CONFIG_KEY), err.c_str());
            }
            if (fs.has_listen && fs.listen >= 1 && fs.listen <= 65535) listen_base = (uint16_t)fs.listen;
            if (fs.has_no_udp) cfg.no_udp = fs.no_udp;
            if (fs.has_notify) cfg.notify = fs.notify;
            if (fs.has_launch) cfg.launch = fs.launch;
            if (fs.has_lang) {
                if (!_stricmp(fs.lang.c_str(), "en") && !_stricmp(fs.lang.c_str(), "ru")) {
                    proxy_logw(S(STR_ERR_LANG_UNKNOWN), fs.lang.c_str());
                    proxy_logw(L"    -> falling back to en");
                } else lang_set(fs.lang.c_str());
            }
        } else {
            proxy_logw(L"%ls\n", S(STR_LOG_CONFIG_PARSE_FAILED));
        }
    }

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if (a[0] == '-') {
            if (!_stricmp(a, "--no-udp")) {
                cfg.no_udp = true;
            } else if (!_stricmp(a, "--verbose")) {
                cfg.verbose = true;
            } else if (!_stricmp(a, "--console")) {
                keep_console = true;
            } else if (!_stricmp(a, "--lang")) {
                if (i + 1 >= argc) {
                    fail_usage(S(STR_ERR_LANG_NO_VALUE));
                    return 2;
                }
                const char* lang = argv[++i];
                if (_stricmp(lang, "en") && _stricmp(lang, "ru")) {
                    wchar_t msg[512];
                    swprintf(msg, 512, S(STR_ERR_LANG_UNKNOWN), lang);
                    fail_usage(msg);
                    return 2;
                }
                lang_set(lang);
            } else if (!_stricmp(a, "--help") || !_stricmp(a, "-h")) {
                /* help is not an error: print to stdout and exit with code 0 */
                printf("%s\n", utf8(S(STR_USAGE)).c_str());
                pause_if_solo_console();
                return 0;
            } else if (!_stricmp(a, "--no-notify")) {
                cfg.notify = false;
            } else if (!_stricmp(a, "--no-launch")) {
                cfg.launch = false;
            } else if (!_stricmp(a, "--save")) {
                save_flag = true;
            } else if (!_stricmp(a, "--listen")) {
                if (i + 1 >= argc) {
                    fail_usage(S(STR_ERR_LISTEN_NO_VALUE));
                    return 2;
                }
                int p = atoi(argv[++i]);
                if (p < 1 || p > 65535) {
                    wchar_t msg[512];
                    swprintf(msg, 512, S(STR_ERR_LISTEN_INVALID), argv[i]);
                    fail_usage(msg);
                    return 2;
                }
                listen_base = (uint16_t)p;
            } else {
                wchar_t msg[512];
                swprintf(msg, 512, S(STR_ERR_UNKNOWN_FLAG), a);
                fail_usage(msg);
                return 2;
            }
        } else if (cli_proxy) {
            wchar_t msg[512];
            swprintf(msg, 512, S(STR_ERR_EXTRA_ARG), a);
            fail_usage(msg);
            return 2;
        } else {
            std::wstring err;
            if (!parse_proxy(a, cfg, err)) {
                std::wstring msg = S(STR_ERR_PREFIX) + err;
                fail_usage(msg.c_str());
                return 2;
            }
            cli_proxy = true;
        }
    }
    cfg.tcp_port = cfg.udp_port = listen_base;
    g_cfg_path = cfg_path;
    g_cfg = cfg;

    if (cfg.proxy_host.empty()) {
        /* do not exit: keep running in the tray without a tunnel - "Start Discord" stays disabled */
        proxy_logw(L"%ls", S(STR_LOG_NO_PROXY_SET));
        g_status = { TUN_RED, S(STR_STATE_NO_PROXY) };
    }

    /* Save settings: on first run (no file and the proxy is known) or via --save.
       Without a proxy we do not rewrite the config - to avoid wiping an existing one. */
    if (save_flag || !cfg_exists) {
        if (save_config_file(cfg_path, cfg))
            proxy_logw(S(STR_LOG_SETTINGS_SAVED), cfg_path.c_str());
        else
            proxy_logw(L"%ls\n", S(STR_LOG_CONFIG_WRITE_FAILED));
    }

    if (!init_target_dir()) {
        proxy_logw(L"%ls\n", S(STR_ERR_NO_DISCORD_DIR));
        pause_if_solo_console();
        return 1;
    }
    proxy_logw(S(STR_LOG_CONFIG_DIR), g_target_dir.c_str());

    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w) != 0) {
        proxy_logw(L"%ls\n", S(STR_WSASTARTUP_FAILED));
        pause_if_solo_console();
        return 1;
    }

    /* Resolve the proxy address BEFORE enabling the tunnel: our own traffic is dropped
       by the redirector as loop protection. */
    /* single instance: a second copy notifies the first one (balloon) and exits */
    if (!acquire_single_instance()) {
        HWND w = FindWindowW(L"DiscordRunnerTray", NULL);
        if (w) PostMessageW(w, WM_ALREADY_RUNNING, 0, 0);
        proxy_logw(L"%ls", S(STR_ALREADY_RUNNING));
        pause_if_solo_console();
        return 0;
    }

    /* Elevation on demand: --help, argument errors, duplicate launches and config
       editing never trigger UAC; the prompt appears only when the tunnel (Wintun
       adapter + routes) is actually started. */
    bool elevated = is_admin();
    if (!elevated) {
        proxy_logw(L"%ls", S(STR_ELEVATING));
        /* the mutex must be released BEFORE spawning the child, otherwise the
           elevated copy sees "already running" and exits while we are exiting */
        release_single_instance_mutex();
        if (self_relaunch_elevated(argc, argv, /*wait_child=*/false))
            return 0;   /* the elevated copy takes over from here */
        /* declined: this instance keeps running in the tray without the tunnel */
        reacquire_single_instance_mutex();
        proxy_logw(L"%ls", S(STR_ELEVATION_DECLINED));
        g_status = { TUN_RED, S(STR_STATE_NOT_RUNNING) };
    }

    bool started = elevated && !cfg.proxy_host.empty();
    if (started && !resolve_proxy(cfg)) {
        proxy_logw(S(STR_LOG_RESOLVE_FAILED), cfg.proxy_host.c_str(), cfg.proxy_port);
        g_status = { TUN_RED, S(STR_STATE_PROXY_NOT_FOUND) };
        started = false;
    }

    if (started && proxy_start(cfg) != 0) {
        proxy_logw(S(STR_LOG_PORT_BUSY), cfg.tcp_port);
        g_status = { TUN_RED, S(STR_STATE_PORT_BUSY) };
        started = false;
    }

    if (started) {
        redir_options o; memset(&o, 0, sizeof o);
        o.tcp_port = cfg.tcp_port;
        o.udp_port = cfg.no_udp ? 0 : cfg.udp_port;
        o.target_cb = target_cb;
        int rc = redir_start(&o);
        if (rc != 0) {
            proxy_logw(S(STR_LOG_TUNNEL_FAIL), rc);
            proxy_stop();
            g_status = { TUN_RED, S(STR_STATE_NOT_RUNNING) };
            started = false;
        }
    }

    if (started) {
        g_tunnel_up = true;
        g_status = { TUN_GREEN, S(STR_STATE_RUNNING) };
        proxy_logw(S(STR_LOG_TUNNEL_ACTIVE), cfg.proxy_host.c_str(), cfg.proxy_port,
               cfg.no_udp ? S(STR_LOG_NO_UDP_SUFFIX) : L"");
        proxy_logw(S(STR_LOG_RELAY_PORT), cfg.tcp_port);
    } else {
        proxy_stop();   /* clean up everything that got opened */
    }

    if (g_tunnel_up && cfg.launch) {
        if (!launch_discord()) {
            proxy_logw(L"%ls\n", S(STR_LOG_LAUNCH_FAILED));
            pause_if_solo_console();
            shutdown_all();
            return 1;
        }
    } else if (!cfg.launch) {
        proxy_logw(L"%ls\n", S(STR_LOG_AUTOLAUNCH_OFF));
    }

    g_notify = cfg.notify;
    g_verbose = cfg.verbose;
    SetConsoleCtrlHandler(ctrl_handler, TRUE);

    /* When launched with its own window (double-click/UAC) hide the console and log to a file;
       --console keeps the window visible. */
    if (console_solo() && !keep_console) {
        HWND cw = GetConsoleWindow();
        if (cw) ShowWindow(cw, SW_HIDE);
        open_logfile();
    }

    if (tray_init()) {
        if (!g_tunnel_up)
            tray_balloon(S(STR_BALLOON_NO_PROXY));
        HANDLE mt = CreateThread(NULL, 0, monitor_thread, NULL, 0, NULL);
        if (mt) CloseHandle(mt);
        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        proxy_log("Message loop ended\n");
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
    } else {
        proxy_log("Failed to create tray icon - running in console mode (exit when Discord closes)\n");
        fallback_wait();
    }

    shutdown_all();
    return 0;
}
