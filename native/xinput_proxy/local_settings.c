#define WIN32_LEAN_AND_MEAN
#include "local_settings.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <wchar.h>
#include <wctype.h>
#include <stdint.h>

enum {
    TIMER_SECONDS = 100, TIMER_VISIBLE, PLAYER1_PAD, PLAYER2_PAD, FIELD_SLOT,
    DEFENSE_CHANCE, DEFENSE_TURNS, SLOT_FIRST, EXTRA3 = SLOT_FIRST + 4, EXTRA4, OWNERS,
    CAMERA_ENABLED = OWNERS + 4, CAMERA_CORNER, CAMERA_OPACITY, CAMERA_ANGLE,
    CAMERA_CUSTOM, CAMERA_X, CAMERA_Y, CAMERA_WIDTH, CAMERA_HEIGHT, CAMERA_RADIUS,
    PAD_LAYOUTS, SETTINGS_PLAYERS, SETTINGS_BATTLE, SETTINGS_CAMERAS, SETTINGS_REACTION, CAMERA_EDGE_STRENGTH, CAMERA_EDGE_WIDTH,
    REACTION_CP_FIELD, REACTION_HP_FIELD, REACTION_STRENGTH_FIELD, REACTION_EP_COST_FIELD, PARRY_ENABLED, PARRY_PERCENT, REACTION_BUFF_FIRST
};

static const WCHAR binding_codes[] = L"0123456789ABCDEFGH";

BOOL local_settings_valid(const LocalSettings *settings) {
    const CameraWindowLayout *window = &settings->camera_window;
    if (window->x > 8191 || window->y > 8191 || window->width > 8191 || window->height > 8191 ||
        window->radius > 257 || window->edge_strength > 101 || window->edge_width > 512 || (window->custom_position != FALSE && window->custom_position != TRUE))
        return FALSE;
    for (unsigned player = 0; player < ARRAYSIZE(settings->layouts); ++player) {
        const PadLayout *layout = &settings->layouts[player];
        if (layout->flags > (PAD_INVERT_X | PAD_INVERT_Y | PAD_SWAP_STICKS)) return FALSE;
        for (unsigned action = 0; action < PAD_ACTION_COUNT; ++action)
            if (layout->bindings[action] >= PAD_BINDING_COUNT) return FALSE;
    }
    UINT a = settings->pad3, b = settings->pad4;
    if (a > 4 || b > 4 || (a && a == b) ||
        (a && (a == settings->player1 + 1 || a == settings->player2 + 1)) ||
        (b && (b == settings->player1 + 1 || b == settings->player2 + 1)) ||
        settings->owners > 255 || (!a && ((settings->owners >> 1) & ~settings->owners & 0x55)) ||
        (!b && (settings->owners & (settings->owners >> 1) & 0x55))) return FALSE;
    return settings->camera <= 2 && settings->camera_corner < 4 && settings->camera_angle < 2 &&
        (settings->camera_opacity == 0 || (settings->camera_opacity >= 10 && settings->camera_opacity <= 100)) &&
        settings->parry_mode <= 2 && settings->parry_counter_percent <= 100 &&
        settings->reaction_ep_cost <= 100 && settings->reaction_cp <= 200 && settings->reaction_hp <= 100 &&
        settings->reaction_buffs <= REACTION_BUFF_ALL && settings->reaction_strength <= 50 &&
        settings->seconds <= 600 && settings->defense_chance <= 100 &&
        settings->defense_turns >= 1 && settings->defense_turns <= REACTION_DEFENSE_MAX_TURNS &&
        settings->visible <= 1 && settings->visible >= 0 &&
        settings->player1 < 4 && settings->player2 < 4 &&
        settings->player1 != settings->player2 && settings->player2_slots < 16 && settings->field_slot >= 2 && settings->field_slot <= 4;
}

