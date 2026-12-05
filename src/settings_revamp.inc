/*
 * Settings dialog: category list on the left, option panels on the right.
 *
 * The include is compiled as part of main.c so it can reuse the fonts,
 * colours and header painter defined there. Each control id is grouped by
 * category, which is what lets the dialog show and hide whole panels without
 * tracking every control individually.
 */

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
#define SETTINGS_H        600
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
        draw_setting_hint(hdc, SET_TEXT_LEFT, 428, 470,
            "All preferences are saved in moonlight.ini next to MoonlightXP.exe. "
            "Saved computers are never removed by the reset button.");
        break;
    case 1:
        draw_setting_section(hdc, 148, right, "Stream quality");
        draw_setting_section(hdc, 296, right, "Renderer and recovery");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 444, 470,
            "H.264 software decode. 1280x720 at 30 FPS and 4 Mbps is the safe "
            "default for a Tablet PC; raise it only after a stable test.");
        break;
    case 2:
        draw_setting_section(hdc, 148, right, "Output");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 272, 470,
            "Stereo Opus at 48 kHz. Choose WaveOut if DirectSound crackles on "
            "older XP audio drivers.");
        break;
    case 3:
        draw_setting_section(hdc, 148, right, "Mouse and gamepads");
        draw_setting_section(hdc, 266, right, "Streaming hotkeys");
        draw_setting_section(hdc, 396, right, "Tablet PC pen");
        draw_setting_hint(hdc, 330, 286, 120, "Key");
        draw_setting_hint(hdc, 532, 286, 120, "Modifiers");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 476, 470,
            "Tap = left click; press and hold ~0.6 s = right click. "
            "Mouse input resumes automatically when the pen is put away.");
        break;
    case 4:
        draw_setting_section(hdc, 148, right, "Network");
        draw_setting_section(hdc, 240, right, "Logs");
        draw_setting_hint(hdc, SET_TEXT_LEFT, 302, 470,
            "ml-stream.log and ml-video.log are written next to the EXE. "
            "Debug mode also writes moonlight-debug.log and image dumps.");
        break;
    default:
        draw_setting_section(hdc, 148, right, "Appearance");
        draw_setting_section(hdc, 330, right, "Header preview");
        draw_settings_preview(hdc, SET_TEXT_LEFT, 356, 482, 56);
        draw_setting_hint(hdc, SET_TEXT_LEFT, 424, 470,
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
        add_setting_label(hwnd, 1402, "Settings file:", SET_TEXT_LEFT, 222, 100, 18);
        add_setting_path(hwnd, 1403, g_IniPath, 342, 222, 380, 18);
        add_setting_label(hwnd, 1404, "Stream log:", SET_TEXT_LEFT, 246, 100, 18);
        add_setting_path(hwnd, 1408, g_StreamLogPath, 342, 246, 380, 18);
        CreateWindowA("BUTTON", "Open settings folder", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      SET_TEXT_LEFT, 274, 150, 26, hwnd, (HMENU)1405, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Open stream log", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      396, 274, 140, 26, hwnd, (HMENU)1406, g_hInstance, NULL);
        CreateWindowA("BUTTON", "Restore defaults", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                      SET_TEXT_LEFT, 306, 170, 26, hwnd, (HMENU)1407, g_hInstance, NULL);
        add_setting_check(hwnd, 1410, "Enable logging to files (ml-stream.log / ml-video.log)", SET_TEXT_LEFT, 372, 470);
        add_setting_label(hwnd, 1409, "Changes apply immediately after OK or Apply.", SET_TEXT_LEFT, 400, 470, 18);

        /* Video */
        add_setting_label(hwnd, 1420, "Resolution:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1421, 398, 173, 320, 190);
        add_setting_label(hwnd, 1422, "Frame rate:", SET_TEXT_LEFT, 206, 150, 18);
        add_setting_combo(hwnd, 1423, 398, 203, 320, 110);
        add_setting_label(hwnd, 1424, "Bitrate:", SET_TEXT_LEFT, 236, 150, 18);
        add_setting_combo(hwnd, 1425, 398, 233, 320, 190);
        add_setting_check(hwnd, 1426, "Start fullscreen", 398, 264, 300);
        add_setting_label(hwnd, 1427, "Renderer:", SET_TEXT_LEFT, 324, 150, 18);
        add_setting_combo(hwnd, 1428, 398, 321, 320, 110);
        add_setting_label(hwnd, 1429, "Request keyframe after:", SET_TEXT_LEFT, 354, 150, 18);
        add_setting_combo(hwnd, 1430, 398, 351, 320, 160);
        add_setting_label(hwnd, 1431, "Auto reconnects:", SET_TEXT_LEFT, 384, 150, 18);
        add_setting_combo(hwnd, 1432, 398, 381, 320, 160);
        add_setting_check(hwnd, 1433, "Show FPS / RTT in the stream title", 398, 412, 320);

        /* Audio */
        add_setting_check(hwnd, 1450, "Enable audio", SET_TEXT_LEFT, 176, 300);
        add_setting_label(hwnd, 1451, "Backend:", SET_TEXT_LEFT, 206, 150, 18);
        add_setting_combo(hwnd, 1452, 398, 203, 320, 140);
        add_setting_label(hwnd, 1453, "Volume:", SET_TEXT_LEFT, 236, 150, 18);
        add_setting_combo(hwnd, 1454, 398, 233, 320, 150);

        /* Input */
        add_setting_label(hwnd, 1470, "Mouse sensitivity:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1471, 398, 173, 320, 180);
        add_setting_check(hwnd, 1472, "Enable XInput gamepads", SET_TEXT_LEFT, 208, 300);
        add_setting_check(hwnd, 1473, "Enable keyboard hotkeys", SET_TEXT_LEFT, 234, 300);
        add_setting_label(hwnd, 1474, "Quit stream", SET_TEXT_LEFT, 308, 90, 18);
        add_setting_combo(hwnd, 1475, 330, 305, 132, 300);
        add_setting_label(hwnd, 1478, "Modifiers", 466, 308, 64, 18);
        add_setting_combo(hwnd, 1479, 532, 305, 186, 200);
        add_setting_label(hwnd, 1476, "Toggle mouse", SET_TEXT_LEFT, 336, 90, 18);
        add_setting_combo(hwnd, 1477, 330, 333, 132, 300);
        add_setting_label(hwnd, 1480, "Modifiers", 466, 336, 64, 18);
        add_setting_combo(hwnd, 1481, 532, 333, 186, 200);
        add_setting_label(hwnd, 1483, "Fullscreen", SET_TEXT_LEFT, 364, 90, 18);
        add_setting_combo(hwnd, 1484, 330, 361, 132, 300);
        add_setting_label(hwnd, 1485, "Modifiers", 466, 364, 64, 18);
        add_setting_combo(hwnd, 1486, 532, 361, 186, 200);
        add_setting_check(hwnd, 1487, "Enable pen/tablet input (Tablet PC)", SET_TEXT_LEFT, 424, 470);
        add_setting_check(hwnd, 1488, "Invert pen buttons (tap = right click)", SET_TEXT_LEFT, 450, 470);
        add_setting_label(hwnd, 1482, "Scroll Lock / Pause are good mouse-toggle keys.", SET_TEXT_LEFT, 476, 470, 18);

        /* Network & logs */
        add_setting_label(hwnd, 1500, "Packet size:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1501, 398, 173, 320, 160);
        add_setting_label(hwnd, 1502, "Request timeout:", SET_TEXT_LEFT, 206, 150, 18);
        add_setting_combo(hwnd, 1503, 398, 203, 320, 160);
        add_setting_label(hwnd, 1504, "Log level:", SET_TEXT_LEFT, 268, 150, 18);
        add_setting_combo(hwnd, 1505, 398, 265, 320, 140);

        /* Interface */
        add_setting_label(hwnd, 1520, "Default view:", SET_TEXT_LEFT, 176, 150, 18);
        add_setting_combo(hwnd, 1521, 398, 173, 320, 120);
        add_setting_label(hwnd, 1522, "Icon size:", SET_TEXT_LEFT, 206, 150, 18);
        add_setting_combo(hwnd, 1523, 398, 203, 320, 140);
        add_setting_label(hwnd, 1524, "Colour scheme:", SET_TEXT_LEFT, 236, 150, 18);
        add_setting_combo(hwnd, 1525, 398, 233, 320, 140);
        add_setting_label(hwnd, 1526, "Font size:", SET_TEXT_LEFT, 266, 150, 18);
        add_setting_combo(hwnd, 1527, 398, 263, 320, 150);
        add_setting_check(hwnd, 1528, "Show status bar", 398, 294, 300);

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
