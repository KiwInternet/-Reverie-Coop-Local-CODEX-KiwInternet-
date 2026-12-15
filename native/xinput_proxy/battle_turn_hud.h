#ifndef REVERIE_BATTLE_TURN_HUD_H
#define REVERIE_BATTLE_TURN_HUD_H

#include <windows.h>

void battle_turn_hud_draw(DWORD remaining_ms, const float wheel_ndc[2]);
BOOL battle_turn_hud_anchor(int viewport_width, int viewport_height, const float wheel_ndc[2], POINT *anchor);
typedef struct BattleHudMotion {
    float x, y;
    BOOL valid;
} BattleHudMotion;
POINT battle_turn_hud_smooth(BattleHudMotion *motion, POINT target, DWORD elapsed_ms);
void battle_turn_hud_hide(void);
void input_hud_draw(const WCHAR *const rows[4]);
void input_hud_hide(void);
void battle_turn_hud_timeout(void);
void battle_parry_hud(const float ndc[2], unsigned row, unsigned party_size);
typedef enum BattleReactionVisual {
    BATTLE_REACTION_CUE, BATTLE_REACTION_FLASH, BATTLE_REACTION_DEFENSE_FLASH, BATTLE_REACTION_PARRY_FLASH
} BattleReactionVisual;
enum { BATTLE_REACTION_FLASH_MS = 1000, BATTLE_REACTION_PARRY_FLASH_MS = 220 };
BOOL battle_reaction_hud_bounds(int width, int height, unsigned row, unsigned party_size,
                                BattleReactionVisual visual, RECT *bounds);
void battle_reaction_hud_draw(unsigned row, unsigned party_size, BattleReactionVisual visual,
                             ULONGLONG deadline, unsigned button);
void battle_reaction_hud_hide(void);
void battle_reaction_hud_hide_cue(void);
BYTE battle_reaction_hud_opacity(DWORD elapsed_ms);
void battle_turn_hud_format(WCHAR text[7], DWORD remaining_ms);

#endif
