#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "Limelight.h"
#include "http_client.h"
#include "nv_pairing.h"
#include "video_renderer.h"
#include "audio_renderer.h"
#include "input_handler.h"
#include <psa/crypto.h>

/*
 * Moonlight client for Windows XP.
 *
 * This file owns the shell: the computer list, the application list, the
 * Settings dialog, pairing, and the stream window with its watchdog. The
 * actual decoding, audio output and input translation live in their own
 * modules.
 *
 * The UI deliberately mimics the Explorer of the era: a banner, a list view
 * and a status bar, with every action reachable from the menus or a double
 * click. There is no toolbar, because the target is a small Tablet PC screen.
 */

/* ------------------------------------------------------------------ */
/* IDs                                                                 */
/* ------------------------------------------------------------------ */

#define IDC_COMPUTER_LIST   1001
#define IDC_APP_LIST        1002
#define IDC_MAIN_STATUS     1003
#define IDC_APPS_STATUS     1004

#define IDM_FILE_OPEN       1101
#define IDM_FILE_ADD        1102
#define IDM_FILE_EDIT       1103
#define IDM_FILE_REMOVE     1104
#define IDM_FILE_CLOSECONN  1105
#define IDM_FILE_EXIT       1106
#define IDM_PAIR_NEW        1110
#define IDM_SETTINGS        1111
#define IDM_ABOUT           1112
#define IDM_VIEW_ICONS      1113
#define IDM_VIEW_LIST       1114
#define IDM_APP_START       1120
#define IDM_APP_QUIT        1121
#define IDM_STREAM_START    1130
#define IDM_STREAM_QUITAPP  1131

#define IDM_STREAM_CLOSE    1140
#define IDM_STREAM_MOUSE    1141
#define IDM_STREAM_FULL     1142

#define IDM_CTX_CHANGEICON      1150
#define IDM_CTX_CHANGEAPPICON   1151
#define IDM_CTX_CHANGEPCICON    1152

/* Toolbar buttons (XP-style flat buttons under the banner) */
#define IDM_TB_OPEN         1160
#define IDM_TB_ADD          1161
#define IDM_TB_EDIT         1162
#define IDM_TB_REMOVE       1163
#define IDM_TB_PAIR         1164
#define IDM_TB_SETTINGS     1165
#define IDM_TB_START        1166
#define IDM_TB_QUITAPP      1167
#define IDM_TB_BACK         1168

#define IDC_EDIT_NAME       1201
#define IDC_EDIT_HOST       1202
#define IDC_BTN_PICKICON    1203
#define IDC_ICON_PREVIEW    1204
#define IDC_BTN_BROWSEICON  1205

/* Settings dialog (left category list + right option panels) */
#define IDC_SET_CATEGORIES  1300
#define IDC_SET_OK          1301
#define IDC_SET_CANCEL      1302
#define IDC_SET_APPLY       1303
#define IDC_SET_HEADING     1304
#define IDC_SET_DESC        1305

#define IDC_ABOUT_TEXT      1250
#define IDC_ABOUT_OK        1251

#define IDC_COMBO_RES       1210
#define IDC_COMBO_FPS       1211
#define IDC_COMBO_BITRATE   1212
#define IDC_CHK_FULLSCREEN  1213

#define IDC_PICKER_LIST     1220
#define IDC_DLG_OK          1230
#define IDC_DLG_CANCEL      1231

/* Setting controls, grouped by category (see g_SettingControls). */
#define S_GENERAL_BASE      1400
#define S_VIDEO_BASE        1420
#define S_AUDIO_BASE        1450
#define S_INPUT_BASE        1470
#define S_NETWORK_BASE      1500
#define S_INTERFACE_BASE    1520

#define WM_USER_PAIR_DONE   (WM_USER + 101)

/* View switching (comctl32 4.71+, present in Windows XP) */
#define ML_LVM_SETVIEW      LVM_SETVIEW
#define ML_LV_VIEW_ICON     LV_VIEW_ICON
#define ML_LV_VIEW_LIST     LV_VIEW_LIST

#define MAX_COMPUTERS       64
#define MAX_ICONS           160
#define MAX_CUSTOM_ICONS    24

/* Layout metrics shared by the browser windows. */
#define BROWSER_W           780
#define BROWSER_H           560
#define BANNER_H            56
#define STATUS_H            22
#define CONTENT_MARGIN      8

/* ------------------------------------------------------------------ */
/* Data model                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char name[64];
    char host[128];
    int icon;
    /* Per-app icon overrides for this PC: "appid=icon;appid=icon;..." */
    char app_icons[1024];
} Computer;

typedef struct {
    /* Video */
    int width;
    int height;
    int fps;
    int bitrate_mbps;
    bool fullscreen;
    int video_backend;      /* 0 auto, 1 D3D9, 2 GDI */
    int idr_timeout_ms;     /* no-video time before requesting a keyframe */
    int max_reconnects;     /* 0..5 */
    bool show_stats;        /* live info in the stream window title */
    /* Audio */
    bool audio_enabled;
    int audio_backend;      /* 0 auto, 1 DirectSound, 2 WaveOut, 3 off */
    int audio_volume;       /* 0..100 */
    /* Input */
    int mouse_sensitivity;  /* 25..200 percent */
    bool gamepads_enabled;
    bool hotkeys_enabled;
    int quit_hotkey;        /* virtual key code, 0 = disabled */
    int quit_modifiers;     /* HOTKEY_MOD_* bitmask */
    int capture_hotkey;
    int capture_modifiers;
    int fullscreen_hotkey;
    int fullscreen_modifiers;
    bool pen_enabled;
    bool pen_invert;
    /* Network and logs */
    int packet_size;
    int timeout_scale;      /* 50..400 percent */
    bool log_enabled;       /* write ml-stream.log / ml-video.log */
    int log_level;          /* 0 off, 1 errors, 2 info, 3 verbose */
    /* Interface */
    int default_view;       /* LV_VIEW_ICON / LV_VIEW_LIST */
    int icon_size;          /* 32, 48, 64 */
    int accent;             /* 0 XP blue, 1 green, 2 silver */
    int font_size;          /* 8..12 points */
    bool show_statusbar;
} AppSettings;

typedef struct {
    int width;
    int height;
    int fps;
    int bitrate_kbps;
    bool fullscreen;
    int app_id;
    int packet_size;
    char host[128];
} StreamSettings;

typedef struct {
    char host[128];
    int https_port;
    char pin[8];
} PairThreadParams;

static const int g_Resolutions[][2] = {
    { 800, 600 }, { 1024, 768 }, { 1280, 720 }, { 1920, 1080 }
};
static const char* g_ResolutionNames[] = {
    "800 x 600 (SVGA)", "1024 x 768 (4:3)", "1280 x 720 (720p)", "1920 x 1080 (1080p)"
};
static const int g_FpsValues[] = { 30, 60 };
static const char* g_FpsNames[] = { "30 FPS", "60 FPS" };
static const int g_Bitrates[] = { 2, 3, 4, 5, 6, 8, 10, 12, 15, 20 };
static const char* g_BitrateNames[] = {
    "2 Mbps (WiFi slab)", "3 Mbps", "4 Mbps (recommandat)", "5 Mbps", "6 Mbps",
    "8 Mbps (LAN)", "10 Mbps (LAN)", "12 Mbps", "15 Mbps", "20 Mbps (LAN rapid)"
};
static const char* g_VideoBackendNames[] = {
    "Auto (D3D9, fallback GDI)", "Direct3D 9 (forced)", "GDI software (forced)"
};
static const char* g_IdrNames[] = {
    "500 ms", "1000 ms", "1500 ms (implicit)", "2000 ms", "3000 ms", "5000 ms"
};
static const int g_IdrValues[] = { 500, 1000, 1500, 2000, 3000, 5000 };
static const char* g_ReconnectNames[] = {
    "0 (no reconnect)", "1", "2 (implicit)", "3", "4", "5"
};
static const char* g_AudioBackendNames[] = {
    "Auto (DirectSound, fallback WaveOut)", "DirectSound", "WaveOut", "Disabled"
};
static const char* g_VolumeNames[] = {
    "Muted", "25 %", "50 %", "75 %", "100 % (implicit)"
};
static const int g_VolumeValues[] = { 0, 25, 50, 75, 100 };
static const char* g_SensitivityNames[] = {
    "50 % (slow)", "75 %", "100 % (implicit)", "125 %", "150 %", "200 % (fast)"
};
static const int g_SensitivityValues[] = { 50, 75, 100, 125, 150, 200 };
typedef struct { const char* name; int vk; } HotkeyChoice;
static const HotkeyChoice g_HotkeyChoices[] = {
    { "Disabled (no key)", 0 },
    { "A", 'A' }, { "B", 'B' }, { "C", 'C' }, { "D", 'D' }, { "E", 'E' },
    { "F", 'F' }, { "G", 'G' }, { "H", 'H' }, { "I", 'I' }, { "J", 'J' },
    { "K", 'K' }, { "L", 'L' }, { "M", 'M' }, { "N", 'N' }, { "O", 'O' },
    { "P", 'P' }, { "Q", 'Q' }, { "R", 'R' }, { "S", 'S' }, { "T", 'T' },
    { "U", 'U' }, { "V", 'V' }, { "W", 'W' }, { "X", 'X' }, { "Y", 'Y' }, { "Z", 'Z' },
    { "0", '0' }, { "1", '1' }, { "2", '2' }, { "3", '3' }, { "4", '4' },
    { "5", '5' }, { "6", '6' }, { "7", '7' }, { "8", '8' }, { "9", '9' },
    { "F1", VK_F1 }, { "F2", VK_F2 }, { "F3", VK_F3 }, { "F4", VK_F4 },
    { "F5", VK_F5 }, { "F6", VK_F6 }, { "F7", VK_F7 }, { "F8", VK_F8 },
    { "F9", VK_F9 }, { "F10", VK_F10 }, { "F11", VK_F11 }, { "F12", VK_F12 },
    { "Space", VK_SPACE }, { "Enter", VK_RETURN }, { "Escape", VK_ESCAPE },
    { "Tab", VK_TAB }, { "Backspace", VK_BACK },
    { "Insert", VK_INSERT }, { "Delete", VK_DELETE },
    { "Home", VK_HOME }, { "End", VK_END },
    { "Page Up", VK_PRIOR }, { "Page Down", VK_NEXT },
    { "Scroll Lock (recomandat)", VK_SCROLL }, { "Pause / Break", VK_PAUSE },
    { "Num Lock", VK_NUMLOCK },
    { "Up", VK_UP }, { "Down", VK_DOWN }, { "Left", VK_LEFT }, { "Right", VK_RIGHT },
    { "Numpad 0", VK_NUMPAD0 }, { "Numpad 1", VK_NUMPAD1 }, { "Numpad 2", VK_NUMPAD2 },
    { "Numpad 3", VK_NUMPAD3 }, { "Numpad 4", VK_NUMPAD4 }, { "Numpad 5", VK_NUMPAD5 },
    { "Numpad 6", VK_NUMPAD6 }, { "Numpad 7", VK_NUMPAD7 }, { "Numpad 8", VK_NUMPAD8 },
    { "Numpad 9", VK_NUMPAD9 },
    { "Numpad *", VK_MULTIPLY }, { "Numpad +", VK_ADD }, { "Numpad -", VK_SUBTRACT },
    { "Numpad .", VK_DECIMAL }, { "Numpad /", VK_DIVIDE },
    { "-", VK_OEM_MINUS }, { "=", VK_OEM_PLUS },
    { "[", VK_OEM_4 }, { "]", VK_OEM_6 }, { "\\", VK_OEM_5 },
    { ";", VK_OEM_1 }, { "'", VK_OEM_7 }, { ",", VK_OEM_COMMA },
    { ".", VK_OEM_PERIOD }, { "/", VK_OEM_2 }, { "`", VK_OEM_3 }
};

typedef struct { const char* name; int mods; } ModifierChoice;
static const ModifierChoice g_ModifierChoices[] = {
    { "None (key only - risky)", 0 },
    { "Ctrl", HOTKEY_MOD_CTRL },
    { "Alt", HOTKEY_MOD_ALT },
    { "Shift", HOTKEY_MOD_SHIFT },
    { "Ctrl + Alt", HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT },
    { "Ctrl + Shift", HOTKEY_MOD_CTRL | HOTKEY_MOD_SHIFT },
    { "Alt + Shift", HOTKEY_MOD_ALT | HOTKEY_MOD_SHIFT },
    { "Ctrl + Alt + Shift (implicit)", HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT | HOTKEY_MOD_SHIFT },
    { "Win", HOTKEY_MOD_WIN },
    { "Ctrl + Alt + Shift + Win", HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT | HOTKEY_MOD_SHIFT | HOTKEY_MOD_WIN }
};
static const char* g_PacketNames[] = {
    "256 B (WiFi instabil)", "512 B", "1024 B (implicit)", "2048 B (LAN rapid)"
};
static const int g_PacketValues[] = { 256, 512, 1024, 2048 };
static const char* g_TimeoutNames[] = {
    "50 % (rapid)", "100 % (implicit)", "150 %", "200 % (LAN slow)", "300 %"
};
static const int g_TimeoutValues[] = { 50, 100, 150, 200, 300 };
static const char* g_LogLevelNames[] = {
    "Off", "Errors only", "Info (implicit)", "Verbose"
};
static const char* g_ViewNames[] = { "Icons (desktop)", "List" };
static const int g_ViewValues[] = { LV_VIEW_ICON, LV_VIEW_LIST };
static const char* g_IconSizeNames[] = { "32 x 32", "48 x 48 (implicit)", "64 x 64" };
static const int g_IconSizeValues[] = { 32, 48, 64 };
static const char* g_AccentNames[] = {
    "Windows XP Blue", "Emerald Green", "Silver Gray"
};
static const char* g_FontSizeNames[] = { "8 pt", "9 pt (implicit)", "10 pt", "11 pt", "12 pt" };
static const int g_FontSizeValues[] = { 8, 9, 10, 11, 12 };

#define NRES  (sizeof(g_Resolutions) / sizeof(g_Resolutions[0]))
#define NFPS  (sizeof(g_FpsValues) / sizeof(g_FpsValues[0]))
#define NBIT  (sizeof(g_Bitrates) / sizeof(g_Bitrates[0]))
#define NIDR  (sizeof(g_IdrValues) / sizeof(g_IdrValues[0]))
#define NREC  (sizeof(g_ReconnectNames) / sizeof(g_ReconnectNames[0]))
#define NAUDIO (sizeof(g_AudioBackendNames) / sizeof(g_AudioBackendNames[0]))
#define NVOL  (sizeof(g_VolumeValues) / sizeof(g_VolumeValues[0]))
#define NSENS (sizeof(g_SensitivityValues) / sizeof(g_SensitivityValues[0]))
#define NHOTKEY (sizeof(g_HotkeyChoices) / sizeof(g_HotkeyChoices[0]))
#define NMOD    (sizeof(g_ModifierChoices) / sizeof(g_ModifierChoices[0]))
#define NPAK  (sizeof(g_PacketValues) / sizeof(g_PacketValues[0]))
#define NTIMEO (sizeof(g_TimeoutValues) / sizeof(g_TimeoutValues[0]))
#define NVIEW (sizeof(g_ViewValues) / sizeof(g_ViewValues[0]))
#define NISIZE (sizeof(g_IconSizeValues) / sizeof(g_IconSizeValues[0]))
#define NFSIZE (sizeof(g_FontSizeValues) / sizeof(g_FontSizeValues[0]))

static HINSTANCE g_hInstance;
static HWND g_hMainWnd = NULL;
static HWND g_hAppsWnd = NULL;
static HWND g_hComputerList = NULL;
static HWND g_hAppList = NULL;
static HWND g_hMainStatus = NULL;
static HWND g_hAppsStatus = NULL;
static HMENU g_hMainMenu = NULL;
static HMENU g_hAppsMenu = NULL;
static HMENU g_hStreamMenu = NULL;

static char g_IniPath[MAX_PATH] = {0};
static Computer g_Computers[MAX_COMPUTERS];
static int g_ComputerCount = 0;
static int g_SelectedComputer = -1;
static bool g_DebugMode = false;

static AppSettings g_Settings = {
    1280, 720, 30, 4, false,        /* video */
    0, 1500, 2, false,              /* backend, IDR timeout, reconnects, stats */
    true, 0, 100,                   /* audio */
    100, true, true, 'Q', 7, VK_SCROLL, 0, VK_RETURN, HOTKEY_MOD_ALT, true, false, /* input */
    true, 1024, 100, 2,             /* logs enabled, network + logs */
    LV_VIEW_ICON, 48, 0, 9, true    /* interface */
};
static Computer g_EditComputer;
static AppSettings g_DialogSettings;
static int g_PickerResult = 0;

static NvClientIdentity g_Ident;
static NvServerInfo g_ServerInfo;
static bool g_IsStreaming = false;
static HANDLE g_hStreamThread = NULL;
static HANDLE g_hPairThread = NULL;
static char g_StreamTitle[256] = "Moonlight XP - Stream";

/* Streaming watchdog / reconnect state */
static bool g_ConnectionStarted = false;
static bool g_ConnectionLost = false;
static bool g_UserQuit = false;
static int g_TerminatedError = 0;

#define STREAM_MAX_RECONNECTS    2
#define STREAM_STALL_IDR_MS      1500
#define STREAM_STALL_RESTART_MS  8000
#define STREAM_STATS_INTERVAL_MS 5000

static StreamSettings g_StreamSettings;
static PairThreadParams g_PairParams;
static char g_StreamLogPath[MAX_PATH] = {0};

/* System icon set */
typedef struct {
    char label[64];
    char module[MAX_PATH];   /* DLL/EXE path for ICON_MODULE, file path for ICON_FILE */
    int index;
    int kind;                /* ICON_CSIDL, ICON_MODULE, ICON_FILE */
    int csidl;
} IconDef;

#define ICON_CSIDL   0
#define ICON_MODULE  1
#define ICON_FILE    2

static IconDef g_IconDefs[MAX_ICONS];
static int g_IconCount = 0;
static HIMAGELIST g_hIconsBig = NULL;
static HIMAGELIST g_hIconsSmall = NULL;
static int g_AppIconIndex = 0;
static int g_CustomIconCount = 0;
static char g_CustomIconPaths[MAX_CUSTOM_ICONS][MAX_PATH];
static char g_CustomIconLabels[MAX_CUSTOM_ICONS][64];

/* Generic modal support */
static HWND g_hModalWnd = NULL;
static bool g_ModalDone = false;
static int g_ModalResult = 0;
static HFONT g_hXpFont = NULL;
static HFONT g_hBannerFont = NULL;
static HFONT g_hBannerSubFont = NULL;
static HFONT g_hHeadingFont = NULL;
static HFONT g_hSectionFont = NULL;
static HWND g_hMainBannerText = NULL;
static HWND g_hAppsBannerText = NULL;
static int g_SettingsCategory = 0;
static int g_StatsFrames = 0;
static int g_StatsFps = 0;
static uint32_t g_StatsRtt = 0;

static void status_set_text(HWND hwnd, const char* text);
static void status_set_part(HWND hwnd, int part, const char* text);
static void status_layout(HWND hwnd, int width);
static void draw_empty_list_hint(HDC hdc, HWND list, int kind);
static void paint_banner_dc(HDC hdc, const RECT* client, const char* title, const char* subtitle);

/* Forward declarations */
static void select_list_item(HWND list, int index);
static void show_about(HWND parent);
static void quit_host_session_silent(void);
static void apply_xp_font(HWND parent);
static void rebuild_imagelists(void);
static void apply_runtime_settings(bool iconsChanged);
static void refresh_computer_list(void);
static void refresh_app_list(void);
static void update_main_status(void);
static void update_apps_status(void);
static void set_view(HWND list, int view, HMENU menu);
static void layout_browser(HWND hwnd, HWND list, HWND status, int kind);

/* ------------------------------------------------------------------ */
/* Logging and Moonlight callbacks                                     */
/* ------------------------------------------------------------------ */

static int find_index(const int* values, int count, int value, int fallback) {
    for (int i = 0; i < count; i++) if (values[i] == value) return i;
    return fallback;
}

static int find_hotkey_index(int vk) {
    for (size_t i = 0; i < NHOTKEY; i++) if (g_HotkeyChoices[i].vk == vk) return (int)i;
    return 0;
}

static int find_modifier_index(int mods) {
    for (size_t i = 0; i < NMOD; i++) if (g_ModifierChoices[i].mods == mods) return (int)i;
    return 7; /* Ctrl + Alt + Shift */
}

