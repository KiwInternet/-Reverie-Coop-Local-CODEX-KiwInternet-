#ifndef REVERIE_LOCAL_SETTINGS_H
#define REVERIE_LOCAL_SETTINGS_H

#include <windows.h>
#include "hud_frame.h"
#include "pad_layout.h"

enum {
    REACTION_DEFENSE_DEFAULT_CHANCE = 50,
    REACTION_DEFENSE_DEFAULT_TURNS = 3,
    REACTION_DEFENSE_MAX_TURNS = 9,
    REACTION_DEFAULT_CP = 5,
    REACTION_DEFAULT_HP = 5, REACTION_DEFAULT_EP_COST = 5,
    REACTION_BUFF_STR = 1, REACTION_BUFF_DEF = 2, REACTION_BUFF_ATS = 4,
    REACTION_BUFF_ADF = 8, REACTION_BUFF_ALL = 15,
    REACTION_DEFAULT_STRENGTH = 25, PARRY_DEFAULT_COUNTER_PERCENT = 25
};

typedef struct LocalSettings {
    UINT seconds, player1, player2, player2_slots, field_slot;
    UINT defense_chance, defense_turns;
    UINT reaction_cp, reaction_hp, reaction_buffs, reaction_strength, reaction_ep_cost;
    UINT parry_mode, parry_counter_percent; /* Mode: 0 inherits the INI, 1 off, 2 on. */
    BOOL visible;
    UINT pad3, pad4, owners;
    UINT camera; /* 0 inherits the INI, 1 disables, 2 enables. */
    UINT camera_corner, camera_opacity, camera_angle;
    CameraWindowLayout camera_window;
    PadLayout layouts[4];
} LocalSettings;

BOOL local_settings_valid(const LocalSettings *settings);
BOOL local_settings_read(const WCHAR *path, LocalSettings *settings);
BOOL local_settings_save(const WCHAR *path, const LocalSettings *settings);
BOOL local_settings_profile_path(const WCHAR *game_ini, WCHAR path[MAX_PATH]);
BOOL local_settings_save_profile(const WCHAR *profile, const LocalSettings *settings);
BOOL local_settings_dialog(HWND owner, HINSTANCE module, LocalSettings *settings);

#endif