BOOL local_settings_read(const WCHAR *path, LocalSettings *settings) {
    WCHAR value[320];
    const DWORD length = GetPrivateProfileStringW(L"coop", L"local_options", L"", value, ARRAYSIZE(value), path);
    if (!length || length >= ARRAYSIZE(value) - 1) return FALSE;
    UINT fields[30] = {0, 0, 0, 0, 0, 0, REACTION_DEFENSE_DEFAULT_CHANCE, REACTION_DEFENSE_DEFAULT_TURNS,
        [23] = REACTION_DEFAULT_CP, [24] = REACTION_DEFAULT_HP,
        [25] = REACTION_BUFF_DEF, [26] = REACTION_DEFAULT_STRENGTH, [27] = REACTION_DEFAULT_EP_COST,
        [29] = PARRY_DEFAULT_COUNTER_PERCENT};
    const WCHAR *token = value;
    unsigned count = 0;
    for (;;) {
        while (iswspace(*token)) ++token;
        if (!*token || *token == L'|') break;
        if (count == ARRAYSIZE(fields) || *token < L'0' || *token > L'9') return FALSE;
        WCHAR *end;
        errno = 0;
        const unsigned long number = wcstoul(token, &end, 10);
        if (errno == ERANGE || number > UINT_MAX || (*end && !iswspace(*end))) return FALSE;
        fields[count++] = (UINT)number;
        token = end;
    }
    if (count < 6 || (count > 8 && count != 11 && count != 12 && count != 15 && count != 21 && count != 23 && count != 27 && count != 28 && count != 30) ||
        fields[1] > 1 || fields[20] > 1)
        return FALSE;
    LocalSettings loaded = {
        .seconds = fields[0], .visible = fields[1], .player1 = fields[2], .player2 = fields[3],
        .player2_slots = fields[4], .field_slot = fields[5], .defense_chance = fields[6], .defense_turns = fields[7],
        .reaction_cp = fields[23], .reaction_hp = fields[24], .reaction_buffs = fields[25],
        .reaction_strength = fields[26], .reaction_ep_cost = fields[27],
        .parry_mode = fields[28], .parry_counter_percent = fields[29],
        .pad3 = fields[8], .pad4 = fields[9], .owners = fields[10], .camera = fields[11],
        .camera_corner = fields[12], .camera_opacity = fields[13], .camera_angle = fields[14],
        .camera_window = {fields[15], fields[16], fields[17], fields[18], fields[19], fields[20], fields[21], fields[22]}
    };
    if (*token == L'|') {
        if (count != 21 && count != 23 && count != 27 && count != 28 && count != 30) return FALSE;
        ++token;
        for (unsigned player = 0; player < ARRAYSIZE(loaded.layouts); ++player) {
            if (player && *token++ != L'|') return FALSE;
            if (*token < L'0' || *token > L'7') return FALSE;
            loaded.layouts[player].flags = (unsigned char)(*token++ - L'0');
            for (unsigned action = 0; action < PAD_ACTION_COUNT; ++action) {
                if (!*token) return FALSE;
                const WCHAR *code = wcschr(binding_codes, *token++);
                if (!code) return FALSE;
                loaded.layouts[player].bindings[action] = (unsigned char)(code - binding_codes);
            }
        }
        while (iswspace(*token)) ++token;
        if (*token) return FALSE;
    }
    if (!local_settings_valid(&loaded)) return FALSE;
    *settings = loaded;
    return TRUE;
}

BOOL local_settings_save(const WCHAR *path, const LocalSettings *settings) {
    if (!local_settings_valid(settings)) return FALSE;
    WCHAR value[320];
    const CameraWindowLayout *window = &settings->camera_window;
    wsprintfW(value, L"%u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u",
              settings->seconds, (UINT)settings->visible,
              settings->player1, settings->player2, settings->player2_slots, settings->field_slot,
              settings->defense_chance, settings->defense_turns,
              settings->pad3, settings->pad4, settings->owners, settings->camera,
              settings->camera_corner, settings->camera_opacity, settings->camera_angle,
              window->x, window->y, window->width, window->height, window->radius, (UINT)window->custom_position,
              window->edge_strength, window->edge_width, settings->reaction_cp, settings->reaction_hp,
              settings->reaction_buffs, settings->reaction_strength, settings->reaction_ep_cost,
              settings->parry_mode, settings->parry_counter_percent);
    WCHAR *tail = value + wcslen(value);
    *tail++ = L' ';
    for (unsigned player = 0; player < ARRAYSIZE(settings->layouts); ++player) {
        const PadLayout *layout = &settings->layouts[player];
        *tail++ = L'|';
        *tail++ = L'0' + layout->flags;
        for (unsigned action = 0; action < PAD_ACTION_COUNT; ++action)
            *tail++ = binding_codes[layout->bindings[action]];
    }
    *tail = 0;
    if (!WritePrivateProfileStringW(L"coop", L"local_options", value, path)) return FALSE;
    WritePrivateProfileStringW(NULL, NULL, NULL, path);
    WCHAR written[ARRAYSIZE(value)];
    return GetPrivateProfileStringW(L"coop", L"local_options", L"", written, ARRAYSIZE(written), path) &&
        wcscmp(written, value) == 0;
}

BOOL local_settings_profile_path(const WCHAR *game_ini, WCHAR path[MAX_PATH]) {
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    static const WCHAR folder[] = L"\\ReverieCoop";
    if (!length || length >= MAX_PATH || length + ARRAYSIZE(folder) + 25 > MAX_PATH) return FALSE;
    CopyMemory(path + length, folder, sizeof(folder));
    if (!CreateDirectoryW(path, NULL)) {
        if (GetLastError() != ERROR_ALREADY_EXISTS) return FALSE;
        const DWORD attributes = GetFileAttributesW(path);
        if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) return FALSE;
    }
    WCHAR full_path[MAX_PATH];
    const DWORD full_length = GetFullPathNameW(game_ini, ARRAYSIZE(full_path), full_path, NULL);
    if (!full_length || full_length >= ARRAYSIZE(full_path)) return FALSE;
    CharLowerBuffW(full_path, full_length);
    uint64_t hash = UINT64_C(14695981039346656037);
    for (DWORD i = 0; i < full_length; ++i) {
        hash ^= full_path[i];
        hash *= UINT64_C(1099511628211);
    }
    const size_t directory_length = length + ARRAYSIZE(folder) - 1;
    return swprintf(path + directory_length, MAX_PATH - directory_length, L"\\F8-%08lx%08lx.ini",
                    (unsigned long)(hash >> 32), (unsigned long)(hash & 0xffffffffu)) > 0;
}