static void fill_hotkey_combo(HWND combo, int vk) {
    SendMessageA(combo, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < NHOTKEY; i++) {
        SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)g_HotkeyChoices[i].name);
    }
    SendMessageA(combo, CB_SETCURSEL, find_hotkey_index(vk), 0);
}

static void fill_modifier_combo(HWND combo, int mods) {
    SendMessageA(combo, CB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < NMOD; i++) {
        SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)g_ModifierChoices[i].name);
    }
    SendMessageA(combo, CB_SETCURSEL, find_modifier_index(mods), 0);
}

static int hotkey_combo_value(HWND hwnd, int id, int fallback) {
    int idx = (int)SendMessageA(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0);
    if (idx < 0 || idx >= (int)NHOTKEY) return fallback;
    return g_HotkeyChoices[idx].vk;
}

static int modifier_combo_value(HWND hwnd, int id, int fallback) {
    int idx = (int)SendMessageA(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0);
    if (idx < 0 || idx >= (int)NMOD) return fallback;
    return g_ModifierChoices[idx].mods;
}

static void log_message(const char* format, ...) {
    char buf[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);

    if (!g_Settings.log_enabled || g_Settings.log_level == 0) return;
    if (g_Settings.log_level == 1) {
        const char* low = buf;
        bool important = strstr(low, "failed") || strstr(low, "error") ||
                         strstr(low, "terminated") || strstr(low, "Watchdog") ||
                         strstr(low, "interrupted") || strstr(low, "Stage failed") ||
                         strstr(low, "cannot") || strstr(low, "Cannot");
        if (!important) return;
    }

    OutputDebugStringA(buf);

    if (g_StreamLogPath[0]) {
        FILE* f = fopen(g_StreamLogPath, "a");
        if (f) {
            fprintf(f, "[%8lu] %s", (unsigned long)GetTickCount(), buf);
            fclose(f);
        }
    }
}

static void cl_stage_starting(int stage) {
    log_message("[Moonlight] Stage starting: %s\n", LiGetStageName(stage));
}

static void cl_stage_complete(int stage) {
    log_message("[Moonlight] Stage complete: %s\n", LiGetStageName(stage));
}

static void cl_stage_failed(int stage, int errorCode) {
    log_message("[Moonlight] Stage failed: %s (error %d)\n", LiGetStageName(stage), errorCode);
    char buf[128];
    snprintf(buf, sizeof(buf), "Stage '%s' (%d) failed (error %d)", LiGetStageName(stage), stage, errorCode);
    MessageBoxA(NULL, buf, "Stream Stage Error", MB_ICONERROR);
}

static void cl_connection_started(void) {
    g_ConnectionStarted = true;
    log_message("[Moonlight] Connection established!\n");
}

static void cl_connection_terminated(int errorCode) {
    log_message("[Moonlight] Connection terminated: %d\n", errorCode);
    g_TerminatedError = errorCode;
    g_ConnectionLost = true;
    if (g_VideoContext.hwnd) {
        PostMessage(g_VideoContext.hwnd, WM_CLOSE, 0, 0);
    }
}

static void cl_log_message(const char* format, ...) {
    char buf[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    OutputDebugStringA(buf);
}

static CONNECTION_LISTENER_CALLBACKS g_ConnCallbacks = {
    .stageStarting = cl_stage_starting,
    .stageComplete = cl_stage_complete,
    .stageFailed = cl_stage_failed,
    .connectionStarted = cl_connection_started,
    .connectionTerminated = cl_connection_terminated,
    .logMessage = cl_log_message,
};

/* ------------------------------------------------------------------ */
/* Stream window                                                       */
/* ------------------------------------------------------------------ */

static HMENU build_menu(int kind);
static void toggle_stream_fullscreen(HWND hwnd);

static LRESULT CALLBACK StreamWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    /* Disable Tablet PC press-and-hold (it turns pen taps into right-clicks). */
    if (uMsg == 0x02CC) {
        return input_handler_tablet_query();
    }

    if (input_handler_process_message(hwnd, uMsg, wParam, lParam)) {
        return 0;
    }

    switch (uMsg) {
    case WM_CREATE:
        g_hStreamMenu = build_menu(2);
        SetMenu(hwnd, g_hStreamMenu);
        CheckMenuItem(g_hStreamMenu, IDM_STREAM_MOUSE,
                      input_handler_is_captured() ? MF_CHECKED : MF_UNCHECKED);
        apply_xp_font(hwnd);
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_STREAM_CLOSE:
            g_UserQuit = true;
            g_IsStreaming = false;
            return 0;
        case IDM_STREAM_MOUSE:
            input_handler_set_capture(!input_handler_is_captured());
            CheckMenuItem(g_hStreamMenu, IDM_STREAM_MOUSE,
                          input_handler_is_captured() ? MF_CHECKED : MF_UNCHECKED);
            return 0;
        case IDM_STREAM_FULL:
            toggle_stream_fullscreen(hwnd);
            return 0;
        case IDM_STREAM_QUITAPP:
            if (g_SelectedComputer >= 0) {
                nv_quit_app(g_Computers[g_SelectedComputer].host,
                            g_ServerInfo.https_port, &g_Ident);
            }
            return 0;
        }
        return 0;

    case WM_CLOSE:
        /* A library callback also posts WM_CLOSE when the host drops us. Only
           a direct user close (X / Alt+F4) means "stop the session for good":
           tell Sunshine to close the app instead of leaving it paused. */
        if (!g_ConnectionLost) {
            log_message("[Moonlight] User closed stream window - quitting host session\n");
            quit_host_session_silent();
            g_UserQuit = true;
        }
        g_IsStreaming = false;
        return 0;

    case WM_DESTROY:
        g_VideoContext.hwnd = NULL;
        if (g_hStreamMenu) {
            DestroyMenu(g_hStreamMenu);
            g_hStreamMenu = NULL;
        }
        return 0;
    }

    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

