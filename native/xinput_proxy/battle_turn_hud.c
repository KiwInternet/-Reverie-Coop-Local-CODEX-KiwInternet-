#define WIN32_LEAN_AND_MEAN
#include "battle_turn_hud.h"
#include "pad_layout.h"
#include "hud_frame.h"
#include <math.h>
#include <wchar.h>

enum {
    HUD_FRAME_MS = 16,
    HUD_IDLE_MS = 300,
    HUD_TIMEOUT_NOTICE_MS = 400,
    HUD_TIMEOUT_NOTICE_ALPHA = 160,
    HUD_TIMEOUT_NOTICE_Y_OFFSET = 60,
    HUD_WATCHDOG_TIMER = 1,
    HUD_CLOCK_POLL_MS = 100,
    HUD_REACTION_POLL_MS = 16,
    HUD_REACTION_FADE_IN_MS = 85,
    HUD_REACTION_ORB_SIZE = 23,
    HUD_REACTION_BURST_SIZE = 57,
    HUD_NOTICE_POLL_MS = 25,
    HUD_BASE_WIDTH = 1920,
    HUD_BASE_HEIGHT = 1080,
    HUD_MOVE_CENTER_X = 358,
    HUD_MOVE_LABEL_BOTTOM = 52,
    HUD_CLOCK_SAMPLES = 3
};

typedef struct {
    HWND window;
    HWND owner;
    ULONGLONG visible_until;
    HDC buffer;
    HBITMAP bitmap;
    HFONT font;
    HDC mask_buffer;
    HBITMAP mask_bitmap;
    unsigned char *mask_pixels;
    unsigned char *pixels;
    SIZE size;
    int font_height;
} BattleHud;

static BattleHud clock_hud;
static BattleHud timeout_hud;
static BattleHud parry_hud;
static BattleHud reaction_hud;
static BattleHud input_hud;
static ULONGLONG reaction_cue_start;
static unsigned reaction_button = PAD_B;
static unsigned reaction_row, reaction_party_size;
static BOOL reaction_highlight;
static BattleReactionVisual reaction_visual;

static void render_reaction_hud(int burst_ms, BYTE opacity);
static void tick_reaction_hud(ULONGLONG now);
static ULONGLONG clock_last_frame;
static BattleHudMotion clock_motion;
static SIZE clock_client;

POINT battle_turn_hud_smooth(BattleHudMotion *motion, POINT target, DWORD elapsed_ms) {
    const float dx = target.x - motion->x;
    const float dy = target.y - motion->y;
    const float distance = fmaxf(fabsf(dx), fabsf(dy));
    if (!motion->valid || elapsed_ms >= 100 || distance > 96.0f) {
        *motion = (BattleHudMotion){target.x, target.y, TRUE};
    } else if (distance > 1.0f) {
        const float response = distance > 14.0f ? 16.0f : 34.0f;
        const float weight = elapsed_ms / (response + elapsed_ms);
        motion->x += dx * weight;
        motion->y += dy * weight;
    }
    return (POINT){lroundf(motion->x), lroundf(motion->y)};
}

void battle_turn_hud_format(WCHAR text[7], DWORD remaining_ms) {
    if (remaining_ms > 600000) {
        remaining_ms = 600000;
    }
    DWORD hundredths = (remaining_ms + 9) / 10;
    wsprintfW(text, L"%02u:%02u", (unsigned int)(hundredths / 100),
              (unsigned int)(hundredths % 100));
}

static enum HudFrameLayer frame_layer(const BattleHud *hud) {
    if (hud == &clock_hud) return HUD_FRAME_CLOCK;
    if (hud == &input_hud) return HUD_FRAME_INPUT;
    if (hud == &parry_hud) return HUD_FRAME_PARRY;
    return hud == &timeout_hud ? HUD_FRAME_TIMEOUT : HUD_FRAME_REACTION;
}

static BOOL is_notice(const BattleHud *hud) {
    return hud == &timeout_hud || hud == &parry_hud;
}