BOOL local_settings_save_profile(const WCHAR *profile, const LocalSettings *settings) {
    if (!local_settings_valid(settings)) return FALSE;
    WCHAR directory[MAX_PATH], temporary[MAX_PATH];
    const WCHAR *separator = wcsrchr(profile, L'\\');
    if (!separator || separator == profile || separator - profile >= MAX_PATH) return FALSE;
    const size_t length = (size_t)(separator - profile);
    CopyMemory(directory, profile, length * sizeof(*directory));
    directory[length] = 0;
    if (!GetTempFileNameW(directory, L"RVC", 0, temporary)) return FALSE;

    const BOOL saved = local_settings_save(temporary, settings) &&
        MoveFileExW(temporary, profile, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!saved) DeleteFileW(temporary);
    else WritePrivateProfileStringW(NULL, NULL, NULL, profile);
    return saved;
}

static HWND add_control(HWND dialog, const WCHAR *type, const WCHAR *label, DWORD style,
                        int id, int x, int y, int w, int h) {
    RECT rect = {x, y, x + w, y + h};
    MapDialogRect(dialog, &rect);
    HWND control = CreateWindowExW(0, type, label, WS_CHILD | WS_VISIBLE | style,
        rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, dialog,
        (HMENU)(INT_PTR)id, (HINSTANCE)GetWindowLongPtrW(dialog, GWLP_HINSTANCE), NULL);
    SendMessageW(control, WM_SETFONT, SendMessageW(dialog, WM_GETFONT, 0, 0), TRUE);
    return control;
}

static void add_choices(HWND dialog, int id, int x, int y, int width,
                        const WCHAR *const *choices, int count, int selected) {
    HWND combo = add_control(dialog, L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST,
                             id, x, y, width, 84);
    for (int i = 0; i < count; ++i) SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)choices[i]);
    SendMessageW(combo, CB_SETCURSEL, selected, 0);
}

static void number_setting(HWND dialog, int id, const WCHAR *label,
                           int x, int y, UINT value, int digits) {
    add_control(dialog, L"STATIC", label, 0, 0, x, y + 2, 113, 12);
    add_control(dialog, L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_NUMBER, id, x + 117, y, 35, 14);
    SendDlgItemMessageW(dialog, id, EM_SETLIMITTEXT, digits, 0);
    SetDlgItemInt(dialog, id, value, FALSE);
}

enum { LAYOUT_PLAYER = 200, LAYOUT_RESET, LAYOUT_INVERT_X, LAYOUT_INVERT_Y, LAYOUT_SWAP, LAYOUT_FIRST };

typedef struct LayoutEditor {
    PadLayout layouts[4];
    unsigned player;
} LayoutEditor;

static INT_PTR show_settings_dialog(HWND owner, HINSTANCE module, short width, short height,
                                   const WCHAR *title, DLGPROC proc, LPARAM data);