static void toggle_stream_fullscreen(HWND hwnd) {
    bool isFullscreen = (GetWindowLong(hwnd, GWL_STYLE) & WS_POPUP) != 0;

    if (isFullscreen) {
        SetWindowLong(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 100, 100, 900, 600,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        SetWindowLong(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP, 0, 0, GetSystemMetrics(SM_CXSCREEN),
                     GetSystemMetrics(SM_CYSCREEN), SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    SetMenu(hwnd, g_hStreamMenu);
}

/* Pump messages and wait, so the window stays responsive during reconnects. */
static bool stream_wait(DWORD ms) {
    DWORD end = GetTickCount() + ms;
    while ((LONG)(end - GetTickCount()) > 0) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_UserQuit = true;
                g_IsStreaming = false;
                return false;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        if (!g_IsStreaming) return false;
        Sleep(10);
    }
    return g_IsStreaming;
}

static DWORD WINAPI StreamThreadProc(LPVOID lpParam) {
    StreamSettings* settings = (StreamSettings*)lpParam;

    timeBeginPeriod(1);

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = StreamWndProc;
    wc.hInstance = g_hInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = "MoonlightStreamWndClass";
    RegisterClassExA(&wc);

    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    int posX = 100, posY = 100;
    int winW = settings->width;
    int winH = settings->height;

    if (settings->fullscreen) {
        style = WS_POPUP | WS_VISIBLE;
        posX = 0;
        posY = 0;
        winW = GetSystemMetrics(SM_CXSCREEN);
        winH = GetSystemMetrics(SM_CYSCREEN);
    }

    HWND hwndStream = CreateWindowExA(
        0, "MoonlightStreamWndClass", g_StreamTitle,
        style, posX, posY, winW, winH,
        NULL, NULL, g_hInstance, NULL);

    if (!hwndStream) {
        MessageBoxA(g_hMainWnd, "Failed to create streaming window", "Error", MB_ICONERROR);
        g_IsStreaming = false;
        ShowWindow(g_hAppsWnd ? g_hAppsWnd : g_hMainWnd, SW_SHOW);
        timeEndPeriod(1);
        return 1;
    }

    g_VideoContext.hwnd = hwndStream;
    g_VideoContext.fullscreen = settings->fullscreen;
    g_VideoContext.quit_requested = false;

    audio_renderer_set_hwnd(hwndStream);
    input_handler_init(hwndStream);

    ShowWindow(hwndStream, SW_SHOW);
    UpdateWindow(hwndStream);

    int attempt = 0;
    bool finalFailure = false;

    g_UserQuit = false;

    for (;;) {
        g_IsStreaming = true;
        g_ConnectionStarted = false;
        g_ConnectionLost = false;
        g_TerminatedError = 0;
        g_VideoContext.quit_requested = false;

        if (attempt > 0) {
            log_message("[Moonlight] Reconnect attempt %d/%d\n", attempt, g_Settings.max_reconnects);
            if (!stream_wait(2000)) break;
        }

        char rtsp_session_url[256] = {0};
        bool launched;
        if (attempt > 0) {
            log_message("[Moonlight] Reconnect: trying resume\n");
            launched = nv_resume_app(settings->host, g_ServerInfo.https_port, &g_Ident,
                                     rtsp_session_url, sizeof(rtsp_session_url));
            if (!launched) {
                log_message("[Moonlight] Resume failed, trying launch\n");
                launched = nv_launch_app(settings->host, g_ServerInfo.https_port, &g_Ident, settings->app_id,
                                         settings->width, settings->height, settings->fps, settings->bitrate_kbps,
                                         rtsp_session_url, sizeof(rtsp_session_url));
            }
        } else {
            launched = nv_launch_app(settings->host, g_ServerInfo.https_port, &g_Ident, settings->app_id,
                                     settings->width, settings->height, settings->fps, settings->bitrate_kbps,
                                     rtsp_session_url, sizeof(rtsp_session_url));
        }

        if (!launched) {
            log_message("[Moonlight] Failed to start application on server\n");
            MessageBoxA(hwndStream, "Failed to launch application on the server.\r\n\r\n"
                                    "If an app is already running there, use \"Quit app on host\" first.",
                        "Error", MB_ICONERROR);
            break;
        }

        STREAM_CONFIGURATION streamConfig;
        LiInitializeStreamConfiguration(&streamConfig);
        streamConfig.width = settings->width;
        streamConfig.height = settings->height;
        streamConfig.fps = settings->fps;
        streamConfig.bitrate = settings->bitrate_kbps;
        streamConfig.packetSize = settings->packet_size;
        streamConfig.streamingRemotely = STREAM_CFG_AUTO;
        streamConfig.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
        streamConfig.supportedVideoFormats = VIDEO_FORMAT_H264;
        streamConfig.encryptionFlags = ENCFLG_NONE;

        memcpy(streamConfig.remoteInputAesKey, "0123456789ABCDEF", 16);

        SERVER_INFORMATION serverInfo;
        LiInitializeServerInformation(&serverInfo);
        serverInfo.address = settings->host;
        serverInfo.serverInfoAppVersion = "7.1.431.0";
        serverInfo.serverInfoGfeVersion = "3.22.0.32";
        serverInfo.rtspSessionUrl = rtsp_session_url;
        serverInfo.serverCodecModeSupport = SCM_H264;

        char stream_address[128];
        strncpy(stream_address, settings->host, sizeof(stream_address) - 1);
        stream_address[sizeof(stream_address) - 1] = '\0';
        char* port_colon = strrchr(stream_address, ':');
        if (port_colon) *port_colon = '\0';
        serverInfo.address = stream_address;

        log_message("[Moonlight] Starting stream %dx%d@%d bitrate=%dkbps packet=%d fullscreen=%d (attempt %d)\n",
                    settings->width, settings->height, settings->fps,
                    settings->bitrate_kbps, settings->packet_size,
                    settings->fullscreen ? 1 : 0, attempt + 1);

        int res = LiStartConnection(
            &serverInfo, &streamConfig, &g_ConnCallbacks,
            &g_VideoCallbacks, &g_AudioCallbacks,
            NULL, 0, NULL, 0);

        log_message("[Moonlight] LiStartConnection returned %d\n", res);

        if (res != 0) {
            log_message("[Moonlight] Stream connection failed, will retry\n");
        } else {
            int lastFrames = video_renderer_frames_decoded();
            DWORD lastFrameTick = GetTickCount();
            DWORD lastIdrTick = 0;
            DWORD lastStatsTick = GetTickCount();
            DWORD lastGamepadTick = 0;
            int statsFrames = lastFrames;

            while (g_IsStreaming) {
                /* Sleep until an input message arrives instead of always
                   burning the full 5 ms quantum. This removes several
                   milliseconds of latency from every pen sample. */
                MsgWaitForMultipleObjects(0, NULL, FALSE, 5, QS_ALLINPUT);

                MSG msg;
                while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
                    if (msg.message == WM_QUIT) {
                        g_UserQuit = true;
                        g_IsStreaming = false;
                        break;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageA(&msg);
                }
                if (!g_IsStreaming) break;

                DWORD now = GetTickCount();
                input_handler_tick_pen();
                /* XInput polling is cheap but pointless at 200 Hz. */
                if ((now - lastGamepadTick) >= 16) {
                    lastGamepadTick = now;
                    input_handler_poll_gamepads();
                }

                int frames = video_renderer_frames_decoded();

                if (!g_ConnectionStarted || frames != lastFrames) {
                    lastFrames = frames;
                    lastFrameTick = now;
                } else {
                    DWORD silent = now - lastFrameTick;

                    DWORD idrMs = (DWORD)g_Settings.idr_timeout_ms;
                    if (silent > idrMs &&
                        (lastIdrTick == 0 || (now - lastIdrTick) > idrMs)) {
                        lastIdrTick = now;
                        LiRequestIdrFrame();
                        log_message("[Moonlight] Watchdog: no video for %lums, requested IDR\n",
                                    (unsigned long)silent);
                    }

                    if (silent > STREAM_STALL_RESTART_MS) {
                        log_message("[Moonlight] Watchdog: video lost for %lums, restarting connection\n",
                                    (unsigned long)silent);
                        break;
                    }
                }

                if ((now - lastStatsTick) >= STREAM_STATS_INTERVAL_MS) {
                    uint32_t rtt = 0, variance = 0;
                    LiGetEstimatedRttInfo(&rtt, &variance);
                    log_message("[Moonlight] stats: frames=%d (+%d) rtt=%ums\n",
                                frames, frames - statsFrames, (unsigned)rtt);
                    g_StatsFrames = frames;
                    g_StatsFps = (int)((frames - statsFrames) * 1000 / (now - lastStatsTick));
                    g_StatsRtt = rtt;
                    if (g_Settings.show_stats) {
                        char liveTitle[300];
                        snprintf(liveTitle, sizeof(liveTitle),
                                 "%s  |  %d fps  |  RTT %ums  |  frames %d",
                                 g_StreamTitle, g_StatsFps, (unsigned)rtt, frames);
                        SetWindowTextA(hwndStream, liveTitle);
                    }
                    statsFrames = frames;
                    lastStatsTick = now;
                }
            }

            log_message("[Moonlight] Leaving stream loop\n");
        }

        LiStopConnection();
        g_ConnectionStarted = false;

        if (g_UserQuit) break;

        if (g_TerminatedError != 0) {
            log_message("[Moonlight] Stream ended by host/library (error %d)\n", g_TerminatedError);
        }

        if (attempt < g_Settings.max_reconnects) {
            attempt++;
            continue;
        }

        finalFailure = true;
        break;
    }

    input_handler_destroy();
    if (g_VideoContext.hwnd) {
        DestroyWindow(g_VideoContext.hwnd);
    }

    timeEndPeriod(1);
    g_IsStreaming = false;

    HWND backTo = (g_hAppsWnd && IsWindow(g_hAppsWnd)) ? g_hAppsWnd : g_hMainWnd;
    ShowWindow(backTo, SW_SHOW);
    SetForegroundWindow(backTo);

    if (finalFailure) {
        MessageBoxA(backTo,
                    "The stream stopped and could not be restored automatically.\r\n\r\n"
                    "Try a lower bitrate (2-5 Mbps) or a lower resolution in Settings.",
                    "Stream interrupted", MB_ICONWARNING);
        if (g_hAppsStatus) {
            SetWindowTextA(g_hAppsStatus, "Status: Stream interrupted. Lower the bitrate in Settings.");
        }
    } else if (!g_UserQuit) {
        if (g_hAppsStatus) SetWindowTextA(g_hAppsStatus, "Status: Stream ended.");
    } else {
        if (g_hAppsStatus) SetWindowTextA(g_hAppsStatus, "Status: Ready.");
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* INI: saved computers and settings                                   */
/* ------------------------------------------------------------------ */

static void init_ini_path(void) {
    GetModuleFileNameA(NULL, g_IniPath, sizeof(g_IniPath));
    char* slash = strrchr(g_IniPath, '\\');
    if (slash) {
        *(slash + 1) = '\0';
        strncat(g_IniPath, "moonlight.ini", sizeof(g_IniPath) - strlen(g_IniPath) - 1);
    } else {
        snprintf(g_IniPath, sizeof(g_IniPath), "moonlight.ini");
    }
}

static int find_res_index(int width, int height) {
    for (size_t i = 0; i < NRES; i++) {
        if (g_Resolutions[i][0] == width && g_Resolutions[i][1] == height) return (int)i;
    }
    return 2;
}

static int find_fps_index(int fps) {
    for (size_t i = 0; i < NFPS; i++) if (g_FpsValues[i] == fps) return (int)i;
    return 0;
}

static int find_bitrate_index(int mbps) {
    for (size_t i = 0; i < NBIT; i++) if (g_Bitrates[i] == mbps) return (int)i;
    return 2;
}

static void load_data(void) {
    memset(g_Computers, 0, sizeof(g_Computers));
    g_ComputerCount = GetPrivateProfileIntA("Computers", "Count", 0, g_IniPath);
    if (g_ComputerCount < 0) g_ComputerCount = 0;
    if (g_ComputerCount > MAX_COMPUTERS) g_ComputerCount = MAX_COMPUTERS;

    char key[32];
    for (int i = 0; i < g_ComputerCount; i++) {
        snprintf(key, sizeof(key), "Name%d", i + 1);
        GetPrivateProfileStringA("Computers", key, "", g_Computers[i].name,
                                 sizeof(g_Computers[i].name), g_IniPath);
        snprintf(key, sizeof(key), "Host%d", i + 1);
        GetPrivateProfileStringA("Computers", key, "", g_Computers[i].host,
                                 sizeof(g_Computers[i].host), g_IniPath);
        snprintf(key, sizeof(key), "Icon%d", i + 1);
        g_Computers[i].icon = GetPrivateProfileIntA("Computers", key, 0, g_IniPath);
        if (g_Computers[i].icon < 0 || g_Computers[i].icon >= g_IconCount) {
            g_Computers[i].icon = 0;
        }
        snprintf(key, sizeof(key), "AppIcons%d", i + 1);
        GetPrivateProfileStringA("Computers", key, "", g_Computers[i].app_icons,
                                 sizeof(g_Computers[i].app_icons), g_IniPath);
    }

    int r = GetPrivateProfileIntA("Settings", "Resolution", 2, g_IniPath);
    if (r < 0 || r >= (int)NRES) r = 2;
    int f = GetPrivateProfileIntA("Settings", "FpsIndex", 0, g_IniPath);
    if (f < 0 || f >= (int)NFPS) f = 0;
    int b = GetPrivateProfileIntA("Settings", "BitrateIndex", 2, g_IniPath);
    if (b < 0 || b >= (int)NBIT) b = 2;

    g_Settings.width = g_Resolutions[r][0];
    g_Settings.height = g_Resolutions[r][1];
    g_Settings.fps = g_FpsValues[f];
    g_Settings.bitrate_mbps = g_Bitrates[b];
    g_Settings.fullscreen = GetPrivateProfileIntA("Settings", "Fullscreen", 0, g_IniPath) != 0;

    /* Extended options */
    g_Settings.video_backend = GetPrivateProfileIntA("Settings", "VideoBackend", 0, g_IniPath);
    if (g_Settings.video_backend < 0 || g_Settings.video_backend > 2) g_Settings.video_backend = 0;
    g_Settings.idr_timeout_ms = GetPrivateProfileIntA("Settings", "IdrTimeout", 1500, g_IniPath);
    if (g_Settings.idr_timeout_ms < 500 || g_Settings.idr_timeout_ms > 5000) g_Settings.idr_timeout_ms = 1500;
    g_Settings.max_reconnects = GetPrivateProfileIntA("Settings", "MaxReconnects", 2, g_IniPath);
    if (g_Settings.max_reconnects < 0 || g_Settings.max_reconnects > 5) g_Settings.max_reconnects = 2;
    g_Settings.show_stats = GetPrivateProfileIntA("Settings", "ShowStats", 0, g_IniPath) != 0;

    g_Settings.audio_enabled = GetPrivateProfileIntA("Settings", "AudioEnabled", 1, g_IniPath) != 0;
    g_Settings.audio_backend = GetPrivateProfileIntA("Settings", "AudioBackend", 0, g_IniPath);
    if (g_Settings.audio_backend < 0 || g_Settings.audio_backend >= (int)NAUDIO) g_Settings.audio_backend = 0;
    g_Settings.audio_volume = GetPrivateProfileIntA("Settings", "AudioVolume", 100, g_IniPath);
    if (g_Settings.audio_volume < 0 || g_Settings.audio_volume > 100) g_Settings.audio_volume = 100;

    g_Settings.mouse_sensitivity = GetPrivateProfileIntA("Settings", "MouseSensitivity", 100, g_IniPath);
    if (g_Settings.mouse_sensitivity < 25 || g_Settings.mouse_sensitivity > 200) g_Settings.mouse_sensitivity = 100;
    g_Settings.gamepads_enabled = GetPrivateProfileIntA("Settings", "Gamepads", 1, g_IniPath) != 0;
    g_Settings.hotkeys_enabled = GetPrivateProfileIntA("Settings", "Hotkeys", 1, g_IniPath) != 0;
    g_Settings.quit_hotkey = GetPrivateProfileIntA("Settings", "QuitKey", 'Q', g_IniPath);
    g_Settings.capture_hotkey = GetPrivateProfileIntA("Settings", "CaptureKey", VK_SCROLL, g_IniPath);
    if (g_Settings.quit_hotkey < 0 || g_Settings.quit_hotkey > 255) g_Settings.quit_hotkey = 'Q';
    if (g_Settings.capture_hotkey < 0 || g_Settings.capture_hotkey > 255) g_Settings.capture_hotkey = 'Z';
    g_Settings.quit_modifiers = GetPrivateProfileIntA("Settings", "QuitModifiers", 7, g_IniPath);
    g_Settings.capture_modifiers = GetPrivateProfileIntA("Settings", "CaptureModifiers", 7, g_IniPath);
    if (g_Settings.quit_modifiers < 0 || g_Settings.quit_modifiers > 15) g_Settings.quit_modifiers = 7;
    if (g_Settings.capture_modifiers < 0 || g_Settings.capture_modifiers > 15) g_Settings.capture_modifiers = 7;
    g_Settings.fullscreen_hotkey = GetPrivateProfileIntA("Settings", "FullscreenKey", VK_RETURN, g_IniPath);
    g_Settings.fullscreen_modifiers = GetPrivateProfileIntA("Settings", "FullscreenModifiers", HOTKEY_MOD_ALT, g_IniPath);
    g_Settings.pen_enabled = GetPrivateProfileIntA("Settings", "PenEnabled", 1, g_IniPath) != 0;
    g_Settings.pen_invert = GetPrivateProfileIntA("Settings", "PenInvert", 0, g_IniPath) != 0;


    g_Settings.packet_size = GetPrivateProfileIntA("Settings", "PacketSize", 1024, g_IniPath);
    if (g_Settings.packet_size != 256 && g_Settings.packet_size != 512 &&
        g_Settings.packet_size != 1024 && g_Settings.packet_size != 2048) g_Settings.packet_size = 1024;
    g_Settings.timeout_scale = GetPrivateProfileIntA("Settings", "TimeoutScale", 100, g_IniPath);
    if (g_Settings.timeout_scale < 50 || g_Settings.timeout_scale > 300) g_Settings.timeout_scale = 100;
    g_Settings.log_level = GetPrivateProfileIntA("Settings", "LogLevel", 2, g_IniPath);
    if (g_Settings.log_level < 0 || g_Settings.log_level > 3) g_Settings.log_level = 2;
    g_Settings.log_enabled = GetPrivateProfileIntA("Settings", "LogEnabled", 1, g_IniPath) != 0;

    int v = GetPrivateProfileIntA("Settings", "DefaultView", 0, g_IniPath);
    g_Settings.default_view = (v == LV_VIEW_LIST) ? LV_VIEW_LIST : LV_VIEW_ICON;
    g_Settings.icon_size = GetPrivateProfileIntA("Settings", "IconSize", 48, g_IniPath);
    if (g_Settings.icon_size != 32 && g_Settings.icon_size != 48 && g_Settings.icon_size != 64) g_Settings.icon_size = 48;
    g_Settings.accent = GetPrivateProfileIntA("Settings", "Accent", 0, g_IniPath);
    if (g_Settings.accent < 0 || g_Settings.accent > 2) g_Settings.accent = 0;
    g_Settings.font_size = GetPrivateProfileIntA("Settings", "FontSize", 9, g_IniPath);
    if (g_Settings.font_size < 8 || g_Settings.font_size > 12) g_Settings.font_size = 9;
    g_Settings.show_statusbar = GetPrivateProfileIntA("Settings", "ShowStatusBar", 1, g_IniPath) != 0;

    g_SelectedComputer = GetPrivateProfileIntA("Computers", "Selected", -1, g_IniPath);
    if (g_SelectedComputer < 0 || g_SelectedComputer >= g_ComputerCount) g_SelectedComputer = -1;

    // Migrate the IP saved by the previous version into the new computer list.
    if (g_ComputerCount == 0) {
        char saved[128] = {0};
        GetPrivateProfileStringA("Moonlight", "ServerIP", "", saved, sizeof(saved), g_IniPath);
        if (saved[0]) {
            strncpy(g_Computers[0].host, saved, sizeof(g_Computers[0].host) - 1);
            strncpy(g_Computers[0].name, saved, sizeof(g_Computers[0].name) - 1);
            char* colon = strchr(g_Computers[0].name, ':');
            if (colon) *colon = '\0';
            g_Computers[0].icon = 0;
            g_ComputerCount = 1;
            g_SelectedComputer = 0;
        }
    }
}

static void save_data(void) {
    char buf[32];

    WritePrivateProfileStringA("Computers", NULL, NULL, g_IniPath);
    snprintf(buf, sizeof(buf), "%d", g_ComputerCount);
    WritePrivateProfileStringA("Computers", "Count", buf, g_IniPath);

    for (int i = 0; i < g_ComputerCount; i++) {
        char key[32];
        snprintf(key, sizeof(key), "Name%d", i + 1);
        WritePrivateProfileStringA("Computers", key, g_Computers[i].name, g_IniPath);
        snprintf(key, sizeof(key), "Host%d", i + 1);
        WritePrivateProfileStringA("Computers", key, g_Computers[i].host, g_IniPath);
        snprintf(key, sizeof(key), "Icon%d", i + 1);
        snprintf(buf, sizeof(buf), "%d", g_Computers[i].icon);
        WritePrivateProfileStringA("Computers", key, buf, g_IniPath);
        snprintf(key, sizeof(key), "AppIcons%d", i + 1);
        WritePrivateProfileStringA("Computers", key, g_Computers[i].app_icons, g_IniPath);
    }

    snprintf(buf, sizeof(buf), "%d", g_SelectedComputer);
    WritePrivateProfileStringA("Computers", "Selected", buf, g_IniPath);

    snprintf(buf, sizeof(buf), "%d", find_res_index(g_Settings.width, g_Settings.height));
    WritePrivateProfileStringA("Settings", "Resolution", buf, g_IniPath);
    snprintf(buf, sizeof(buf), "%d", find_fps_index(g_Settings.fps));
    WritePrivateProfileStringA("Settings", "FpsIndex", buf, g_IniPath);
    snprintf(buf, sizeof(buf), "%d", find_bitrate_index(g_Settings.bitrate_mbps));
    WritePrivateProfileStringA("Settings", "BitrateIndex", buf, g_IniPath);
    WritePrivateProfileStringA("Settings", "Fullscreen", g_Settings.fullscreen ? "1" : "0", g_IniPath);

#define WRITE_INT(key, val) do { \
    snprintf(buf, sizeof(buf), "%d", (int)(val)); \
    WritePrivateProfileStringA("Settings", key, buf, g_IniPath); \
} while (0)

    WRITE_INT("VideoBackend", g_Settings.video_backend);
    WRITE_INT("IdrTimeout", g_Settings.idr_timeout_ms);
    WRITE_INT("MaxReconnects", g_Settings.max_reconnects);
    WRITE_INT("ShowStats", g_Settings.show_stats ? 1 : 0);
    WRITE_INT("AudioEnabled", g_Settings.audio_enabled ? 1 : 0);
    WRITE_INT("AudioBackend", g_Settings.audio_backend);
    WRITE_INT("AudioVolume", g_Settings.audio_volume);
    WRITE_INT("MouseSensitivity", g_Settings.mouse_sensitivity);
    WRITE_INT("Gamepads", g_Settings.gamepads_enabled ? 1 : 0);
    WRITE_INT("Hotkeys", g_Settings.hotkeys_enabled ? 1 : 0);
    WRITE_INT("QuitKey", g_Settings.quit_hotkey);
    WRITE_INT("QuitModifiers", g_Settings.quit_modifiers);
    WRITE_INT("CaptureKey", g_Settings.capture_hotkey);
    WRITE_INT("CaptureModifiers", g_Settings.capture_modifiers);
    WRITE_INT("FullscreenKey", g_Settings.fullscreen_hotkey);
    WRITE_INT("FullscreenModifiers", g_Settings.fullscreen_modifiers);
    WRITE_INT("PenEnabled", g_Settings.pen_enabled ? 1 : 0);
    WRITE_INT("PenInvert", g_Settings.pen_invert ? 1 : 0);

    WRITE_INT("PacketSize", g_Settings.packet_size);
    WRITE_INT("TimeoutScale", g_Settings.timeout_scale);
    WRITE_INT("LogEnabled", g_Settings.log_enabled);
    WRITE_INT("LogLevel", g_Settings.log_level);
    WRITE_INT("DefaultView", g_Settings.default_view);
    WRITE_INT("IconSize", g_Settings.icon_size);
    WRITE_INT("Accent", g_Settings.accent);
    WRITE_INT("FontSize", g_Settings.font_size);
    WRITE_INT("ShowStatusBar", g_Settings.show_statusbar ? 1 : 0);
#undef WRITE_INT
}

/* ------------------------------------------------------------------ */
/* System icons                                                        */
/* ------------------------------------------------------------------ */

static void add_icon_def(const char* label, const char* module, int index, int kind, int csidl) {
    if (g_IconCount >= MAX_ICONS) return;
    IconDef* d = &g_IconDefs[g_IconCount];
    memset(d, 0, sizeof(*d));
    strncpy(d->label, label, sizeof(d->label) - 1);
    if (module) strncpy(d->module, module, sizeof(d->module) - 1);
    d->index = index;
    d->kind = kind;
    d->csidl = csidl;
    g_IconCount++;
}

/* Draw an HICON into a 32-bpp DIB at an arbitrary size, preserving alpha. */
static void debug_log(const char* fmt, ...);

static void image_list_add_scaled(HIMAGELIST himl, HICON icon, int size) {
    (void)size;
    if (!himl) return;

    HICON toAdd = icon;
    HICON owned = NULL;
    if (!toAdd) {
        owned = CopyIcon(LoadIconA(NULL, IDI_APPLICATION));
        toAdd = owned;
    }
    if (toAdd) {
        int added = ImageList_AddIcon(himl, toAdd);
        debug_log("add icon: ptr=%p added_index=%d", (void*)toAdd, added);
    }
    if (owned) DestroyIcon(owned);
}

static HICON load_def_icon(const IconDef* d, bool small) {
    HICON result = NULL;
    if (d->kind == ICON_CSIDL) {
        LPITEMIDLIST pidl = NULL;
        if (FAILED(SHGetSpecialFolderLocation(NULL, d->csidl, &pidl))) {
            /* fall through to the system default icon below */
        } else {
            SHFILEINFOA sfi;
            memset(&sfi, 0, sizeof(sfi));
            SHGetFileInfoA((LPCSTR)pidl, 0, &sfi, sizeof(sfi),
                           SHGFI_PIDL | SHGFI_ICON | (small ? SHGFI_SMALLICON : 0));
            result = sfi.hIcon;
            CoTaskMemFree(pidl);
        }
    } else if (d->module[0]) {
        const char* ext = strrchr(d->module, '.');
        bool isIconFile = ext && (_stricmp(ext, ".ico") == 0);
        if (isIconFile) {
            /* LoadImage is the reliable way to read .ico files of any size. */
            result = (HICON)LoadImageA(NULL, d->module, IMAGE_ICON, 0, 0,
                                       LR_LOADFROMFILE | LR_DEFAULTSIZE);
        } else {
            HICON big = NULL, sm = NULL;
            if (ExtractIconExA(d->module, d->index, &big, &sm, 1) >= 1) {
                result = small ? sm : big;
                if (result == sm && big) DestroyIcon(big);
                if (result == big && sm) DestroyIcon(sm);
            } else {
                if (big) DestroyIcon(big);
                if (sm) DestroyIcon(sm);
                /* Some modules expose only a single icon resource. */
                HICON single = ExtractIconA(GetModuleHandleA(NULL), d->module, d->index);
                if (single && single != (HICON)1) result = single;
            }
        }
    }

    if (!result) {
        HICON sys = LoadIconA(NULL, IDI_APPLICATION);
        if (sys) result = CopyIcon(sys);
    }
    return result;
}

static void debug_mode_init(void) {
    char buf[16];
    if (GetEnvironmentVariableA("MOONLIGHT_DEBUG", buf, sizeof(buf)) > 0) {
        g_DebugMode = true;
        return;
    }
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char* slash = strrchr(path, '\\');
    if (slash) *(slash + 1) = '\0';
    strncat(path, "moonlight.debug", sizeof(path) - strlen(path) - 1);
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) g_DebugMode = true;
}

static void debug_log(const char* fmt, ...) {
    if (!g_DebugMode) return;
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof(path));
    char* slash = strrchr(path, '\\');
    if (slash) *(slash + 1) = '\0';
    strncat(path, "moonlight-debug.log", sizeof(path) - strlen(path) - 1);
    FILE* f = fopen(path, "a");
    if (!f) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(f, fmt, args);
    va_end(args);
    fputc('\n', f);
    fclose(f);
}

static void debug_dump_image(int index, const char* tag) {
    if (!g_DebugMode || !g_hIconsBig) return;
    HICON icon = ImageList_GetIcon(g_hIconsBig, index, ILD_TRANSPARENT);
    int size = g_Settings.icon_size > 0 ? g_Settings.icon_size : 32;
    HDC screen = GetDC(NULL);
    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    HBITMAP hbm = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    if (hbm && bits) {
        memset(bits, 0, (size_t)size * size * 4);
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP old = (HBITMAP)SelectObject(mem, hbm);
        ImageList_Draw(g_hIconsBig, index, mem, 0, 0, ILD_TRANSPARENT);
        SelectObject(mem, old);
        DeleteDC(mem);

        /* Save as 32-bit BMP for later inspection. */
        char path[MAX_PATH];
        GetModuleFileNameA(NULL, path, sizeof(path));
        char* slash = strrchr(path, '\\');
        if (slash) *(slash + 1) = '\0';
        char name[128];
        snprintf(name, sizeof(name), "moonlight-debug-img-%s-%d.bmp", tag, index);
        strncat(path, name, sizeof(path) - strlen(path) - 1);
        FILE* f = fopen(path, "wb");
        if (f) {
            BITMAPFILEHEADER bfh;
            memset(&bfh, 0, sizeof(bfh));
            bfh.bfType = 0x4D42;
            bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
            bfh.bfSize = bfh.bfOffBits + (DWORD)size * size * 4;
            fwrite(&bfh, sizeof(bfh), 1, f);
            fwrite(&bi.bmiHeader, sizeof(bi.bmiHeader), 1, f);
            fwrite(bits, (size_t)size * size * 4, 1, f);
            fclose(f);
        }
    }
    if (hbm) DeleteObject(hbm);
    ReleaseDC(NULL, screen);
    if (icon) DestroyIcon(icon);
    debug_log("dump image: himl=%p idx=%d tag=%s icon=%p", (void*)g_hIconsBig, index, tag, (void*)icon);
}

static void rebuild_imagelists(void) {
    if (g_hIconsBig) ImageList_Destroy(g_hIconsBig);
    if (g_hIconsSmall) ImageList_Destroy(g_hIconsSmall);
    g_hIconsBig = ImageList_Create(g_Settings.icon_size, g_Settings.icon_size,
                                   ILC_COLOR32, MAX_ICONS, 16);
    g_hIconsSmall = ImageList_Create(16, 16, ILC_COLOR32, MAX_ICONS, 16);

    for (int i = 0; i < g_IconCount; i++) {
        HICON big = load_def_icon(&g_IconDefs[i], false);
        HICON small = load_def_icon(&g_IconDefs[i], true);
        image_list_add_scaled(g_hIconsBig, big, g_Settings.icon_size);
        image_list_add_scaled(g_hIconsSmall, small, 16);
        if (big) DestroyIcon(big);
        if (small) DestroyIcon(small);
    }

    debug_log("rebuild: size=%d count=%d imagelist=%d",
              g_Settings.icon_size, g_IconCount, ImageList_GetImageCount(g_hIconsBig));
    if (g_DebugMode) {
        debug_dump_image(0, "rebuild");
        if (g_IconCount > 5) debug_dump_image(5, "rebuild");
    }

    if (g_hComputerList && IsWindow(g_hComputerList)) {
        SendMessageA(g_hComputerList, LVM_SETIMAGELIST, LVSIL_NORMAL, (LPARAM)g_hIconsBig);
        SendMessageA(g_hComputerList, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)g_hIconsSmall);
        refresh_computer_list();
    }
    if (g_hAppList && IsWindow(g_hAppList)) {
        SendMessageA(g_hAppList, LVM_SETIMAGELIST, LVSIL_NORMAL, (LPARAM)g_hIconsBig);
        SendMessageA(g_hAppList, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)g_hIconsSmall);
        refresh_app_list();
    }
}

static void init_icons(void) {
    g_IconCount = 0;

    add_icon_def("My Computer", NULL, 0, ICON_CSIDL, CSIDL_DRIVES);
    add_icon_def("Network Places", NULL, 0, ICON_CSIDL, CSIDL_NETWORK);
    add_icon_def("Recycle Bin", NULL, 0, ICON_CSIDL, CSIDL_BITBUCKET);
    add_icon_def("Control Panel", NULL, 0, ICON_CSIDL, CSIDL_CONTROLS);
    add_icon_def("Printers", NULL, 0, ICON_CSIDL, CSIDL_PRINTERS);
    add_icon_def("My Documents", NULL, 0, ICON_CSIDL, CSIDL_PERSONAL);
    add_icon_def("Desktop", NULL, 0, ICON_CSIDL, CSIDL_DESKTOP);
    add_icon_def("Favorites", NULL, 0, ICON_CSIDL, CSIDL_FAVORITES);
    add_icon_def("Start Menu", NULL, 0, ICON_CSIDL, CSIDL_STARTMENU);
    add_icon_def("Fonts", NULL, 0, ICON_CSIDL, CSIDL_FONTS);

    char sysdir[MAX_PATH];
    GetSystemDirectoryA(sysdir, sizeof(sysdir));
    char shell32[MAX_PATH];
    snprintf(shell32, sizeof(shell32), "%s\\shell32.dll", sysdir);

    for (int i = 0; i < 40 && g_IconCount < MAX_ICONS; i++) {
        char label[64];
        snprintf(label, sizeof(label), "Windows icon %02d", i + 1);
        add_icon_def(label, shell32, i, ICON_MODULE, 0);
    }

    char notepad[MAX_PATH];
    snprintf(notepad, sizeof(notepad), "%s\\notepad.exe", sysdir);
    g_AppIconIndex = g_IconCount;
    add_icon_def("Application", notepad, 0, ICON_FILE, 0);

    for (int i = 0; i < g_CustomIconCount; i++) {
        add_icon_def(g_CustomIconLabels[i], g_CustomIconPaths[i], 0, ICON_FILE, 0);
    }

    rebuild_imagelists();
}