static BOOL output_hud_pixels(BattleHud *hud, POINT destination, BYTE opacity) {
    const BOOL queued = hud_frame_update(frame_layer(hud), hud->owner, destination, hud->size,
                                         hud->pixels, opacity, hud->visible_until);
    if (queued && hud_frame_visible_in_game()) {
        if (IsWindowVisible(hud->window)) ShowWindow(hud->window, SW_HIDE);
        return TRUE;
    }
    if (!ClientToScreen(hud->owner, &destination)) return queued;
    POINT origin = {0, 0};
    BLENDFUNCTION blend = {AC_SRC_OVER, 0, opacity, AC_SRC_ALPHA};
    if (!UpdateLayeredWindow(hud->window, NULL, &destination, &hud->size, hud->buffer,
                             &origin, 0, &blend, ULW_ALPHA)) return queued;
    if (!IsWindowVisible(hud->window)) ShowWindow(hud->window, SW_SHOWNOACTIVATE);
    return TRUE;
}

static void hide_hud(BattleHud *hud) {
    hud_frame_hide(frame_layer(hud));
    hud->visible_until = 0;
    if (is_notice(hud) && hud->window != NULL) {
        KillTimer(hud->window, HUD_WATCHDOG_TIMER);
    }
    if (hud->window != NULL && IsWindowVisible(hud->window)) {
        ShowWindow(hud->window, SW_HIDE);
    }
}

void battle_turn_hud_hide(void) {
    clock_motion.valid = FALSE;
    hide_hud(&clock_hud);
}

static LRESULT CALLBACK hud_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    BattleHud *hud = &timeout_hud;
    if (window == parry_hud.window) hud = &parry_hud;
    if (window == clock_hud.window) hud = &clock_hud;
    if (window == reaction_hud.window) hud = &reaction_hud;
    if (window == input_hud.window) hud = &input_hud;
    switch (message) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_TIMER:
        if (hud_frame_visible_in_game() && IsWindowVisible(window)) ShowWindow(window, SW_HIDE);
        if (hud == &reaction_hud) {
            tick_reaction_hud(GetTickCount64());
            return 0;
        }
        if (hud->window == window &&
            (GetTickCount64() >= hud->visible_until ||
             GetForegroundWindow() != hud->owner || IsIconic(hud->owner))) {
            hide_hud(hud);
        }
        return 0;
    case WM_DESTROY:
        if (hud->window == window) {
            hud_frame_hide(frame_layer(hud));
            hud->window = NULL;
            hud->owner = NULL;
            hud->visible_until = 0;
        }
        return 0;
    default:
        return DefWindowProcW(window, message, wparam, lparam);
    }
}

static BOOL ensure_hud_window(BattleHud *hud, HWND owner) {
    static const WCHAR window_class[] = L"ReverieCoopBattleTurn";
    if (hud->window != NULL && hud->owner == owner) {
        return TRUE;
    }
    if (hud->window != NULL) {
        DestroyWindow(hud->window);
    }
    HINSTANCE instance;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (const WCHAR *)window_class, &instance)) {
        return FALSE;
    }
    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = hud_window_proc;
    wc.hInstance = instance;
    wc.lpszClassName = window_class;
    if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return FALSE;
    }
    hud->window = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT |
                                WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                window_class, L"", WS_POPUP, 0, 0, 0, 0,
                                owner, NULL, instance, NULL);
    if (hud->window == NULL) {
        return FALSE;
    }
    hud->owner = owner;
    if ((hud == &clock_hud || hud == &reaction_hud || hud == &input_hud) &&
        SetTimer(hud->window, HUD_WATCHDOG_TIMER,
                 hud == &reaction_hud ? HUD_REACTION_POLL_MS : HUD_CLOCK_POLL_MS, NULL) == 0) {
        DestroyWindow(hud->window);
        return FALSE;
    }
    return TRUE;
}

static void release_hud_buffer(BattleHud *hud) {
    if (hud->mask_buffer != NULL) { DeleteDC(hud->mask_buffer); }
    if (hud->mask_bitmap != NULL) { DeleteObject(hud->mask_bitmap); }
    hud->mask_buffer = NULL;
    hud->mask_bitmap = NULL;
    hud->mask_pixels = NULL;
    if (hud->buffer != NULL) { DeleteDC(hud->buffer); }
    if (hud->bitmap != NULL) { DeleteObject(hud->bitmap); }
    if (hud->font != NULL) { DeleteObject(hud->font); }
    hud->buffer = NULL;
    hud->bitmap = NULL;
    hud->font = NULL;
    hud->pixels = NULL;
}