static void show_player_layout(HWND dialog, const LayoutEditor *editor) {
    const PadLayout *layout = &editor->layouts[editor->player];
    for (unsigned i = 0; i < PAD_ACTION_COUNT; ++i) {
        SendDlgItemMessageW(dialog, LAYOUT_FIRST + i, CB_SETCURSEL, layout->bindings[i], 0);
        EnableWindow(GetDlgItem(dialog, LAYOUT_FIRST + i),
                     editor->player || i < PAD_FIELD_ATTACK || i == PAD_REACTION);
    }
    CheckDlgButton(dialog, LAYOUT_INVERT_X, (layout->flags & PAD_INVERT_X) ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, LAYOUT_INVERT_Y, (layout->flags & PAD_INVERT_Y) ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(dialog, LAYOUT_SWAP, (layout->flags & PAD_SWAP_STICKS) ? BST_CHECKED : BST_UNCHECKED);
}

static void collect_player_layout(HWND dialog, LayoutEditor *editor) {
    PadLayout *layout = &editor->layouts[editor->player];
    for (unsigned i = 0; i < PAD_ACTION_COUNT; ++i)
        layout->bindings[i] = (unsigned char)SendDlgItemMessageW(dialog, LAYOUT_FIRST + i, CB_GETCURSEL, 0, 0);
    layout->flags =
        (IsDlgButtonChecked(dialog, LAYOUT_INVERT_X) == BST_CHECKED ? PAD_INVERT_X : 0) |
        (IsDlgButtonChecked(dialog, LAYOUT_INVERT_Y) == BST_CHECKED ? PAD_INVERT_Y : 0) |
        (IsDlgButtonChecked(dialog, LAYOUT_SWAP) == BST_CHECKED ? PAD_SWAP_STICKS : 0);
}

static INT_PTR CALLBACK layout_proc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    LayoutEditor *editor = (LayoutEditor *)GetWindowLongPtrW(dialog, DWLP_USER);
    if (message == WM_INITDIALOG) {
        editor = (LayoutEditor *)lparam;
        SetWindowLongPtrW(dialog, DWLP_USER, lparam);
        static const WCHAR *const players[] = {L"Игрок 1", L"Игрок 2", L"Игрок 3", L"Игрок 4"};
        static const WCHAR *const choices[] = {L"По умолчанию", L"× / A", L"○ / B", L"□ / X",
            L"△ / Y", L"L1 / LB", L"R1 / RB", L"L2 / LT", L"R2 / RT", L"L3", L"R3",
            L"Крестовина ↑", L"Крестовина ↓", L"Крестовина ←", L"Крестовина →",
            L"Create / Back", L"Options / Start", L"Отключено"};
        static const WCHAR *const actions[] = {L"× / A", L"○ / B", L"□ / X", L"△ / Y", L"L1 / LB",
            L"R1 / RB", L"L2 / LT", L"R2 / RT", L"L3", L"R3", L"Крестовина ↑", L"Крестовина ↓",
            L"Крестовина ←", L"Крестовина →", L"Create / Back", L"Options / Start",
            L"Атака (□)", L"Взаимодействие (×)", L"Бег (R1)", L"Телепорт (L1)",
            L"Окно камеры (R2)", L"Поддержка (○)"};
        _Static_assert(ARRAYSIZE(choices) == PAD_BINDING_COUNT && ARRAYSIZE(actions) == PAD_ACTION_COUNT,
                       "Gamepad layout menu must cover every binding");
        add_choices(dialog, LAYOUT_PLAYER, 12, 10, 97, players, ARRAYSIZE(players), 0);
        add_control(dialog, L"BUTTON", L"Сбросить у этого игрока", WS_TABSTOP | BS_PUSHBUTTON,
                    LAYOUT_RESET, 239, 10, 127, 15);
        add_control(dialog, L"BUTTON", L"Кнопки игры", BS_GROUPBOX, 0, 8, 30, 174, 282);
        add_control(dialog, L"BUTTON", L"Действия коопа", BS_GROUPBOX, 0, 188, 30, 183, 133);
        for (unsigned i = 0; i < PAD_ACTION_COUNT; ++i) {
            const BOOL mod = i >= PAD_FIELD_ATTACK;
            const int x = mod ? 196 : 16;
            const int y = 46 + 16 * (mod ? i - PAD_FIELD_ATTACK : i);
            add_control(dialog, L"STATIC", actions[i], 0, 0, x, y + 1, 82, 12);
            add_choices(dialog, LAYOUT_FIRST + i, x + 84, y, mod ? 82 : 76, choices, ARRAYSIZE(choices), 0);
        }
        add_control(dialog, L"BUTTON", L"Стики и камера", BS_GROUPBOX, 0, 188, 170, 183, 80);
        add_control(dialog, L"BUTTON", L"Инвертировать камеру по горизонтали",
                    WS_TABSTOP | BS_AUTOCHECKBOX, LAYOUT_INVERT_X, 196, 187, 171, 12);
        add_control(dialog, L"BUTTON", L"Инвертировать камеру по вертикали",
                    WS_TABSTOP | BS_AUTOCHECKBOX, LAYOUT_INVERT_Y, 196, 205, 171, 12);
        add_control(dialog, L"BUTTON", L"Поменять стики местами",
                    WS_TABSTOP | BS_AUTOCHECKBOX, LAYOUT_SWAP, 196, 223, 171, 12);
        add_control(dialog, L"STATIC", L"Слева выберите физическую кнопку для каждой кнопки игры. "
                    L"У игрока 1 атака и взаимодействие на поле меняются через □ и ×. "
                    L"«По умолчанию» справа учитывает раскладку слева.",
                    0, 0, 193, 257, 178, 58);
        add_control(dialog, L"BUTTON", L"Применить", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK, 238, 320, 61, 17);
        add_control(dialog, L"BUTTON", L"Отмена", WS_TABSTOP | BS_PUSHBUTTON, IDCANCEL, 305, 320, 61, 17);
        show_player_layout(dialog, editor);
        return TRUE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wparam) == IDCANCEL)) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wparam) == LAYOUT_PLAYER && HIWORD(wparam) == CBN_SELCHANGE) {
        collect_player_layout(dialog, editor);
        editor->player = (unsigned)SendDlgItemMessageW(dialog, LAYOUT_PLAYER, CB_GETCURSEL, 0, 0);
        show_player_layout(dialog, editor);
        return TRUE;
    }
    if (LOWORD(wparam) == LAYOUT_RESET) {
        editor->layouts[editor->player] = (PadLayout){0};
        show_player_layout(dialog, editor);
        return TRUE;
    }
    if (LOWORD(wparam) == IDOK) {
        collect_player_layout(dialog, editor);
        EndDialog(dialog, IDOK);
        return TRUE;
    }
    return FALSE;
}

static void tag_settings_page(HWND dialog, unsigned page) {
    for (HWND control = GetWindow(dialog, GW_CHILD); control; control = GetWindow(control, GW_HWNDNEXT)) {
        const int id = GetDlgCtrlID(control);
        if ((id < SETTINGS_PLAYERS || id > SETTINGS_REACTION) &&
            !GetWindowLongPtrW(control, GWLP_USERDATA))
            SetWindowLongPtrW(control, GWLP_USERDATA, page);
    }
}