static void load_custom_icons(void) {
    g_CustomIconCount = 0;
    int count = GetPrivateProfileIntA("CustomIcons", "Count", 0, g_IniPath);
    if (count < 0) count = 0;
    if (count > MAX_CUSTOM_ICONS) count = MAX_CUSTOM_ICONS;
    char key[32];
    for (int i = 0; i < count; i++) {
        char path[MAX_PATH];
        char label[64];
        snprintf(key, sizeof(key), "Path%d", i + 1);
        GetPrivateProfileStringA("CustomIcons", key, "", path, MAX_PATH, g_IniPath);
        snprintf(key, sizeof(key), "Label%d", i + 1);
        GetPrivateProfileStringA("CustomIcons", key, "", label, 64, g_IniPath);
        if (path[0] && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
            strncpy(g_CustomIconPaths[g_CustomIconCount], path, MAX_PATH - 1);
            strncpy(g_CustomIconLabels[g_CustomIconCount], label, 63);
            g_CustomIconCount++;
        }
    }
}

static void save_custom_icons(void) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", g_CustomIconCount);
    WritePrivateProfileStringA("CustomIcons", "Count", buf, g_IniPath);
    char key[32];
    for (int i = 0; i < g_CustomIconCount; i++) {
        snprintf(key, sizeof(key), "Path%d", i + 1);
        WritePrivateProfileStringA("CustomIcons", key, g_CustomIconPaths[i], g_IniPath);
        snprintf(key, sizeof(key), "Label%d", i + 1);
        WritePrivateProfileStringA("CustomIcons", key, g_CustomIconLabels[i], g_IniPath);
    }
}

/* Browse for a .ico/.exe, copy it next to the EXE and add it to the palette. */
static int browse_custom_icon(HWND parent) {
    char file[MAX_PATH] = {0};
    OPENFILENAMEA ofn;
    memset(&ofn, 0, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = parent;
    ofn.lpstrFilter = "Icon files (*.ico)\0*.ico\0"
                      "Executables (*.exe;*.dll)\0*.exe;*.dll\0"
                      "All files (*.*)\0*.*\0\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = "Choose a Windows icon (.ico or .exe)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER | OFN_HIDEREADONLY;
    if (!GetOpenFileNameA(&ofn)) return -1;
    if (g_CustomIconCount >= MAX_CUSTOM_ICONS || g_IconCount >= MAX_ICONS) {
        MessageBoxA(parent, "Too many custom icons. Remove some files from the icons folder first.",
                    "Moonlight XP", MB_ICONWARNING);
        return -1;
    }

    char dir[MAX_PATH];
    GetModuleFileNameA(NULL, dir, sizeof(dir));
    char* slash = strrchr(dir, '\\');
    if (slash) *(slash + 1) = '\0';
    strncat(dir, "icons", sizeof(dir) - strlen(dir) - 1);
    CreateDirectoryA(dir, NULL);

    const char* ext = strrchr(file, '.');
    if (!ext) ext = ".ico";
    char target[MAX_PATH];
    snprintf(target, sizeof(target), "%s\\custom%02d%s", dir, g_CustomIconCount + 1, ext);
    if (!CopyFileA(file, target, FALSE)) {
        MessageBoxA(parent, "Could not copy the icon into the application folder.",
                    "Moonlight XP", MB_ICONERROR);
        return -1;
    }

    const char* base = strrchr(file, '\\');
    base = base ? base + 1 : file;
    strncpy(g_CustomIconPaths[g_CustomIconCount], target, MAX_PATH - 1);
    strncpy(g_CustomIconLabels[g_CustomIconCount], base, 63);
    g_CustomIconCount++;

    add_icon_def(g_CustomIconLabels[g_CustomIconCount - 1],
                 g_CustomIconPaths[g_CustomIconCount - 1], 0, ICON_FILE, 0);
    rebuild_imagelists();
    save_custom_icons();
    return g_IconCount - 1;
}

static int clamp_icon(int index) {
    if (index < 0 || index >= g_IconCount) return 0;
    return index;
}

/* ------------------------------------------------------------------ */
/* XP look: use the system's message font (Tahoma 8 on XP)             */
/* ------------------------------------------------------------------ */

static BOOL CALLBACK SetChildFont(HWND hwndChild, LPARAM lParam) {
    SendMessageA(hwndChild, WM_SETFONT, (WPARAM)lParam, TRUE);
    return TRUE;
}

static HFONT make_font(int points, bool bold) {
    HDC dc = GetDC(NULL);
    int px = -MulDiv(points, GetDeviceCaps(dc, LOGPIXELSY), 72);
    ReleaseDC(NULL, dc);
    return CreateFontA(px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL,
                       0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, "Tahoma");
}

static void ensure_fonts(void) {
    if (g_hXpFont) DeleteObject(g_hXpFont);
    if (g_hBannerFont) DeleteObject(g_hBannerFont);
    if (g_hBannerSubFont) DeleteObject(g_hBannerSubFont);
    if (g_hHeadingFont) DeleteObject(g_hHeadingFont);
    if (g_hSectionFont) DeleteObject(g_hSectionFont);
    g_hXpFont = make_font(g_Settings.font_size, false);
    g_hBannerFont = make_font(13, true);
    g_hBannerSubFont = make_font(9, false);
    g_hHeadingFont = make_font(g_Settings.font_size + 2, true);
    g_hSectionFont = make_font(g_Settings.font_size, true);
}

static void apply_xp_font(HWND parent) {
    if (!g_hXpFont) ensure_fonts();
    if (g_hXpFont && parent) EnumChildWindows(parent, SetChildFont, (LPARAM)g_hXpFont);
}

/* 2004-style header colours. */
static void accent_colors(COLORREF* top, COLORREF* bottom, COLORREF* line) {
    switch (g_Settings.accent) {
    case 1: /* Emerald */
        *top = RGB(12, 84, 58); *bottom = RGB(72, 162, 108); *line = RGB(16, 104, 70); break;
    case 2: /* Silver */
        *top = RGB(84, 90, 102); *bottom = RGB(176, 181, 191); *line = RGB(96, 102, 114); break;
    default: /* XP Luna blue */
        *top = RGB(8, 54, 118); *bottom = RGB(66, 146, 216); *line = RGB(12, 78, 152); break;
    }
}

static COLORREF gradient_color(COLORREF top, COLORREF bottom, int y, int height) {
    if (height < 1) height = 1;
    if (y < 0) y = 0;
    if (y > height) y = height;
    return RGB(
        (int)GetRValue(top) + ((int)GetRValue(bottom) - (int)GetRValue(top)) * y / height,
        (int)GetGValue(top) + ((int)GetGValue(bottom) - (int)GetGValue(top)) * y / height,
        (int)GetBValue(top) + ((int)GetBValue(bottom) - (int)GetBValue(top)) * y / height);
}

static COLORREF blend_color(COLORREF base, COLORREF over, int amount) {
    if (amount < 0) amount = 0;
    if (amount > 100) amount = 100;
    return RGB(
        (int)GetRValue(base) + ((int)GetRValue(over) - (int)GetRValue(base)) * amount / 100,
        (int)GetGValue(base) + ((int)GetGValue(over) - (int)GetGValue(base)) * amount / 100,
        (int)GetBValue(base) + ((int)GetBValue(over) - (int)GetBValue(base)) * amount / 100);
}

/* One header renderer used by the browser windows, Settings and About. */
static void paint_banner_dc(HDC hdc, const RECT* client, const char* title, const char* subtitle) {
    COLORREF top, bottom, line;
    accent_colors(&top, &bottom, &line);
    int height = BANNER_H;

    for (int y = 0; y < height; y++) {
        COLORREF rowColor = gradient_color(top, bottom, y, height);
        /* Soft gloss over the upper half, like the Luna title bars. */
        if (y < height * 3 / 5) {
            int strength = (height * 3 / 5 - y) * 34 / (height * 3 / 5);
            rowColor = blend_color(rowColor, RGB(255, 255, 255), strength);
        }
        RECT row = { client->left, client->top + y, client->right, client->top + y + 1 };
        HBRUSH br = CreateSolidBrush(rowColor);
        FillRect(hdc, &row, br);
        DeleteObject(br);
    }

    RECT separator = { client->left, client->top + height - 2, client->right, client->top + height };
    HBRUSH sep = CreateSolidBrush(line);
    FillRect(hdc, &separator, sep);
    DeleteObject(sep);

    int cx = client->left + 31;
    int cy = client->top + height / 2;
    int radius = 17;
    HBRUSH badge = CreateSolidBrush(RGB(244, 250, 255));
    HPEN badgePen = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
    HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, badge);
    HPEN oldPen = (HPEN)SelectObject(hdc, badgePen);
    Ellipse(hdc, cx - radius, cy - radius, cx + radius, cy + radius);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(badge);
    DeleteObject(badgePen);

    /* Crescent: cut a circle from the pale badge using the local gradient. */
    COLORREF cutColor = gradient_color(top, bottom, cy - client->top, height);
    HBRUSH cut = CreateSolidBrush(cutColor);
    HPEN cutPen = CreatePen(PS_SOLID, 1, cutColor);
    oldBrush = (HBRUSH)SelectObject(hdc, cut);
    oldPen = (HPEN)SelectObject(hdc, cutPen);
    Ellipse(hdc, cx - radius + 5, cy - radius - 4, cx + radius + 5, cy + radius - 4);
    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(cut);
    DeleteObject(cutPen);

    SetBkMode(hdc, TRANSPARENT);
    HFONT old = (HFONT)SelectObject(hdc, g_hBannerFont ? g_hBannerFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(255, 255, 255));
    RECT text = { client->left + 58, client->top + 2, client->right - 150, client->top + 32 };
    DrawTextA(hdc, title, -1, &text, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    SelectObject(hdc, g_hBannerSubFont ? g_hBannerSubFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(222, 236, 252));
    RECT sub = { client->left + 59, client->top + 29, client->right - 150, client->top + 51 };
    DrawTextA(hdc, subtitle, -1, &sub, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    RECT tag = { client->right - 138, client->top + 14, client->right - 14, client->top + 38 };
    SetTextColor(hdc, RGB(226, 239, 253));
    DrawTextA(hdc, "Windows XP SP3", -1, &tag, DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    SelectObject(hdc, old);
}

static void paint_banner(HWND hwnd, const char* title, const char* subtitle) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    HDC hdc = GetDC(hwnd);
    paint_banner_dc(hdc, &rc, title, subtitle);
    ReleaseDC(hwnd, hdc);
}

static HWND create_status_bar(HWND parent, int id) {
    HWND bar = CreateWindowExA(0, STATUSCLASSNAMEA, "",
        WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP, 0, 0, 0, 0,
        parent, (HMENU)(UINT_PTR)id, g_hInstance, NULL);
    if (bar) SendMessageA(bar, WM_SETFONT, (WPARAM)g_hXpFont, TRUE);
    return bar;
}

static void status_set_text(HWND hwnd, const char* text) {
    if (!hwnd) return;
    SendMessageA(hwnd, SB_SETTEXT, 0, (LPARAM)text);
}

static void status_set_part(HWND hwnd, int part, const char* text) {
    if (!hwnd) return;
    SendMessageA(hwnd, SB_SETTEXT, (WPARAM)part, (LPARAM)text);
}

static void status_layout(HWND hwnd, int width) {
    if (!hwnd) return;
    int parts[3];
    parts[2] = width - 8;
    parts[1] = parts[2] - 170;
    parts[0] = parts[1] - 130;
    if (parts[0] < 80) parts[0] = 80;
    if (parts[1] <= parts[0]) parts[1] = parts[0] + 60;
    SendMessageA(hwnd, SB_SETPARTS, 3, (LPARAM)parts);
}

/* Painted in the ListView's post-paint pass so empty lists still explain
   themselves without an extra control stealing the mouse. */
static void draw_empty_list_hint(HDC hdc, HWND list, int kind) {
    if (!hdc || !list) return;
    RECT rc;
    GetClientRect(list, &rc);
    if (rc.right <= 40 || rc.bottom <= 80) return;

    int centerX = (rc.left + rc.right) / 2;
    if (g_hIconsBig) {
        int iconW = 48, iconH = 48;
        ImageList_GetIconSize(g_hIconsBig, &iconW, &iconH);
        ImageList_Draw(g_hIconsBig, 0, hdc, centerX - iconW / 2,
                       (rc.top + rc.bottom) / 2 - 92, ILD_TRANSPARENT);
    }

    SetBkMode(hdc, TRANSPARENT);
    HFONT old = (HFONT)SelectObject(hdc, g_hHeadingFont ? g_hHeadingFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(104, 116, 136));
    const char* title = kind == 0 ? "No computers yet" : "No applications found";
    RECT tr = { rc.left + 24, (rc.top + rc.bottom) / 2 - 40, rc.right - 24, (rc.top + rc.bottom) / 2 - 4 };
    DrawTextA(hdc, title, -1, &tr, DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    SelectObject(hdc, g_hXpFont ? g_hXpFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(132, 142, 158));
    const char* hint = kind == 0
        ? "Use File > Add Computer to add the PC running Sunshine,\r\nthen double-click it to connect."
        : "The host returned an empty application list.\r\nCheck the Applications tab in Sunshine.";
    RECT hr = { rc.left + 40, (rc.top + rc.bottom) / 2, rc.right - 40, (rc.top + rc.bottom) / 2 + 66 };
    DrawTextA(hdc, hint, -1, &hr, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(hdc, old);
}

static void layout_browser(HWND hwnd, HWND list, HWND status, int kind) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right;
    int h = rc.bottom;
    int statusY = g_Settings.show_statusbar ? h - STATUS_H : h;

    if (status && IsWindow(status)) {
        ShowWindow(status, g_Settings.show_statusbar ? SW_SHOW : SW_HIDE);
        if (g_Settings.show_statusbar) {
            SetWindowPos(status, NULL, 0, statusY, w, STATUS_H, SWP_NOZORDER);
            status_layout(status, w);
            /* Parts must exist before SB_SETTEXT can fill them. */
            if (kind == 0) update_main_status();
            else update_apps_status();
        }
    }

    /* Clean layout: the list is the only content child. Actions stay in the
       menus, double-click and the context menu. */
    int top = BANNER_H + CONTENT_MARGIN;
    int bottom = statusY - CONTENT_MARGIN;
    if (list && IsWindow(list)) {
        SetWindowPos(list, NULL, CONTENT_MARGIN, top, w - CONTENT_MARGIN * 2,
                     bottom - top, SWP_NOZORDER);
    }
    InvalidateRect(hwnd, NULL, FALSE);
}

static void create_toolbar(HWND parent, int kind) {
    static const int mainIds[] = { IDM_TB_OPEN, IDM_TB_ADD, IDM_TB_EDIT,
                                   IDM_TB_REMOVE, IDM_TB_PAIR, IDM_TB_SETTINGS };
    static const char* mainLabels[] = { "Open", "Add PC", "Rename", "Remove", "Pair", "Settings" };
    static const int appsIds[] = { IDM_TB_START, IDM_TB_QUITAPP, IDM_TB_PAIR,
                                   IDM_TB_SETTINGS, IDM_TB_BACK };
    static const char* appsLabels[] = { "Stream", "Quit App", "Pair", "Settings", "Back" };

    int n = kind == 0 ? (int)(sizeof(mainIds) / sizeof(mainIds[0]))
                      : (int)(sizeof(appsIds) / sizeof(appsIds[0]));
    const int* ids = kind == 0 ? mainIds : appsIds;
    const char* const* labels = kind == 0 ? mainLabels : appsLabels;

    for (int i = 0; i < n; i++) {
        HWND b = CreateWindowA("BUTTON", labels[i],
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_FLAT,
                               8 + i * 92, BANNER_H + 6, 86, 24, parent,
                               (HMENU)(UINT_PTR)ids[i], g_hInstance, NULL);
        SendMessageA(b, WM_SETFONT, (WPARAM)g_hXpFont, TRUE);
    }
}

static void apply_runtime_settings(bool iconsChanged) {
    ensure_fonts();
    apply_xp_font(g_hMainWnd);
    apply_xp_font(g_hAppsWnd);
    if (iconsChanged) {
        rebuild_imagelists();
        if (g_hMainWnd && IsWindow(g_hMainWnd)) {
            set_view(g_hComputerList, g_Settings.default_view, g_hMainMenu);
            layout_browser(g_hMainWnd, g_hComputerList, g_hMainStatus, 0);
            InvalidateRect(g_hMainWnd, NULL, TRUE);
        }
        if (g_hAppsWnd && IsWindow(g_hAppsWnd)) {
            set_view(g_hAppList, g_Settings.default_view, g_hAppsMenu);
            layout_browser(g_hAppsWnd, g_hAppList, g_hAppsStatus, 1);
            InvalidateRect(g_hAppsWnd, NULL, TRUE);
        }
    }
    video_renderer_set_backend(g_Settings.video_backend);
    video_renderer_set_logging(g_Settings.log_enabled && g_Settings.log_level >= 2);
    audio_renderer_set_enabled(g_Settings.audio_enabled && g_Settings.audio_backend != AUDIO_PREF_NONE);
    audio_renderer_set_backend(g_Settings.audio_backend);
    audio_renderer_set_volume(g_Settings.audio_volume);
    input_handler_set_mouse_sensitivity(g_Settings.mouse_sensitivity);
    input_handler_set_gamepads_enabled(g_Settings.gamepads_enabled);
    input_handler_set_hotkeys(g_Settings.hotkeys_enabled,
                              g_Settings.quit_hotkey, g_Settings.quit_modifiers,
                              g_Settings.capture_hotkey, g_Settings.capture_modifiers);
    input_handler_set_fullscreen_hotkey(g_Settings.fullscreen_hotkey, g_Settings.fullscreen_modifiers);
    input_handler_set_pen_enabled(g_Settings.pen_enabled);
    input_handler_set_pen_invert(g_Settings.pen_invert);
    http_client_set_timeout_scale(g_Settings.timeout_scale);
    update_main_status();
    update_apps_status();
}

/* ------------------------------------------------------------------ */
/* Per-app icon overrides                                              */
/* ------------------------------------------------------------------ */

static int get_app_icon_override(int app_id) {
    if (g_SelectedComputer < 0) return g_AppIconIndex;
    const char* p = g_Computers[g_SelectedComputer].app_icons;
    while (p && *p) {
        int id = -1, idx = -1;
        if (sscanf(p, "%d=%d", &id, &idx) == 2 && id == app_id) {
            return clamp_icon(idx);
        }
        p = strchr(p, ';');
        if (p) p++;
    }
    return g_AppIconIndex;
}

static void set_app_icon_override(int app_id, int icon) {
    if (g_SelectedComputer < 0) return;
    char out[1024] = {0};
    size_t used = 0;
    const char* p = g_Computers[g_SelectedComputer].app_icons;

    while (p && *p) {
        int id = -1, idx = -1;
        const char* next = strchr(p, ';');
        size_t len = next ? (size_t)(next - p) : strlen(p);
        if (sscanf(p, "%d=%d", &id, &idx) == 2 && id != app_id) {
            if (used + len + 2 < sizeof(out)) {
                if (used) out[used++] = ';';
                memcpy(out + used, p, len);
                used += len;
                out[used] = '\0';
            }
        }
        if (!next) break;
        p = next + 1;
    }

    char add[64];
    snprintf(add, sizeof(add), "%s%d=%d", used ? ";" : "", app_id, icon);
    if (used + strlen(add) < sizeof(out)) {
        strcat(out, add);
    }
    strncpy(g_Computers[g_SelectedComputer].app_icons, out,
            sizeof(g_Computers[g_SelectedComputer].app_icons) - 1);
    g_Computers[g_SelectedComputer].app_icons[sizeof(g_Computers[g_SelectedComputer].app_icons) - 1] = '\0';
    save_data();
}

/* ------------------------------------------------------------------ */
/* Modal helper                                                        */
/* ------------------------------------------------------------------ */

static void workarea_center(int w, int h, int* x, int* y) {
    RECT work;
    if (!SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0)) {
        work.left = work.top = 0;
        work.right = GetSystemMetrics(SM_CXSCREEN);
        work.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    *x = work.left + (work.right - work.left - w) / 2;
    *y = work.top + (work.bottom - work.top - h) / 2;
    if (*x < work.left) *x = work.left;
    if (*y < work.top) *y = work.top;
}

static HWND create_centered_window(const char* cls, const char* title,
                                   int w, int h, DWORD style, HWND parent) {
    RECT rc, work;
    if (parent && IsWindow(parent)) GetWindowRect(parent, &rc);
    else { rc.left = rc.top = 0; rc.right = w; rc.bottom = h; }
    int x = rc.left + (rc.right - rc.left - w) / 2;
    int y = rc.top + (rc.bottom - rc.top - h) / 2;

    /* Keep modal dialogs on screen even on a small 800x600 tablet display. */
    if (SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0)) {
        if (x + w > work.right) x = work.right - w;
        if (y + h > work.bottom) y = work.bottom - h;
        if (x < work.left) x = work.left;
        if (y < work.top) y = work.top;
    }
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    return CreateWindowExA(WS_EX_DLGMODALFRAME, cls, title, style,
                           x, y, w, h, parent, NULL, g_hInstance, NULL);
}

static int run_modal(HWND hwnd, HWND parent) {
    g_hModalWnd = hwnd;
    g_ModalDone = false;
    g_ModalResult = 0;

    if (parent) EnableWindow(parent, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);

    MSG msg;
    while (!g_ModalDone && GetMessageA(&msg, NULL, 0, 0)) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            g_ModalResult = 0;
            g_ModalDone = true;
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (parent) {
        EnableWindow(parent, TRUE);
        SetForegroundWindow(parent);
    }
    DestroyWindow(hwnd);
    g_hModalWnd = NULL;
    return g_ModalResult;
}

/* ------------------------------------------------------------------ */
/* System icon picker                                                  */
/* ------------------------------------------------------------------ */

static void fill_picker_list(HWND list, int selected) {
    SendMessageA(list, LVM_DELETEALLITEMS, 0, 0);
    SendMessageA(list, LVM_SETIMAGELIST, LVSIL_NORMAL, (LPARAM)g_hIconsBig);
    SendMessageA(list, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)g_hIconsSmall);
    LVITEMA item;
    memset(&item, 0, sizeof(item));
    item.mask = LVIF_TEXT | LVIF_IMAGE;
    for (int i = 0; i < g_IconCount; i++) {
        item.iItem = i;
        item.iSubItem = 0;
        item.pszText = g_IconDefs[i].label;
        item.iImage = i;
        SendMessageA(list, LVM_INSERTITEMA, 0, (LPARAM)&item);
    }
    select_list_item(list, selected);
    SendMessageA(list, LVM_ENSUREVISIBLE, selected, FALSE);
}

static void layout_icon_picker(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int w = rc.right;
    int h = rc.bottom;

    HWND list = GetDlgItem(hwnd, IDC_PICKER_LIST);
    HWND browse = GetDlgItem(hwnd, IDC_BTN_BROWSEICON);
    HWND ok = GetDlgItem(hwnd, IDC_DLG_OK);
    HWND cancel = GetDlgItem(hwnd, IDC_DLG_CANCEL);

    int buttonY = h - 38;
    if (list) {
        SetWindowPos(list, NULL, 12, BANNER_H + 8, w - 24,
                     buttonY - BANNER_H - 20, SWP_NOZORDER);
    }
    if (browse) SetWindowPos(browse, NULL, 12, buttonY, 150, 26, SWP_NOZORDER);
    if (cancel) SetWindowPos(cancel, NULL, w - 92, buttonY, 80, 26, SWP_NOZORDER);
    if (ok) SetWindowPos(ok, NULL, w - 180, buttonY, 80, 26, SWP_NOZORDER);
}

static LRESULT CALLBACK IconPickerProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_CREATE: {
        HWND list = CreateWindowExA(WS_EX_CLIENTEDGE, WC_LISTVIEWA, "",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
            LVS_ICON | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_AUTOARRANGE |
            LVS_SHAREIMAGELISTS,
            12, BANNER_H + 8, 480, 300, hwnd, (HMENU)IDC_PICKER_LIST, g_hInstance, NULL);
        SendMessageA(list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                     LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP | LVS_EX_BORDERSELECT);
        fill_picker_list(list, g_PickerResult);

        CreateWindowA("BUTTON", "Browse .ico / .exe / .dll...", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      12, 370, 190, 26, hwnd, (HMENU)IDC_BTN_BROWSEICON, g_hInstance, NULL);
        CreateWindowA("BUTTON", "OK", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                      330, 370, 80, 26, hwnd, (HMENU)IDC_DLG_OK, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      418, 370, 80, 26, hwnd, (HMENU)IDC_DLG_CANCEL, g_hInstance, NULL);
        apply_xp_font(hwnd);
        layout_icon_picker(hwnd);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_SIZE:
        layout_icon_picker(hwnd);
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, GetSysColorBrush(COLOR_BTNFACE));
        RECT banner = { 0, 0, rc.right, BANNER_H };
        paint_banner_dc(hdc, &banner, "Choose an icon",
                        "Pick a system icon or browse for your own");
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_BTN_BROWSEICON) {
            int added = browse_custom_icon(hwnd);
            if (added >= 0) {
                g_PickerResult = added;
                fill_picker_list(GetDlgItem(hwnd, IDC_PICKER_LIST), added);
            }
            return 0;
        }
        if (LOWORD(wParam) == IDC_DLG_OK) {
            HWND list = GetDlgItem(hwnd, IDC_PICKER_LIST);
            int sel = (int)SendMessageA(list, LVM_GETNEXTITEM, -1, LVNI_SELECTED);
            g_PickerResult = sel >= 0 ? sel : g_PickerResult;
            g_ModalResult = g_PickerResult + 1;
            g_ModalDone = true;
            return 0;
        }
        if (LOWORD(wParam) == IDC_DLG_CANCEL) {
            g_ModalResult = 0;
            g_ModalDone = true;
            return 0;
        }
        return 0;

    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)lParam;
        if (nh->idFrom == IDC_PICKER_LIST && nh->code == NM_DBLCLK) {
            HWND list = GetDlgItem(hwnd, IDC_PICKER_LIST);
            int sel = (int)SendMessageA(list, LVM_GETNEXTITEM, -1, LVNI_SELECTED);
            if (sel >= 0) {
                g_PickerResult = sel;
                g_ModalResult = sel + 1;
                g_ModalDone = true;
            }
            return 0;
        }
        return 0;
    }

    case WM_CLOSE:
        g_ModalResult = 0;
        g_ModalDone = true;
        return 0;
    }

    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