static HBITMAP create_hud_bitmap(HDC buffer, int width, int height, unsigned char **pixels) {
    BITMAPINFO bitmap = {0};
    bitmap.bmiHeader.biSize = sizeof(bitmap.bmiHeader);
    bitmap.bmiHeader.biWidth = width;
    bitmap.bmiHeader.biHeight = -height;
    bitmap.bmiHeader.biPlanes = 1;
    bitmap.bmiHeader.biBitCount = 32;
    bitmap.bmiHeader.biCompression = BI_RGB;
    return CreateDIBSection(buffer, &bitmap, DIB_RGB_COLORS, (void **)pixels, NULL, 0);
}

static BOOL ensure_hud_buffer(BattleHud *hud, int width, int height, int font_height) {
    if (hud->buffer != NULL && hud->size.cx == width && hud->size.cy == height &&
        hud->font_height == font_height) {
        return TRUE;
    }
    release_hud_buffer(hud);
    hud->buffer = CreateCompatibleDC(NULL);
    if (hud->buffer == NULL) {
        return FALSE;
    }
    hud->bitmap = create_hud_bitmap(hud->buffer, width, height, &hud->pixels);
    const BOOL notice = is_notice(hud);
    const BOOL direct = notice || hud == &input_hud;
    const int scale = direct ? 1 : HUD_CLOCK_SAMPLES;
    HDC text_buffer = hud->buffer;
    if (!direct) {
        hud->mask_buffer = CreateCompatibleDC(NULL);
        if (hud->mask_buffer == NULL) {
            release_hud_buffer(hud);
            return FALSE;
        }
        hud->mask_bitmap = create_hud_bitmap(hud->mask_buffer, width * scale, height * scale,
                                             &hud->mask_pixels);
        if (hud->mask_bitmap == NULL) {
            release_hud_buffer(hud);
            return FALSE;
        }
        SelectObject(hud->mask_buffer, hud->mask_bitmap);
        text_buffer = hud->mask_buffer;
    }
    hud->font = CreateFontW(-font_height * scale, 0, 0, 0, notice ? FW_BOLD : FW_NORMAL,
                            hud != &input_hud, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                            direct ? FF_SWISS : FF_ROMAN,
                            notice ? L"Arial" : hud == &input_hud ? L"Segoe UI" : L"Times New Roman");
    if (hud->bitmap == NULL || hud->font == NULL ||
        (!direct && !SetGraphicsMode(text_buffer, GM_ADVANCED))) {
        release_hud_buffer(hud);
        return FALSE;
    }
    SelectObject(hud->buffer, hud->bitmap);
    SelectObject(text_buffer, hud->font);
    SetBkMode(text_buffer, TRANSPARENT);
    SetTextColor(text_buffer, RGB(255, 255, 255));
    hud->size.cx = width;
    hud->size.cy = height;
    hud->font_height = font_height;
    return TRUE;
}

static void downsample_clock_mask(BattleHud *hud) {
    const int scale = HUD_CLOCK_SAMPLES;
    const int mask_stride = hud->size.cx * scale * 4;
    for (int y = 0; y < hud->size.cy; ++y) {
        for (int x = 0; x < hud->size.cx; ++x) {
            const unsigned char *sample = hud->mask_pixels + y * scale * mask_stride + x * scale * 4;
            unsigned int coverage = 0;
            for (int sy = 0; sy < scale; ++sy) {
                for (int sx = 0; sx < scale; ++sx) {
                    coverage += sample[sy * mask_stride + sx * 4];
                }
            }
            hud->pixels[(y * hud->size.cx + x) * 4] =
                (unsigned char)((coverage + scale * scale / 2) / (scale * scale));
        }
    }
}