static void select_settings_page(HWND dialog, unsigned page) {
    for (HWND control = GetWindow(dialog, GW_CHILD); control; control = GetWindow(control, GW_HWNDNEXT)) {
        const UINT_PTR section = (UINT_PTR)GetWindowLongPtrW(control, GWLP_USERDATA);
        if (section) ShowWindow(control, section == page ? SW_SHOWNA : SW_HIDE);
    }
    CheckRadioButton(dialog, SETTINGS_PLAYERS, SETTINGS_REACTION, SETTINGS_PLAYERS + page - 1);
}

static void create_controls(HWND dialog, const LocalSettings *settings) {
    static const WCHAR *const players[] = {L"Игрок 1", L"Игрок 2", L"Игрок 3", L"Игрок 4"};
    static const WCHAR *const ports[] = {L"Геймпад 1", L"Геймпад 2", L"Геймпад 3", L"Геймпад 4", L"Выключен"};
    static const WCHAR *const places[] = {L"Место 1", L"Место 2", L"Место 3", L"Место 4"};
    const int pad_ids[] = {PLAYER1_PAD, PLAYER2_PAD, EXTRA3, EXTRA4};
    const int selected[] = {settings->player1, settings->player2,
                            settings->pad3 ? (int)settings->pad3 - 1 : 4,
                            settings->pad4 ? (int)settings->pad4 - 1 : 4};

    static const WCHAR *const tabs[] = {L"Игроки", L"Бой", L"Камеры", L"Реакция"};
    for (int i = 0; i < 4; ++i)
        add_control(dialog, L"BUTTON", tabs[i], (i == 0 ? WS_GROUP : 0) |
                    WS_TABSTOP | BS_AUTORADIOBUTTON | BS_PUSHLIKE, SETTINGS_PLAYERS + i,
                    8 + i * 89, 10, 86, 19);

    add_control(dialog, L"BUTTON", L"Геймпады", BS_GROUPBOX | WS_GROUP, 0, 8, 38, 172, 113);
    for (int i = 0; i < 4; ++i) {
        const int y = 55 + 18 * i;
        add_control(dialog, L"STATIC", players[i], 0, 0, 18, y + 2, 58, 12);
        add_choices(dialog, pad_ids[i], 84, y, 83, ports, i < 2 ? 4 : 5, selected[i]);
    }
    add_control(dialog, L"BUTTON", L"Исследование", BS_GROUPBOX, 0, 190, 38, 172, 63);
    add_control(dialog, L"STATIC", L"Игрок 1 — лидер. Игрок 2 — напарник.", 0, 0, 200, 53, 153, 12);
    add_control(dialog, L"STATIC", L"Место напарника", 0, 0, 200, 72, 65, 12);
    add_choices(dialog, FIELD_SLOT, 266, 70, 83, places + 1, 3, settings->field_slot - 2);
    add_control(dialog, L"STATIC", L"Игроки 3 и 4 — свободные напарники.", 0, 0, 200, 86, 153, 12);

    add_control(dialog, L"BUTTON", L"Раскладка и инверсия камеры", WS_TABSTOP | BS_PUSHBUTTON,
                PAD_LAYOUTS, 18, 162, 158, 19);
    tag_settings_page(dialog, 1);

    add_control(dialog, L"BUTTON", L"Кто управляет в бою", BS_GROUPBOX, 0, 8, 38, 172, 113);
    for (int i = 0; i < 4; ++i) {
        const int y = 55 + 18 * i;
        const UINT owner = (settings->owners >> (2 * i)) & 3;
        const UINT player = owner ? owner : (settings->player2_slots >> i) & 1;
        add_control(dialog, L"STATIC", places[i], 0, 0, 18, y + 2, 59, 12);
        add_choices(dialog, OWNERS + i, 84, y, 83, players, 4, player);
    }
    add_control(dialog, L"BUTTON", L"Таймер хода", BS_GROUPBOX, 0, 190, 38, 172, 63);
    number_setting(dialog, TIMER_SECONDS, L"Секунд на ход (0 — выкл.)", 200, 54, settings->seconds, 3);
    add_control(dialog, L"BUTTON", L"Показывать таймер в бою", WS_TABSTOP | BS_AUTOCHECKBOX,
                TIMER_VISIBLE, 200, 75, 152, 13);
    CheckDlgButton(dialog, TIMER_VISIBLE, settings->visible ? BST_CHECKED : BST_UNCHECKED);

    tag_settings_page(dialog, 2);

    add_control(dialog, L"BUTTON", L"Камера напарников", BS_GROUPBOX, 0, 8, 38, 354, 179);
    add_control(dialog, L"BUTTON", L"Показывать камеру на поле при удержании кнопки (по умолчанию RT / R2)",
                WS_TABSTOP | BS_AUTOCHECKBOX, CAMERA_ENABLED, 18, 53, 330, 13);
    CheckDlgButton(dialog, CAMERA_ENABLED, settings->camera == 2 ? BST_CHECKED : BST_UNCHECKED);
    static const WCHAR *const corners[] = {L"Сверху справа", L"Сверху слева", L"Снизу справа", L"Снизу слева"};
    static const WCHAR *const angles[] = {L"Авто — как у игрока 1", L"За спиной напарника"};
    add_control(dialog, L"STATIC", L"Расположение окна", 0, 0, 18, 73, 88, 12);
    add_choices(dialog, CAMERA_CORNER, 108, 71, 88, corners, 4, settings->camera_corner);
    add_control(dialog, L"STATIC", L"Начальный ракурс", 0, 0, 18, 98, 88, 12);
    add_choices(dialog, CAMERA_ANGLE, 108, 96, 112, angles, 2, settings->camera_angle);
    add_control(dialog, L"STATIC", L"Непрозрачность (%)", 0, 0, 202, 73, 100, 12);
    add_control(dialog, L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_NUMBER, CAMERA_OPACITY, 312, 71, 35, 14);
    SendDlgItemMessageW(dialog, CAMERA_OPACITY, EM_SETLIMITTEXT, 3, 0);
    SetDlgItemInt(dialog, CAMERA_OPACITY, settings->camera_opacity ? settings->camera_opacity : 62, FALSE);
    add_control(dialog, L"BUTTON", L"Указать положение окна в пикселях", WS_TABSTOP | BS_AUTOCHECKBOX,
                CAMERA_CUSTOM, 18, 118, 230, 12);
    CheckDlgButton(dialog, CAMERA_CUSTOM, settings->camera_window.custom_position ? BST_CHECKED : BST_UNCHECKED);
    const WCHAR *labels[] = {L"X слева", L"Y сверху", L"Ширина", L"Высота", L"Скругление"};
    const UINT values[] = {settings->camera_window.x, settings->camera_window.y,
        settings->camera_window.width, settings->camera_window.height,
        settings->camera_window.radius ? settings->camera_window.radius - 1 : 0};
    for (int i = 0; i < 5; ++i) {
        const int x = 18 + i * 66;
        add_control(dialog, L"STATIC", labels[i], 0, 0, x, 135, 62, 11);
        add_control(dialog, L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_NUMBER, CAMERA_X + i, x, 147, 58, 14);
        SendDlgItemMessageW(dialog, CAMERA_X + i, EM_SETLIMITTEXT, 4, 0);
        if (i != 4 || settings->camera_window.radius)
            SetDlgItemInt(dialog, CAMERA_X + i, values[i], FALSE);
    }
    add_control(dialog, L"STATIC", L"В пикселях. Размер 0 — авто. Скругление: пусто — авто, 0 — выкл.",
                0, 0, 18, 165, 330, 11);
    number_setting(dialog, CAMERA_EDGE_STRENGTH, L"Затухание края, %", 18, 188,
                   settings->camera_window.edge_strength ? settings->camera_window.edge_strength - 1 : 100, 3);
    number_setting(dialog, CAMERA_EDGE_WIDTH, L"Ширина края (0 — авто), px", 200, 188,
                   settings->camera_window.edge_width, 3);
    tag_settings_page(dialog, 3);

    add_control(dialog, L"BUTTON", L"Награда за реакцию", BS_GROUPBOX, 0, 8, 38, 354, 52);
    number_setting(dialog, REACTION_CP_FIELD, L"Восстановление CP", 18, 54, settings->reaction_cp, 3);
    number_setting(dialog, REACTION_HP_FIELD, L"Восстановление HP, %", 200, 54, settings->reaction_hp, 3);
    number_setting(dialog, REACTION_EP_COST_FIELD, L"Цена реакции, % EP", 18, 72, settings->reaction_ep_cost, 3);
    add_control(dialog, L"STATIC", L"HP и EP считаются от максимума.", 0, 0, 200, 74, 153, 12);
    add_control(dialog, L"BUTTON", L"Баффы за точное попадание в тайминг", BS_GROUPBOX, 0, 8, 96, 354, 108);
    number_setting(dialog, DEFENSE_CHANCE, L"Шанс срабатывания, %", 18, 112, settings->defense_chance, 3);
    number_setting(dialog, DEFENSE_TURNS, L"Длительность, ходов", 200, 112, settings->defense_turns, 1);
    number_setting(dialog, REACTION_STRENGTH_FIELD, L"Сила баффов, %", 18, 134, settings->reaction_strength, 2);
    static const WCHAR *const buffs[] = {L"STR — сила", L"DEF — защита", L"ATS — маг. сила", L"ADF — маг. защита"};
    for (unsigned i = 0; i < ARRAYSIZE(buffs); ++i) {
        add_control(dialog, L"BUTTON", buffs[i], WS_TABSTOP | BS_AUTOCHECKBOX,
                    REACTION_BUFF_FIRST + i, 18 + (i % 2) * 182, 156 + (i / 2) * 19, 155, 13);
        CheckDlgButton(dialog, REACTION_BUFF_FIRST + i,
                       settings->reaction_buffs & (1u << i) ? BST_CHECKED : BST_UNCHECKED);
    }
    add_control(dialog, L"BUTTON", L"Парирование", BS_GROUPBOX, 0, 8, 210, 354, 55);
    add_control(dialog, L"BUTTON", L"Включить парирование (○ / B)", WS_TABSTOP | BS_AUTOCHECKBOX,
                PARRY_ENABLED, 18, 227, 171, 13);
    CheckDlgButton(dialog, PARRY_ENABLED, settings->parry_mode == 2 ? BST_CHECKED : BST_UNCHECKED);
    number_setting(dialog, PARRY_PERCENT, L"Контрурон, %", 200, 226, settings->parry_counter_percent, 3);
    add_control(dialog, L"STATIC", L"Окно 500 мс до удара. Контрурон считается от заблокированного урона.",
                0, 0, 18, 246, 334, 12);
    tag_settings_page(dialog, 4);


    add_control(dialog, L"BUTTON", L"Сохранить", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK, 226, 276, 60, 17);
    add_control(dialog, L"BUTTON", L"Отмена", WS_TABSTOP | BS_PUSHBUTTON, IDCANCEL, 292, 276, 60, 17);
    select_settings_page(dialog, 1);
}