static bool show_icon_picker(HWND parent, int current) {
    g_PickerResult = clamp_icon(current);
    HWND hwnd = create_centered_window("MoonlightIconPicker", "Select icon (Windows / custom)",
                                       520, 430, WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, parent);
    if (!hwnd) return false;
    int res = run_modal(hwnd, parent);
    if (res > 0) {
        g_PickerResult = res - 1;
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Add / edit computer dialog                                          */
/* ------------------------------------------------------------------ */

static LRESULT CALLBACK ComputerEditorProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_CREATE:
        CreateWindowA("STATIC", "Name:", WS_CHILD | WS_VISIBLE, 16, 78, 80, 18, hwnd, NULL, g_hInstance, NULL);
        CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", g_EditComputer.name,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 104, 74, 310, 22, hwnd,
            (HMENU)IDC_EDIT_NAME, g_hInstance, NULL);

        CreateWindowA("STATIC", "IP / Hostname:", WS_CHILD | WS_VISIBLE, 16, 110, 80, 18, hwnd, NULL, g_hInstance, NULL);
        CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", g_EditComputer.host,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 104, 106, 310, 22, hwnd,
            (HMENU)IDC_EDIT_HOST, g_hInstance, NULL);

        CreateWindowA("STATIC", "Icon:", WS_CHILD | WS_VISIBLE, 16, 146, 80, 18, hwnd, NULL, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Change icon...", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      104, 140, 140, 26, hwnd, (HMENU)IDC_BTN_PICKICON, g_hInstance, NULL);
        /* The icon preview is painted by the parent; a STATIC child here
           would repaint over it with the dialog background. */

        CreateWindowA("STATIC",
            "Use the IP address or hostname shown on the PC running Sunshine.",
            WS_CHILD | WS_VISIBLE, 16, 188, 390, 20, hwnd, NULL, g_hInstance, NULL);

        CreateWindowA("BUTTON", "OK", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                      242, 224, 80, 26, hwnd, (HMENU)IDC_DLG_OK, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      332, 224, 80, 26, hwnd, (HMENU)IDC_DLG_CANCEL, g_hInstance, NULL);
        apply_xp_font(hwnd);
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, GetSysColorBrush(COLOR_BTNFACE));
        RECT banner = { 0, 0, rc.right, BANNER_H };
        const char* subtitle = g_EditComputer.name[0]
            ? "Edit this saved computer"
            : "Add a PC running Sunshine";
        paint_banner_dc(hdc, &banner, "Computer", subtitle);

        RECT frame = { 259, 125, 313, 179 };
        FillRect(hdc, &frame, (HBRUSH)GetStockObject(WHITE_BRUSH));
        DrawEdge(hdc, &frame, EDGE_SUNKEN, BF_RECT);
        ImageList_Draw(g_hIconsBig, clamp_icon(g_EditComputer.icon), hdc,
                       262, 128, ILD_TRANSPARENT);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam;
        SetBkColor(hdc, GetSysColor(COLOR_BTNFACE));
        SetTextColor(hdc, RGB(28, 32, 40));
        return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }

    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_BTN_PICKICON) {
            if (show_icon_picker(hwnd, g_EditComputer.icon)) {
                g_EditComputer.icon = g_PickerResult;
                InvalidateRect(hwnd, NULL, TRUE);
            }
            return 0;
        }
        if (LOWORD(wParam) == IDC_DLG_OK) {
            GetWindowTextA(GetDlgItem(hwnd, IDC_EDIT_NAME), g_EditComputer.name, sizeof(g_EditComputer.name));
            GetWindowTextA(GetDlgItem(hwnd, IDC_EDIT_HOST), g_EditComputer.host, sizeof(g_EditComputer.host));
            if (g_EditComputer.name[0] == '\0' || g_EditComputer.host[0] == '\0') {
                MessageBoxA(hwnd, "Both name and host are required.", "Moonlight XP", MB_ICONWARNING);
                return 0;
            }
            g_ModalResult = 1;
            g_ModalDone = true;
            return 0;
        }
        if (LOWORD(wParam) == IDC_DLG_CANCEL) {
            g_ModalResult = 0;
            g_ModalDone = true;
            return 0;
        }
        return 0;

    case WM_CLOSE:
        g_ModalResult = 0;
        g_ModalDone = true;
        return 0;
    }

    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

static bool show_computer_editor(HWND parent, Computer* computer) {
    g_EditComputer = *computer;
    HWND hwnd = create_centered_window("MoonlightComputerEditor",
        (computer->name[0] ? "Edit computer" : "Add computer"),
        440, 300, WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, parent);
    if (!hwnd) return false;
    if (run_modal(hwnd, parent) != 1) return false;
    *computer = g_EditComputer;
    return true;
}

/* ------------------------------------------------------------------ */
/* Settings dialog                                                     */
/* ------------------------------------------------------------------ */

static AppSettings default_settings(void) {
    AppSettings s;
    memset(&s, 0, sizeof(s));
    s.width = 1280; s.height = 720; s.fps = 30; s.bitrate_mbps = 4;
    s.fullscreen = false;
    s.video_backend = 0; s.idr_timeout_ms = 1500; s.max_reconnects = 2; s.show_stats = false;
    s.audio_enabled = true; s.audio_backend = AUDIO_PREF_AUTO; s.audio_volume = 100;
    s.mouse_sensitivity = 100; s.gamepads_enabled = true;
    s.hotkeys_enabled = true;
    s.quit_hotkey = 'Q'; s.quit_modifiers = 7;
    s.capture_hotkey = VK_SCROLL; s.capture_modifiers = 0;
    s.fullscreen_hotkey = VK_RETURN; s.fullscreen_modifiers = HOTKEY_MOD_ALT;
    s.pen_enabled = true;
    s.pen_invert = false;
    s.log_enabled = true; s.packet_size = 1024; s.timeout_scale = 100; s.log_level = 2;
    s.default_view = LV_VIEW_ICON; s.icon_size = 48; s.accent = 0;
    s.font_size = 9; s.show_statusbar = true;
    return s;
}

static void fill_combo(HWND combo, const char* const* names, int count, int selected) {
    SendMessageA(combo, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < count; i++) SendMessageA(combo, CB_ADDSTRING, 0, (LPARAM)names[i]);
    if (selected < 0 || selected >= count) selected = 0;
    SendMessageA(combo, CB_SETCURSEL, selected, 0);
}

static int combo_value(HWND hwnd, int id, const int* values, int count, int fallback) {
    int idx = (int)SendMessageA(GetDlgItem(hwnd, id), CB_GETCURSEL, 0, 0);
    if (idx < 0 || idx >= count) return fallback;
    return values[idx];
}

static bool check_value(HWND hwnd, int id, bool fallback) {
    LRESULT r = SendMessageA(GetDlgItem(hwnd, id), BM_GETCHECK, 0, 0);
    if (r == BST_CHECKED) return true;
    if (r == BST_UNCHECKED) return false;
    return fallback;
}

static const char* g_SettingCategories[] = {
    "General", "Video / Advanced", "Audio", "Input", "Network & Logs", "Interface"
};
static const char* g_SettingDescriptions[] = {
    "Application files, logs and the built-in reset.",
    "Stream quality, renderer choice and automatic recovery.",
    "Audio output device, volume and Opus playback.",
    "Mouse, gamepads, hotkeys and Tablet PC pen behaviour.",
    "Packet size, request timeout and log detail.",
    "List view, colours, fonts and header preview."
};

typedef struct { int id; int category; } SettingControl;
static const SettingControl g_SettingControls[] = {
    { 1400, 0 }, { 1401, 0 }, { 1402, 0 }, { 1403, 0 }, { 1404, 0 },
    { 1405, 0 }, { 1406, 0 }, { 1407, 0 }, { 1408, 0 }, { 1409, 0 },
    { 1410, 0 },
    { 1420, 1 }, { 1421, 1 }, { 1422, 1 }, { 1423, 1 }, { 1424, 1 }, { 1425, 1 },
    { 1426, 1 }, { 1427, 1 }, { 1428, 1 }, { 1429, 1 }, { 1430, 1 },
    { 1431, 1 }, { 1432, 1 }, { 1433, 1 },
    { 1450, 2 }, { 1451, 2 }, { 1452, 2 }, { 1453, 2 }, { 1454, 2 },
    { 1470, 3 }, { 1471, 3 }, { 1472, 3 }, { 1473, 3 }, { 1474, 3 },
    { 1475, 3 }, { 1476, 3 }, { 1477, 3 }, { 1478, 3 }, { 1479, 3 },
    { 1480, 3 }, { 1481, 3 }, { 1482, 3 }, { 1483, 3 }, { 1484, 3 },
    { 1485, 3 }, { 1486, 3 }, { 1487, 3 }, { 1488, 3 },
    { 1500, 4 }, { 1501, 4 }, { 1502, 4 }, { 1503, 4 }, { 1504, 4 }, { 1505, 4 },
    { 1520, 5 }, { 1521, 5 }, { 1522, 5 }, { 1523, 5 },
    { 1524, 5 }, { 1525, 5 }, { 1526, 5 }, { 1527, 5 }, { 1528, 5 }
};

/* ------------------------------------------------------------------ */
/* Settings: shared panel drawing                                      */
/* ------------------------------------------------------------------ */

#define SETTINGS_W        760
#define SETTINGS_H        560
#define SET_PANEL_LEFT    216
#define SET_PANEL_TOP     64
#define SET_TEXT_LEFT     236

static void draw_setting_section(HDC hdc, int y, int right, const char* text) {
    SetBkMode(hdc, TRANSPARENT);
    HFONT old = (HFONT)SelectObject(hdc, g_hSectionFont ? g_hSectionFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(24, 65, 138));
    RECT tr = { SET_TEXT_LEFT, y, right - 12, y + 20 };
    DrawTextA(hdc, text, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(hdc, old);

    RECT line = { SET_TEXT_LEFT, y + 20, right - 12, y + 21 };
    HBRUSH br = CreateSolidBrush(RGB(219, 223, 231));
    FillRect(hdc, &line, br);
    DeleteObject(br);
}

static void draw_setting_hint(HDC hdc, int x, int y, int w, const char* text) {
    SetBkMode(hdc, TRANSPARENT);
    HFONT old = (HFONT)SelectObject(hdc, g_hXpFont ? g_hXpFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(99, 108, 124));
    RECT rc = { x, y, x + w, y + 40 };
    DrawTextA(hdc, text, -1, &rc, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(hdc, old);
}

static void draw_settings_preview(HDC hdc, int x, int y, int w, int h) {
    COLORREF top, bottom, line;
    accent_colors(&top, &bottom, &line);
    for (int i = 0; i < h; i++) {
        COLORREF c = gradient_color(top, bottom, i, h);
        if (i < h * 3 / 5) {
            int strength = (h * 3 / 5 - i) * 34 / (h * 3 / 5);
            c = blend_color(c, RGB(255, 255, 255), strength);
        }
        RECT row = { x, y + i, x + w, y + i + 1 };
        HBRUSH br = CreateSolidBrush(c);
        FillRect(hdc, &row, br);
        DeleteObject(br);
    }
    RECT border = { x, y, x + w, y + h };
    HBRUSH frame = CreateSolidBrush(line);
    FrameRect(hdc, &border, frame);
    DeleteObject(frame);

    SetBkMode(hdc, TRANSPARENT);
    HFONT old = (HFONT)SelectObject(hdc, g_hBannerFont ? g_hBannerFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(255, 255, 255));
    RECT title = { x + 16, y + 7, x + w - 16, y + 31 };
    DrawTextA(hdc, "Moonlight XP", -1, &title, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(hdc, g_hBannerSubFont ? g_hBannerSubFont : GetStockObject(DEFAULT_GUI_FONT));
    SetTextColor(hdc, RGB(224, 237, 252));
    RECT sub = { x + 17, y + 29, x + w - 16, y + 49 };
    DrawTextA(hdc, "Header preview - colour scheme and gloss", -1, &sub,
              DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(hdc, old);
}

static void paint_settings_content(HDC hdc, const RECT* rc) {
    int right = rc->right - 10;

    switch (g_SettingsCategory) {
    case 0:
        draw_setting_section(hdc, 148, right, "Configuration files");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 388, 470,
            "All preferences are saved in moonlight.ini next to MoonlightXP.exe. "
            "Saved computers are never removed by the reset button.");
        break;
    case 1:
        draw_setting_section(hdc, 148, right, "Stream quality");
        draw_setting_section(hdc, 280, right, "Renderer and recovery");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 420, 470,
            "H.264 software decode. 1280x720 at 30 FPS and 4 Mbps is the safe "
            "default for a Tablet PC; raise it only after a stable test.");
        break;
    case 2:
        draw_setting_section(hdc, 148, right, "Output");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 262, 470,
            "Stereo Opus at 48 kHz. Choose WaveOut if DirectSound crackles on "
            "older XP audio drivers.");
        break;
    case 3:
        draw_setting_section(hdc, 148, right, "Mouse and gamepads");
        draw_setting_section(hdc, 256, right, "Streaming hotkeys");
        draw_setting_section(hdc, 366, right, "Tablet PC pen");
        draw_setting_hint(hdc, 400, 256, 80, "Key");
        draw_setting_hint(hdc, 603, 256, 100, "Modifiers");
        break;
    case 4:
        draw_setting_section(hdc, 148, right, "Network");
        draw_setting_section(hdc, 232, right, "Logs");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 286, 470,
            "ml-stream.log and ml-video.log are written next to the EXE. "
            "Debug mode also writes moonlight-debug.log and image dumps.");
        break;
    default:
        draw_setting_section(hdc, 148, right, "Appearance");
        draw_setting_section(hdc, 316, right, "Header preview");
        draw_settings_preview(hdc, SET_TEXT_LEFT, 340, 482, 56);
        draw_setting_hint(hdc, SET_TEXT_LEFT, 404, 470,
            "The preview follows the selected colour scheme and font size.");
        break;
    }
}

static void layout_settings(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);

    HWND cats = GetDlgItem(hwnd, IDC_SET_CATEGORIES);
    if (cats) {
        int top = 82;
        int height = rc.bottom - top - 82;
        if (height < 200) height = 200;
        SetWindowPos(cats, NULL, 12, top, 192, height, SWP_NOZORDER);
    }

    int by = rc.bottom - 48;
    int right = rc.right - 14;
    HWND ok = GetDlgItem(hwnd, IDC_SET_OK);
    HWND cancel = GetDlgItem(hwnd, IDC_SET_CANCEL);
    HWND apply = GetDlgItem(hwnd, IDC_SET_APPLY);
    if (ok) SetWindowPos(ok, NULL, right - 264, by, 80, 26, SWP_NOZORDER);
    if (cancel) SetWindowPos(cancel, NULL, right - 176, by, 80, 26, SWP_NOZORDER);
    if (apply) SetWindowPos(apply, NULL, right - 88, by, 80, 26, SWP_NOZORDER);
}