static BOOL draw_hud_text(BattleHud *hud, POINT destination, const WCHAR *text) {
    const BOOL notice = is_notice(hud);
    const int scale = notice ? 1 : HUD_CLOCK_SAMPLES;
    const int count = hud->size.cx * hud->size.cy;
    HDC text_buffer = notice ? hud->buffer : hud->mask_buffer;
    unsigned char *mask = notice ? hud->pixels : hud->mask_pixels;
    RECT region = {0, 0, hud->size.cx * scale, hud->size.cy * scale};
    ZeroMemory(mask, (size_t)count * scale * scale * 4);
    if (!notice) {
        /* Rotate at higher resolution before filtering back to window pixels. */
        const float cosine = 0.994522f;
        const float sine = 0.104528f;
        const float center_x = region.right * 0.5f;
        const float center_y = region.bottom * 0.5f;
        XFORM tilt = {
            cosine, sine, -sine, cosine,
            center_x * (1.0f - cosine) + center_y * sine,
            center_y * (1.0f - cosine) - center_x * sine
        };
        if (!SetWorldTransform(text_buffer, &tilt)) {
            return FALSE;
        }
    }
    if (!DrawTextW(text_buffer, text, -1, &region, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX)) {
        return FALSE;
    }
    GdiFlush();
    if (!notice) {
        downsample_clock_mask(hud);
    }
    /* The blue channel stays untouched until all neighboring coverage
       samples have been read for the outline and shadow. */
    const int stride = hud->size.cx;
    const int radius = notice && hud->font_height >= 24 ? 2 : 1;
    for (int i = 0; i < count; ++i) {
        unsigned char *pixel = hud->pixels + i * 4;
        const unsigned int coverage = pixel[0];
        unsigned int outline = 0;
        const int x = i % stride;
        if (notice && x >= radius && x < stride - radius &&
            i >= stride * radius && i < count - stride * radius) {
            for (int y = -radius; y <= radius; ++y) {
                for (int dx = -radius; dx <= radius; ++dx) {
                    const unsigned int neighbor = pixel[(y * stride + dx) * 4];
                    if (neighbor > outline) {
                        outline = neighbor;
                    }
                }
            }
        } else if (!notice && i >= stride && x != 0) {
            outline = (pixel[-(stride + 1) * 4] * 154u + 127u) / 255u;
        }
        const unsigned int fill_alpha = notice ? coverage : (coverage * 225u + 127u) / 255u;
        const unsigned int gray = hud == &timeout_hud ? (coverage * 188u + 127u) / 255u : fill_alpha;
        pixel[1] = pixel[2] = (unsigned char)gray;
        pixel[3] = (unsigned char)(fill_alpha + (255 - fill_alpha) * outline / 255);
    }
    for (int i = 0; i < count; ++i) {
        hud->pixels[i * 4] = hud->pixels[i * 4 + 1];
    }
    const BYTE opacity = hud == &timeout_hud ? HUD_TIMEOUT_NOTICE_ALPHA : hud == &parry_hud ? 135 : 255;
    return output_hud_pixels(hud, destination, opacity);
}

BOOL battle_turn_hud_anchor(int viewport_width, int viewport_height, const float wheel_ndc[2], POINT *anchor) {
    /* The wheel root is in clip space. The Move caption is offset from
       that root in the wheel's 1920x1080 layout units. */
    const float x = wheel_ndc[0];
    const float y = wheel_ndc[1];
    if (!(x >= -2.0f && x <= 2.0f && y >= -2.0f && y <= 2.0f)) {
        return FALSE;
    }
    anchor->x = (LONG)((1.0f + x) * 0.5f * viewport_width) +
        MulDiv(HUD_MOVE_CENTER_X, viewport_width, HUD_BASE_WIDTH);
    anchor->y = (LONG)((1.0f - y) * 0.5f * viewport_height) +
        MulDiv(HUD_MOVE_LABEL_BOTTOM, viewport_height, HUD_BASE_HEIGHT);
    return TRUE;
}

static HWND foreground_game_client(SIZE *client) {
    HWND game = GetForegroundWindow();
    DWORD pid = 0;
    RECT rect;
    if (game == NULL || GetWindowThreadProcessId(game, &pid) == 0 ||
        pid != GetCurrentProcessId() || IsIconic(game) || !GetClientRect(game, &rect)) {
        return NULL;
    }
    client->cx = rect.right - rect.left;
    client->cy = rect.bottom - rect.top;
    return client->cx >= 640 && client->cy >= 360 ? game : NULL;
}

void input_hud_hide(void) {
    hide_hud(&input_hud);
}