static INT_PTR CALLBACK settings_proc(HWND dialog, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lparam);
        create_controls(dialog, (const LocalSettings *)lparam);
        SetFocus(GetDlgItem(dialog, PLAYER1_PAD));
        return FALSE;
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wparam) == IDCANCEL)) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    LocalSettings *draft = (LocalSettings *)GetWindowLongPtrW(dialog, DWLP_USER);
    if (LOWORD(wparam) >= SETTINGS_PLAYERS && LOWORD(wparam) <= SETTINGS_REACTION) {
        select_settings_page(dialog, LOWORD(wparam) - SETTINGS_PLAYERS + 1);
        return TRUE;
    }
    if (LOWORD(wparam) == PAD_LAYOUTS) {
        LayoutEditor editor = {0};
        CopyMemory(editor.layouts, draft->layouts, sizeof(editor.layouts));
        HINSTANCE module = (HINSTANCE)GetWindowLongPtrW(dialog, GWLP_HINSTANCE);
        if (show_settings_dialog(dialog, module, 380, 345, L"Раскладка геймпадов",
                                 layout_proc, (LPARAM)&editor) == IDOK)
            CopyMemory(draft->layouts, editor.layouts, sizeof(draft->layouts));
        return TRUE;
    }
    if (LOWORD(wparam) != IDOK) return FALSE;
    BOOL seconds_ok, defense_ok, defense_turns_ok, opacity_ok;
    LocalSettings entered = {
        .seconds = GetDlgItemInt(dialog, TIMER_SECONDS, &seconds_ok, FALSE),
        .player1 = (UINT)SendDlgItemMessageW(dialog, PLAYER1_PAD, CB_GETCURSEL, 0, 0),
        .player2 = (UINT)SendDlgItemMessageW(dialog, PLAYER2_PAD, CB_GETCURSEL, 0, 0),
        .field_slot = (UINT)SendDlgItemMessageW(dialog, FIELD_SLOT, CB_GETCURSEL, 0, 0) + 2,
        .defense_chance = GetDlgItemInt(dialog, DEFENSE_CHANCE, &defense_ok, FALSE),
        .defense_turns = GetDlgItemInt(dialog, DEFENSE_TURNS, &defense_turns_ok, FALSE),
        .visible = IsDlgButtonChecked(dialog, TIMER_VISIBLE) == BST_CHECKED,
        .camera = IsDlgButtonChecked(dialog, CAMERA_ENABLED) == BST_CHECKED ? 2 : 1,
        .camera_corner = (UINT)SendDlgItemMessageW(dialog, CAMERA_CORNER, CB_GETCURSEL, 0, 0),
        .camera_angle = (UINT)SendDlgItemMessageW(dialog, CAMERA_ANGLE, CB_GETCURSEL, 0, 0),
        .camera_opacity = GetDlgItemInt(dialog, CAMERA_OPACITY, &opacity_ok, FALSE)
    };
    CopyMemory(entered.layouts, draft->layouts, sizeof(entered.layouts));
    LRESULT pad3 = SendDlgItemMessageW(dialog, EXTRA3, CB_GETCURSEL, 0, 0);
    LRESULT pad4 = SendDlgItemMessageW(dialog, EXTRA4, CB_GETCURSEL, 0, 0);
    entered.pad3 = pad3 == 4 ? 0 : (UINT)(pad3 + 1);
    entered.pad4 = pad4 == 4 ? 0 : (UINT)(pad4 + 1);

    const WCHAR *error = NULL;
    UINT pixels[5];
    for (unsigned i = 0; i < ARRAYSIZE(pixels); ++i) {
        if (i == 4 && GetWindowTextLengthW(GetDlgItem(dialog, CAMERA_RADIUS)) == 0) {
            pixels[i] = 0;
            continue;
        }
        BOOL ok;
        pixels[i] = GetDlgItemInt(dialog, CAMERA_X + i, &ok, FALSE);
        if (!ok || pixels[i] > (i == 4 ? 256u : 8191u))
            error = L"Укажите координаты и размеры от 0 до 8191 и скругление от 0 до 256 пикселей.";
        if (i == 4) ++pixels[i];
    }
    entered.camera_window = (CameraWindowLayout){pixels[0], pixels[1], pixels[2], pixels[3],
        pixels[4], IsDlgButtonChecked(dialog, CAMERA_CUSTOM) == BST_CHECKED, 0, 0};
    BOOL strength_ok, width_ok;
    const UINT edge_strength = GetDlgItemInt(dialog, CAMERA_EDGE_STRENGTH, &strength_ok, FALSE);
    const UINT edge_width = GetDlgItemInt(dialog, CAMERA_EDGE_WIDTH, &width_ok, FALSE);
    if (!error && (!strength_ok || edge_strength > 100 || !width_ok || edge_width > 512))
        error = L"Укажите затухание от 0 до 100% и ширину края от 0 до 512 пикселей.";
    entered.camera_window.edge_strength = edge_strength + 1;
    entered.camera_window.edge_width = edge_width;
    for (unsigned i = 0; i < 4; ++i) {
        LRESULT owner = SendDlgItemMessageW(dialog, OWNERS + i, CB_GETCURSEL, 0, 0);
        if (owner < 0 || (owner == 2 && !entered.pad3) || (owner == 3 && !entered.pad4)) {
            error = L"У места в бою должен быть игрок с включённым геймпадом.";
            break;
        }
        if (owner == 1) entered.player2_slots |= 1u << i;
        if (owner >= 2) entered.owners |= (UINT)owner << (2 * i);
    }
    if (!error && (!opacity_ok || entered.camera_opacity < 10 || entered.camera_opacity > 100))
        error = L"Введите непрозрачность окна камеры от 10 до 100%.";
    if (!error && (!seconds_ok || entered.seconds > 600))
        error = L"Введите время хода от 0 до 600 секунд.";
    BOOL cp_ok, hp_ok, strength_ok_reaction, ep_ok, parry_ok;
    entered.parry_mode = IsDlgButtonChecked(dialog, PARRY_ENABLED) == BST_CHECKED ? 2 : 1;
    entered.parry_counter_percent = GetDlgItemInt(dialog, PARRY_PERCENT, &parry_ok, FALSE);
    if (!error && (!parry_ok || entered.parry_counter_percent > 100)) {
        select_settings_page(dialog, 4);
        error = L"Укажите контрурон от 0 до 100%.";
    }
    entered.reaction_ep_cost = GetDlgItemInt(dialog, REACTION_EP_COST_FIELD, &ep_ok, FALSE);
    entered.reaction_cp = GetDlgItemInt(dialog, REACTION_CP_FIELD, &cp_ok, FALSE);
    entered.reaction_hp = GetDlgItemInt(dialog, REACTION_HP_FIELD, &hp_ok, FALSE);
    entered.reaction_strength = GetDlgItemInt(dialog, REACTION_STRENGTH_FIELD, &strength_ok_reaction, FALSE);
    for (unsigned i = 0; i < 4; ++i)
        if (IsDlgButtonChecked(dialog, REACTION_BUFF_FIRST + i) == BST_CHECKED)
            entered.reaction_buffs |= 1u << i;
    if (!error && (!ep_ok || entered.reaction_ep_cost > 100)) {
        select_settings_page(dialog, 4);
        error = L"Укажите стоимость реакции от 0 до 100% EP.";
    }
    if (!error && (!cp_ok || entered.reaction_cp > 200 || !hp_ok || entered.reaction_hp > 100 ||
                   !strength_ok_reaction || entered.reaction_strength > 50)) {
        select_settings_page(dialog, 4);
        error = L"Укажите CP от 0 до 200, HP от 0 до 100% и силу баффов от 0 до 50%.";
    }
    if (!error && (!defense_ok || !defense_turns_ok || entered.defense_chance > 100 ||
                   entered.defense_turns < 1 || entered.defense_turns > REACTION_DEFENSE_MAX_TURNS))
        error = L"Укажите шанс баффов от 0 до 100% и длительность от 1 до 9 ходов.";
    if (!error && (pad3 < 0 || pad4 < 0 || !local_settings_valid(&entered)))
        error = L"Выберите разные геймпады для включённых игроков и место напарника на поле.";
    if (error) {
        MessageBoxW(dialog, error, L"Настройки коопа", MB_OK | MB_ICONWARNING);
        return TRUE;
    }
    *draft = entered;
    EndDialog(dialog, IDOK);
    return TRUE;
}