static void show_category(HWND hwnd, int cat) {
    if (cat < 0 || cat >= 6) cat = 0;
    g_SettingsCategory = cat;

    SetWindowTextA(GetDlgItem(hwnd, IDC_SET_HEADING), g_SettingCategories[cat]);
    SetWindowTextA(GetDlgItem(hwnd, IDC_SET_DESC), g_SettingDescriptions[cat]);

    for (size_t i = 0; i < sizeof(g_SettingControls) / sizeof(g_SettingControls[0]); i++) {
        HWND c = GetDlgItem(hwnd, g_SettingControls[i].id);
        if (c) ShowWindow(c, g_SettingControls[i].category == cat ? SW_SHOW : SW_HIDE);
    }
    SendMessageA(GetDlgItem(hwnd, IDC_SET_CATEGORIES), LB_SETCURSEL, cat, 0);
    InvalidateRect(hwnd, NULL, TRUE);
}

static void write_settings_controls(HWND hwnd, const AppSettings* s) {
    SendMessageA(GetDlgItem(hwnd, 1410), BM_SETCHECK, s->log_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    fill_combo(GetDlgItem(hwnd, 1421), g_ResolutionNames, (int)NRES,
               find_res_index(s->width, s->height));
    fill_combo(GetDlgItem(hwnd, 1423), g_FpsNames, (int)NFPS, find_fps_index(s->fps));
    fill_combo(GetDlgItem(hwnd, 1425), g_BitrateNames, (int)NBIT, find_bitrate_index(s->bitrate_mbps));
    SendMessageA(GetDlgItem(hwnd, 1426), BM_SETCHECK, s->fullscreen ? BST_CHECKED : BST_UNCHECKED, 0);
    fill_combo(GetDlgItem(hwnd, 1428), g_VideoBackendNames, 3, s->video_backend);
    fill_combo(GetDlgItem(hwnd, 1430), g_IdrNames, (int)NIDR, find_index(g_IdrValues, (int)NIDR, s->idr_timeout_ms, 2));
    fill_combo(GetDlgItem(hwnd, 1432), g_ReconnectNames, (int)NREC, s->max_reconnects);
    SendMessageA(GetDlgItem(hwnd, 1433), BM_SETCHECK, s->show_stats ? BST_CHECKED : BST_UNCHECKED, 0);

    SendMessageA(GetDlgItem(hwnd, 1450), BM_SETCHECK, s->audio_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    fill_combo(GetDlgItem(hwnd, 1452), g_AudioBackendNames, (int)NAUDIO, s->audio_backend);
    fill_combo(GetDlgItem(hwnd, 1454), g_VolumeNames, (int)NVOL, find_index(g_VolumeValues, (int)NVOL, s->audio_volume, 4));

    fill_combo(GetDlgItem(hwnd, 1471), g_SensitivityNames, (int)NSENS,
               find_index(g_SensitivityValues, (int)NSENS, s->mouse_sensitivity, 2));
    SendMessageA(GetDlgItem(hwnd, 1472), BM_SETCHECK, s->gamepads_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(GetDlgItem(hwnd, 1473), BM_SETCHECK, s->hotkeys_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    fill_hotkey_combo(GetDlgItem(hwnd, 1475), s->quit_hotkey);
    fill_modifier_combo(GetDlgItem(hwnd, 1479), s->quit_modifiers);
    fill_hotkey_combo(GetDlgItem(hwnd, 1477), s->capture_hotkey);
    fill_modifier_combo(GetDlgItem(hwnd, 1481), s->capture_modifiers);
    fill_hotkey_combo(GetDlgItem(hwnd, 1484), s->fullscreen_hotkey);
    fill_modifier_combo(GetDlgItem(hwnd, 1486), s->fullscreen_modifiers);
    SendMessageA(GetDlgItem(hwnd, 1487), BM_SETCHECK, s->pen_enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageA(GetDlgItem(hwnd, 1488), BM_SETCHECK, s->pen_invert ? BST_CHECKED : BST_UNCHECKED, 0);

    fill_combo(GetDlgItem(hwnd, 1501), g_PacketNames, (int)NPAK, find_index(g_PacketValues, (int)NPAK, s->packet_size, 2));
    fill_combo(GetDlgItem(hwnd, 1503), g_TimeoutNames, (int)NTIMEO, find_index(g_TimeoutValues, (int)NTIMEO, s->timeout_scale, 1));
    fill_combo(GetDlgItem(hwnd, 1505), g_LogLevelNames, 4, s->log_level);

    fill_combo(GetDlgItem(hwnd, 1521), g_ViewNames, (int)NVIEW,
               s->default_view == LV_VIEW_LIST ? 1 : 0);
    fill_combo(GetDlgItem(hwnd, 1523), g_IconSizeNames, (int)NISIZE,
               find_index(g_IconSizeValues, (int)NISIZE, s->icon_size, 1));
    fill_combo(GetDlgItem(hwnd, 1525), g_AccentNames, 3, s->accent);
    fill_combo(GetDlgItem(hwnd, 1527), g_FontSizeNames, (int)NFSIZE,
               find_index(g_FontSizeValues, (int)NFSIZE, s->font_size, 1));
    SendMessageA(GetDlgItem(hwnd, 1528), BM_SETCHECK, s->show_statusbar ? BST_CHECKED : BST_UNCHECKED, 0);
    InvalidateRect(hwnd, NULL, TRUE);
}

static void read_settings_controls(HWND hwnd, AppSettings* s) {
    int r = (int)SendMessageA(GetDlgItem(hwnd, 1421), CB_GETCURSEL, 0, 0);
    int f = (int)SendMessageA(GetDlgItem(hwnd, 1423), CB_GETCURSEL, 0, 0);
    int b = (int)SendMessageA(GetDlgItem(hwnd, 1425), CB_GETCURSEL, 0, 0);
    if (r < 0) r = 2; if (f < 0) f = 0; if (b < 0) b = 2;
    s->width = g_Resolutions[r][0]; s->height = g_Resolutions[r][1];
    s->fps = g_FpsValues[f]; s->bitrate_mbps = g_Bitrates[b];
    s->fullscreen = check_value(hwnd, 1426, s->fullscreen);
    s->video_backend = (int)SendMessageA(GetDlgItem(hwnd, 1428), CB_GETCURSEL, 0, 0);
    if (s->video_backend < 0 || s->video_backend > 2) s->video_backend = 0;
    s->idr_timeout_ms = combo_value(hwnd, 1430, g_IdrValues, (int)NIDR, 1500);
    s->max_reconnects = (int)SendMessageA(GetDlgItem(hwnd, 1432), CB_GETCURSEL, 0, 0);
    if (s->max_reconnects < 0 || s->max_reconnects > 5) s->max_reconnects = 2;
    s->show_stats = check_value(hwnd, 1433, s->show_stats);

    s->audio_enabled = check_value(hwnd, 1450, s->audio_enabled);
    s->audio_backend = (int)SendMessageA(GetDlgItem(hwnd, 1452), CB_GETCURSEL, 0, 0);
    if (s->audio_backend < 0 || s->audio_backend >= (int)NAUDIO) s->audio_backend = 0;
    s->audio_volume = combo_value(hwnd, 1454, g_VolumeValues, (int)NVOL, 100);

    s->mouse_sensitivity = combo_value(hwnd, 1471, g_SensitivityValues, (int)NSENS, 100);
    s->gamepads_enabled = check_value(hwnd, 1472, s->gamepads_enabled);
    s->hotkeys_enabled = check_value(hwnd, 1473, s->hotkeys_enabled);
    s->quit_hotkey = hotkey_combo_value(hwnd, 1475, 'Q');
    s->quit_modifiers = modifier_combo_value(hwnd, 1479, 7);
    s->capture_hotkey = hotkey_combo_value(hwnd, 1477, 'Z');
    s->capture_modifiers = modifier_combo_value(hwnd, 1481, 7);
    s->fullscreen_hotkey = hotkey_combo_value(hwnd, 1484, VK_RETURN);
    s->fullscreen_modifiers = modifier_combo_value(hwnd, 1486, HOTKEY_MOD_ALT);
    s->pen_enabled = check_value(hwnd, 1487, s->pen_enabled);
    s->pen_invert = check_value(hwnd, 1488, s->pen_invert);

    s->packet_size = combo_value(hwnd, 1501, g_PacketValues, (int)NPAK, 1024);
    s->timeout_scale = combo_value(hwnd, 1503, g_TimeoutValues, (int)NTIMEO, 100);
    s->log_level = (int)SendMessageA(GetDlgItem(hwnd, 1505), CB_GETCURSEL, 0, 0);
    if (s->log_level < 0 || s->log_level > 3) s->log_level = 2;

    int view = (int)SendMessageA(GetDlgItem(hwnd, 1521), CB_GETCURSEL, 0, 0);
    s->default_view = view == 1 ? LV_VIEW_LIST : LV_VIEW_ICON;
    s->icon_size = combo_value(hwnd, 1523, g_IconSizeValues, (int)NISIZE, 48);
    s->accent = (int)SendMessageA(GetDlgItem(hwnd, 1525), CB_GETCURSEL, 0, 0);
    if (s->accent < 0 || s->accent > 2) s->accent = 0;
    s->font_size = combo_value(hwnd, 1527, g_FontSizeValues, (int)NFSIZE, 9);
    s->show_statusbar = check_value(hwnd, 1528, s->show_statusbar);
    s->log_enabled = check_value(hwnd, 1410, s->log_enabled);
}

static void add_setting_label(HWND hwnd, int id, const char* text, int x, int y, int w, int h) {
    CreateWindowA("STATIC", text, WS_CHILD | WS_VISIBLE, x, y, w, h, hwnd,
                  (HMENU)(UINT_PTR)id, g_hInstance, NULL);
}

static void add_setting_path(HWND hwnd, int id, const char* text, int x, int y, int w, int h) {
    CreateWindowA("STATIC", text, WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS, x, y, w, h, hwnd,
                  (HMENU)(UINT_PTR)id, g_hInstance, NULL);
}

static void add_setting_combo(HWND hwnd, int id, int x, int y, int w, int h) {
    CreateWindowA("COMBOBOX", "", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                  x, y, w, h, hwnd, (HMENU)(UINT_PTR)id, g_hInstance, NULL);
}

static void add_setting_check(HWND hwnd, int id, const char* text, int x, int y, int w) {
    CreateWindowA("BUTTON", text, WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP,
                  x, y, w, 20, hwnd, (HMENU)(UINT_PTR)id, g_hInstance, NULL);
}

static AppSettings g_SettingsBeforeDialog;

static LRESULT CALLBACK SettingsProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_CREATE: {
        HWND cats = CreateWindowExA(WS_EX_CLIENTEDGE, "LISTBOX", "",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY |
            LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
            12, 82, 192, 404, hwnd, (HMENU)IDC_SET_CATEGORIES, g_hInstance, NULL);
        SendMessageA(cats, LB_SETITEMHEIGHT, 0, 36);
        for (size_t i = 0; i < sizeof(g_SettingCategories) / sizeof(g_SettingCategories[0]); i++) {
            SendMessageA(cats, LB_ADDSTRING, 0, (LPARAM)g_SettingCategories[i]);
        }

        CreateWindowA("STATIC", "", WS_CHILD | WS_VISIBLE, SET_TEXT_LEFT, 76, 490, 24,
                      hwnd, (HMENU)IDC_SET_HEADING, g_hInstance, NULL);
        CreateWindowA("STATIC", "", WS_CHILD | WS_VISIBLE, SET_TEXT_LEFT, 101, 490, 30,
                      hwnd, (HMENU)IDC_SET_DESC, g_hInstance, NULL);

        /* General */
        add_setting_label(hwnd, 1400, "Moonlight XP keeps all preferences and saved computers", SET_TEXT_LEFT, 176, 470, 18);
        add_setting_label(hwnd, 1401, "in moonlight.ini, next to MoonlightXP.exe.", SET_TEXT_LEFT, 194, 470, 18);
        add_setting_label(hwnd, 1402, "Settings file:", SET_TEXT_LEFT, 218, 100, 18);
        add_setting_path(hwnd, 1403, g_IniPath, 342, 218, 380, 18);
        add_setting_label(hwnd, 1404, "Stream log:", SET_TEXT_LEFT, 242, 100, 18);
        add_setting_path(hwnd, 1408, g_StreamLogPath, 342, 242, 380, 18);
        CreateWindowA("BUTTON", "Open settings folder", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      SET_TEXT_LEFT, 268, 150, 26, hwnd, (HMENU)1405, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Open stream log", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      396, 268, 140, 26, hwnd, (HMENU)1406, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Restore defaults", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      SET_TEXT_LEFT, 296, 170, 26, hwnd, (HMENU)1407, g_hInstance, NULL);
        add_setting_check(hwnd, 1410, "Enable logging to files (ml-stream.log / ml-video.log)", SET_TEXT_LEFT, 330, 470);
        add_setting_label(hwnd, 1409, "Changes apply immediately after OK or Apply.", SET_TEXT_LEFT, 356, 470, 18);

        /* Video */
        add_setting_label(hwnd, 1420, "Resolution:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1421, 398, 173, 320, 190);
        add_setting_label(hwnd, 1422, "Frame rate:", SET_TEXT_LEFT, 204, 150, 18);
        add_setting_combo(hwnd, 1423, 398, 201, 320, 110);
        add_setting_label(hwnd, 1424, "Bitrate:", SET_TEXT_LEFT, 232, 150, 18);
        add_setting_combo(hwnd, 1425, 398, 229, 320, 190);
        add_setting_check(hwnd, 1426, "Start fullscreen", 398, 258, 300);
        add_setting_label(hwnd, 1427, "Renderer:", SET_TEXT_LEFT, 312, 150, 18);
        add_setting_combo(hwnd, 1428, 398, 309, 320, 110);
        add_setting_label(hwnd, 1429, "Request keyframe after:", SET_TEXT_LEFT, 338, 160, 18);
        add_setting_combo(hwnd, 1430, 398, 335, 320, 160);
        add_setting_label(hwnd, 1431, "Auto reconnects:", SET_TEXT_LEFT, 364, 150, 18);
        add_setting_combo(hwnd, 1432, 398, 361, 320, 160);
        add_setting_check(hwnd, 1433, "Show FPS / RTT in the stream title", 398, 390, 320);

        /* Audio */
        add_setting_check(hwnd, 1450, "Enable audio", SET_TEXT_LEFT, 176, 300);
        add_setting_label(hwnd, 1451, "Backend:", SET_TEXT_LEFT, 206, 150, 18);
        add_setting_combo(hwnd, 1452, 398, 203, 320, 140);
        add_setting_label(hwnd, 1453, "Volume:", SET_TEXT_LEFT, 236, 150, 18);
        add_setting_combo(hwnd, 1454, 398, 233, 320, 150);

        /* Input */
        add_setting_label(hwnd, 1470, "Mouse sensitivity:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1471, 398, 173, 320, 180);
        add_setting_check(hwnd, 1472, "Enable XInput gamepads", SET_TEXT_LEFT, 204, 300);
        add_setting_check(hwnd, 1473, "Enable keyboard hotkeys", SET_TEXT_LEFT, 230, 300);
        add_setting_label(hwnd, 1474, "Quit stream", SET_TEXT_LEFT, 286, 100, 18);
        add_setting_combo(hwnd, 1475, 344, 283, 132, 300);
        add_setting_label(hwnd, 1478, "Modifiers", 480, 286, 64, 18);
        add_setting_combo(hwnd, 1479, 548, 283, 170, 200);
        add_setting_label(hwnd, 1476, "Toggle mouse", SET_TEXT_LEFT, 312, 100, 18);
        add_setting_combo(hwnd, 1477, 344, 309, 132, 300);
        add_setting_label(hwnd, 1480, "Modifiers", 480, 312, 64, 18);
        add_setting_combo(hwnd, 1481, 548, 309, 170, 200);
        add_setting_label(hwnd, 1483, "Fullscreen", SET_TEXT_LEFT, 338, 100, 18);
        add_setting_combo(hwnd, 1484, 344, 335, 132, 300);
        add_setting_label(hwnd, 1485, "Modifiers", 480, 338, 64, 18);
        add_setting_combo(hwnd, 1486, 548, 335, 170, 200);
        add_setting_check(hwnd, 1487, "Enable pen/tablet input (Tablet PC)", SET_TEXT_LEFT, 392, 470);
        add_setting_check(hwnd, 1488, "Invert pen buttons (tap = right click)", SET_TEXT_LEFT, 418, 470);
        add_setting_label(hwnd, 1482, "Tap = left click, hold = right click. Mouse resumes when the pen is away.", SET_TEXT_LEFT, 444, 490, 18);

        /* Network & logs */
        add_setting_label(hwnd, 1500, "Packet size:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1501, 398, 173, 320, 160);
        add_setting_label(hwnd, 1502, "Request timeout:", SET_TEXT_LEFT, 204, 150, 18);
        add_setting_combo(hwnd, 1503, 398, 201, 320, 160);
        add_setting_label(hwnd, 1504, "Log level:", SET_TEXT_LEFT, 258, 150, 18);
        add_setting_combo(hwnd, 1505, 398, 255, 320, 140);

        /* Interface */
        add_setting_label(hwnd, 1520, "Default view:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1521, 398, 173, 320, 120);
        add_setting_label(hwnd, 1522, "Icon size:", SET_TEXT_LEFT, 204, 150, 18);
        add_setting_combo(hwnd, 1523, 398, 201, 320, 140);
        add_setting_label(hwnd, 1524, "Colour scheme:", SET_TEXT_LEFT, 232, 150, 18);
        add_setting_combo(hwnd, 1525, 398, 229, 320, 140);
        add_setting_label(hwnd, 1526, "Font size:", SET_TEXT_LEFT, 260, 150, 18);
        add_setting_combo(hwnd, 1527, 398, 257, 320, 150);
        add_setting_check(hwnd, 1528, "Show status bar", 398, 286, 300);

        CreateWindowA("BUTTON", "OK", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON | WS_TABSTOP,
                      482, 516, 80, 26, hwnd, (HMENU)IDC_SET_OK, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      572, 516, 80, 26, hwnd, (HMENU)IDC_SET_CANCEL, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Apply", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      662, 516, 80, 26, hwnd, (HMENU)IDC_SET_APPLY, g_hInstance, NULL);

        apply_xp_font(hwnd);
        SendMessageA(GetDlgItem(hwnd, IDC_SET_HEADING), WM_SETFONT, (WPARAM)g_hHeadingFont, TRUE);
        write_settings_controls(hwnd, &g_DialogSettings);
        show_category(hwnd, 0);
        layout_settings(hwnd);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_SIZE:
        layout_settings(hwnd);
        InvalidateRect(hwnd, NULL, TRUE);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);

        HBRUSH face = GetSysColorBrush(COLOR_BTNFACE);
        FillRect(hdc, &rc, face);

        RECT banner = { 0, 0, rc.right, BANNER_H };
        paint_banner_dc(hdc, &banner, "Settings", "Preferences for streaming, input and interface");

        RECT caption = { 16, 62, 204, 80 };
        SetBkMode(hdc, TRANSPARENT);
        HFONT old = (HFONT)SelectObject(hdc, g_hSectionFont ? g_hSectionFont : GetStockObject(DEFAULT_GUI_FONT));
        SetTextColor(hdc, RGB(38, 46, 58));
        DrawTextA(hdc, "Categories", -1, &caption, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(hdc, old);

        RECT panel = { SET_PANEL_LEFT, SET_PANEL_TOP, rc.right - 10, rc.bottom - 64 };
        FillRect(hdc, &panel, (HBRUSH)GetStockObject(WHITE_BRUSH));
        DrawEdge(hdc, &panel, EDGE_ETCHED, BF_RECT);

        paint_settings_content(hdc, &rc);

        RECT footerLine = { 12, rc.bottom - 64, rc.right - 12, rc.bottom - 63 };
        HBRUSH lineBrush = CreateSolidBrush(RGB(202, 207, 216));
        FillRect(hdc, &footerLine, lineBrush);
        DeleteObject(lineBrush);

        SetBkMode(hdc, TRANSPARENT);
        old = (HFONT)SelectObject(hdc, g_hXpFont ? g_hXpFont : GetStockObject(DEFAULT_GUI_FONT));
        SetTextColor(hdc, RGB(96, 104, 118));
        RECT foot = { 16, rc.bottom - 58, rc.right - 300, rc.bottom - 34 };
        DrawTextA(hdc, "OK applies and closes. Apply keeps this window open.", -1, &foot,
                  DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(hdc, old);

        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam;
        HWND ctl = (HWND)lParam;
        SetBkColor(hdc, RGB(255, 255, 255));
        int id = GetDlgCtrlID(ctl);
        if (id == IDC_SET_DESC || id == 1403 || id == 1408) {
            SetTextColor(hdc, RGB(96, 104, 118));
        } else {
            SetTextColor(hdc, RGB(28, 32, 40));
        }
        return (LRESULT)GetStockObject(WHITE_BRUSH);
    }

    case WM_CTLCOLORBTN: {
        HWND ctl = (HWND)lParam;
        LONG style = GetWindowLongA(ctl, GWL_STYLE) & 0x0F;
        if (style == BS_AUTOCHECKBOX || style == BS_CHECKBOX) {
            HDC hdc = (HDC)wParam;
            SetBkColor(hdc, RGB(255, 255, 255));
            SetTextColor(hdc, RGB(28, 32, 40));
            return (LRESULT)GetStockObject(WHITE_BRUSH);
        }
        break;
    }

    case WM_DRAWITEM: {
        DRAWITEMSTRUCT* dis = (DRAWITEMSTRUCT*)lParam;
        if (dis->CtlID != IDC_SET_CATEGORIES || dis->itemID == (UINT)-1) return FALSE;

        char text[96];
        text[0] = '\0';
        SendMessageA(dis->hwndItem, LB_GETTEXT, dis->itemID, (LPARAM)text);

        bool selected = (dis->itemState & ODS_SELECTED) != 0;
        COLORREF bg = selected ? RGB(49, 106, 197) : RGB(248, 249, 251);
        HBRUSH br = CreateSolidBrush(bg);
        FillRect(dis->hDC, &dis->rcItem, br);
        DeleteObject(br);

        RECT stripe = { dis->rcItem.left, dis->rcItem.top, dis->rcItem.left + 4, dis->rcItem.bottom };
        HBRUSH sb = CreateSolidBrush(selected ? RGB(255, 255, 255) : RGB(186, 199, 218));
        FillRect(dis->hDC, &stripe, sb);
        DeleteObject(sb);

        RECT sep = { dis->rcItem.left + 12, dis->rcItem.bottom - 1, dis->rcItem.right - 8, dis->rcItem.bottom };
        HBRUSH lb = CreateSolidBrush(RGB(229, 232, 237));
        FillRect(dis->hDC, &sep, lb);
        DeleteObject(lb);

        SetBkMode(dis->hDC, TRANSPARENT);
        HFONT old = (HFONT)SelectObject(dis->hDC, g_hXpFont ? g_hXpFont : GetStockObject(DEFAULT_GUI_FONT));
        SetTextColor(dis->hDC, selected ? RGB(255, 255, 255) : RGB(38, 44, 54));
        RECT tr = dis->rcItem;
        tr.left += 16;
        DrawTextA(dis->hDC, text, -1, &tr, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dis->hDC, old);
        return TRUE;
    }

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int code = HIWORD(wParam);
        if (id == IDC_SET_CATEGORIES && code == LBN_SELCHANGE) {
            int sel = (int)SendMessageA(GetDlgItem(hwnd, IDC_SET_CATEGORIES), LB_GETCURSEL, 0, 0);
            if (sel >= 0 && sel < 6) show_category(hwnd, sel);
            return 0;
        }
        if (id == IDC_SET_OK || id == IDC_SET_APPLY) {
            read_settings_controls(hwnd, &g_DialogSettings);
            g_Settings = g_DialogSettings;
            apply_runtime_settings(true);
            save_data();

            /* The font may have changed; rebuild the dialog fonts too. */
            ensure_fonts();
            apply_xp_font(hwnd);
            SendMessageA(GetDlgItem(hwnd, IDC_SET_HEADING), WM_SETFONT, (WPARAM)g_hHeadingFont, TRUE);
            InvalidateRect(hwnd, NULL, TRUE);

            if (id == IDC_SET_OK) {
                g_ModalResult = 1;
                g_ModalDone = true;
            }
            return 0;
        }
        if (id == IDC_SET_CANCEL) {
            g_ModalResult = 0;
            g_ModalDone = true;
            return 0;
        }
        if (id == 1405) {
            char folder[MAX_PATH];
            strncpy(folder, g_IniPath, MAX_PATH - 1);
            folder[MAX_PATH - 1] = '\0';
            char* slash = strrchr(folder, '\\');
            if (slash) *(slash + 1) = '\0';
            ShellExecuteA(hwnd, "open", folder, NULL, NULL, SW_SHOWNORMAL);
            return 0;
        }
        if (id == 1406) {
            ShellExecuteA(hwnd, "open", g_StreamLogPath, NULL, NULL, SW_SHOWNORMAL);
            return 0;
        }
        if (id == 1407) {
            if (MessageBoxA(hwnd, "Reset all preferences to their defaults?\r\n"
                                  "Saved computers are not affected.",
                            "Moonlight XP", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                g_DialogSettings = default_settings();
                write_settings_controls(hwnd, &g_DialogSettings);
                show_category(hwnd, g_SettingsCategory);
            }
            return 0;
        }
        return 0;
    }

    case WM_CLOSE:
        g_ModalResult = 0;
        g_ModalDone = true;
        return 0;
    }

    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

static bool show_settings(HWND parent) {
    g_DialogSettings = g_Settings;
    g_SettingsBeforeDialog = g_Settings;
    HWND hwnd = create_centered_window("MoonlightSettings", "Settings - Moonlight XP",
                                       SETTINGS_W, SETTINGS_H,
                                       WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, parent);
    if (!hwnd) return false;
    int res = run_modal(hwnd, parent);
    if (res != 1) {
        /* Undo anything applied with the Apply button. */
        g_Settings = g_SettingsBeforeDialog;
        apply_runtime_settings(true);
        save_data();
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* Menus                                                               */
/* ------------------------------------------------------------------ */

static HMENU build_menu(int kind) {
    HMENU root = CreateMenu();
    HMENU file = CreatePopupMenu();

    if (kind == 0) {
        AppendMenuA(file, MF_STRING, IDM_FILE_OPEN, "&Open Connection\tEnter");
        AppendMenuA(file, MF_STRING, IDM_FILE_ADD, "&Add Computer...\tInsert");
        AppendMenuA(file, MF_STRING, IDM_FILE_EDIT, "&Edit Computer...\tF2");
        AppendMenuA(file, MF_STRING, IDM_FILE_REMOVE, "&Remove Computer\tDel");
        AppendMenuA(file, MF_SEPARATOR, 0, NULL);
        AppendMenuA(file, MF_STRING, IDM_VIEW_ICONS, "View: &Icons");
        AppendMenuA(file, MF_STRING, IDM_VIEW_LIST, "View: &List");
        AppendMenuA(file, MF_SEPARATOR, 0, NULL);
        AppendMenuA(file, MF_STRING, IDM_FILE_EXIT, "E&xit");
    } else if (kind == 1) {
        AppendMenuA(file, MF_STRING, IDM_STREAM_START, "&Start Streaming\tEnter");
        AppendMenuA(file, MF_STRING, IDM_APP_QUIT, "&Quit App on Host");
        AppendMenuA(file, MF_SEPARATOR, 0, NULL);
        AppendMenuA(file, MF_STRING, IDM_VIEW_ICONS, "View: &Icons");
        AppendMenuA(file, MF_STRING, IDM_VIEW_LIST, "View: &List");
        AppendMenuA(file, MF_SEPARATOR, 0, NULL);
        AppendMenuA(file, MF_STRING, IDM_FILE_CLOSECONN, "&Close Connection\tBackspace");
        AppendMenuA(file, MF_STRING, IDM_FILE_EXIT, "E&xit");
    } else {
        AppendMenuA(file, MF_STRING, IDM_STREAM_CLOSE, "&Disconnect / Close");
        AppendMenuA(file, MF_STRING, IDM_STREAM_MOUSE, "Toggle &Mouse Capture");
        AppendMenuA(file, MF_STRING, IDM_STREAM_FULL, "Toggle &Fullscreen");
        AppendMenuA(file, MF_SEPARATOR, 0, NULL);
        AppendMenuA(file, MF_STRING, IDM_STREAM_QUITAPP, "&Quit App on Host");
    }

    AppendMenuA(root, MF_POPUP, (UINT_PTR)file, "&File");

    if (kind != 2) {
        HMENU pair = CreatePopupMenu();
        AppendMenuA(pair, MF_STRING, IDM_PAIR_NEW, "&Create New Pair...");
        AppendMenuA(root, MF_POPUP, (UINT_PTR)pair, "&Pair");

        AppendMenuA(root, MF_STRING, IDM_SETTINGS, "&Settings...");
        AppendMenuA(root, MF_STRING, IDM_ABOUT, "&About Moonlight XP");
    }

    if (kind == 0) SetMenuDefaultItem(file, IDM_FILE_OPEN, FALSE);
    if (kind == 1) SetMenuDefaultItem(file, IDM_STREAM_START, FALSE);
    return root;
}

/* ------------------------------------------------------------------ */
/* List views                                                          */
/* ------------------------------------------------------------------ */

static HWND create_icon_list(HWND parent, int id, int w, int h) {
    HWND list = CreateWindowExA(WS_EX_CLIENTEDGE, WC_LISTVIEWA, "",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
        LVS_ICON | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_AUTOARRANGE |
        LVS_SHAREIMAGELISTS,
        0, 0, w, h, parent, (HMENU)(UINT_PTR)id, g_hInstance, NULL);
    SendMessageA(list, LVM_SETIMAGELIST, LVSIL_NORMAL, (LPARAM)g_hIconsBig);
    SendMessageA(list, LVM_SETIMAGELIST, LVSIL_SMALL, (LPARAM)g_hIconsSmall);
    /* XP Explorer / desktop behaviour: smooth repaint, hover selection,
       border select and full label tooltips. */
    SendMessageA(list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP |
                 LVS_EX_BORDERSELECT | LVS_EX_TRACKSELECT);
    return list;
}

static void update_main_status(void) {
    if (!g_hMainStatus) return;
    char info[64];
    char profile[96];
    snprintf(info, sizeof(info), "%d computer%s", g_ComputerCount,
             g_ComputerCount == 1 ? "" : "s");
    snprintf(profile, sizeof(profile), "%dx%d  %d FPS  %d Mbps",
             g_Settings.width, g_Settings.height, g_Settings.fps,
             g_Settings.bitrate_mbps);
    status_set_part(g_hMainStatus, 1, info);
    status_set_part(g_hMainStatus, 2, profile);
}

static void update_apps_status(void) {
    if (!g_hAppsStatus) return;
    char info[64];
    snprintf(info, sizeof(info), "%d application%s", g_ServerInfo.app_count,
             g_ServerInfo.app_count == 1 ? "" : "s");
    status_set_part(g_hAppsStatus, 1, info);
    if (g_SelectedComputer >= 0 && g_SelectedComputer < g_ComputerCount) {
        status_set_part(g_hAppsStatus, 2, g_Computers[g_SelectedComputer].host);
    }
}

static void refresh_computer_list(void) {
    SendMessageA(g_hComputerList, LVM_DELETEALLITEMS, 0, 0);
    LVITEMA item;
    memset(&item, 0, sizeof(item));
    item.mask = LVIF_TEXT | LVIF_IMAGE;
    for (int i = 0; i < g_ComputerCount; i++) {
        item.iItem = i;
        item.iSubItem = 0;
        item.pszText = g_Computers[i].name;
        item.iImage = clamp_icon(g_Computers[i].icon);
        SendMessageA(g_hComputerList, LVM_INSERTITEMA, 0, (LPARAM)&item);
        debug_log("refresh computer %d: himl=%p icon_index=%d (raw=%d) count=%d",
                  i, (void*)g_hIconsBig, item.iImage, g_Computers[i].icon, g_IconCount);
    }
    if (g_SelectedComputer >= 0 && g_SelectedComputer < g_ComputerCount) {
        select_list_item(g_hComputerList, g_SelectedComputer);
    }

    update_main_status();

    InvalidateRect(g_hComputerList, NULL, TRUE);
    UpdateWindow(g_hComputerList);
}

static void refresh_app_list(void) {
    if (!g_hAppList) return;
    SendMessageA(g_hAppList, LVM_DELETEALLITEMS, 0, 0);
    LVITEMA item;
    memset(&item, 0, sizeof(item));
    item.mask = LVIF_TEXT | LVIF_IMAGE;
    for (int i = 0; i < g_ServerInfo.app_count; i++) {
        item.iItem = i;
        item.iSubItem = 0;
        item.pszText = g_ServerInfo.apps[i].name;
        item.iImage = get_app_icon_override(g_ServerInfo.apps[i].id);
        SendMessageA(g_hAppList, LVM_INSERTITEMA, 0, (LPARAM)&item);
    }
    if (g_ServerInfo.app_count > 0) {
        select_list_item(g_hAppList, 0);
    }

    update_apps_status();

    InvalidateRect(g_hAppList, NULL, TRUE);
    UpdateWindow(g_hAppList);
}

static int selected_list_item(HWND list) {
    return (int)SendMessageA(list, LVM_GETNEXTITEM, -1, LVNI_SELECTED);
}

static void select_list_item(HWND list, int index) {
    LVITEMA item;
    memset(&item, 0, sizeof(item));
    item.state = LVIS_SELECTED | LVIS_FOCUSED;
    item.stateMask = LVIS_SELECTED | LVIS_FOCUSED;
    SendMessageA(list, LVM_SETITEMSTATE, index, (LPARAM)&item);
}

static void set_view(HWND list, int view, HMENU menu) {
    if (!list) return;
    SendMessageA(list, ML_LVM_SETVIEW, view, 0);
    if (menu) {
        CheckMenuItem(menu, IDM_VIEW_ICONS, view == ML_LV_VIEW_ICON ? MF_CHECKED : MF_UNCHECKED);
        CheckMenuItem(menu, IDM_VIEW_LIST, view == ML_LV_VIEW_LIST ? MF_CHECKED : MF_UNCHECKED);
    }
}

/* ------------------------------------------------------------------ */
/* Connection, pairing, streaming                                      */
/* ------------------------------------------------------------------ */

static void show_apps_window(void);
static void connect_computer(int index);
static void start_pairing(void);

static void set_status(HWND hwnd, const char* text) {
    if (!hwnd) return;
    char cls[32];
    GetClassNameA(hwnd, cls, sizeof(cls));
    if (_stricmp(cls, STATUSCLASSNAMEA) == 0) {
        status_set_text(hwnd, text);
    } else {
        SetWindowTextA(hwnd, text);
        UpdateWindow(hwnd);
    }
}

static void show_apps_window(void) {
    if (!g_hAppsWnd) {
        int x, y;
        workarea_center(BROWSER_W, BROWSER_H, &x, &y);
        g_hAppsWnd = CreateWindowExA(WS_EX_WINDOWEDGE, "MoonlightXPAppsWnd",
            "Moonlight XP", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            x, y, BROWSER_W, BROWSER_H,
            NULL, NULL, g_hInstance, NULL);
        if (!g_hAppsWnd) return;
    }
    char title[256];
    if (g_SelectedComputer >= 0) {
        snprintf(title, sizeof(title), "Moonlight XP - Conectat la %s",
                 g_Computers[g_SelectedComputer].name);
    } else {
        snprintf(title, sizeof(title), "Moonlight XP - Conectat");
    }
    SetWindowTextA(g_hAppsWnd, title);
    ShowWindow(g_hAppsWnd, SW_SHOW);
    UpdateWindow(g_hAppsWnd);
    SetForegroundWindow(g_hAppsWnd);
    ShowWindow(g_hMainWnd, SW_HIDE);
}

static void connect_computer(int index) {
    if (index < 0 || index >= g_ComputerCount) {
        MessageBoxA(g_hMainWnd, "Select a computer first (double-click it).", "Moonlight XP", MB_ICONINFORMATION);
        return;
    }

    g_SelectedComputer = index;
    save_data();

    const char* host = g_Computers[index].host;
    set_status(g_hMainStatus, "Status: Connecting...");

    memset(&g_ServerInfo, 0, sizeof(g_ServerInfo));
    if (!nv_get_server_info(host, 47984, &g_ServerInfo)) {
        char msg[256];
        snprintf(msg, sizeof(msg), "Cannot reach '%s'.\r\nCheck the IP and that Sunshine is running.", host);
        MessageBoxA(g_hMainWnd, msg, "Connection failed", MB_ICONERROR);
        set_status(g_hMainStatus, "Status: Connection failed.");
        return;
    }

    bool app_ok = nv_get_app_list(host, g_ServerInfo.https_port, &g_Ident, &g_ServerInfo);
    if (app_ok && g_ServerInfo.app_count > 0) g_ServerInfo.is_paired = true;

    show_apps_window();
    refresh_app_list();

    char status[300];
    if (g_ServerInfo.is_paired) {
        snprintf(status, sizeof(status), "Connected to %s (%s) - %d applications. Double-click an app to stream.",
                 g_ServerInfo.hostname[0] ? g_ServerInfo.hostname : host,
                 g_ServerInfo.server_version, g_ServerInfo.app_count);
    } else {
        snprintf(status, sizeof(status), "Connected to %s but NOT paired. Use Pair -> Create New Pair.",
                 g_ServerInfo.hostname[0] ? g_ServerInfo.hostname : host);
    }
    set_status(g_hAppsStatus, status);
}

static DWORD WINAPI PairThreadProc(LPVOID lpParam) {
    PairThreadParams* params = (PairThreadParams*)lpParam;
    bool success = nv_pair_server(params->host, params->https_port, &g_Ident, params->pin);
    PostMessageA(g_hMainWnd, WM_USER_PAIR_DONE, success ? 1 : 0, 0);
    return 0;
}

static void start_pairing(void) {
    if (g_SelectedComputer < 0 || g_SelectedComputer >= g_ComputerCount) {
        MessageBoxA(g_hMainWnd, "Select a computer first, then use Pair -> Create New Pair.",
                    "Moonlight XP", MB_ICONINFORMATION);
        return;
    }

    const char* host = g_Computers[g_SelectedComputer].host;
    strncpy(g_PairParams.host, host, sizeof(g_PairParams.host) - 1);
    g_PairParams.host[sizeof(g_PairParams.host) - 1] = '\0';
    g_PairParams.https_port = g_ServerInfo.https_port > 0 ? g_ServerInfo.https_port : 47984;

    int pinNum = rand() % 10000;
    snprintf(g_PairParams.pin, sizeof(g_PairParams.pin), "%04d", pinNum);

    char statusBuf[256];
    snprintf(statusBuf, sizeof(statusBuf), "Pairing with %s... Enter PIN [ %s ] on the server!",
             g_Computers[g_SelectedComputer].name, g_PairParams.pin);
    set_status(g_hAppsWnd && IsWindowVisible(g_hAppsWnd) ? g_hAppsStatus : g_hMainStatus, statusBuf);

    if (g_hPairThread) CloseHandle(g_hPairThread);
    g_hPairThread = CreateThread(NULL, 0, PairThreadProc, &g_PairParams, 0, NULL);
}

static void on_pair_done(bool success) {
    if (success) {
        g_ServerInfo.is_paired = true;
        if (g_hAppsWnd && IsWindow(g_hAppsWnd)) {
            connect_computer(g_SelectedComputer);
        } else {
            set_status(g_hMainStatus, "Status: Paired. Open the connection to see apps.");
        }
    } else {
        MessageBoxA(g_hAppsWnd && IsWindowVisible(g_hAppsWnd) ? g_hAppsWnd : g_hMainWnd,
                    "Pairing failed or timed out. Enter the PIN in Sunshine's web UI before it expires.",
                    "Pairing Error", MB_ICONERROR);
        set_status(g_hMainStatus, "Status: Pairing failed.");
    }
}

static void start_streaming(int app_index) {
    if (g_IsStreaming) return;
    if (app_index < 0 || app_index >= g_ServerInfo.app_count) {
        MessageBoxA(g_hAppsWnd, "Select an application first (double-click it).", "Moonlight XP", MB_ICONINFORMATION);
        return;
    }
    if (g_SelectedComputer < 0) return;

    strncpy(g_StreamSettings.host, g_Computers[g_SelectedComputer].host,
            sizeof(g_StreamSettings.host) - 1);
    g_StreamSettings.host[sizeof(g_StreamSettings.host) - 1] = '\0';
    g_StreamSettings.app_id = g_ServerInfo.apps[app_index].id;
    g_StreamSettings.width = g_Settings.width;
    g_StreamSettings.height = g_Settings.height;
    g_StreamSettings.fps = g_Settings.fps;
    g_StreamSettings.bitrate_kbps = g_Settings.bitrate_mbps * 1000;
    g_StreamSettings.fullscreen = g_Settings.fullscreen;
    g_StreamSettings.packet_size = g_Settings.packet_size;

    snprintf(g_StreamTitle, sizeof(g_StreamTitle), "Conectat la %s - %s",
             g_Computers[g_SelectedComputer].name, g_ServerInfo.apps[app_index].name);

    ShowWindow(g_hAppsWnd, SW_HIDE);
    if (g_hStreamThread) CloseHandle(g_hStreamThread);
    g_hStreamThread = CreateThread(NULL, 0, StreamThreadProc, &g_StreamSettings, 0, NULL);
    if (!g_hStreamThread) {
        ShowWindow(g_hAppsWnd, SW_SHOW);
        MessageBoxA(g_hAppsWnd, "Could not start the streaming thread.", "Error", MB_ICONERROR);
    }
}

static void quit_host_session_silent(void) {
    if (g_SelectedComputer < 0) return;
    int port = g_ServerInfo.https_port > 0 ? g_ServerInfo.https_port : 47984;
    log_message("[Moonlight] Sending /cancel to %s to stop the host session\n",
                g_Computers[g_SelectedComputer].host);
    nv_quit_app(g_Computers[g_SelectedComputer].host, port, &g_Ident);
}

static void quit_app_on_host(void) {
    if (g_SelectedComputer < 0) return;
    if (nv_quit_app(g_Computers[g_SelectedComputer].host, g_ServerInfo.https_port, &g_Ident)) {
        MessageBoxA(g_hAppsWnd, "Quit request sent to the server.\r\n\r\n"
                                "Any app running there will now close.",
                    "Quit App", MB_OK);
    } else {
        MessageBoxA(g_hAppsWnd, "Could not reach the server. Check the IP address and that Sunshine is running.",
                    "Quit App", MB_ICONWARNING);
    }
}

/* Right-click menu shared by the computers and applications list views.
   kind 0 = computers, kind 1 = applications. */
static void show_context_menu(HWND hwnd, int kind) {
    POINT pt;
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    if (kind == 0) {
        AppendMenuA(menu, MF_STRING, IDM_FILE_OPEN, "Open Connection");
        AppendMenuA(menu, MF_STRING, IDM_CTX_CHANGEICON, "Change icon...");
        AppendMenuA(menu, MF_STRING, IDM_FILE_EDIT, "Rename / Edit...");
        AppendMenuA(menu, MF_STRING, IDM_FILE_REMOVE, "Remove Computer");
    } else {
        AppendMenuA(menu, MF_STRING, IDM_STREAM_START, "Start Streaming");
        AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
        AppendMenuA(menu, MF_STRING, IDM_CTX_CHANGEAPPICON, "Change app icon...");
        AppendMenuA(menu, MF_STRING, IDM_CTX_CHANGEPCICON, "Change computer icon...");
        AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
        AppendMenuA(menu, MF_STRING, IDM_APP_QUIT, "Quit App on Host");
    }
    TrackPopupMenuEx(menu, TPM_LEFTALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd, NULL);
    DestroyMenu(menu);
}

/* Select the item under the right-click cursor before showing the menu. */
static bool select_item_under_cursor(HWND list, int* indexOut) {
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(list, &pt);
    LVHITTESTINFO hti;
    memset(&hti, 0, sizeof(hti));
    hti.pt = pt;
    int idx = (int)SendMessageA(list, LVM_HITTEST, 0, (LPARAM)&hti);
    if (idx >= 0) {
        select_list_item(list, idx);
        if (indexOut) *indexOut = idx;
        return true;
    }
    if (indexOut) *indexOut = selected_list_item(list);
    return false;
}

/* ------------------------------------------------------------------ */
/* Apps window                                                         */
/* ------------------------------------------------------------------ */

static LRESULT CALLBACK AppsWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_CREATE:
        g_hAppsMenu = build_menu(1);
        SetMenu(hwnd, g_hAppsMenu);
        g_hAppList = create_icon_list(hwnd, IDC_APP_LIST, 500, 350);
        g_hAppsStatus = create_status_bar(hwnd, IDC_APPS_STATUS);
        set_status(g_hAppsStatus, "Double-click an application to start streaming.");
        status_set_part(g_hAppsStatus, 1, "0 applications");
        status_set_part(g_hAppsStatus, 2, "");
        set_view(g_hAppList, g_Settings.default_view, g_hAppsMenu);
        apply_xp_font(hwnd);
        layout_browser(hwnd, g_hAppList, g_hAppsStatus, 1);
        return 0;

    case WM_GETMINMAXINFO: {
        MINMAXINFO* mmi = (MINMAXINFO*)lParam;
        mmi->ptMinTrackSize.x = 600;
        mmi->ptMinTrackSize.y = 420;
        return 0;
    }

    case WM_SIZE:
        layout_browser(hwnd, g_hAppList, g_hAppsStatus, 1);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        char subtitle[224];
        if (g_SelectedComputer >= 0 && g_SelectedComputer < g_ComputerCount) {
            snprintf(subtitle, sizeof(subtitle), "%s  -  applications on the host  -  double-click to stream",
                     g_Computers[g_SelectedComputer].name);
        } else {
            snprintf(subtitle, sizeof(subtitle), "Applications on the host - double-click to stream");
        }
        paint_banner(hwnd, "Moonlight XP", subtitle);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_TB_START:
        case IDM_STREAM_START:
            start_streaming(selected_list_item(g_hAppList));
            return 0;
        case IDM_TB_QUITAPP:
        case IDM_APP_QUIT:
            quit_app_on_host();
            return 0;
        case IDM_TB_PAIR:
        case IDM_PAIR_NEW:
            start_pairing();
            return 0;
        case IDM_TB_SETTINGS:
        case IDM_SETTINGS:
            show_settings(hwnd);
            return 0;
        case IDM_TB_BACK:
        case IDM_FILE_CLOSECONN:
            ShowWindow(hwnd, SW_HIDE);
            ShowWindow(g_hMainWnd, SW_SHOW);
            SetForegroundWindow(g_hMainWnd);
            set_status(g_hAppsStatus, "Status: Connection closed.");
            set_status(g_hMainStatus, "Status: Ready. Double-click a computer to connect, or File -> Add Computer.");
            return 0;
        case IDM_CTX_CHANGEAPPICON: {
            int appIdx = selected_list_item(g_hAppList);
            if (appIdx >= 0 && appIdx < g_ServerInfo.app_count) {
                int current = get_app_icon_override(g_ServerInfo.apps[appIdx].id);
                if (show_icon_picker(hwnd, current)) {
                    set_app_icon_override(g_ServerInfo.apps[appIdx].id, g_PickerResult);
                    refresh_app_list();
                    set_status(g_hAppsStatus, "Status: Application icon changed and saved.");
                }
            }
            return 0;
        }
        case IDM_CTX_CHANGEPCICON:
            if (g_SelectedComputer >= 0) {
                if (show_icon_picker(hwnd, g_Computers[g_SelectedComputer].icon)) {
                    g_Computers[g_SelectedComputer].icon = g_PickerResult;
                    save_data();
                    refresh_computer_list();
                    set_status(g_hAppsStatus, "Status: Computer icon changed and saved.");
                }
            }
            return 0;
        case IDM_VIEW_ICONS:
            set_view(g_hAppList, ML_LV_VIEW_ICON, g_hAppsMenu);
            return 0;
        case IDM_VIEW_LIST:
            set_view(g_hAppList, ML_LV_VIEW_LIST, g_hAppsMenu);
            return 0;
        case IDM_ABOUT:
            show_about(hwnd);
            return 0;
        case IDM_FILE_EXIT:
            PostMessageA(g_hMainWnd, WM_COMMAND, IDM_FILE_EXIT, 0);
            return 0;
        }
        return 0;

    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)lParam;
        if (nh->idFrom == IDC_APP_LIST && nh->code == NM_CUSTOMDRAW) {
            NMLVCUSTOMDRAW* cd = (NMLVCUSTOMDRAW*)lParam;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYPOSTPAINT;
            if (cd->nmcd.dwDrawStage == CDDS_POSTPAINT) {
                if (SendMessageA(g_hAppList, LVM_GETITEMCOUNT, 0, 0) == 0) {
                    draw_empty_list_hint(cd->nmcd.hdc, g_hAppList, 1);
                }
                return CDRF_DODEFAULT;
            }
            return CDRF_DODEFAULT;
        }
        if (nh->idFrom == IDC_APP_LIST && nh->code == LVN_KEYDOWN) {
            NMLVKEYDOWN* kd = (NMLVKEYDOWN*)lParam;
            if (kd->wVKey == VK_RETURN) {
                start_streaming(selected_list_item(g_hAppList));
                return 0;
            }
        }
        if (nh->idFrom == IDC_APP_LIST && nh->code == NM_DBLCLK) {
            start_streaming(selected_list_item(g_hAppList));
            return 0;
        }
        if (nh->idFrom == IDC_APP_LIST && nh->code == NM_RCLICK) {
            select_item_under_cursor(g_hAppList, NULL);
            show_context_menu(hwnd, 1);
            return 0;
        }
        return 0;
    }

    case WM_CLOSE:
        /* While connected, X must stop the host session, not leave it paused. */
        quit_host_session_silent();
        ShowWindow(hwnd, SW_HIDE);
        ShowWindow(g_hMainWnd, SW_SHOW);
        SetForegroundWindow(g_hMainWnd);
        return 0;

    case WM_DESTROY:
        if (g_hAppsMenu) DestroyMenu(g_hAppsMenu);
        g_hAppsMenu = NULL;
        g_hAppsWnd = NULL;
        g_hAppList = NULL;
        g_hAppsStatus = NULL;
        return 0;
    }

    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

/* ------------------------------------------------------------------ */
/* Main window                                                         */
/* ------------------------------------------------------------------ */

static void show_about(HWND parent) {
    MessageBoxA(parent,
        "Moonlight for Windows XP\n\n"
        "Native client for Windows XP SP3 (32-bit).\n"
        "H.264 software decoding, Opus stereo audio.\n\n"
        "Build 2026-12-05",
        "About Moonlight XP", MB_ICONINFORMATION);
}

static LRESULT CALLBACK MainWndProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_CREATE:
        g_hMainMenu = build_menu(0);
        SetMenu(hwnd, g_hMainMenu);
        g_hComputerList = create_icon_list(hwnd, IDC_COMPUTER_LIST, 500, 330);
        g_hMainStatus = create_status_bar(hwnd, IDC_MAIN_STATUS);
        set_status(g_hMainStatus, "Ready. Double-click a computer to connect.");
        set_view(g_hComputerList, g_Settings.default_view, g_hMainMenu);
        apply_xp_font(hwnd);
        refresh_computer_list();
        layout_browser(hwnd, g_hComputerList, g_hMainStatus, 0);
        return 0;

    case WM_GETMINMAXINFO: {
        MINMAXINFO* mmi = (MINMAXINFO*)lParam;
        mmi->ptMinTrackSize.x = 600;
        mmi->ptMinTrackSize.y = 420;
        return 0;
    }

    case WM_SIZE:
        layout_browser(hwnd, g_hComputerList, g_hMainStatus, 0);
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        paint_banner(hwnd, "Moonlight XP", "My Computers  -  double-click a computer to connect");
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_TB_OPEN:
        case IDM_FILE_OPEN:
            connect_computer(selected_list_item(g_hComputerList));
            return 0;
        case IDM_TB_ADD:
        case IDM_FILE_ADD: {
            if (g_ComputerCount >= MAX_COMPUTERS) {
                MessageBoxA(hwnd, "Maximum number of computers reached.", "Moonlight XP", MB_ICONWARNING);
                return 0;
            }
            Computer c;
            memset(&c, 0, sizeof(c));
            c.icon = 0;
            if (show_computer_editor(hwnd, &c)) {
                g_Computers[g_ComputerCount++] = c;
                g_SelectedComputer = g_ComputerCount - 1;
                save_data();
                refresh_computer_list();
                set_status(g_hMainStatus, "Status: Computer added. Double-click it to connect.");
            }
            return 0;
        }
        case IDM_TB_EDIT:
        case IDM_FILE_EDIT: {
            int sel = selected_list_item(g_hComputerList);
            if (sel < 0) {
                MessageBoxA(hwnd, "Select a computer first.", "Moonlight XP", MB_ICONINFORMATION);
                return 0;
            }
            if (show_computer_editor(hwnd, &g_Computers[sel])) {
                g_SelectedComputer = sel;
                save_data();
                refresh_computer_list();
            }
            return 0;
        }
        case IDM_TB_REMOVE:
        case IDM_FILE_REMOVE: {
            int sel = selected_list_item(g_hComputerList);
            if (sel < 0) {
                MessageBoxA(hwnd, "Select a computer first.", "Moonlight XP", MB_ICONINFORMATION);
                return 0;
            }
            char msg[256];
            snprintf(msg, sizeof(msg), "Remove '%s' from the list?", g_Computers[sel].name);
            if (MessageBoxA(hwnd, msg, "Moonlight XP", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                for (int i = sel; i < g_ComputerCount - 1; i++) {
                    g_Computers[i] = g_Computers[i + 1];
                }
                g_ComputerCount--;
                g_SelectedComputer = g_ComputerCount > 0 ? 0 : -1;
                save_data();
                refresh_computer_list();
            }
            return 0;
        }
        case IDM_CTX_CHANGEICON: {
            int sel = selected_list_item(g_hComputerList);
            if (sel >= 0 && sel < g_ComputerCount) {
                g_EditComputer = g_Computers[sel];
                if (show_icon_picker(hwnd, g_Computers[sel].icon)) {
                    debug_log("change icon (context): himl=%p sel=%d old=%d new=%d count=%d",
                              (void*)g_hIconsBig, sel, g_Computers[sel].icon, g_PickerResult, g_IconCount);
                    g_Computers[sel].icon = g_PickerResult;
                    g_SelectedComputer = sel;
                    save_data();
                    refresh_computer_list();
                    if (g_DebugMode) debug_dump_image(g_PickerResult, "changed");
                    set_status(g_hMainStatus, "Status: Icon changed and saved.");
                }
            }
            return 0;
        }
        case IDM_VIEW_ICONS:
            set_view(g_hComputerList, ML_LV_VIEW_ICON, g_hMainMenu);
            return 0;
        case IDM_VIEW_LIST:
            set_view(g_hComputerList, ML_LV_VIEW_LIST, g_hMainMenu);
            return 0;
        case IDM_TB_PAIR:
        case IDM_PAIR_NEW:
            start_pairing();
            return 0;
        case IDM_TB_SETTINGS:
        case IDM_SETTINGS:
            show_settings(hwnd);
            return 0;
        case IDM_ABOUT:
            show_about(hwnd);
            return 0;
        case IDM_FILE_EXIT:
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;

    case WM_USER_PAIR_DONE:
        on_pair_done(wParam != 0);
        return 0;

    case WM_NOTIFY: {
        NMHDR* nh = (NMHDR*)lParam;
        if (nh->idFrom == IDC_COMPUTER_LIST && nh->code == NM_CUSTOMDRAW) {
            NMLVCUSTOMDRAW* cd = (NMLVCUSTOMDRAW*)lParam;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYPOSTPAINT;
            if (cd->nmcd.dwDrawStage == CDDS_POSTPAINT) {
                if (SendMessageA(g_hComputerList, LVM_GETITEMCOUNT, 0, 0) == 0) {
                    draw_empty_list_hint(cd->nmcd.hdc, g_hComputerList, 0);
                }
                return CDRF_DODEFAULT;
            }
            return CDRF_DODEFAULT;
        }
        if (nh->idFrom == IDC_COMPUTER_LIST && nh->code == LVN_KEYDOWN) {
            NMLVKEYDOWN* kd = (NMLVKEYDOWN*)lParam;
            if (kd->wVKey == VK_RETURN) {
                PostMessageA(hwnd, WM_COMMAND, IDM_FILE_OPEN, 0);
                return 0;
            }
            if (kd->wVKey == VK_DELETE) {
                PostMessageA(hwnd, WM_COMMAND, IDM_FILE_REMOVE, 0);
                return 0;
            }
            if (kd->wVKey == VK_F2) {
                PostMessageA(hwnd, WM_COMMAND, IDM_FILE_EDIT, 0);
                return 0;
            }
            if (kd->wVKey == VK_INSERT) {
                PostMessageA(hwnd, WM_COMMAND, IDM_FILE_ADD, 0);
                return 0;
            }
        }
        if (nh->idFrom == IDC_COMPUTER_LIST && nh->code == NM_DBLCLK) {
            connect_computer(selected_list_item(g_hComputerList));
            return 0;
        }
        if (nh->idFrom == IDC_COMPUTER_LIST && nh->code == NM_RCLICK) {
            select_item_under_cursor(g_hComputerList, NULL);
            show_context_menu(hwnd, 0);
            return 0;
        }
        return 0;
    }

    case WM_DESTROY:
        if (g_hMainMenu) DestroyMenu(g_hMainMenu);
        if (g_hAppsWnd && IsWindow(g_hAppsWnd)) DestroyWindow(g_hAppsWnd);
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

/* ------------------------------------------------------------------ */
/* WinMain                                                             */
/* ------------------------------------------------------------------ */

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    g_hInstance = hInstance;

    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
    CoInitialize(NULL);
    psa_crypto_init();

    INITCOMMONCONTROLSEX icex;
    icex.dwSize = sizeof(INITCOMMONCONTROLSEX);
    icex.dwICC = ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES;
    InitCommonControlsEx(&icex);

    srand((unsigned int)time(NULL));
    nv_init_client_identity(&g_Ident, NULL);

    init_ini_path();
    debug_mode_init();
    debug_log("debug mode=%d", g_DebugMode ? 1 : 0);

    GetModuleFileNameA(NULL, g_StreamLogPath, sizeof(g_StreamLogPath));
    {
        char* slash = strrchr(g_StreamLogPath, '\\');
        if (slash) *(slash + 1) = '\0';
    }
    strncat(g_StreamLogPath, "ml-stream.log",
            sizeof(g_StreamLogPath) - strlen(g_StreamLogPath) - 1);

    load_custom_icons();
    init_icons();
    load_data();
    if (g_DebugMode && g_ComputerCount > 0) {
        debug_log("debug: forcing computer 0 icon from %d to 5", g_Computers[0].icon);
        g_Computers[0].icon = 5;
    }
    apply_runtime_settings(g_Settings.icon_size != 48);
    if (g_DebugMode && g_ComputerCount > 0) {
        save_data();
        debug_log("debug: computer 0 icon saved as %d", g_Computers[0].icon);
    }

    WNDCLASSEXA wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.hInstance = hInstance;

    wc.lpfnWndProc = MainWndProc;
    wc.lpszClassName = "MoonlightXPMainWnd";
    RegisterClassExA(&wc);

    wc.lpfnWndProc = AppsWndProc;
    wc.lpszClassName = "MoonlightXPAppsWnd";
    RegisterClassExA(&wc);

    wc.lpfnWndProc = ComputerEditorProc;
    wc.lpszClassName = "MoonlightComputerEditor";
    RegisterClassExA(&wc);

    wc.lpfnWndProc = SettingsProc;
    wc.lpszClassName = "MoonlightSettings";
    RegisterClassExA(&wc);

    wc.lpfnWndProc = IconPickerProc;
    wc.lpszClassName = "MoonlightIconPicker";
    RegisterClassExA(&wc);

    int mainX, mainY;
    workarea_center(BROWSER_W, BROWSER_H, &mainX, &mainY);

    g_hMainWnd = CreateWindowExA(
        WS_EX_WINDOWEDGE, "MoonlightXPMainWnd", "Moonlight for Windows XP",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        mainX, mainY, BROWSER_W, BROWSER_H,
        NULL, NULL, hInstance, NULL);

    if (!g_hMainWnd) return 1;

    ShowWindow(g_hMainWnd, nCmdShow);
    UpdateWindow(g_hMainWnd);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    CoUninitialize();
    WSACleanup();
    return (int)msg.wParam;
}