void input_hud_draw(const WCHAR *const rows[4]) {
    SIZE client = {0};
    HWND game = foreground_game_client(&client);
    BattleHud *hud = &input_hud;
    const int width = 540;
    const int line = client.cy >= 720 ? 19 : 16;
    const int height = 9 * line + 12;
    if (!game || !ensure_hud_window(hud, game) ||
        !ensure_hud_buffer(hud, width, height, line - 3)) {
        input_hud_hide();
        return;
    }
    const size_t count = (size_t)width * height;
    for (size_t i = 0; i < count; ++i) {
        unsigned char *pixel = hud->pixels + i * 4;
        pixel[0] = 35;
        pixel[1] = 26;
        pixel[2] = 20;
        pixel[3] = 255;
    }
    const WCHAR title[] = L"Ввод геймпадов   •   F5 — скрыть";
    TextOutW(hud->buffer, 10, 5, title, ARRAYSIZE(title) - 1);
    for (int i = 0; i < 4; ++i) {
        RECT region = {10, 5 + (2 * i + 1) * line, width - 8, 5 + (2 * i + 3) * line};
        DrawTextW(hud->buffer, rows[i], -1, &region, DT_NOPREFIX);
    }
    GdiFlush();
    for (size_t i = 0; i < count; ++i) hud->pixels[i * 4 + 3] = 255;
    hud->visible_until = GetTickCount64() + HUD_IDLE_MS;
    output_hud_pixels(hud, (POINT){10, client.cy - height - 10}, 225);
}

static SIZE battle_viewport(SIZE client) {
    /* The battle wheel uses a centered 16:9 design canvas. */
    SIZE viewport = {MulDiv(client.cy, HUD_BASE_WIDTH, HUD_BASE_HEIGHT), client.cy};
    if (viewport.cx > client.cx) {
        viewport.cx = client.cx;
        viewport.cy = MulDiv(client.cx, HUD_BASE_HEIGHT, HUD_BASE_WIDTH);
    }
    return viewport;
}

static BOOL show_hud(BattleHud *hud, HWND game, POINT position, int width, int height,
                     int font_height, const WCHAR *text, ULONGLONG visible_until) {
    if (!ensure_hud_window(hud, game) || !ensure_hud_buffer(hud, width, height, font_height)) {
        hide_hud(hud);
        return FALSE;
    }
    /* The compositor snapshots the deadline when text is submitted. */
    hud->visible_until = visible_until;
    if (!draw_hud_text(hud, position, text) ||
        (is_notice(hud) && SetTimer(hud->window, HUD_WATCHDOG_TIMER, HUD_NOTICE_POLL_MS, NULL) == 0)) {
        hide_hud(hud);
        return FALSE;
    }
    return TRUE;
}