static INT_PTR show_settings_dialog(HWND owner, HINSTANCE module, short width, short height,
                                   const WCHAR *title, DLGPROC proc, LPARAM data) {
    /* The controls are created in WM_INITDIALOG. The template only owns the modal frame. */
    _Alignas(DWORD) WORD words[64] = {0};
    DLGTEMPLATE *layout = (DLGTEMPLATE *)words;
    layout->style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER | DS_SETFONT;
    layout->cx = width;
    layout->cy = height;
    WORD *item = words + 9;
    *item++ = 0; /* menu */
    *item++ = 0; /* window class */
    const size_t title_length = wcslen(title) + 1;
    CopyMemory(item, title, title_length * sizeof(*item));
    item += title_length;
    *item++ = 9;
    const WCHAR font[] = L"Segoe UI";
    CopyMemory(item, font, sizeof(font));
    return DialogBoxIndirectParamW(module, layout, owner, proc, data);
}

BOOL local_settings_dialog(HWND owner, HINSTANCE module, LocalSettings *settings) {
    LocalSettings draft = *settings;
    if (show_settings_dialog(owner, module, 370, 303, L"Reverie — локальный кооп",
                             settings_proc, (LPARAM)&draft) != IDOK) return FALSE;
    *settings = draft;
    return TRUE;
}
