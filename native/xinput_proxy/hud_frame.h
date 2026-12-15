#ifndef REVERIE_HUD_FRAME_H
#define REVERIE_HUD_FRAME_H

#include <windows.h>

enum HudFrameLayer {
    HUD_FRAME_CLOCK, HUD_FRAME_TIMEOUT, HUD_FRAME_REACTION, HUD_FRAME_INPUT, HUD_FRAME_PARRY, HUD_FRAME_LAYERS
};
typedef struct CameraWindowLayout {
    UINT x, y, width, height, radius;
    BOOL custom_position;
    UINT edge_strength, edge_width; /* Strength is stored as percent + 1. Zero uses the default. */
} CameraWindowLayout;

void hud_frame_enable(void);
BOOL hud_frame_update(enum HudFrameLayer slot, HWND owner, POINT origin, SIZE size,
                      const unsigned char *bgra, BYTE opacity, ULONGLONG visible_until);
void hud_frame_hide(enum HudFrameLayer slot);
struct ID3D11ShaderResourceView;
/* NULL view clears the inset. The caller publishes a completed off-screen scene. */
BOOL hud_frame_camera(HWND owner, struct ID3D11ShaderResourceView *view, ULONGLONG visible_until);
void hud_frame_camera_style(unsigned corner, unsigned opacity);
void hud_frame_camera_layout(const CameraWindowLayout *layout);
struct ID3D11Texture2D;
BOOL hud_frame_copy_camera(HWND owner, struct ID3D11Texture2D *source, ULONGLONG visible_until);
BOOL hud_frame_visible_in_game(void);
ULONGLONG hud_frame_present_count(void);
HRESULT STDMETHODCALLTYPE hud_frame_present(void *swap_chain, UINT interval, UINT flags);

#endif