void battle_turn_hud_draw(DWORD remaining_ms, const float wheel_ndc[2]) {
    SIZE client;
    HWND game = foreground_game_client(&client);
    if (game == NULL) {
        battle_turn_hud_hide();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (clock_hud.owner == game && (hud_frame_visible_in_game() || IsWindowVisible(clock_hud.window)) &&
        now - clock_last_frame < HUD_FRAME_MS) {
        clock_hud.visible_until = now + HUD_IDLE_MS;
        return;
    }
    const SIZE viewport = battle_viewport(client);
    const int width = MulDiv(80, viewport.cy, HUD_BASE_HEIGHT);
    const int height = MulDiv(24, viewport.cy, HUD_BASE_HEIGHT);
    const int font = MulDiv(21, viewport.cy, HUD_BASE_HEIGHT);
    POINT position;
    if (!battle_turn_hud_anchor(viewport.cx, viewport.cy, wheel_ndc, &position) ||
        position.x < 0 || position.x >= viewport.cx ||
        position.y < 0 || position.y >= viewport.cy) {
        battle_turn_hud_hide();
        return;
    }
    position.x += (client.cx - viewport.cx - width) / 2;
    position.y += (client.cy - viewport.cy) / 2;
    if (clock_hud.owner != game || client.cx != clock_client.cx || client.cy != clock_client.cy ||
        (!hud_frame_visible_in_game() && !IsWindowVisible(clock_hud.window))) {
        clock_motion.valid = FALSE;
        clock_client = client;
    }
    position = battle_turn_hud_smooth(&clock_motion, position, (DWORD)(now - clock_last_frame));
    WCHAR text[7];
    battle_turn_hud_format(text, remaining_ms);
    if (show_hud(&clock_hud, game, position, width, height, font, text, now + HUD_IDLE_MS)) {
        clock_last_frame = now;
    }
}

static void show_center_notice(BattleHud *hud, const WCHAR *text, DWORD duration_ms, int offset_y) {
    SIZE client;
    HWND game = foreground_game_client(&client);
    if (game == NULL) {
        return;
    }
    const SIZE viewport = battle_viewport(client);
    const int width = MulDiv(420, viewport.cy, HUD_BASE_HEIGHT);
    const int height = MulDiv(56, viewport.cy, HUD_BASE_HEIGHT);
    const int font = MulDiv(34, viewport.cy, HUD_BASE_HEIGHT);
    POINT position = {
        (client.cx - width) / 2,
        (client.cy - height) / 2 + MulDiv(offset_y, viewport.cy, HUD_BASE_HEIGHT)
    };
    show_hud(hud, game, position, width, height, font, text,
             GetTickCount64() + duration_ms);
}

void battle_turn_hud_timeout(void) {
    show_center_notice(&timeout_hud, L"TIME LIMITE", HUD_TIMEOUT_NOTICE_MS, HUD_TIMEOUT_NOTICE_Y_OFFSET);
}

void battle_parry_hud(const float ndc[2], unsigned row, unsigned party_size) {
    SIZE client;
    HWND game = foreground_game_client(&client);
    if (!game) return;
    const SIZE viewport = battle_viewport(client);
    const int width = MulDiv(240, viewport.cy, HUD_BASE_HEIGHT);
    const int height = MulDiv(42, viewport.cy, HUD_BASE_HEIGHT);
    const int font = MulDiv(28, viewport.cy, HUD_BASE_HEIGHT);
    POINT position;
    if (ndc) {
        position.x = (int)(client.cx * 0.5f + ndc[0] * viewport.cx * 0.5f) - width / 2;
        position.y = (int)(client.cy * 0.5f - ndc[1] * viewport.cy * 0.5f) - height;
    } else {
        RECT orb;
        if (!battle_reaction_hud_bounds(client.cx, client.cy, row, party_size, BATTLE_REACTION_CUE, &orb)) return;
        position = (POINT){(orb.left + orb.right - width) / 2, orb.top - height};
    }
    if (position.x < 0) position.x = 0;
    if (position.x + width > client.cx) position.x = client.cx - width;
    if (position.y < 0) position.y = 0;
    show_hud(&parry_hud, game, position, width, height, font, L"PARRIES", GetTickCount64() + 650);
}

static BOOL reaction_uses_orb(BattleReactionVisual visual) {
    return visual == BATTLE_REACTION_CUE || visual == BATTLE_REACTION_PARRY_FLASH;
}

BOOL battle_reaction_hud_bounds(int width, int height, unsigned row, unsigned party_size,
                                BattleReactionVisual visual, RECT *bounds) {
    /* The status plates are bottom-aligned, including in short parties.
       These centers were measured on the stock orb rims at 2560x1440. */
    static const POINT centers[] = {{2120, 823}, {2051, 972}, {1976, 1122}, {1899, 1271}};
    if (!party_size || party_size > ARRAYSIZE(centers) || row >= party_size || width < 640 || height < 360) {
        return FALSE;
    }
    const POINT center = centers[ARRAYSIZE(centers) - party_size + row];
    const SIZE viewport = battle_viewport((SIZE){width, height});
    const int diameter = reaction_uses_orb(visual) ? HUD_REACTION_ORB_SIZE : HUD_REACTION_BURST_SIZE;
    const int scale = visual == BATTLE_REACTION_DEFENSE_FLASH ? 3 : 1;
    const int size = MulDiv(diameter, viewport.cy, HUD_BASE_HEIGHT) * scale;
    const int x = (width - viewport.cx) / 2 + MulDiv(center.x, viewport.cx, 2560);
    const int y = (height - viewport.cy) / 2 + MulDiv(center.y, viewport.cy, 1440);
    *bounds = (RECT){x - size / 2, y - size / 2, x - size / 2 + size, y - size / 2 + size};
    return TRUE;
}

static float clamp_unit(float value) {
    return fminf(1.0f, fmaxf(0.0f, value));
}

static void draw_circle_pixel(unsigned char *pixel, int size, float clip, float radius) {
    if (reaction_highlight) {
        const float ring = clamp_unit((.18f - fabsf(radius - .62f)) * size * .5f);
        pixel[0] = (unsigned char)(160 * clip * ring);
        pixel[1] = (unsigned char)(232 * clip * ring);
        pixel[2] = (unsigned char)(255 * clip * ring);
        pixel[3] = (unsigned char)(clip * (180 + 75 * ring));
        return;
    }
    const float ring = clamp_unit((.16f - fabsf(radius - .51f)) * size * .5f);
    const unsigned alpha = (unsigned)(clip * (45 + 112 * ring));
    pixel[0] = pixel[1] = pixel[2] = (unsigned char)(alpha * ring);
    pixel[3] = (unsigned char)alpha;
}

static void draw_burst_pixel(unsigned char *pixel, float x, float y, float clip,
                             float radius, float progress) {
    const float ring_radius = .18f + progress * .69f;
    const float ring = clamp_unit(1.0f - fabsf(radius - ring_radius) * 6.8f);
    const float rays = powf(fabsf(cosf(atan2f(y, x) * 4.0f + .38f)), 8);
    const float spark = rays * clamp_unit(1.0f - fabsf(radius - ring_radius * .9f) * 2.5f);
    const float core = clamp_unit(1.0f - radius * 3.8f) * (1.0f - progress);
    const float intensity = (1.0f - progress) * fmaxf(core, fmaxf(ring * .82f, spark * .8f));
    const float alpha = 255.0f * clip * clamp_unit(intensity * 1.14f);
    pixel[0] = (unsigned char)(alpha * (.19f + core * .76f));
    pixel[1] = (unsigned char)(alpha * (.54f + core * .45f));
    pixel[2] = (unsigned char)alpha;
    pixel[3] = (unsigned char)alpha;
}

BYTE battle_reaction_hud_opacity(DWORD elapsed_ms) {
    const float progress = clamp_unit((float)elapsed_ms / HUD_REACTION_FADE_IN_MS);
    const float remaining = 1.0f - progress;
    return (BYTE)lroundf(255.0f - 173.0f * remaining * remaining);
}

void battle_reaction_hud_hide(void) {
    reaction_cue_start = 0;
    reaction_visual = BATTLE_REACTION_CUE;
    hide_hud(&reaction_hud);
}

void battle_reaction_hud_hide_cue(void) {
    if (reaction_visual == BATTLE_REACTION_CUE) battle_reaction_hud_hide();
}

static void tick_reaction_hud(ULONGLONG now) {
    if (now >= reaction_hud.visible_until || GetForegroundWindow() != reaction_hud.owner ||
        IsIconic(reaction_hud.owner)) {
        battle_reaction_hud_hide();
        return;
    }
    if (reaction_visual == BATTLE_REACTION_PARRY_FLASH) {
        const ULONGLONG remaining = reaction_hud.visible_until - now;
        const BYTE opacity = remaining >= 90 ? 255 : (BYTE)(remaining * 255 / 90);
        render_reaction_hud(-1, opacity);
    } else if (reaction_visual != BATTLE_REACTION_CUE) {
        render_reaction_hud(BATTLE_REACTION_FLASH_MS - (int)(reaction_hud.visible_until - now), 255);
    } else if (now - reaction_cue_start <= HUD_REACTION_FADE_IN_MS + HUD_REACTION_POLL_MS) {
        render_reaction_hud(-1, battle_reaction_hud_opacity((DWORD)(now - reaction_cue_start)));
    }
}

void battle_reaction_hud_draw(unsigned row, unsigned party_size, BattleReactionVisual visual,
                             ULONGLONG deadline, unsigned button) {
    const ULONGLONG now = GetTickCount64();
    if (visual == BATTLE_REACTION_CUE && reaction_visual != BATTLE_REACTION_CUE &&
        now < reaction_hud.visible_until) return;
    if (deadline && now >= deadline) {
        battle_reaction_hud_hide();
        return;
    }
    const BOOL moved = row != reaction_row || party_size != reaction_party_size;
    reaction_row = row;
    reaction_party_size = party_size;
    reaction_visual = visual;
    reaction_button = button;
    reaction_highlight = reaction_uses_orb(visual) && deadline != 0;
    if (visual == BATTLE_REACTION_PARRY_FLASH) {
        reaction_hud.visible_until = deadline;
        render_reaction_hud(-1, 255);
        return;
    }
    if (!reaction_uses_orb(visual)) {
        reaction_cue_start = 0;
        reaction_hud.visible_until = deadline;
        render_reaction_hud(BATTLE_REACTION_FLASH_MS - (int)(deadline - now), 255);
        return;
    }
    if (!reaction_cue_start || moved) reaction_cue_start = now;
    reaction_hud.visible_until = deadline ? deadline : now + HUD_IDLE_MS;
    render_reaction_hud(-1, battle_reaction_hud_opacity((DWORD)(now - reaction_cue_start)));
}

static void render_reaction_hud(int burst_ms, BYTE opacity) {
    SIZE client;
    RECT bounds;
    HWND game = foreground_game_client(&client);
    const BOOL burst = !reaction_uses_orb(reaction_visual);
    if (!game || !battle_reaction_hud_bounds(client.cx, client.cy, reaction_row, reaction_party_size, reaction_visual, &bounds)) {
        battle_reaction_hud_hide();
        return;
    }
    BattleHud *hud = &reaction_hud;
    const int size = bounds.right - bounds.left;
    const BOOL custom_cue = !burst && reaction_button > PAD_DEFAULT &&
                            reaction_button < PAD_DISABLED && reaction_button != PAD_B;
    const int font = custom_cue ? (size + 1) / 2 : size;
    POINT destination = {bounds.left, bounds.top};
    if (!ensure_hud_window(hud, game) ||
        !ensure_hud_buffer(hud, size, size, font)) {
        battle_reaction_hud_hide();
        return;
    }
    const float progress = clamp_unit((float)burst_ms / BATTLE_REACTION_FLASH_MS);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float px = (2.0f * x + 1) / size - 1.0f;
            const float py = (2.0f * y + 1) / size - 1.0f;
            const float radius = hypotf(px, py);
            unsigned char *pixel = hud->pixels + 4 * (y * size + x);
            const float clip = clamp_unit((1.0f - radius) * size * .5f);
            if (burst) {
                draw_burst_pixel(pixel, px, py, clip, radius, progress);
            } else if (!custom_cue) {
                draw_circle_pixel(pixel, size, clip, radius);
            } else {
                pixel[0] = pixel[1] = pixel[2] = 0;
                pixel[3] = (unsigned char)((reaction_highlight ? 220 : 160) * clip);
            }
        }
    }
    if (custom_cue) {
        static const WCHAR *const labels[PAD_DISABLED] = {
            [PAD_A] = L"×", [PAD_X] = L"□", [PAD_Y] = L"△", [PAD_LB] = L"L1", [PAD_RB] = L"R1",
            [PAD_LT] = L"L2", [PAD_RT] = L"R2", [PAD_L3] = L"L3", [PAD_R3] = L"R3",
            [PAD_UP] = L"↑", [PAD_DOWN] = L"↓", [PAD_LEFT] = L"←", [PAD_RIGHT] = L"→",
            [PAD_BACK] = L"⧉", [PAD_START] = L"≡"
        };
        const int side = size * HUD_CLOCK_SAMPLES;
        RECT rect = {0, 0, side, side};
        ZeroMemory(hud->mask_pixels, (size_t)side * side * 4);
        DrawTextW(hud->mask_buffer, labels[reaction_button], -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        GdiFlush();
        downsample_clock_mask(hud);
        for (int i = 0; i < size * size; ++i) {
            unsigned char *pixel = hud->pixels + 4 * i;
            const unsigned coverage = pixel[0] * pixel[3] / 255u;
            pixel[0] = (unsigned char)(reaction_highlight ? coverage * 2 / 3 : coverage);
            pixel[1] = pixel[2] = (unsigned char)coverage;
        }
    }
    if (!output_hud_pixels(hud, destination, opacity)) battle_reaction_hud_hide();
}
