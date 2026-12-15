#define WIN32_LEAN_AND_MEAN
#include "battle_turn_hud.h"
#include "hud_frame.h"
#include "local_settings.h"
#include "companion_camera.h"
#include "battle_random.h"
#include "battle_random_sites.h"
#include "battle_at_ui.h"

enum { local_build = TRUE };
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>

#include <stdint.h>
#include <stddef.h>
#include <math.h>
#include <string.h>
#include <wchar.h>

/*
 * XINPUT9_1_0 proxy for Trails into Reverie 1.1.5.
 *
 * The game normally polls all four XInput slots and merges them into one
 * logical controller.  Pass-through is therefore the safe default.  A native
 * co-op hook can opt into exclusive routing while a particular actor owns the
 * input focus.  In exclusive mode the game's logical slot 0 is backed by one
 * selected physical slot and logical slots 1..3 appear disconnected.
 *
 * The real DLL is loaded lazily from System32 by absolute path.  No work that
 * may load another DLL is performed from DllMain.
 */

typedef struct XINPUT_GAMEPAD {
    WORD buttons;
    BYTE left_trigger;
    BYTE right_trigger;
    SHORT thumb_lx;
    SHORT thumb_ly;
    SHORT thumb_rx;
    SHORT thumb_ry;
} XINPUT_GAMEPAD;

typedef struct XINPUT_STATE {
    DWORD packet_number;
    XINPUT_GAMEPAD gamepad;
} XINPUT_STATE;

typedef struct XINPUT_VIBRATION {
    WORD left_motor_speed;
    WORD right_motor_speed;
} XINPUT_VIBRATION;

typedef struct COOP_XINPUT_ROUTING_STATE {
    DWORD structure_version;
    DWORD exclusive_enabled;
    DWORD physical_controller;
} COOP_XINPUT_ROUTING_STATE;

typedef DWORD(WINAPI *XInputGetStateFn)(DWORD, XINPUT_STATE *);
typedef DWORD(WINAPI *XInputSetStateFn)(DWORD, XINPUT_VIBRATION *);
typedef void (*PlayerControllerUpdateFn)(void *, float);
typedef void (*SetActorVectorFn)(void *, const float *);
typedef void (*SetActorMovementFn)(void *, const float *, float);
typedef void (*SetActorActionFn)(void *, WORD, BYTE);
typedef void (*StartFieldAttackFn)(void *);
typedef void (*FieldAttackEffectFn)(void *, void *);

static INIT_ONCE backend_once = INIT_ONCE_STATIC_INIT;
static HMODULE self_module = NULL;
static HMODULE backend_module = NULL;
static XInputGetStateFn backend_get_state = NULL;
static XInputSetStateFn backend_set_state = NULL;
static volatile LONG exclusive_enabled = 0;
static volatile LONG physical_controller = 0;
static INIT_ONCE runtime_gate_once = INIT_ONCE_STATIC_INIT;
static BOOL supported_runtime = FALSE;
static BOOL online_field_enabled;
static BOOL online_host_actions;
static BOOL online_guest_actions;
static BOOL online_combat_input;
static BOOL online_attack_down, online_interact_down;
static BOOL online_recall_down;
static DWORD online_attack_seq, online_interact_seq, online_recall_seq;
static BOOL online_ack_baselined;
static DWORD online_seen_ack;
typedef struct OnlineGuestActions {
    BOOL baselined, interact, recall;
    DWORD attack;
    DWORD seen_attack, seen_interact, seen_recall, recall_ack;
    ULONGLONG hold_until, interact_until, attack_until;
} OnlineGuestActions;
static OnlineGuestActions online_guest_actions_by_slot[3];
static ULONGLONG online_primary_last_seen;
static void capture_online_encounter(unsigned char *field);

static BOOL take_online_action(BOOL *pending) {
    BOOL pressed = *pending;
    *pending = FALSE;
    return pressed;
}
static BOOL take_online_attack(OnlineGuestActions *guest, ULONGLONG now) {
    if (now >= guest->attack_until) guest->attack = 0;
    if (!guest->attack) return FALSE;
    --guest->attack;
    return TRUE;
}
static volatile LONG coop_enabled = 1;
static LONG coop_requested = -1;
static BOOL coop_settings_key_down;
static volatile LONG coop_settings_key_queued;
static BOOL f8_key_down;
static volatile LONG f8_key_queued;
static ULONGLONG f8_last_launch;
static void ensure_companion_keyboard_hook(DWORD thread_id);
static void note_companion_action(const WCHAR *config, const WCHAR *key, const WCHAR *value);
static BOOL coop_settings_open;
static volatile LONG local_menu_open;
static volatile LONG local_menu_pause_ms;
static SRWLOCK local_settings_lock = SRWLOCK_INIT;
static LocalSettings active_local_settings;
static BOOL local_settings_loaded;

static void apply_local_settings(const LocalSettings *settings) {
    AcquireSRWLockExclusive(&local_settings_lock);
    active_local_settings = *settings;
    local_settings_loaded = TRUE;
    ReleaseSRWLockExclusive(&local_settings_lock);
}

static BOOL configured_local_settings(LocalSettings *settings) {
    if (!local_build) return FALSE;
    AcquireSRWLockShared(&local_settings_lock);
    const BOOL loaded = local_settings_loaded;
    if (loaded) *settings = active_local_settings;
    ReleaseSRWLockShared(&local_settings_lock);
    return loaded;
}

static BOOL coop_is_enabled(void);

static PadLayout pad_layout_for_port(DWORD port) {
    PadLayout layout = {0};
    if (!local_build || port >= 4 || !coop_is_enabled()) return layout;
    AcquireSRWLockShared(&local_settings_lock);
    if (local_settings_loaded) {
        const LocalSettings *settings = &active_local_settings;
        if (port == settings->player1) layout = settings->layouts[0];
        else if (port == settings->player2) layout = settings->layouts[1];
        else if (port + 1 == settings->pad3) layout = settings->layouts[2];
        else if (port + 1 == settings->pad4) layout = settings->layouts[3];
    }
    ReleaseSRWLockShared(&local_settings_lock);
    return layout;
}

static const WORD pad_button_masks[PAD_DISABLED] = {
    [PAD_A] = 0x1000, [PAD_B] = 0x2000, [PAD_X] = 0x4000, [PAD_Y] = 0x8000,
    [PAD_LB] = 0x0100, [PAD_RB] = 0x0200, [PAD_L3] = 0x0040, [PAD_R3] = 0x0080,
    [PAD_UP] = 0x0001, [PAD_DOWN] = 0x0002, [PAD_LEFT] = 0x0004, [PAD_RIGHT] = 0x0008,
    [PAD_BACK] = 0x0020, [PAD_START] = 0x0010
};

static unsigned pad_source(const PadLayout *layout, unsigned action, unsigned stock_button) {
    unsigned source = layout->bindings[action];
    if (!source) source = layout->bindings[stock_button - 1];
    return source ? source : stock_button;
}

static BYTE pad_value(const XINPUT_GAMEPAD *pad, unsigned source) {
    if (source == PAD_LT) return pad->left_trigger;
    if (source == PAD_RT) return pad->right_trigger;
    return source < PAD_DISABLED && (pad->buttons & pad_button_masks[source]) ? 255 : 0;
}

static SHORT pad_invert_axis(SHORT axis) {
    return axis == -32768 ? 32767 : (SHORT)-axis;
}

static void pad_remap_sticks(const PadLayout *layout, XINPUT_GAMEPAD *pad) {
    if (layout->flags & PAD_SWAP_STICKS) {
        const SHORT x = pad->thumb_lx, y = pad->thumb_ly;
        pad->thumb_lx = pad->thumb_rx;
        pad->thumb_ly = pad->thumb_ry;
        pad->thumb_rx = x;
        pad->thumb_ry = y;
    }
    if (layout->flags & PAD_INVERT_X) pad->thumb_rx = pad_invert_axis(pad->thumb_rx);
    if (layout->flags & PAD_INVERT_Y) pad->thumb_ry = pad_invert_axis(pad->thumb_ry);
}

static void pad_remap_game(const PadLayout *layout, XINPUT_GAMEPAD *pad) {
    const XINPUT_GAMEPAD raw = *pad;
    pad->buttons &= 0x0c00; /* Preserve bits outside the configurable XInput buttons. */
    for (unsigned button = PAD_A; button < PAD_DISABLED; ++button) {
        const unsigned source = pad_source(layout, button - 1, button);
        const BYTE value = pad_value(&raw, source);
        if (button == PAD_LT) pad->left_trigger = value;
        else if (button == PAD_RT) pad->right_trigger = value;
        else if (value >= 30) pad->buttons |= pad_button_masks[button];
    }
    pad_remap_sticks(layout, pad);
}

static DWORD local_pad_index(DWORD logical) {
    LocalSettings settings;
    if (logical >= 4 || !coop_is_enabled() || !configured_local_settings(&settings)) return logical;
    if (logical == 0) return settings.player1;
    if (logical == 1) return settings.player2;
    for (DWORD physical = 0; physical < 4; ++physical) {
        if (physical != settings.player1 && physical != settings.player2 && logical-- == 2) return physical;
    }
    return logical;
}
typedef struct FieldCompanionState {
    _Alignas(16) float slot_parked_position[4], slot_parked_orientation[4];
    unsigned char *slot_activated_field;
    unsigned char *slot_activated_companion;
    ULONGLONG slot_next_field_spawn_attempt;
    unsigned char *slot_field_spawn_map;
    unsigned char *slot_field_spawn_actor;
    void *slot_field_animated_actor;
    BOOL slot_field_animation_moving;
    BOOL slot_field_animation_running;
    BOOL slot_field_animation_dashing;
    const void *slot_online_visual_actor;
    DWORD slot_online_visual_clip;
    BOOL slot_companion_attack_was_down;
    BOOL slot_companion_recall_pad_was_down;
    ULONGLONG slot_companion_recall_until;
    ULONGLONG slot_companion_attack_request_until;
    unsigned char *slot_companion_input_field;
    unsigned char *slot_companion_input_actor;
    void *slot_companion_attacking_actor;
    ULONGLONG slot_companion_attack_until;
    BOOL slot_companion_combo_queued;
    BOOL slot_companion_combo_started;
    BOOL slot_companion_interact_was_down;
} FieldCompanionState;

static FieldCompanionState field_companions[3];
static unsigned field_companion_index;
_Static_assert(ARRAYSIZE(online_guest_actions_by_slot) == ARRAYSIZE(field_companions),
               "Each companion needs its own LAN input state");
#define activated_field (field_companions[field_companion_index].slot_activated_field)
#define activated_companion (field_companions[field_companion_index].slot_activated_companion)
#define next_field_spawn_attempt (field_companions[field_companion_index].slot_next_field_spawn_attempt)
#define field_spawn_map (field_companions[field_companion_index].slot_field_spawn_map)
#define field_spawn_actor (field_companions[field_companion_index].slot_field_spawn_actor)
#define field_animated_actor (field_companions[field_companion_index].slot_field_animated_actor)
#define field_animation_moving (field_companions[field_companion_index].slot_field_animation_moving)
#define field_animation_running (field_companions[field_companion_index].slot_field_animation_running)
#define field_animation_dashing (field_companions[field_companion_index].slot_field_animation_dashing)
#define companion_attack_was_down (field_companions[field_companion_index].slot_companion_attack_was_down)
#define companion_recall_pad_was_down (field_companions[field_companion_index].slot_companion_recall_pad_was_down)
#define companion_recall_until (field_companions[field_companion_index].slot_companion_recall_until)
#define companion_attack_request_until (field_companions[field_companion_index].slot_companion_attack_request_until)
#define companion_input_field (field_companions[field_companion_index].slot_companion_input_field)
#define companion_input_actor (field_companions[field_companion_index].slot_companion_input_actor)
#define companion_attacking_actor (field_companions[field_companion_index].slot_companion_attacking_actor)
#define companion_attack_until (field_companions[field_companion_index].slot_companion_attack_until)
#define companion_combo_queued (field_companions[field_companion_index].slot_companion_combo_queued)
#define companion_combo_started (field_companions[field_companion_index].slot_companion_combo_started)
#define parked_position (field_companions[field_companion_index].slot_parked_position)
#define parked_orientation (field_companions[field_companion_index].slot_parked_orientation)

static BOOL coop_is_enabled(void) {
    return InterlockedCompareExchange(&coop_enabled, 0, 0) != 0;
}
static LONG auto_battle_was_active = 0;
static LONG last_diagnostic_state = -1;
static volatile LONG auto_field_was_active = 0;
static volatile LONG field_hook_install_state = 0;
static volatile LONG field_mode0_install_state = 0;
static volatile LONG field_mode0_seen = 0;
static volatile LONG field_move_active = 0;
static volatile LONG field_move_tick = 0;
static BOOL companion_recall_was_down = FALSE;
static HHOOK companion_keyboard_hook = NULL;
static DWORD companion_keyboard_thread = 0;
static volatile LONG companion_recall_message_tick = 0;
static DWORD companion_recall_last_tick = 0;
static unsigned char *companion_interaction_map;
static unsigned char *companion_interaction_actor;
static ULONGLONG companion_interaction_until;
static WORD companion_interaction_targets[2] = {0xffff, 0xffff};
static BOOL companion_interaction_input;
static BOOL companion_interaction_consumed;
static FieldAttackEffectFn original_field_attack_effect = NULL;
static BOOL companion_attack_effect_installed = FALSE;
static volatile LONG field_hook_seen = 0;
static LONG last_field_diagnostic_state = -1;
static LONG last_field_probe_state = -1;
static unsigned char *cached_gamepad_manager = NULL;
static void *field_controller_source = NULL;
static void *field_controller_actor = NULL;
_Alignas(16) static unsigned char field_controller_state[0x100];
static PlayerControllerUpdateFn original_field_update_a = NULL;
static PlayerControllerUpdateFn original_field_update_b = NULL;
static PlayerControllerUpdateFn original_field_update_mode0 = NULL;
typedef BYTE (*FieldEncounterContactFn)(void *, void *, void *, void *);
static FieldEncounterContactFn original_encounter_contact = NULL;
typedef void (*MinimapIconFn)(void *, DWORD, const float *, float, float);
typedef void (*MinimapArrowFn)(void *, DWORD, const float *, float, float, DWORD);
static MinimapIconFn original_minimap_icon = NULL;
static MinimapArrowFn original_minimap_arrow = NULL;
static _Alignas(16) float companion_minimap_matrix[16];
static float companion_minimap_scale;
static float companion_minimap_alpha;
static void *companion_minimap_renderer;
static BOOL companion_minimap_matrix_ready;

static const BYTE supported_exe_sha256[32] = {
    0x9f, 0x64, 0xbd, 0xd4, 0x90, 0xfe, 0x98, 0x9c,
    0xec, 0xf6, 0x04, 0xbc, 0x64, 0x39, 0x3b, 0xd6,
    0xb4, 0x94, 0x0f, 0x9b, 0x4d, 0x87, 0x4f, 0xfb,
    0x72, 0x08, 0x49, 0x2e, 0x00, 0xca, 0xe2, 0xef
};

enum {
    REVERIE_BATTLE_PROC_VTABLE_RVA = 0x00c24248,
    REVERIE_BATTLE_AT_MANAGER_VTABLE_RVA = 0x00c1f3c8,
    REVERIE_BATTLE_AT_MANAGER_OFFSET = 0x8188,
    REVERIE_BATTLE_PHASE_OFFSET = 0x14,
    REVERIE_BATTLE_ENTRIES_COUNT_OFFSET = 0xf8,
    REVERIE_BATTLE_ENTRIES_OFFSET = 0x100,
    REVERIE_BATTLE_ACTIVE_COUNT_OFFSET = 0x118,
    REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET = 0x120,
    REVERIE_BATTLE_LAYOUT_PROC_OFFSET = 0x6cb70,
    REVERIE_CURRENT_TURN_OFFSET = 0x358,
    REVERIE_CURRENT_ACTOR_OFFSET = 0x18,
    REVERIE_CHARACTER_ID_OFFSET = 0x9e0,
    REVERIE_FIELD_ACTOR_KIND_OFFSET = 0x9e4,
    REVERIE_FIELD_PARTY_ACTOR_KIND = 1,
    REVERIE_ROOT_POINTER_RVA = 0x00e7cfe0,
    REVERIE_FIELD_MAP_VTABLE_RVA = 0x00c3cf20,
    REVERIE_GAMEPAD_MANAGER_VTABLE_RVA = 0x00cad3d8,
    REVERIE_GAMEPAD_MANAGER_UPDATE_RVA = 0x00878bf0,
    REVERIE_FIELD_UPDATE_A_RVA = 0x00309300,
    REVERIE_FIELD_UPDATE_B_RVA = 0x00307b60,
    REVERIE_FIELD_UPDATE_A_CALL_RVA = 0x00301494,
    REVERIE_FIELD_UPDATE_B_CALL_RVA = 0x0030149b,
    REVERIE_FIELD_UPDATE_MODE0_RVA = 0x0030abf0,
    REVERIE_FIELD_UPDATE_MODE0_CALL_RVA = 0x003016ba,
    REVERIE_FIELD_CYCLE_LEADER_CALL_RVA = 0x00301721,
    REVERIE_FIELD_CHANGE_LEADER_RVA = 0x002d5590,
    REVERIE_FIELD_ENCOUNTER_CONTACT_RVA = 0x002e4310,
    REVERIE_FIELD_ENCOUNTER_ENEMY_OFFSET = 0x6e38e,
    REVERIE_FIELD_ENCOUNTER_ATTACK_OFFSET = 0x6e618,
    REVERIE_FIELD_ENCOUNTER_RETRY_ENEMY_OFFSET = 0x6e380,
    REVERIE_FIELD_ENEMY_ACTOR_KIND = 2,
    REVERIE_FIELD_ENEMY_GROUP_COUNT_OFFSET = 0xa08,
    REVERIE_FIELD_ENEMY_GROUP_OFFSET = 0xa10,
    REVERIE_FIELD_MAP_ROOT_OFFSET = 0x1da8,
    REVERIE_FIELD_ACTOR_COUNT_OFFSET = 0x1038,
    REVERIE_FIELD_ACTOR_ARRAY_OFFSET = 0x1040,
    REVERIE_FIELD_MINIMAP_MARKER_COUNT_OFFSET = 0x1088,
    REVERIE_FIELD_MINIMAP_MARKER_ARRAY_OFFSET = 0x1090,
    REVERIE_FIELD_MINIMAP_MARKER_SIZE = 0xd0,
    REVERIE_FIELD_PLAYER_MARKER_STYLE = 0x178,
    REVERIE_FIELD_COMPANION_MARKER_ID = 0x7ffe,
    REVERIE_FIELD_PRIMARY_ACTOR_OFFSET = 0x185a8,
    REVERIE_FIELD_PARTY_IDS_OFFSET = 0x6ca74,
    REVERIE_FIELD_CONTROLLER_OFFSET = 0x6cea0,
    REVERIE_FIELD_MODE_OFFSET = 0x6cf30
};

enum {
    REVERIE_FIELD_ACTOR_VTABLE_RVA = 0xc367b0,
    REVERIE_FIELD_ACTOR_ACTIVATE_RVA = 0x2555c0,
    REVERIE_FIELD_ACTOR_SET_ACTION_RVA = 0x25e270,
    REVERIE_FIELD_START_ATTACK_RVA = 0x30c710,
    REVERIE_FIELD_ATTACK_EFFECT_RVA = 0x2f35e0,
    REVERIE_FIELD_ATTACK_EFFECT_CALLBACK_RVA = 0x5bbd9c,
    REVERIE_FIELD_EFFECT_ACTOR_OFFSET = 0x370,
    REVERIE_FIELD_ATTACK_TARGET_OFFSET = 0x6ca90,
    REVERIE_FIELD_ATTACK_CAMERA_OFFSET = 0xa40,
    REVERIE_FIELD_CONTROL_FLAGS_OFFSET = 0x470c,
    REVERIE_FIELD_UI_OFFSET = 0x6e038,
    REVERIE_FIELD_UI_INPUT_OFFSET = 0x3c8,
    REVERIE_FIELD_UI_BLOCKED_OFFSET = 0x340,
    REVERIE_FIELD_STEERING_ENABLED_OFFSET = 0x54,
    REVERIE_FIELD_INPUT_LOCK_OFFSET = 0x58,
    REVERIE_FIELD_ACTOR_ANIMATION_CONTROLLER_OFFSET = 0xcb8,
    REVERIE_FIELD_ACTOR_ACTION_OFFSET = 0x2edc,
    REVERIE_FIELD_ACTOR_GROUNDED_OFFSET = 0x3e52,
    REVERIE_FIELD_ATTACK_REQUEST_OFFSET = 0x51,
    REVERIE_FIELD_COMBO_REQUEST_OFFSET = 0x53,
    REVERIE_FIELD_ACTOR_ANIMATION_INDEX_OFFSET = 0xd54,
    REVERIE_FIELD_INTERACT_BUTTON = 0x1000,
    REVERIE_FIELD_INTERACT_SCAN_RVA = 0x2ea020,
    REVERIE_FIELD_INTERACT_SCAN_CALL_RVA = 0x2e1add,
    REVERIE_FIELD_COMMAND_UPDATE_RVA = 0x300a80,
    REVERIE_FIELD_COMMAND_UPDATE_CALL_RVA = 0x2e194e,
    REVERIE_FIELD_CONFIRM_QUERY_CALL_RVA = 0x301658,
    REVERIE_FIELD_INPUT_QUERY_RVA = 0x856e40,
    REVERIE_FIELD_INTERACT_ACTOR_OFFSET = 0x6ca60,
    REVERIE_FIELD_INTERACT_EVENT_OFFSET = 0x6ca64,
    REVERIE_FIELD_EVENT_LOCK_OFFSET = 0x19134,
    REVERIE_FIELD_RECALL_BUTTON = 0x0100, /* XInput LB / DualShock and DualSense L1 */
    REVERIE_FIELD_RUN_BUTTON = 0x0200,    /* XInput RB / DualShock and DualSense R1 */
    REVERIE_FIELD_ATTACK_BUTTON = 0x4000,
    REVERIE_FIELD_ACTION_NORMAL = 0x64,
    REVERIE_FIELD_ACTION_ATTACK = 0x66,
    REVERIE_FIELD_ACTION_UNINITIALIZED = 0,
    REVERIE_FIELD_INPUT_BUFFER_MS = 250,
    REVERIE_FIELD_ATTACK_DURATION_MS = 650,
    REVERIE_FIELD_ACTOR_SET_POSITION_RVA = 0x2520f0,
    REVERIE_FIELD_ACTOR_SET_ORIENTATION_RVA = 0x252100,
    REVERIE_FIELD_ACTOR_SET_MOVEMENT_RVA = 0x252190,
    REVERIE_FIELD_CAMERA_VECTOR_OFFSET = 0x170,
    REVERIE_FIELD_RUN_SPEED_OFFSET = 0x1905c,
    REVERIE_FIELD_ANIMATION_RATE_OFFSET = 0x19068,
    REVERIE_FIELD_PLAY_ANIMATION_RVA = 0x25b660,
    REVERIE_FIELD_ADD_MINIMAP_MARKER_RVA = 0x2fd4c0,
    REVERIE_FIELD_MINIMAP_ICON_RVA = 0x520120,
    REVERIE_FIELD_MINIMAP_ARROW_RVA = 0x5202a0,
    REVERIE_FIELD_MINIMAP_ICON_CALL_RVA = 0x51ff23,
    REVERIE_FIELD_MINIMAP_ARROW_CALL_RVA = 0x5200c2,
    REVERIE_FIELD_WALK_ANIMATION_RVA = 0xc36e10,
    REVERIE_FIELD_RUN_ANIMATION_RVA = 0xc36e18,
    REVERIE_FIELD_DASH_ANIMATION_RVA = 0xc36e20,
    REVERIE_FIELD_WAIT_ANIMATION_RVA = 0xc36ad8,
    REVERIE_FIELD_ACTOR_POSITION_OFFSET = 0x380,
    REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET = 0x390,
    REVERIE_FIELD_ACTOR_FLAGS_OFFSET = 0xa28
};

enum {
    REVERIE_FIELD_PARTY_OWNER_OFFSET = 0xc30,
    REVERIE_PARTY_COUNT_OFFSET = 0x79cf40,
    REVERIE_PARTY_ARRAY_OFFSET = 0x79cf48,
    REVERIE_ACTOR_TRANSITION_FLAG = 0x20000,
    REVERIE_ACTOR_ATTACK_FLAG = 0x10,
    REVERIE_COMPANION_ACTIVE_FLAGS = 0x60001000,
    REVERIE_COMPANION_INACTIVE_FLAGS = 0x60001021
};

static DWORD get_physical_state(DWORD index, XINPUT_STATE *state, const WCHAR *test_path);

static BOOL get_adjacent_path(
    const WCHAR *file_name,
    WCHAR path[MAX_PATH]
) {
    WCHAR *cursor;
    DWORD length = GetModuleFileNameW(self_module, path, MAX_PATH);
    size_t file_name_length = (size_t)lstrlenW(file_name) + 1;
    if (length == 0 || length >= MAX_PATH) {
        return FALSE;
    }

    cursor = path + length;
    while (cursor != path && cursor[-1] != L'\\' && cursor[-1] != L'/') {
        --cursor;
    }
    if ((size_t)(cursor - path) + file_name_length > MAX_PATH) {
        return FALSE;
    }
    lstrcpyW(cursor, file_name);
    return TRUE;
}

static BOOL get_test_input_path(WCHAR path[MAX_PATH]) {
    static const WCHAR file_name[] = L"reverie_coop_test.ini";
    return get_adjacent_path(file_name, path);
}

static BOOL hash_main_executable(BYTE output[32]) {
    BCRYPT_ALG_HANDLE algorithm = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    HANDLE file = INVALID_HANDLE_VALUE;
    BYTE *hash_object = NULL;
    BYTE *buffer = NULL;
    WCHAR executable[MAX_PATH];
    DWORD object_length = 0;
    DWORD hash_length = 0;
    DWORD property_size = 0;
    DWORD bytes_read = 0;
    BOOL ok = FALSE;

    DWORD path_length = GetModuleFileNameW(NULL, executable, MAX_PATH);
    if (path_length == 0 || path_length >= MAX_PATH) {
        goto cleanup;
    }
    if (BCryptOpenAlgorithmProvider(
            &algorithm,
            BCRYPT_SHA256_ALGORITHM,
            NULL,
            0
        ) < 0) {
        goto cleanup;
    }
    if (BCryptGetProperty(
            algorithm,
            BCRYPT_OBJECT_LENGTH,
            (PUCHAR)&object_length,
            sizeof(object_length),
            &property_size,
            0
        ) < 0 ||
        BCryptGetProperty(
            algorithm,
            BCRYPT_HASH_LENGTH,
            (PUCHAR)&hash_length,
            sizeof(hash_length),
            &property_size,
            0
        ) < 0 || hash_length != 32) {
        goto cleanup;
    }

    hash_object = (BYTE *)HeapAlloc(GetProcessHeap(), 0, object_length);
    buffer = (BYTE *)HeapAlloc(GetProcessHeap(), 0, 64 * 1024);
    if (hash_object == NULL || buffer == NULL) {
        goto cleanup;
    }
    if (BCryptCreateHash(
            algorithm,
            &hash,
            hash_object,
            object_length,
            NULL,
            0,
            0
        ) < 0) {
        goto cleanup;
    }

    file = CreateFileW(
        executable,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL
    );
    if (file == INVALID_HANDLE_VALUE) {
        goto cleanup;
    }
    for (;;) {
        if (!ReadFile(file, buffer, 64 * 1024, &bytes_read, NULL)) {
            goto cleanup;
        }
        if (bytes_read == 0) {
            break;
        }
        if (BCryptHashData(hash, buffer, bytes_read, 0) < 0) {
            goto cleanup;
        }
    }
    if (BCryptFinishHash(hash, output, 32, 0) < 0) {
        goto cleanup;
    }
    ok = TRUE;

cleanup:
    if (file != INVALID_HANDLE_VALUE) {
        CloseHandle(file);
    }
    if (hash != NULL) {
        BCryptDestroyHash(hash);
    }
    if (algorithm != NULL) {
        BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    if (buffer != NULL) {
        HeapFree(GetProcessHeap(), 0, buffer);
    }
    if (hash_object != NULL) {
        HeapFree(GetProcessHeap(), 0, hash_object);
    }
    return ok;
}

static BOOL CALLBACK initialize_runtime_gate(
    PINIT_ONCE init_once,
    PVOID parameter,
    PVOID *context
) {
    BYTE digest[32];
    WCHAR config_path[MAX_PATH];
    WCHAR status_path[MAX_PATH];
    BOOL hash_computed;
    (void)init_once;
    (void)parameter;
    (void)context;

    hash_computed = hash_main_executable(digest);
    supported_runtime = hash_computed &&
        memcmp(digest, supported_exe_sha256, sizeof(digest)) == 0;
    if (get_adjacent_path(L"reverie_coop.ini", config_path) &&
        GetPrivateProfileIntW(L"battle", L"diagnostics", 0, config_path) != 0 &&
        get_adjacent_path(L"reverie_coop_status.ini", status_path)) {
        WritePrivateProfileStringW(
            L"runtime",
            L"hash_computed",
            hash_computed ? L"1" : L"0",
            status_path
        );
        WritePrivateProfileStringW(
            L"runtime",
            L"supported_executable",
            supported_runtime ? L"1" : L"0",
            status_path
        );
    }
    return TRUE;
}

static BOOL is_supported_runtime(void) {
    InitOnceExecuteOnce(
        &runtime_gate_once,
        initialize_runtime_gate,
        NULL,
        NULL
    );
    return supported_runtime;
}

static BOOL read_process_memory(const void *address, void *output, SIZE_T size) {
    SIZE_T read = 0;
    return ReadProcessMemory(
        GetCurrentProcess(),
        address,
        output,
        size,
        &read
    ) && read == size;
}

static BOOL read_pointer(const void *address, void **output) {
    return read_process_memory(address, output, sizeof(*output));
}

static unsigned char *find_writable_object_by_vtable(void *expected_vtable) {
    SYSTEM_INFO info;
    MEMORY_BASIC_INFORMATION memory;
    unsigned char *cursor;
    unsigned char *maximum;
    unsigned char *buffer = NULL;
    SIZE_T buffer_size = 1024 * 1024;

    GetSystemInfo(&info);
    cursor = (unsigned char *)info.lpMinimumApplicationAddress;
    maximum = (unsigned char *)info.lpMaximumApplicationAddress;
    buffer = (unsigned char *)HeapAlloc(GetProcessHeap(), 0, buffer_size);
    if (buffer == NULL) {
        return NULL;
    }

    while (cursor < maximum) {
        SIZE_T queried = VirtualQuery(cursor, &memory, sizeof(memory));
        if (queried == 0) {
            break;
        }
        if (memory.State == MEM_COMMIT &&
            (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0 &&
            (memory.Protect & 0xff) != PAGE_READONLY &&
            (memory.Protect & 0xff) != PAGE_EXECUTE &&
            (memory.Protect & 0xff) != PAGE_EXECUTE_READ) {
            SIZE_T offset;
            for (offset = 0; offset < memory.RegionSize; offset += buffer_size) {
                SIZE_T requested = memory.RegionSize - offset;
                SIZE_T bytes_read = 0;
                SIZE_T index;
                if (requested > buffer_size) {
                    requested = buffer_size;
                }
                if (!ReadProcessMemory(
                        GetCurrentProcess(),
                        (unsigned char *)memory.BaseAddress + offset,
                        buffer,
                        requested,
                        &bytes_read
                    )) {
                    continue;
                }
                for (index = 0; index + sizeof(void *) <= bytes_read;
                     index += sizeof(void *)) {
                    void *candidate_vtable;
                    CopyMemory(
                        &candidate_vtable,
                        buffer + index,
                        sizeof(candidate_vtable)
                    );
                    if (candidate_vtable == expected_vtable) {
                        unsigned char *candidate =
                            (unsigned char *)memory.BaseAddress + offset + index;
                        LONG state[5];
                        BYTE connected[4];
                        if (read_process_memory(candidate + 8, state, sizeof(state)) &&
                            read_process_memory(
                                candidate + 0x28,
                                connected,
                                sizeof(connected)
                            ) &&
                            (state[0] & ~0xffffL) == 0 &&
                            state[1] >= -127 && state[1] <= 127 &&
                            state[2] >= -127 && state[2] <= 127 &&
                            state[3] >= -127 && state[3] <= 127 &&
                            state[4] >= -127 && state[4] <= 127 &&
                            connected[0] <= 1 && connected[1] <= 1 &&
                            connected[2] <= 1 && connected[3] <= 1) {
                            HeapFree(GetProcessHeap(), 0, buffer);
                            return candidate;
                        }
                    }
                }
            }
        }
        if ((unsigned char *)memory.BaseAddress + memory.RegionSize <= cursor) {
            break;
        }
        cursor = (unsigned char *)memory.BaseAddress + memory.RegionSize;
    }

    HeapFree(GetProcessHeap(), 0, buffer);
    return NULL;
}

static unsigned char *current_field_map(void) {
    unsigned char *module_base = (unsigned char *)GetModuleHandleW(NULL);
    void *root;
    void *field;
    void *vtable;
    if (!read_pointer(module_base + REVERIE_ROOT_POINTER_RVA, &root) ||
        root == NULL ||
        !read_pointer(
            (unsigned char *)root + REVERIE_FIELD_MAP_ROOT_OFFSET,
            &field
        ) || field == NULL ||
        !read_pointer(field, &vtable) ||
        vtable != module_base + REVERIE_FIELD_MAP_VTABLE_RVA) {
        return NULL;
    }
    return (unsigned char *)field;
}

static DWORD read_ordered_party(const unsigned char *field, WORD ids[4]) {
    void *party_owner, *entries;
    DWORD count;
    if (field == NULL ||
        !read_pointer(field + REVERIE_FIELD_PARTY_OWNER_OFFSET, &party_owner) ||
        party_owner == NULL ||
        !read_process_memory(
            (unsigned char *)party_owner + REVERIE_PARTY_COUNT_OFFSET, &count, sizeof(count)
        ) ||
        !read_pointer((unsigned char *)party_owner + REVERIE_PARTY_ARRAY_OFFSET, &entries) ||
        entries == NULL) {
        return 0;
    }
    count &= 0x7fffffffu;
    if (count == 0 || count > 64) {
        return 0;
    }
    if (count > 4) {
        count = 4;
    }
    if (!read_process_memory(entries, ids, count * sizeof(*ids))) {
        return 0;
    }
    for (DWORD slot = 0; slot < count; ++slot) {
        if (ids[slot] == 0xffff) {
            return 0;
        }
        for (DWORD other = 0; other < slot; ++other) {
            if (ids[other] == ids[slot]) {
                return 0;
            }
        }
    }
    return count;
}

static unsigned char *find_field_actor(
    unsigned char *field,
    WORD character_id
) {
    DWORD count;
    void *array;
    DWORD index;
    if (field == NULL || character_id == 0xffff ||
        !read_process_memory(
            field + REVERIE_FIELD_ACTOR_COUNT_OFFSET,
            &count,
            sizeof(count)
        ) ||
        !read_pointer(field + REVERIE_FIELD_ACTOR_ARRAY_OFFSET, &array)) {
        return NULL;
    }
    count &= 0x7fffffffu;
    if (count == 0 || count > 256 || array == NULL) {
        return NULL;
    }
    for (index = 0; index < count; ++index) {
        void *actor;
        WORD observed_id;
        if (!read_pointer(
                (unsigned char *)array + index * sizeof(void *),
                &actor
            ) || actor == NULL ||
            !read_process_memory(
                (unsigned char *)actor + REVERIE_CHARACTER_ID_OFFSET,
                &observed_id,
                sizeof(observed_id)
            )) {
            continue;
        }
        if (observed_id == character_id) {
            return (unsigned char *)actor;
        }
    }
    return NULL;
}

static BOOL field_contains_actor(
    unsigned char *field,
    const void *candidate
) {
    DWORD count;
    void *array;
    DWORD index;
    if (field == NULL || candidate == NULL ||
        !read_process_memory(
            field + REVERIE_FIELD_ACTOR_COUNT_OFFSET,
            &count,
            sizeof(count)
        ) ||
        !read_pointer(field + REVERIE_FIELD_ACTOR_ARRAY_OFFSET, &array)) {
        return FALSE;
    }
    count &= 0x7fffffffu;
    if (count == 0 || count > 256 || array == NULL) {
        return FALSE;
    }
    for (index = 0; index < count; ++index) {
        void *actor;
        if (read_pointer(
                (unsigned char *)array + index * sizeof(void *),
                &actor
            ) && actor == candidate) {
            return TRUE;
        }
    }
    return FALSE;
}

static unsigned char *gamepad_manager(void) {
    unsigned char *module_base = (unsigned char *)GetModuleHandleW(NULL);
    void *vtable;
    void *expected = module_base + REVERIE_GAMEPAD_MANAGER_VTABLE_RVA;
    if (cached_gamepad_manager != NULL &&
        read_pointer(cached_gamepad_manager, &vtable) &&
        vtable == expected) {
        return cached_gamepad_manager;
    }
    cached_gamepad_manager = find_writable_object_by_vtable(expected);
    return cached_gamepad_manager;
}

static BOOL poll_physical_controller(int controller) {
    unsigned char *manager;
    void (*update)(void *);
    unsigned char *module_base = (unsigned char *)GetModuleHandleW(NULL);
    if (controller < 0 || controller >= 4) {
        return FALSE;
    }
    manager = gamepad_manager();
    if (manager == NULL) {
        return FALSE;
    }
    InterlockedExchange(&physical_controller, controller);
    InterlockedExchange(&exclusive_enabled, 1);
    update = (void (*)(void *))(
        module_base + REVERIE_GAMEPAD_MANAGER_UPDATE_RVA
    );
    update(manager);
    return TRUE;
}

static void write_field_diagnostic(
    BOOL active,
    WORD character_id,
    BOOL actor_found,
    int player2_controller
) {
    WCHAR status_path[MAX_PATH];
    WCHAR value[32];
    LONG diagnostic_state = active
        ? (LONG)(0x10000000u |
            ((DWORD)(actor_found ? 1 : 0) << 24) |
            ((DWORD)(player2_controller & 0x0f) << 16) |
            character_id)
        : 0;
    if (InterlockedExchange(
            &last_field_diagnostic_state,
            diagnostic_state
        ) == diagnostic_state ||
        !get_adjacent_path(L"reverie_coop_status.ini", status_path)) {
        return;
    }
    WritePrivateProfileStringW(
        L"field",
        L"active",
        active ? L"1" : L"0",
        status_path
    );
    wsprintfW(value, L"%ld", active ? (LONG)character_id : -1);
    WritePrivateProfileStringW(
        L"field",
        L"player2_character_id",
        value,
        status_path
    );
    WritePrivateProfileStringW(
        L"field",
        L"player2_actor_found",
        actor_found ? L"1" : L"0",
        status_path
    );
    wsprintfW(value, L"%d", active ? player2_controller : -1);
    WritePrivateProfileStringW(
        L"field",
        L"player2_controller",
        value,
        status_path
    );
}

static void write_field_probe_diagnostic(
    unsigned char *field,
    const WCHAR *config_path
) {
    WCHAR status_path[MAX_PATH];
    WCHAR value[32];
    BYTE mode = 0xff;
    BYTE variant = 0xff;
    DWORD actor_count = 0;
    unsigned char *primary_actor = NULL;
    unsigned char *configured_actor = NULL;
    WORD primary_character_id = 0xffff;
    int configured_character;
    BOOL primary_in_actor_array = FALSE;
    LONG diagnostic_state;

    if (GetPrivateProfileIntW(
            L"field",
            L"diagnostics",
            0,
            config_path
        ) == 0) {
        return;
    }
    configured_character = GetPrivateProfileIntW(
        L"field",
        L"player2_character_id",
        0xffff,
        config_path
    );
    if (field != NULL) {
        read_process_memory(
            field + REVERIE_FIELD_MODE_OFFSET,
            &mode,
            sizeof(mode)
        );
        read_process_memory(
            field + REVERIE_FIELD_MODE_OFFSET + 1,
            &variant,
            sizeof(variant)
        );
        if (read_process_memory(
                field + REVERIE_FIELD_ACTOR_COUNT_OFFSET,
                &actor_count,
                sizeof(actor_count)
            )) {
            actor_count &= 0x7fffffffu;
        }
        read_pointer(
            field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET,
            (void **)&primary_actor
        );
        if (primary_actor != NULL) {
            read_process_memory(
                primary_actor + REVERIE_CHARACTER_ID_OFFSET,
                &primary_character_id,
                sizeof(primary_character_id)
            );
            primary_in_actor_array = field_contains_actor(
                field,
                primary_actor
            );
        }
        if (configured_character >= 0 && configured_character < 0xffff) {
            configured_actor = find_field_actor(
                field,
                (WORD)configured_character
            );
        }
    }
    diagnostic_state =
        (field != NULL ? 1L << 18 : 0) |
        (primary_in_actor_array ? 1L << 17 : 0) |
        (configured_actor != NULL ? 1L << 16 : 0) |
        ((LONG)variant << 8) |
        mode |
        ((LONG)(actor_count > 255 ? 255 : actor_count) << 20);
    if (InterlockedExchange(
            &last_field_probe_state,
            diagnostic_state
        ) == diagnostic_state ||
        !get_adjacent_path(L"reverie_coop_status.ini", status_path)) {
        return;
    }
    WritePrivateProfileStringW(
        L"field",
        L"map_found",
        field != NULL ? L"1" : L"0",
        status_path
    );
    wsprintfW(value, L"%d", field != NULL ? (int)mode : -1);
    WritePrivateProfileStringW(L"field", L"mode", value, status_path);
    wsprintfW(value, L"%d", field != NULL ? (int)variant : -1);
    WritePrivateProfileStringW(L"field", L"variant", value, status_path);
    wsprintfW(value, L"%lu", field != NULL ? actor_count : 0);
    WritePrivateProfileStringW(L"field", L"actor_count", value, status_path);
    WritePrivateProfileStringW(
        L"field",
        L"configured_actor_found",
        configured_actor != NULL ? L"1" : L"0",
        status_path
    );
    WritePrivateProfileStringW(
        L"field",
        L"primary_in_actor_array",
        primary_in_actor_array ? L"1" : L"0",
        status_path
    );
    wsprintfW(
        value,
        L"%ld",
        field != NULL && primary_actor != NULL
            ? (LONG)primary_character_id
            : -1
    );
    WritePrivateProfileStringW(
        L"field",
        L"primary_character_id",
        value,
        status_path
    );
}

static void note_field_hook_invocation(const WCHAR *variant) {
    WCHAR config_path[MAX_PATH];
    WCHAR status_path[MAX_PATH];
    if (InterlockedCompareExchange(&field_hook_seen, 1, 0) != 0 ||
        !get_adjacent_path(L"reverie_coop.ini", config_path) ||
        GetPrivateProfileIntW(
            L"field",
            L"diagnostics",
            0,
            config_path
        ) == 0 ||
        !get_adjacent_path(L"reverie_coop_status.ini", status_path)) {
        return;
    }
    WritePrivateProfileStringW(
        L"field",
        L"hook_invoked",
        L"1",
        status_path
    );
    WritePrivateProfileStringW(
        L"field",
        L"hook_variant",
        variant,
        status_path
    );
}

static void stop_field_routing(void) {
    InterlockedExchange(&auto_field_was_active, 0);
    if (InterlockedCompareExchange(&auto_battle_was_active, 0, 0) == 0) {
        InterlockedExchange(&exclusive_enabled, 0);
    }
}

static void run_field_update(
    PlayerControllerUpdateFn original,
    void *controller,
    float delta_seconds
) {
    WCHAR config_path[MAX_PATH];
    unsigned char *field;
    unsigned char *primary_actor;
    unsigned char *player2_actor;
    WORD party_ids[4];
    WORD hidden_party_ids[4] = {0xffff, 0xffff, 0xffff, 0xffff};
    int player1_controller;
    int player2_controller;
    int configured_character;
    BYTE field_mode;

    if (original == NULL || controller == NULL) {
        return;
    }
    if (online_field_enabled || !coop_is_enabled() || !get_adjacent_path(L"reverie_coop.ini", config_path) ||
        GetPrivateProfileIntW(L"field", L"enabled", 0, config_path) == 0) {
        stop_field_routing();
        original(controller, delta_seconds);
        return;
    }

    field = current_field_map();
    if (field == NULL ||
        !read_process_memory(
            field + REVERIE_FIELD_MODE_OFFSET,
            &field_mode,
            sizeof(field_mode)
        ) || field_mode != 2 ||
        controller != field + REVERIE_FIELD_CONTROLLER_OFFSET ||
        !read_pointer(
            field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET,
            (void **)&primary_actor
        ) || primary_actor == NULL) {
        stop_field_routing();
        original(controller, delta_seconds);
        return;
    }

    player1_controller = GetPrivateProfileIntW(
        L"field",
        L"player1_controller",
        0,
        config_path
    );
    player2_controller = GetPrivateProfileIntW(
        L"field",
        L"player2_controller",
        1,
        config_path
    );
    LocalSettings local;
    if (configured_local_settings(&local)) {
        player1_controller = local.player1;
        player2_controller = local.player2;
    }
    configured_character = GetPrivateProfileIntW(
        L"field",
        L"player2_character_id",
        0xffff,
        config_path
    );
    if (player1_controller < 0 || player1_controller >= 4 ||
        player2_controller < 0 || player2_controller >= 4 ||
        player1_controller == player2_controller ||
        configured_character < 0 || configured_character > 0xffff) {
        stop_field_routing();
        original(controller, delta_seconds);
        return;
    }

    player2_actor = find_field_actor(field, (WORD)configured_character);
    if (GetPrivateProfileIntW(
            L"field",
            L"diagnostics",
            0,
            config_path
        ) != 0) {
        write_field_diagnostic(
            TRUE,
            (WORD)configured_character,
            player2_actor != NULL && player2_actor != primary_actor,
            player2_controller
        );
    }
    if (player2_actor == NULL || player2_actor == primary_actor ||
        !poll_physical_controller(player2_controller)) {
        stop_field_routing();
        original(controller, delta_seconds);
        return;
    }

    if (field_controller_source != controller ||
        field_controller_actor != player2_actor) {
        CopyMemory(field_controller_state, controller, sizeof(field_controller_state));
        field_controller_source = controller;
        field_controller_actor = player2_actor;
    }

    CopyMemory(
        party_ids,
        field + REVERIE_FIELD_PARTY_IDS_OFFSET,
        sizeof(party_ids)
    );
    CopyMemory(
        field + REVERIE_FIELD_PARTY_IDS_OFFSET,
        hidden_party_ids,
        sizeof(hidden_party_ids)
    );
    CopyMemory(
        field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET,
        &player2_actor,
        sizeof(player2_actor)
    );
    original(field_controller_state, delta_seconds);
    CopyMemory(
        field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET,
        &primary_actor,
        sizeof(primary_actor)
    );
    CopyMemory(
        field + REVERIE_FIELD_PARTY_IDS_OFFSET,
        party_ids,
        sizeof(party_ids)
    );

    if (!poll_physical_controller(player1_controller)) {
        stop_field_routing();
    } else {
        InterlockedExchange(&auto_field_was_active, 1);
    }
    original(controller, delta_seconds);
}

static void field_update_hook_a(void *controller, float delta_seconds) {
    note_field_hook_invocation(L"a");
    run_field_update(original_field_update_a, controller, delta_seconds);
}

static void field_update_hook_b(void *controller, float delta_seconds) {
    note_field_hook_invocation(L"b");
    run_field_update(original_field_update_b, controller, delta_seconds);
}

static BOOL field_input_ready(const unsigned char *field, const void *controller) {
    unsigned char *ui, *input;
    BYTE blocked;
    float input_lock;
    return read_process_memory((const unsigned char *)controller + REVERIE_FIELD_INPUT_LOCK_OFFSET,
                               &input_lock, sizeof(input_lock)) &&
        isfinite(input_lock) && input_lock <= 0.0f &&
        read_pointer(field + REVERIE_FIELD_UI_OFFSET, (void **)&ui) && ui != NULL &&
        read_pointer(ui + REVERIE_FIELD_UI_INPUT_OFFSET, (void **)&input) && input != NULL &&
        read_process_memory(input + REVERIE_FIELD_UI_BLOCKED_OFFSET, &blocked, sizeof(blocked)) &&
        blocked == 0;
}

static BOOL field_steering_allowed(const unsigned char *field, const void *controller) {
    BYTE enabled;
    /* The stock mode-0 controller checks this byte separately from attack locks. */
    return read_process_memory((const unsigned char *)controller + REVERIE_FIELD_STEERING_ENABLED_OFFSET,
                               &enabled, sizeof(enabled)) &&
        enabled != 0 && field_input_ready(field, controller);
}

static BOOL field_battle_clear(const unsigned char *field) {
    DWORD phase;
    void *battle;
    return field && read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) &&
        (battle == NULL ||
         (read_process_memory((unsigned char *)battle + REVERIE_BATTLE_PHASE_OFFSET,
                              &phase, sizeof(phase)) && phase == 0));
}

static void open_lan_lobby(HWND game) {
    WCHAR relative[MAX_PATH], launcher[MAX_PATH];
    const DWORD length = get_adjacent_path(L"..\\..\\Reverie-LAN.cmd", relative)
        ? GetFullPathNameW(relative, MAX_PATH, launcher, NULL) : 0;
    const DWORD attributes = length && length < MAX_PATH
        ? GetFileAttributesW(launcher) : INVALID_FILE_ATTRIBUTES;
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        MessageBoxW(game, L"Reverie-LAN.cmd не найден. Распакуйте архив LAN-мода в корневую папку игры.",
                    L"Reverie. Комнаты LAN", MB_OK | MB_ICONINFORMATION);
        return;
    }
    SHELLEXECUTEINFOW launch = {
        .cbSize = sizeof(launch),
        .fMask = SEE_MASK_FLAG_NO_UI,
        .hwnd = game,
        .lpVerb = L"open",
        .lpFile = launcher,
        .nShow = SW_SHOWNORMAL
    };
    if (!ShellExecuteExW(&launch)) {
        MessageBoxW(game, L"Не удалось открыть окно комнат LAN.",
                    L"Reverie. Комнаты LAN", MB_OK | MB_ICONERROR);
    }
}

static void open_local_settings(HWND game, const WCHAR *config) {
    if (InterlockedCompareExchange(&local_menu_open, 1, 0)) return;
    const ULONGLONG opened = GetTickCount64();
    LocalSettings settings;
    if (!configured_local_settings(&settings)) {
        settings = (LocalSettings){
            .seconds = GetPrivateProfileIntW(L"battle", L"turn_seconds", 0, config),
            .visible = GetPrivateProfileIntW(L"battle", L"turn_timer_visible", 1, config) != 0,
            .player1 = GetPrivateProfileIntW(L"battle", L"player1_controller", 0, config),
            .player2 = GetPrivateProfileIntW(L"battle", L"player2_controller", 1, config),
            .player2_slots = 10, .field_slot = 2, .defense_chance = REACTION_DEFENSE_DEFAULT_CHANCE,
            .defense_turns = REACTION_DEFENSE_DEFAULT_TURNS,
            .reaction_cp = REACTION_DEFAULT_CP, .reaction_hp = REACTION_DEFAULT_HP,
            .reaction_ep_cost = REACTION_DEFAULT_EP_COST,
            .parry_counter_percent = PARRY_DEFAULT_COUNTER_PERCENT,
            .reaction_buffs = REACTION_BUFF_DEF, .reaction_strength = REACTION_DEFAULT_STRENGTH
        };
        if (settings.seconds > 600) settings.seconds = 0;
        if (!local_settings_valid(&settings)) {
            settings.player1 = 0;
            settings.player2 = 1;
        }
    }
    battle_turn_hud_hide();
    if (!settings.parry_mode)
        settings.parry_mode = GetPrivateProfileIntW(L"battle", L"team_parry", 0, config) ? 2 : 1;
    if (!settings.camera)
        settings.camera = GetPrivateProfileIntW(L"field", L"companion_camera", 0, config) ? 2 : 1;
    while (local_settings_dialog(game, self_module, &settings)) {
        WCHAR profile[MAX_PATH];
        const BOOL has_profile = local_settings_profile_path(config, profile);
        const BOOL saved = has_profile ? local_settings_save_profile(profile, &settings) :
            local_settings_save(config, &settings);
        if (saved) {
            apply_local_settings(&settings);
            break;
        }
        WCHAR error[MAX_PATH + 80];
        swprintf(error, ARRAYSIZE(error), L"Не удалось сохранить настройки F8.\n%ls", has_profile ? profile : config);
        MessageBoxW(game, error, L"Локальный кооп", MB_OK | MB_ICONERROR);
    }
    const ULONGLONG elapsed = GetTickCount64() - opened;
    InterlockedExchangeAdd(&local_menu_pause_ms, (LONG)(elapsed > MAXLONG ? MAXLONG : elapsed));
    InterlockedExchange(&local_menu_open, 0);
}

static void poll_f8_key(HWND game, BOOL foreground, const WCHAR *config) {
    const BOOL down = foreground && (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    const BOOL pressed = down && !f8_key_down;
    f8_key_down = down;
    const BOOL queued = InterlockedExchange(&f8_key_queued, 0) != 0;
    const ULONGLONG now = GetTickCount64();
    if (foreground && (pressed || queued) &&
        (!f8_last_launch || now - f8_last_launch >= 500)) {
        f8_last_launch = now;
        if (local_build) open_local_settings(game, config);
        else open_lan_lobby(game);
    }
}

static void poll_coop_settings(void) {
    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(L"reverie_coop.ini", path)) return;
    if (coop_requested < 0) {
        coop_requested = GetPrivateProfileIntW(L"coop", L"enabled", 1, path) != 0;
        InterlockedExchange(&coop_enabled, coop_requested);
        LocalSettings saved;
        WCHAR profile[MAX_PATH];
        if (local_build &&
            ((local_settings_profile_path(path, profile) && local_settings_read(profile, &saved)) ||
             local_settings_read(path, &saved)))
            apply_local_settings(&saved);
    }

    HWND game = GetForegroundWindow();
    DWORD process_id = 0;
    DWORD window_thread = game ? GetWindowThreadProcessId(game, &process_id) : 0;
    BOOL foreground = process_id == GetCurrentProcessId();
    if (foreground) ensure_companion_keyboard_hook(window_thread);
    if (InterlockedCompareExchange(&local_menu_open, 0, 0)) return;
    poll_f8_key(game, foreground, path);
    BOOL down = foreground && (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    BOOL pressed = down && !coop_settings_key_down;
    coop_settings_key_down = down;
    BOOL queued = InterlockedExchange(&coop_settings_key_queued, 0) != 0;
    if (foreground && (pressed || queued) && !coop_settings_open) {
        coop_settings_open = TRUE;
        const WCHAR *message = coop_requested
            ? L"Кооп включён. Отключить?\n\nВо время боя изменение применяется после выхода из боя."
            : L"Кооп выключен. Включить?\n\nВо время боя изменение применяется после выхода из боя.";
        if (MessageBoxW(game, message, L"Reverie. Настройки коопа",
                        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
            coop_requested = !coop_requested;
            if (!WritePrivateProfileStringW(L"coop", L"enabled", coop_requested ? L"1" : L"0", path)) {
                MessageBoxW(game, L"Режим изменится в этой сессии. Сохранить его в INI не удалось.",
                            L"Reverie. Настройки коопа", MB_OK | MB_ICONINFORMATION);
            }
        }
        coop_settings_open = FALSE;
    }

    if (coop_requested != coop_is_enabled()) {
        const unsigned char *field = current_field_map();
        if (field == NULL || field_battle_clear(field)) {
            InterlockedExchange(&coop_enabled, coop_requested);
        }
    }
}

static unsigned char *find_loaded_companion(
    unsigned char *field, const unsigned char *leader, const unsigned char *base,
    WORD character_id
) {
    unsigned char *actor = find_field_actor(field, character_id);
    void *vtable;
    BYTE kind;
    if (actor == NULL || actor == leader ||
        !read_pointer(actor, &vtable) || vtable != base + REVERIE_FIELD_ACTOR_VTABLE_RVA ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_KIND_OFFSET, &kind, sizeof(kind)) ||
        kind != REVERIE_FIELD_PARTY_ACTOR_KIND) {
        return NULL;
    }
    return actor;
}

static BOOL field_actor_available(const void *actor) {
    for (unsigned i = 0; i < field_companion_index; ++i) {
        if (field_companions[i].slot_field_spawn_actor == actor) return FALSE;
    }
    return TRUE;
}

static FieldCompanionState *field_companion_for(const void *field, const void *actor) {
    if (field == NULL || actor == NULL) return NULL;
    for (unsigned i = 0; i < ARRAYSIZE(field_companions); ++i) {
        FieldCompanionState *slot = &field_companions[i];
        if (slot->slot_field_spawn_map == field && slot->slot_field_spawn_actor == actor) return slot;
    }
    return NULL;
}

static DWORD field_companion_pad(unsigned index) {
    if (index == 0) return local_pad_index(1);
    LocalSettings settings;
    if (!configured_local_settings(&settings)) return MAXDWORD;
    const UINT port = index == 1 ? settings.pad3 : settings.pad4;
    return port ? port - 1 : MAXDWORD;
}

static unsigned char *find_field_companion(
    unsigned char *field, const unsigned char *leader, const unsigned char *base,
    BOOL ordered
) {
    if (!ordered) {
        return leader == find_field_actor(field, 29)
            ? find_loaded_companion(field, leader, base, 30) : NULL;
    }

    WORD party[4], map_party[4];
    DWORD count = read_ordered_party(field, party);
    unsigned char *actor;
    LocalSettings settings;
    const DWORD preferred = field_companion_index == 0 && configured_local_settings(&settings)
        ? settings.field_slot - 1 : field_companion_index + 1;
    if (preferred < count &&
        (actor = find_loaded_companion(field, leader, base, party[preferred])) != NULL &&
        field_actor_available(actor)) {
        return actor;
    }
    /* A map can set its own leader and load a subset of the story party. */
    if (read_process_memory(field + REVERIE_FIELD_PARTY_IDS_OFFSET,
                            map_party, sizeof(map_party))) {
        for (DWORD slot = 0; slot < ARRAYSIZE(map_party); ++slot) {
            actor = find_loaded_companion(field, leader, base, map_party[slot]);
            if (actor != NULL && field_actor_available(actor)) {
                return actor;
            }
        }
    }
    for (DWORD slot = 0; slot < count; ++slot) {
        if (slot != preferred) {
            actor = find_loaded_companion(field, leader, base, party[slot]);
            if (actor != NULL && field_actor_available(actor)) {
                return actor;
            }
        }
    }
    return NULL;
}

/* Activate only a loaded, inactive second party member on a free field. */
static void probe_field_spawn(
    void *controller, unsigned char *field, unsigned char *leader,
    unsigned char *companion, BOOL ordered
) {
    typedef void (*ActivateActorFn)(void *, BYTE);
    WCHAR status[MAX_PATH];
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    void *leader_vtable, *companion_vtable, *set_position, *set_orientation, *animation_controller;
    DWORD flags;
    ULONGLONG now;
    _Alignas(16) float position[4], orientation[4];

    now = GetTickCount64();
    if (companion == NULL || now < next_field_spawn_attempt || !field_battle_clear(field) ||
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) != 0 ||
        !get_adjacent_path(L"reverie_coop_status.ini", status) ||
        !read_pointer(leader, &leader_vtable) ||
        !read_pointer(companion, &companion_vtable) ||
        leader_vtable != base + REVERIE_FIELD_ACTOR_VTABLE_RVA ||
        companion_vtable != leader_vtable ||
        !read_process_memory(companion + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags))) {
        return;
    }
    flags &= ~(REVERIE_ACTOR_TRANSITION_FLAG | REVERIE_ACTOR_ATTACK_FLAG);
    if (ordered && flags == REVERIE_COMPANION_ACTIVE_FLAGS) {
        /* A save can restore a previously activated companion in place. */
        if (field != field_spawn_map || companion != field_spawn_actor) {
            field_spawn_map = field;
            field_spawn_actor = companion;
            field_animated_actor = NULL;
            WritePrivateProfileStringW(L"field", L"spawn_probe", L"reused-active", status);
        }
        return;
    }
    /* Maps park inactive party models at different heights, including floor
       level. Use the native actor state to identify a hidden party member. */
    if (flags != REVERIE_COMPANION_INACTIVE_FLAGS ||
        !field_steering_allowed(field, controller) ||
        !read_pointer(companion + REVERIE_FIELD_ACTOR_ANIMATION_CONTROLLER_OFFSET, &animation_controller) ||
        animation_controller == NULL ||
        !read_pointer((unsigned char *)companion_vtable + 0x10, &set_position) ||
        !read_pointer((unsigned char *)companion_vtable + 0x18, &set_orientation) ||
        set_position != base + REVERIE_FIELD_ACTOR_SET_POSITION_RVA ||
        set_orientation != base + REVERIE_FIELD_ACTOR_SET_ORIENTATION_RVA ||
        !read_process_memory(leader + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position)) ||
        !read_process_memory(leader + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, orientation, sizeof(orientation)) ||
        !(fabsf(position[0]) < 9900.0f && fabsf(position[1]) < 990.0f &&
          fabsf(position[2]) < 9900.0f && isfinite(position[3])) ||
        !isfinite(orientation[0]) || !isfinite(orientation[1]) ||
        !isfinite(orientation[2]) || !isfinite(orientation[3])) {
        return;
    }
    if (!read_process_memory(companion + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                             parked_position, sizeof(parked_position)) ||
        !read_process_memory(companion + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET,
                             parked_orientation, sizeof(parked_orientation))) {
        return;
    }
    activated_field = NULL;
    activated_companion = NULL;
    next_field_spawn_attempt = now + 1500;
    WritePrivateProfileStringW(L"field", L"spawn_probe", L"activating", status);
    ((ActivateActorFn)(base + REVERIE_FIELD_ACTOR_ACTIVATE_RVA))(companion, 1);
    if (!read_process_memory(companion + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) ||
        (flags & ~(REVERIE_ACTOR_TRANSITION_FLAG | REVERIE_ACTOR_ATTACK_FLAG)) != REVERIE_COMPANION_ACTIVE_FLAGS) {
        WritePrivateProfileStringW(L"field", L"spawn_probe", L"activation-incomplete", status);
        return;
    }
    activated_field = field;
    activated_companion = companion;
    WritePrivateProfileStringW(L"field", L"spawn_probe", L"setting-transform", status);
    ((SetActorVectorFn)set_orientation)(companion, orientation);
    ((SetActorVectorFn)set_position)(companion, position);
    field_spawn_map = field;
    field_spawn_actor = companion;
    field_animated_actor = NULL;
    WritePrivateProfileStringW(L"field", L"spawn_probe", L"applied", status);
}

static float field_stick_vector(const XINPUT_GAMEPAD *pad, float direction[4]) {
    const float deadzone = 7849.0f;
    float x = (float)pad->thumb_lx;
    float z = (float)pad->thumb_ly;
    float magnitude = sqrtf(x * x + z * z);
    if (magnitude > deadzone) {
        float strength = (fminf(magnitude, 32767.0f) - deadzone) /
            (32767.0f - deadzone);
        direction[0] = x * (strength / magnitude);
        direction[2] = z * (strength / magnitude);
        return strength;
    }
    return 0.0f;
}

typedef struct CompanionCameraRequest {
    const void *field, *actor;
    CompanionCameraView view;
    float actor_position[3];
    ULONGLONG updated;
} CompanionCameraRequest;

static void field_project_camera(const unsigned char *field, const void *actor,
                                 const CompanionCameraRequest *request, float direction[4]) {
    float camera[3];
    if (request && request->field == field && request->actor == actor) {
        camera[0] = request->view.eye[0] - request->view.target[0];
        camera[2] = request->view.eye[2] - request->view.target[2];
    } else if (!read_process_memory(field + REVERIE_FIELD_CAMERA_VECTOR_OFFSET, camera, sizeof(camera))) {
        return;
    }
    const float length = sqrtf(camera[0] * camera[0] + camera[2] * camera[2]);
    if (!(length > 0.001f && length < 10000.0f)) {
        return;
    }
    companion_camera_project(-camera[0] / length, -camera[2] / length, direction);
}

static void face_field_movement(
    const unsigned char *base, void *actor, const float direction[4], float delta_seconds
) {
    typedef void (*SetActorOrientationFn)(void *, const float *);
    const float full_turn = 6.283185307f;
    const float turn_speed = 15.0f;
    _Alignas(16) float orientation[4];
    if (!read_process_memory(
            (unsigned char *)actor + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET,
            orientation, sizeof(orientation)
        ) || !isfinite(orientation[1])) {
        return;
    }

    /* The stock controller uses sine for world X and cosine for world Z. */
    float target_yaw = atan2f(direction[0], direction[2]);
    float turn = remainderf(target_yaw - orientation[1], full_turn);
    if (fabsf(turn) < 0.001f) {
        return;
    }
    float max_turn = turn_speed * delta_seconds;
    float yaw = fmodf(orientation[1] + fminf(fmaxf(turn, -max_turn), max_turn), full_turn);
    orientation[1] = yaw < 0.0f ? yaw + full_turn : yaw;
    SetActorOrientationFn set_orientation = (SetActorOrientationFn)(
        base + REVERIE_FIELD_ACTOR_SET_ORIENTATION_RVA
    );
    set_orientation(actor, orientation);
}

static BOOL read_field_actor_animation_name(const void *actor, char name[32]) {
    const unsigned char *animation;
    DWORD table_offset, count;
    int current;
    WORD name_offset;
    if (actor == NULL ||
        !read_pointer((const unsigned char *)actor + 0xd30, (void **)&animation) ||
        animation == NULL ||
        !read_process_memory((const unsigned char *)actor + REVERIE_FIELD_ACTOR_ANIMATION_INDEX_OFFSET,
                             &current, sizeof(current)) ||
        !read_process_memory(animation + 0x10, &table_offset, sizeof(table_offset)) ||
        !read_process_memory(animation + 0x14, &count, sizeof(count)) ||
        current < 0 || (DWORD)current >= count || count > 4096 || table_offset > 0x1000000 ||
        !read_process_memory(animation + table_offset + (size_t)current * sizeof(WORD),
                             &name_offset, sizeof(name_offset)) ||
        name_offset > 0xffe0 ||
        !read_process_memory(animation + name_offset, name, 32)) {
        return FALSE;
    }
    name[31] = '\0';
    return TRUE;
}

static BOOL field_actor_animation_matches(const void *actor, const char *expected) {
    char name[32];
    return expected && read_field_actor_animation_name(actor, name) && strcmp(name, expected) == 0;
}

typedef void (*PlayActorAnimationFn)(
        void *, int, const char *, BYTE, BYTE, BYTE, DWORD, float, float, float, DWORD
);

static void update_field_animation(
    const unsigned char *base, const unsigned char *field, void *actor, BOOL moving, BOOL running, BOOL dashing
) {
    void *animation_controller;
    float rate = 1.0f;
    float observed;
    const char *name = (const char *)(base + (!moving
        ? REVERIE_FIELD_WAIT_ANIMATION_RVA
        : dashing ? REVERIE_FIELD_DASH_ANIMATION_RVA
        : running ? REVERIE_FIELD_RUN_ANIMATION_RVA
                  : REVERIE_FIELD_WALK_ANIMATION_RVA));
    if (actor == field_animated_actor && moving == field_animation_moving &&
        running == field_animation_running && dashing == field_animation_dashing &&
        field_actor_animation_matches(actor, name)) return;
    if (!read_pointer((unsigned char *)actor + REVERIE_FIELD_ACTOR_ANIMATION_CONTROLLER_OFFSET, &animation_controller) ||
        animation_controller == NULL) {
        return;
    }
    if (moving && read_process_memory(
            field + REVERIE_FIELD_ANIMATION_RATE_OFFSET, &observed, sizeof(observed)
        ) && observed >= 0.25f && observed <= 4.0f) {
        rate = observed;
    }
    /* Use the game's separate clips instead of only speeding up AniRun. */
    PlayActorAnimationFn play = (PlayActorAnimationFn)(
        base + REVERIE_FIELD_PLAY_ANIMATION_RVA
    );
    play(actor, 0, name, 0, 0, 1, 0, 0.15f, rate, 0.0f, 0);
    field_animated_actor = actor;
    field_animation_moving = moving;
    field_animation_running = running;
    field_animation_dashing = dashing;
}

typedef struct MinimapMarkerTemplate {
    WORD style, icon, value_a, value_b, value_c;
    unsigned char *entry;
} MinimapMarkerTemplate;

typedef enum MinimapMarkerLookup {
    MINIMAP_MARKER_MISSING,
    MINIMAP_MARKER_ADD,
    MINIMAP_MARKER_EXISTS
} MinimapMarkerLookup;

static MinimapMarkerLookup find_companion_minimap_template(
    const unsigned char *field, WORD leader_id, WORD companion_id,
    MinimapMarkerTemplate *result
) {
    DWORD count;
    unsigned char *markers = NULL;
    MinimapMarkerTemplate candidate = {
        REVERIE_FIELD_PLAYER_MARKER_STYLE,
        REVERIE_FIELD_COMPANION_MARKER_ID - field_companion_index,
        0, 0, 0, NULL
    };
    if (field == NULL || leader_id == 0xffff || companion_id == 0xffff ||
        !read_process_memory(field + REVERIE_FIELD_MINIMAP_MARKER_COUNT_OFFSET,
                             &count, sizeof(count)) ||
        !read_pointer(field + REVERIE_FIELD_MINIMAP_MARKER_ARRAY_OFFSET,
                      (void **)&markers)) {
        return MINIMAP_MARKER_MISSING;
    }
    count &= 0x7fffffffu;
    if (count > 512 || (count != 0 && markers == NULL)) {
        return MINIMAP_MARKER_MISSING;
    }
    /* The stock player arrow is rendered outside this list.  Maps without a
       scripted character marker therefore need a synthetic entry which uses
       the same icon resource as the primary player arrow. */
    for (DWORD index = 0; index < count; ++index) {
        unsigned char *entry = markers + index * REVERIE_FIELD_MINIMAP_MARKER_SIZE;
        DWORD type;
        WORD character;
        MinimapMarkerTemplate existing;
        if (read_process_memory(entry, &type, sizeof(type)) && type == 1 &&
            read_process_memory(entry + 0x10, &character, sizeof(character)) &&
            read_process_memory(entry + 4, &existing.style, sizeof(existing.style)) &&
            read_process_memory(entry + 6, &existing.icon, sizeof(existing.icon)) &&
            read_process_memory(entry + 0xa, &existing.value_a, sizeof(existing.value_a)) &&
            read_process_memory(entry + 0xc, &existing.value_b, sizeof(existing.value_b)) &&
            read_process_memory(entry + 0xe, &existing.value_c, sizeof(existing.value_c)) &&
            existing.style == candidate.style && existing.icon == candidate.icon &&
            existing.value_a == candidate.value_a && existing.value_b == candidate.value_b &&
            existing.value_c == candidate.value_c) {
            candidate.entry = entry;
            if (result != NULL) *result = candidate;
            return character == companion_id ? MINIMAP_MARKER_EXISTS : MINIMAP_MARKER_ADD;
        }
    }
    if (result != NULL) {
        *result = candidate;
    }
    return MINIMAP_MARKER_ADD;
}

static void ensure_companion_minimap_marker(
    const unsigned char *base, unsigned char *field,
    const unsigned char *leader, const unsigned char *actor, const WCHAR *config
) {
    typedef void (*AddMinimapMarkerFn)(
        void *, DWORD, WORD, WORD, WORD, WORD, WORD, WORD, const float *, const char *
    );
    WORD leader_id, companion_id;
    _Alignas(16) float position[4];
    MinimapMarkerTemplate marker;
    if (GetPrivateProfileIntW(L"field", L"companion_minimap", 1, config) == 0 ||
        !read_process_memory(leader + REVERIE_CHARACTER_ID_OFFSET, &leader_id, sizeof(leader_id)) ||
        !read_process_memory(actor + REVERIE_CHARACTER_ID_OFFSET, &companion_id, sizeof(companion_id)) ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position))) {
        return;
    }
    MinimapMarkerLookup lookup = find_companion_minimap_template(
        field, leader_id, companion_id, &marker
    );
    if (lookup == MINIMAP_MARKER_EXISTS) {
        return;
    }
    if (lookup != MINIMAP_MARKER_ADD) {
        return;
    }
    if (marker.entry != NULL) {
        CopyMemory(marker.entry + 0x10, &companion_id, sizeof(companion_id));
        return;
    }
    ((AddMinimapMarkerFn)(base + REVERIE_FIELD_ADD_MINIMAP_MARKER_RVA))(
        field, 1, marker.icon, marker.style, marker.value_a, marker.value_b,
        marker.value_c, companion_id, position, NULL
    );
    if (find_companion_minimap_template(field, leader_id, companion_id, NULL) ==
        MINIMAP_MARKER_EXISTS) {
        note_companion_action(config, L"companion_minimap", L"added");
    }
}

static void rotate_minimap_matrix(float matrix[16], float angle);

static void minimap_icon_hook(
    void *renderer, DWORD icon, const float *matrix, float scale, float alpha
) {
    if (icon == REVERIE_FIELD_PLAYER_MARKER_STYLE && matrix != NULL &&
        field_spawn_map == current_field_map() && field_spawn_actor != NULL) {
        unsigned nearest = 0;
        float distance = INFINITY;
        for (unsigned i = 0; i < ARRAYSIZE(field_companions); ++i) {
            FieldCompanionState *slot = &field_companions[i];
            float position[4];
            if (slot->slot_field_spawn_map != field_spawn_map || !slot->slot_field_spawn_actor ||
                !read_process_memory(slot->slot_field_spawn_actor + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                                     position, sizeof(position))) continue;
            const float dx = matrix[12] - position[0], dz = matrix[14] - position[2];
            const float squared = dx * dx + dz * dz;
            if (squared < distance) {
                nearest = i;
                distance = squared;
            }
        }
        if (nearest != 0) {
            float rotated[16], facing[4];
            CopyMemory(rotated, matrix, sizeof(rotated));
            if (read_process_memory(field_companions[nearest].slot_field_spawn_actor +
                                    REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, facing, sizeof(facing)) &&
                isfinite(facing[1])) rotate_minimap_matrix(rotated, facing[1] + 4.71238898f);
            original_minimap_icon(renderer, icon, rotated, scale, alpha);
            return;
        }
        CopyMemory(companion_minimap_matrix, matrix, sizeof(companion_minimap_matrix));
        companion_minimap_scale = scale;
        companion_minimap_alpha = alpha;
        companion_minimap_renderer = renderer;
        companion_minimap_matrix_ready = TRUE;
        return;
    }
    original_minimap_icon(renderer, icon, matrix, scale, alpha);
}

static void rotate_minimap_matrix(float matrix[16], float angle) {
    const float cosine = cosf(angle);
    const float sine = sinf(angle);
    for (unsigned column = 0; column < 4; ++column) {
        const float first = matrix[column];
        const float second = matrix[4 + column];
        matrix[column] = cosine * first + sine * second;
        matrix[4 + column] = -sine * first + cosine * second;
    }
}

static void minimap_arrow_hook(
    void *renderer, DWORD icon, const float *matrix, float scale, float alpha, DWORD flags
) {
    original_minimap_arrow(renderer, icon, matrix, scale, alpha, flags);
    unsigned char *field = current_field_map();
    unsigned char *companion = field_spawn_actor;
    if (!companion_minimap_matrix_ready || companion_minimap_renderer != renderer ||
        field == NULL || field != field_spawn_map || companion == NULL ||
        !field_contains_actor(field, companion)) {
        companion_minimap_matrix_ready = FALSE;
        return;
    }
    companion_minimap_matrix_ready = FALSE;
    float rotated[16];
    float orientation[4];
    void *leader = NULL;
    CopyMemory(rotated, companion_minimap_matrix, sizeof(rotated));
    if (read_process_memory(companion + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET,
                            orientation, sizeof(orientation)) && isfinite(orientation[1])) {
        rotate_minimap_matrix(rotated, orientation[1] + 4.71238898f);
    }
    if (!read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader)) return;
    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &companion, sizeof(companion));
    original_minimap_arrow(renderer, REVERIE_FIELD_PLAYER_MARKER_STYLE, rotated,
                           companion_minimap_scale, companion_minimap_alpha, 0);
    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader, sizeof(leader));
}

static BOOL consume_press(BOOL down, BOOL *was_down) {
    BOOL pressed = down && !*was_down;
    *was_down = down;
    return pressed;
}

static DWORD foreground_game_thread(void) {
    DWORD process_id = 0;
    HWND foreground = GetForegroundWindow();
    DWORD thread_id = foreground != NULL
        ? GetWindowThreadProcessId(foreground, &process_id) : 0;
    return process_id == GetCurrentProcessId() ? thread_id : 0;
}

/* Capture a full key press even if it happens between two rendered frames. */
static LRESULT CALLBACK companion_keyboard_message(int code, WPARAM removed, LPARAM data) {
    if (code == HC_ACTION && removed == PM_REMOVE) {
        const MSG *message = (const MSG *)data;
        if (message->message == WM_KEYDOWN && message->wParam == VK_F6 &&
            (message->lParam & (1L << 30)) == 0 && foreground_game_thread() != 0) {
            InterlockedExchange(&companion_recall_message_tick, (LONG)(GetTickCount() + 1));
        } else if (message->message == WM_KEYDOWN && message->wParam == VK_F7 &&
                   (message->lParam & (1L << 30)) == 0) {
            InterlockedExchange(&coop_settings_key_queued, 1);
        } else if (message->message == WM_KEYDOWN && message->wParam == VK_F8 &&
                   (message->lParam & (1L << 30)) == 0) {
            InterlockedExchange(&f8_key_queued, 1);
        }
    }
    return CallNextHookEx(NULL, code, removed, data);
}

static void ensure_companion_keyboard_hook(DWORD thread_id) {
    if (thread_id != 0 && thread_id != companion_keyboard_thread) {
        if (companion_keyboard_hook != NULL) {
            UnhookWindowsHookEx(companion_keyboard_hook);
        }
        companion_keyboard_hook = SetWindowsHookExW(
            WH_GETMESSAGE, companion_keyboard_message, NULL, thread_id
        );
        companion_keyboard_thread = companion_keyboard_hook != NULL ? thread_id : 0;
    }

}

static BOOL companion_recall_pressed(DWORD now) {
    DWORD thread_id = foreground_game_thread();
    ensure_companion_keyboard_hook(thread_id);
    /* Poll the held state as well for a game window using raw input. */
    BOOL down = thread_id != 0 && (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
    BOOL pressed = consume_press(down, &companion_recall_was_down);
    DWORD message_tick = (DWORD)InterlockedExchange(&companion_recall_message_tick, 0);
    BOOL fresh_message = message_tick != 0 && GetTickCount() - (message_tick - 1) < 200;
    if (thread_id == 0 || (!pressed && !fresh_message) ||
        (companion_recall_last_tick != 0 && now - companion_recall_last_tick < 100)) {
        return FALSE;
    }
    companion_recall_last_tick = now;
    return TRUE;
}

static BOOL field_companion_is_active(DWORD flags) {
    return (flags & ~(REVERIE_ACTOR_TRANSITION_FLAG | REVERIE_ACTOR_ATTACK_FLAG)) ==
        REVERIE_COMPANION_ACTIVE_FLAGS;
}

/*
 * An attack effect retains its source actor. The engine's effect callback
 * resolves directional hits and stun using FieldMap's leader. Substitute
 * the source only for a companion-owned effect, including delayed shots.
 */
static void companion_attack_effect_hook(void *effect, void *frame) {
    unsigned char *field = current_field_map();
    void *source, *leader;
    BYTE mode;
    DWORD flags;
    if (!coop_is_enabled() || effect == NULL || field == NULL ||
        !read_pointer((unsigned char *)effect + REVERIE_FIELD_EFFECT_ACTOR_OFFSET, &source) ||
        !field_companion_for(field, source) ||
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) != 0 ||
        !read_process_memory(field + REVERIE_FIELD_MODE_OFFSET, &mode, sizeof(mode)) ||
        mode != 0 ||
        !read_process_memory((unsigned char *)source + REVERIE_FIELD_ACTOR_FLAGS_OFFSET,
                             &flags, sizeof(flags)) ||
        !field_companion_is_active(flags) ||
        !read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader) ||
        leader == NULL || leader == source) {
        original_field_attack_effect(effect, frame);
        return;
    }

    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &source, sizeof(source));
    original_field_attack_effect(effect, frame);
    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader, sizeof(leader));
}

static BOOL field_actions_allowed(
    const unsigned char *base, const unsigned char *field, const void *controller
) {
    unsigned char *root, *owner;
    DWORD root_flags, owner_flags;
    return read_pointer(base + REVERIE_ROOT_POINTER_RVA, (void **)&root) &&
        root != NULL &&
        read_pointer(field + REVERIE_FIELD_PARTY_OWNER_OFFSET, (void **)&owner) &&
        owner != NULL &&
        read_process_memory(root + REVERIE_FIELD_CONTROL_FLAGS_OFFSET, &root_flags, sizeof(root_flags)) &&
        read_process_memory(owner + REVERIE_FIELD_CONTROL_FLAGS_OFFSET, &owner_flags, sizeof(owner_flags)) &&
        (root_flags & 8) == 0 && (owner_flags & 0x10000000) == 0 &&
        field_input_ready(field, controller);
}

static void note_companion_action(const WCHAR *config, const WCHAR *key, const WCHAR *value) {
    WCHAR status[MAX_PATH];
    if (GetPrivateProfileIntW(L"field", L"diagnostics", 0, config) != 0 &&
        get_adjacent_path(L"reverie_coop_status.ini", status)) {
        WritePrivateProfileStringW(L"field", key, value, status);
    }
}

static BOOL recall_companion(
    const unsigned char *base, const unsigned char *leader, unsigned char *actor
) {
    _Alignas(16) float position[4];
    if (!read_process_memory(leader + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                             position, sizeof(position)) ||
        !isfinite(position[0]) || !isfinite(position[1]) ||
        !isfinite(position[2]) || !isfinite(position[3])) {
        return FALSE;
    }

    /* Use the same position setter as the stock leader switch. */
    SetActorVectorFn set_position = (SetActorVectorFn)(base + REVERIE_FIELD_ACTOR_SET_POSITION_RVA);
    set_position(actor, position);
    return TRUE;
}

static BOOL start_companion_attack(
    const unsigned char *base, unsigned char *field, void *leader, unsigned char *actor,
    BOOL combo
) {
    WORD action;
    int previous_animation = -1;
    BYTE grounded;
    void *animation_controller, *saved_target;
    float saved_camera;
    if (!read_process_memory(actor + REVERIE_FIELD_ACTOR_ACTION_OFFSET, &action, sizeof(action)) ||
        (combo ? action != REVERIE_FIELD_ACTION_ATTACK :
            (action != REVERIE_FIELD_ACTION_UNINITIALIZED && action != 0xffff &&
             (action < REVERIE_FIELD_ACTION_NORMAL || action > 0x67 ||
              action == REVERIE_FIELD_ACTION_ATTACK))) ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_GROUNDED_OFFSET, &grounded, sizeof(grounded)) ||
        !grounded ||
        !read_pointer(actor + REVERIE_FIELD_ACTOR_ANIMATION_CONTROLLER_OFFSET, &animation_controller) || animation_controller == NULL ||
        !read_pointer(field + REVERIE_FIELD_ATTACK_TARGET_OFFSET, &saved_target) ||
        !read_process_memory(field + REVERIE_FIELD_ATTACK_CAMERA_OFFSET,
                             &saved_camera, sizeof(saved_camera))) {
        return FALSE;
    }

    if (combo && (!read_process_memory(actor + REVERIE_FIELD_ACTOR_ANIMATION_INDEX_OFFSET,
                                      &previous_animation, sizeof(previous_animation)) ||
                  previous_animation < 0)) {
        return FALSE;
    }
    if (action == REVERIE_FIELD_ACTION_UNINITIALIZED) {
        /* Loaded party actors can move while their player action is still unset. */
        ((SetActorActionFn)(base + REVERIE_FIELD_ACTOR_SET_ACTION_RVA))(
            actor, REVERIE_FIELD_ACTION_NORMAL, 1
        );
    }

    /*
     * The stock strike routine obtains its actor from FieldMap. Give it a
     * scratch controller and restore P1's actor and camera data before
     * returning to the field loop. The strike's actor state persists.
     */
    _Alignas(16) unsigned char attack_controller[0x60] = {0};
    attack_controller[REVERIE_FIELD_ATTACK_REQUEST_OFFSET] = 1;
    attack_controller[REVERIE_FIELD_COMBO_REQUEST_OFFSET] = combo ? 1 : 0;
    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &actor, sizeof(actor));
    ((StartFieldAttackFn)(base + REVERIE_FIELD_START_ATTACK_RVA))(attack_controller);
    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader, sizeof(leader));
    CopyMemory(field + REVERIE_FIELD_ATTACK_TARGET_OFFSET, &saved_target, sizeof(saved_target));
    CopyMemory(field + REVERIE_FIELD_ATTACK_CAMERA_OFFSET, &saved_camera, sizeof(saved_camera));

    int animation;
    return read_process_memory(actor + REVERIE_FIELD_ACTOR_ACTION_OFFSET, &action, sizeof(action)) &&
        action == REVERIE_FIELD_ACTION_ATTACK &&
        (!combo ||
         (read_process_memory(actor + REVERIE_FIELD_ACTOR_ANIMATION_INDEX_OFFSET, &animation, sizeof(animation)) &&
          animation >= 0 && animation != previous_animation));
}

static void clear_companion_attack(void) {
    companion_attacking_actor = NULL;
    companion_combo_queued = FALSE;
    companion_combo_started = FALSE;
    field_animated_actor = NULL;
    field_animation_running = FALSE;
}

static void stop_companion_attack(const unsigned char *base, unsigned char *actor) {
    WORD action;
    if (read_process_memory(actor + REVERIE_FIELD_ACTOR_ACTION_OFFSET, &action, sizeof(action)) &&
        action == REVERIE_FIELD_ACTION_ATTACK) {
        ((SetActorActionFn)(base + REVERIE_FIELD_ACTOR_SET_ACTION_RVA))(
            actor, REVERIE_FIELD_ACTION_NORMAL, 1
        );
    }
    clear_companion_attack();
}

static void bind_companion_input(unsigned char *field, unsigned char *actor) {
    if (field == companion_input_field && actor == companion_input_actor) {
        return;
    }
    companion_input_field = field;
    companion_input_actor = actor;
    companion_recall_until = 0;
    companion_attack_request_until = 0;
    clear_companion_attack();
}

/* Drive the second actor while leaving the stock field controller with P1. */
static void update_companion_field(
    void *controller, float delta_seconds, unsigned char *field, unsigned char *leader,
    unsigned char *actor, BOOL ordered, const WCHAR *config, BOOL remote, BOOL keyboard_recall,
    const CompanionCameraRequest *camera
) {
    const unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    void *vtable, *movement;
    WCHAR test_path[MAX_PATH];
    DWORD flags;
    XINPUT_STATE pad = {0};
    float speed = 2.2f;
    float stock_speed;
    float analog_strength = 0.0f;
    _Alignas(16) float direction[4] = {0};

    const DWORD port = field_companion_pad(field_companion_index);
    BOOL pad_connected = !remote && port < 4 &&
        get_physical_state(port, &pad,
                           get_test_input_path(test_path) ? test_path : NULL) == ERROR_SUCCESS;
    const PadLayout layout = pad_layout_for_port(port);
    OnlineGuestActions *guest = &online_guest_actions_by_slot[field_companion_index];
    BOOL remote_recall = remote && take_online_action(&guest->recall);
    BOOL gamepad_recall = consume_press(
        pad_connected && pad_value(&pad.gamepad, pad_source(&layout, PAD_FIELD_RECALL, PAD_LB)) >= 30,
        &companion_recall_pad_was_down
    );
    BOOL recall_pressed = keyboard_recall || gamepad_recall || remote_recall;
    BOOL attack_pressed = !remote && consume_press(
        pad_connected && pad_value(&pad.gamepad, pad_source(&layout, PAD_FIELD_ATTACK, PAD_X)) >= 30,
        &companion_attack_was_down
    );
    if (actor == NULL || field != field_spawn_map || actor != field_spawn_actor ||
        !field_battle_clear(field) ||
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) != 0) {
        bind_companion_input(NULL, NULL);
        if (field_companion_index == 0) InterlockedExchange(&field_move_active, 0);
        return;
    }
    if (!ordered && GetPrivateProfileIntW(L"field", L"probe_move_mode0", 0, config) != 1) {
        bind_companion_input(NULL, NULL);
        if (field_companion_index == 0) InterlockedExchange(&field_move_active, 0);
        return;
    }
    if (!read_pointer(actor, &vtable) || vtable != base + REVERIE_FIELD_ACTOR_VTABLE_RVA ||
        !read_pointer((unsigned char *)vtable + 0xf0, &movement) ||
        movement != base + REVERIE_FIELD_ACTOR_SET_MOVEMENT_RVA ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) ||
        !field_companion_is_active(flags)) {
        bind_companion_input(NULL, NULL);
        if (field_companion_index == 0) InterlockedExchange(&field_move_active, 0);
        return;
    }
    bind_companion_input(field, actor);
    ensure_companion_minimap_marker(base, field, leader, actor, config);
    BOOL steering_allowed = !ordered || field_steering_allowed(field, controller);
    BOOL valid_delta = delta_seconds > 0.0f && delta_seconds <= 0.25f;
    if (pad_connected && steering_allowed && valid_delta) {
        XINPUT_GAMEPAD movement_pad = pad.gamepad;
        pad_remap_sticks(&layout, &movement_pad);
        analog_strength = field_stick_vector(&movement_pad, direction);
        if (ordered || GetPrivateProfileIntW(L"field", L"probe_camera_mode0", 0, config) == 1) {
            field_project_camera(field, actor, camera, direction);
        }
    }
    if ((ordered || GetPrivateProfileIntW(L"field", L"probe_stock_speed_mode0", 0, config) == 1) &&
        read_process_memory(field + REVERIE_FIELD_RUN_SPEED_OFFSET, &stock_speed, sizeof(stock_speed)) &&
        stock_speed >= 0.5f && stock_speed <= 20.0f) {
        speed = stock_speed;
    }
    BOOL run_button_held = pad_connected &&
        pad_value(&pad.gamepad, pad_source(&layout, PAD_FIELD_RUN, PAD_RB)) >= 30 &&
        GetPrivateProfileIntW(L"field", L"companion_run", 1, config) != 0;
    BOOL running = run_button_held || analog_strength >= 0.65f;
    if (run_button_held) {
        speed = fminf(speed * 1.6f, 20.0f);
    }
    ULONGLONG now = GetTickCount64();
    if (remote && steering_allowed && companion_attack_request_until <= now)
        attack_pressed = take_online_attack(guest, now);
    if (companion_attacking_actor == actor) {
        WORD action;
        if (read_process_memory(actor + REVERIE_FIELD_ACTOR_ACTION_OFFSET, &action, sizeof(action)) &&
            action != REVERIE_FIELD_ACTION_ATTACK) {
            clear_companion_attack();
        } else if (now >= companion_attack_until) {
            stop_companion_attack(base, actor);
        }
    }

    if (ordered && recall_pressed &&
        GetPrivateProfileIntW(L"field", L"companion_recall", 1, config) == 1) {
        companion_recall_until = now + REVERIE_FIELD_INPUT_BUFFER_MS;
    }
    if (ordered && attack_pressed && companion_attack_effect_installed &&
        GetPrivateProfileIntW(L"field", L"companion_attack", 1, config) == 1) {
        companion_attack_request_until = now + REVERIE_FIELD_INPUT_BUFFER_MS;
    }
    BOOL can_act = ordered &&
        (companion_recall_until != 0 || companion_attack_request_until != 0 || companion_combo_queued) &&
        field_battle_clear(field);
    BOOL recalled = can_act && steering_allowed && (remote_recall || foreground_game_thread() != 0 || remote) &&
        companion_recall_until > now && recall_companion(base, leader, actor);
    if (recalled) {
        if (remote) {
            ++guest->recall_ack;
            guest->hold_until = now + REVERIE_FIELD_INPUT_BUFFER_MS;
        }
        companion_recall_until = 0;
        companion_attack_request_until = 0;
    } else if (companion_recall_until != 0 && companion_recall_until <= now) {
        companion_recall_until = 0;
        note_companion_action(config, L"companion_recall", L"not-ready");
    }
    BOOL attack_available = can_act && !recalled &&
        (flags & REVERIE_ACTOR_TRANSITION_FLAG) == 0 &&
        (companion_attack_request_until != 0 || companion_combo_queued) &&
        field_actions_allowed(base, field, controller);
    if (companion_attack_request_until != 0 && companion_attack_request_until <= now) {
        companion_attack_request_until = 0;
        note_companion_action(config, L"companion_attack",
                              attack_available ? L"actor-not-ready" : L"field-locked");
    }
    if (recalled) {
        if (companion_attacking_actor == actor) {
            stop_companion_attack(base, actor);
        }
        ZeroMemory(direction, sizeof(direction));
        note_companion_action(config, L"companion_recall", L"applied");
    }
    if (companion_attacking_actor == actor) {
        if (!attack_available) {
            companion_combo_queued = FALSE;
        } else if (companion_attack_request_until > now) {
            companion_attack_request_until = 0;
            companion_combo_queued = !companion_combo_started;
        }
        if (companion_combo_queued && start_companion_attack(base, field, leader, actor, TRUE)) {
            companion_combo_queued = FALSE;
            companion_combo_started = TRUE;
            companion_attack_until = now + REVERIE_FIELD_ATTACK_DURATION_MS;
            note_companion_action(config, L"companion_attack", L"follow-up");
        }
        goto routed;
    }

    BOOL moving = direction[0] != 0.0f || direction[2] != 0.0f;
    if (ordered && moving) {
        face_field_movement(base, actor, direction, delta_seconds);
    }
    if (attack_available && companion_attack_request_until > now) {
        _Alignas(16) const float stopped[4] = {0};
        ((SetActorMovementFn)movement)(actor, stopped, 0.0f);
        if (start_companion_attack(base, field, leader, actor, FALSE)) {
            companion_attack_request_until = 0;
            companion_attacking_actor = actor;
            companion_attack_until = now + REVERIE_FIELD_ATTACK_DURATION_MS;
            note_companion_action(config, L"companion_attack", L"started");
            goto routed;
        }
    }

    /* The game divides its frame displacement by delta before this call. */
    ((SetActorMovementFn)movement)(actor, direction, speed);
    if (!remote && ordered && GetPrivateProfileIntW(L"field", L"companion_animation", 1, config) != 0) {
        update_field_animation(base, field, actor, moving, moving && running, moving && run_button_held);
    }

routed:
    InterlockedExchange(&field_move_tick, (LONG)GetTickCount());
    InterlockedExchange(&field_move_active, 1);
}

/* When only P2 moves, the stock broad-phase can omit that pair until a
   later collision. Queue close contact through the same native predicate. */
static void check_companion_encounter(void *controller) {
    unsigned char *field = field_spawn_map;
    unsigned char *companion = field_spawn_actor;
    DWORD count, event_lock, companion_flags;
    WORD pending, retry;
    void *array, *battle;
    DWORD phase;
    float position[3];
    if (original_encounter_contact == NULL || field == NULL || companion == NULL ||
        field != current_field_map() || controller != field + REVERIE_FIELD_CONTROLLER_OFFSET ||
        !field_contains_actor(field, companion) ||
        !read_process_memory(companion + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &companion_flags,
                             sizeof(companion_flags)) ||
        !field_companion_is_active(companion_flags) ||
        (companion_flags & REVERIE_ACTOR_TRANSITION_FLAG) != 0 ||
        InterlockedCompareExchange(&field_move_active, 0, 0) == 0 ||
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) != 0 ||
        !read_process_memory(field + REVERIE_FIELD_EVENT_LOCK_OFFSET, &event_lock, sizeof(event_lock)) ||
        event_lock != 0 ||
        !read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) ||
        (battle != NULL &&
         (!read_process_memory((unsigned char *)battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase)) ||
          phase != 0)) ||
        !read_process_memory(field + REVERIE_FIELD_ENCOUNTER_ENEMY_OFFSET, &pending, sizeof(pending)) ||
        pending != 0xffff ||
        !read_process_memory(field + REVERIE_FIELD_ENCOUNTER_RETRY_ENEMY_OFFSET, &retry, sizeof(retry)) ||
        retry != 0xffff ||
        !field_actions_allowed((const unsigned char *)GetModuleHandleW(NULL), field, controller) ||
        !read_process_memory(companion + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position)) ||
        !read_process_memory(field + REVERIE_FIELD_ACTOR_COUNT_OFFSET, &count, sizeof(count)) ||
        !read_pointer(field + REVERIE_FIELD_ACTOR_ARRAY_OFFSET, &array) || array == NULL) {
        return;
    }

    unsigned char *actors[256];
    count &= 0x7fffffffu;
    if (count == 0 || count > ARRAYSIZE(actors) ||
        !read_process_memory(array, actors, count * sizeof(*actors))) {
        return;
    }
    const float contact_radius = 1.35f;
    const float max_height_difference = 1.2f;
    for (DWORD i = 0; i < count; ++i) {
        unsigned char *enemy = actors[i];
        float enemy_position[3];
        BYTE kind;
        DWORD groups;
        void *group;
        SHORT group_id;
        if (enemy == NULL || enemy == companion ||
            !read_process_memory(enemy + REVERIE_FIELD_ACTOR_KIND_OFFSET, &kind, sizeof(kind)) ||
            kind != REVERIE_FIELD_ENEMY_ACTOR_KIND ||
            !read_process_memory(enemy + REVERIE_FIELD_ACTOR_POSITION_OFFSET, enemy_position, sizeof(enemy_position))) {
            continue;
        }
        float dx = position[0] - enemy_position[0];
        float dz = position[2] - enemy_position[2];
        if (!(dx * dx + dz * dz <= contact_radius * contact_radius &&
              fabsf(position[1] - enemy_position[1]) <= max_height_difference) ||
            !read_process_memory(enemy + REVERIE_FIELD_ENEMY_GROUP_COUNT_OFFSET, &groups, sizeof(groups)) ||
            (groups & 0x7fffffffu) == 0 ||
            !read_pointer(enemy + REVERIE_FIELD_ENEMY_GROUP_OFFSET, &group) || group == NULL ||
            !read_process_memory(group, &group_id, sizeof(group_id)) || group_id < 0) {
            continue;
        }
        const BYTE contact = original_encounter_contact(field, companion, enemy, companion);
        if (!contact && online_host_actions) {
            static ULONGLONG next_contact_diagnostic;
            const ULONGLONG now = GetTickCount64();
            if (now >= next_contact_diagnostic) {
                WCHAR config[MAX_PATH];
                next_contact_diagnostic = now + 1000;
                if (get_adjacent_path(L"reverie_coop.ini", config))
                    note_companion_action(config, L"companion_encounter", L"native-contact-rejected");
            }
        }
        if (contact) {
            if (online_host_actions) capture_online_encounter(field);
            WCHAR status[MAX_PATH];
            if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
                WritePrivateProfileStringW(L"field", L"companion_encounter", L"close-contact", status);
            }
            return;
        }
    }
}

/* Only the game thread applies transforms. The separate room process exchanges
   fixed-size snapshots and never touches engine memory. */
typedef struct OnlinePose {
    char magic[8];
    ULONGLONG time;
    DWORD scene;
    WORD actor, peer;
    float position[4], orientation[4];
    DWORD attack, interact, recall, encounter;
    DWORD battle_flags, battle_turn, battle_fighter, remaining_ms;
} OnlinePose;
_Static_assert(sizeof(OnlinePose) == 88 && offsetof(OnlinePose, battle_flags) == 72,
               "Online pose layout must match the room client");

static DWORD online_room_scope, online_scene;
static BOOL online_reliable_commands;
static WORD online_local_actor, online_peer_actor;
static WORD online_extra_actors[2] = {0xffff, 0xffff};
enum { ONLINE_BATTLE_READY_MS = 4000, ONLINE_BATTLE_RECOVERY_MS = 8000,
       ONLINE_BATTLE_READY_POLL_MS = 100 };
typedef struct OnlineBattleReadiness {
    unsigned participants, ready, expired;
    ULONGLONG deadline, next_poll, recovery_started;
    DWORD recovery_remaining;
    BOOL started;
} OnlineBattleReadiness;
static OnlineBattleReadiness online_battle_readiness;
static BOOL read_online_slot_pose(OnlinePose *pose, unsigned slot, WORD peer_actor, BOOL relayed_guest);
static BOOL is_turn_menu(DWORD state);
static unsigned char *online_map;
static BOOL online_leader_attempted;
static ULONGLONG online_next_update;

enum {
    REVERIE_FIELD_MAP_OWNER_OFFSET = 0xc30,
    REVERIE_FIELD_MAP_NAME_OFFSET = 0x260c,
    REVERIE_FIELD_MAP_NAME_SIZE = 0x18
};

static DWORD online_scene_key(DWORD room_scope, const char name[REVERIE_FIELD_MAP_NAME_SIZE]) {
    /* FNV-1a over the room scope and the stock map resource name. */
    if (!room_scope) return 0;
    DWORD hash = 2166136261u;
    for (unsigned shift = 0; shift < 32; shift += 8) {
        hash = (hash ^ ((room_scope >> shift) & 0xff)) * 16777619u;
    }
    for (unsigned i = 0; i < REVERIE_FIELD_MAP_NAME_SIZE; ++i) {
        unsigned char ch = (unsigned char)name[i];
        if (!ch) return i >= 3 ? (hash ? hash : 1) : 0;
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')) {
            return 0;
        }
        hash = (hash ^ ch) * 16777619u;
    }
    return 0;
}

static DWORD read_online_scene(const unsigned char *field) {
    void *owner;
    char name[REVERIE_FIELD_MAP_NAME_SIZE];
    if (!field || !read_pointer(field + REVERIE_FIELD_MAP_OWNER_OFFSET, &owner) || !owner ||
        !read_process_memory((unsigned char *)owner + REVERIE_FIELD_MAP_NAME_OFFSET, name, sizeof(name))) {
        return 0;
    }
    return online_scene_key(online_room_scope, name);
}
enum {
    ONLINE_BATTLE = 1, ONLINE_CLOCK = 2, ONLINE_PAUSED = 4, ONLINE_TIMEOUT = 8,
    ONLINE_READY = 16, ONLINE_MAX_TURN_MS = 600000
};

static OnlinePose online_host_pose, online_local_pose;
static void bind_online_random_turn(const void *battle, const void *actor, const OnlinePose *pose, BOOL accepted);
static BOOL online_host_in_battle;
static DWORD online_clock_turn;
static ULONGLONG online_timeout_until;
static OnlinePose online_timeout_pose;
static DWORD online_encounter_token, online_guest_encounter, online_guest_active_encounter;
static DWORD online_opening_closed_encounter, online_opening_applied_encounter;
static BYTE online_encounter_from_attack;
static ULONGLONG online_guest_queued_at;
enum { ONLINE_GUEST_ENCOUNTER_START_MS = 15000 };
static WORD online_encounter_seq, online_last_pending = 0xffff;
static ULONGLONG online_encounter_until, online_encounter_sent_at;
static const char online_magic[8] = {'R','V','P','O','S','E','0','6'};
static const char online_gait_magic[8] = {'R','V','P','O','S','E','0','7'};
static const char online_field_hit_magic[8] = {'R','V','P','O','S','E','1','2'};
static const char online_pad_magic[8] = {'R','V','P','O','S','E','1','1'};
static const char online_revision_pad_magic[8] = {'R','V','P','O','S','E','1','5'};
static const char online_move_pad_magic[8] = {'R','V','P','O','S','E','1','8'};
static const char online_ability_pad_magic[8] = {'R','V','P','O','S','E','2','2'};
static const char online_ground_pad_magic[8] = {'R','V','P','O','S','E','2','3'};
static BOOL online_ground_pose(const OnlinePose *pose) { return !memcmp(pose->magic, online_ground_pad_magic, 8); }
static BOOL online_ability_pose(const OnlinePose *pose) {
    return online_ground_pose(pose) || !memcmp(pose->magic, online_ability_pad_magic, 8);
}
static BOOL online_ground_target_mode(BYTE mode) { return (mode >= 14 && mode <= 18) || mode == 20; }
static BYTE online_target_action_kind(const OnlinePose *pose) {
    return online_ability_pose(pose) ? (BYTE)((DWORD)pose->position[3] & 255) : (BYTE)pose->position[3];
}
static BOOL online_move_pose(const OnlinePose *pose) {
    return !memcmp(pose->magic, online_move_pad_magic, sizeof(pose->magic));
}
enum { ONLINE_PAD_BUTTONS = 0xf3ff, ONLINE_PAD_EXPIRY_MS = 250, ONLINE_MENU_REVISION_MAX = 10000 };
_Static_assert(sizeof(XINPUT_GAMEPAD) == 3 * sizeof(DWORD) &&
               offsetof(OnlinePose, encounter) - offsetof(OnlinePose, attack) == sizeof(XINPUT_GAMEPAD),
               "Battle controller layout must match the room client");

static BOOL online_pad_has_revision(const OnlinePose *pose) {
    return online_move_pose(pose) || online_ability_pose(pose) || memcmp(pose->magic, online_revision_pad_magic, sizeof(pose->magic)) == 0;
}

static BOOL is_online_pad_pose(const OnlinePose *pose) {
    return online_pad_has_revision(pose) || memcmp(pose->magic, online_pad_magic, sizeof(pose->magic)) == 0;
}

static DWORD online_pad_revision(const OnlinePose *pose) {
    const float value = pose->position[2];
    return online_pad_has_revision(pose) && value >= 1 && value <= ONLINE_MENU_REVISION_MAX &&
        value == floorf(value) ? (DWORD)value : 0;
}
enum {
    ONLINE_GAIT_UNKNOWN, ONLINE_GAIT_IDLE, ONLINE_GAIT_WALK, ONLINE_GAIT_RUN, ONLINE_GAIT_DASH,
    ONLINE_FIELD_ATTACK, ONLINE_FIELD_ATTACK_SECOND, ONLINE_FIELD_ATTACK_END, ONLINE_FIELD_ASSAULT
};

static const char *const online_field_clips[] = {
    NULL, "AniWait", "AniWalk", "AniRun", "AniDash",
    "AniFieldAttack", "AniFieldAttack2", "AniFieldAttackEnd", "AniAssaultAttack"
};

static DWORD sample_online_field_clip(const void *actor) {
    char name[32];
    if (!read_field_actor_animation_name(actor, name)) return ONLINE_GAIT_UNKNOWN;
    for (DWORD clip = ONLINE_GAIT_IDLE; clip < ARRAYSIZE(online_field_clips); ++clip) {
        if (strcmp(name, online_field_clips[clip]) == 0) return clip;
    }
    return ONLINE_GAIT_UNKNOWN;
}

static BOOL online_clip_is_attack(DWORD clip) {
    return clip >= ONLINE_FIELD_ATTACK && clip < ARRAYSIZE(online_field_clips);
}

static void play_online_attack_clip(const unsigned char *base, void *actor, DWORD clip) {
    FieldCompanionState *slot = &field_companions[field_companion_index];
    if (slot->slot_online_visual_actor == actor && slot->slot_online_visual_clip == clip) return;
    void *controller;
    typedef int (*FindAnimationFn)(void *, const char *);
    const char *name = online_field_clips[clip];
    const FindAnimationFn find = (FindAnimationFn)(base + 0x59d5f0);
    if (!read_pointer((unsigned char *)actor + REVERIE_FIELD_ACTOR_ANIMATION_CONTROLLER_OFFSET, &controller) ||
        !controller || find(controller, name) < 0) return;
    slot->slot_online_visual_actor = actor;
    slot->slot_online_visual_clip = clip;
    slot->slot_field_animation_running = FALSE;
    /* Play the model's clip without queuing an attack, hit, or encounter. */
    ((PlayActorAnimationFn)(base + REVERIE_FIELD_PLAY_ANIMATION_RVA))(
        actor, 0, name, 0, 0, 1, 0, 0.08f, 1.0f, 0.0f, 0);
}

typedef enum OnlineStatus {
    ONLINE_DISABLED, ONLINE_CONFIG_INVALID, ONLINE_WAITING_FIELD, ONLINE_WAITING_MAP_NAME,
    ONLINE_WAITING_LEADER, ONLINE_WAITING_PEER, ONLINE_WAITING_SNAPSHOT, ONLINE_RECEIVING
} OnlineStatus;

static void report_online_status(OnlineStatus status) {
    static const WCHAR *const labels[] = {
        L"disabled", L"invalid-config", L"waiting-for-field", L"waiting-for-map-name",
        L"waiting-for-leader", L"waiting-for-peer-actor", L"waiting-for-snapshot", L"receiving"
    };
    static int previous = -1;
    if ((int)status == previous) return;
    WCHAR path[MAX_PATH];
    if (get_adjacent_path(L"reverie_coop_status.ini", path) &&
        WritePrivateProfileStringW(L"online", L"state", labels[status], path)) {
        previous = status;
    }
}

static ULONGLONG online_time(void) {
    FILETIME time;
    GetSystemTimeAsFileTime(&time);
    return ((ULONGLONG)time.dwHighDateTime << 32) | time.dwLowDateTime;
}

static BOOL valid_online_pose(const OnlinePose *pose) {
    for (unsigned i = 0; i < 4; ++i) {
        if (!isfinite(pose->position[i]) || fabsf(pose->position[i]) >
            (i == 3 && online_ability_pose(pose) ? 16777215.0f : 10000.0f) ||
            !isfinite(pose->orientation[i]) ||
            fabsf(pose->orientation[i]) > (online_move_pose(pose) && i < 3 ? 10000.0f : 100.0f)) return FALSE;
    }
    return TRUE;
}

static const WCHAR *const online_input_names[] = {
    L"reverie_online_in.bin", L"reverie_online_in_p3.bin", L"reverie_online_in_p4.bin"
};
static const WCHAR *const online_output_names[] = {
    L"reverie_online_out.bin", L"reverie_online_out_p3.bin", L"reverie_online_out_p4.bin"
};
static const WCHAR *const online_temporary_names[] = {
    L"reverie_online_out.tmp", L"reverie_online_out_p3.tmp", L"reverie_online_out_p4.tmp"
};
static const WCHAR *const online_result_names[] = {
    L"reverie_online_result.bin", L"reverie_online_result_p3.bin", L"reverie_online_result_p4.bin"
};
static const WCHAR *const online_result_temporary_names[] = {
    L"reverie_online_result.tmp", L"reverie_online_result_p3.tmp", L"reverie_online_result_p4.tmp"
};

typedef struct OnlineBattleCommit {
    DWORD scope, ability_code;
    OnlinePose pose;
    float point[4];
    ULONGLONG targets;
    DWORD target_mode, reserved; /* Category 2: pre-use item count; all other families: zero. */
} OnlineBattleCommit;
typedef struct OnlineBattleAck { DWORD scope, encounter, turn; } OnlineBattleAck;
_Static_assert(sizeof(OnlineBattleCommit) == 128, "Battle command wire size");
_Static_assert(sizeof(OnlineBattleAck) == 12, "Battle acknowledgement wire size");
static OnlineBattleCommit online_pending_command;
static OnlineBattleCommit online_host_attack_candidate;
static OnlineBattleCommit online_guest_command;
/* Acceptance survives a transiently missing/unreadable ACK file. Only the
   latest turn is needed: the host waits for all peers before committing again. */
static OnlineBattleAck online_guest_accepted_turn;
static ULONGLONG online_guest_ack_check_at;
static const void *online_guest_command_battle;
typedef struct OnlineCommandAcceptance {
    OnlineBattleCommit command;
    const void *battle, *actor, *queue, *action;
    DWORD generation, thread;
    BOOL valid;
} OnlineCommandAcceptance;
static OnlineCommandAcceptance online_guest_acceptance;
static DWORD online_dispatch_generation;
static const void *online_dispatched_battle, *online_dispatched_actor;

static void begin_online_command_dispatch(const void *battle, const void *actor) {
    if (++online_dispatch_generation == 0) ++online_dispatch_generation;
    online_dispatched_battle = battle; online_dispatched_actor = actor;
    online_guest_acceptance = (OnlineCommandAcceptance){0};
    online_host_attack_candidate = (OnlineBattleCommit){0};
}

/* Basic: low 14 bits ID, family 0x4000. Ability: low WORD 0x8001/0x8005,
   full ID in RVPOSE22/23. Actor targets use high WORD for character + 1;
   ground targets use zero. Geometry follows the 88-byte pose. */
enum { ONLINE_COMMAND_BASIC_ATTACK = 0x4000, ONLINE_COMMAND_ABILITY = 0x8000, ONLINE_COMMAND_ID_MASK = 0x3fff };
static OnlinePose online_last_command_pose;
static unsigned online_command_pending_slots;
static const WCHAR *const online_command_out_names[] = {
    L"reverie_online_command_out.bin", L"reverie_online_command_out_p3.bin", L"reverie_online_command_out_p4.bin"
};
static const WCHAR *const online_command_ack_names[] = {
    L"reverie_online_command_ack.bin", L"reverie_online_command_ack_p3.bin", L"reverie_online_command_ack_p4.bin"
};

static BOOL write_online_frame(const WCHAR *name, const WCHAR *temporary,
                               const void *frame, DWORD size) {
    WCHAR path[MAX_PATH], temp[MAX_PATH];
    if (!get_adjacent_path(name, path) || !get_adjacent_path(temporary, temp)) return FALSE;
    HANDLE file = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    DWORD written = 0;
    BOOL ok = WriteFile(file, frame, size, &written, NULL) && written == size;
    CloseHandle(file);
    return ok && MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING);
}

static BOOL read_online_record(const WCHAR *name, void *record, DWORD size) {
    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(name, path)) return FALSE;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    DWORD received;
    const BOOL ok = GetFileSize(file, NULL) == size &&
        ReadFile(file, record, size, &received, NULL) && received == size;
    CloseHandle(file);
    return ok;
}

static BOOL online_command_ack_matches(const OnlineBattleAck *ack, const OnlineBattleCommit *commit) {
    return commit->scope && ack->scope == commit->scope &&
        ack->encounter == commit->pose.encounter && ack->turn == commit->pose.battle_turn;
}

static BOOL online_guest_already_accepted(const OnlineBattleAck *ack, const OnlineBattleCommit *frame) {
    return frame->scope && ack->scope == frame->scope && ack->encounter == frame->pose.encounter &&
        frame->pose.battle_turn && ack->turn >= frame->pose.battle_turn;
}

static void maintain_online_guest_ack(ULONGLONG now) {
    const OnlineBattleAck *accepted = &online_guest_accepted_turn;
    if (!online_guest_actions || online_host_actions || !online_reliable_commands || !accepted->scope ||
        accepted->scope != online_room_scope || now < online_guest_ack_check_at) return;
    OnlineBattleAck disk;
    online_guest_ack_check_at = now + 250;
    if (read_online_record(online_command_ack_names[0], &disk, sizeof(disk)) &&
        disk.scope == accepted->scope && disk.encounter == accepted->encounter &&
        disk.turn == accepted->turn) return;
    if (!write_online_frame(online_command_ack_names[0], L"reverie_online_command_ack.tmp",
                            accepted, sizeof(*accepted)))
        online_guest_ack_check_at = now + 16;
}

static BOOL online_commands_acknowledged(void) {
    static ULONGLONG next_poll;
    if (!online_reliable_commands || !online_command_pending_slots) return TRUE;
    if (online_pending_command.scope != online_room_scope ||
        online_pending_command.pose.encounter != online_encounter_token) {
        online_command_pending_slots = 0;
        return TRUE;
    }
    const ULONGLONG now = GetTickCount64();
    if (now < next_poll) return FALSE;
    next_poll = now + 50;
    for (unsigned slot = 0; slot < ARRAYSIZE(online_command_ack_names); ++slot) {
        if (!(online_command_pending_slots & (1u << slot))) continue;
        OnlineBattleAck ack;
        if (read_online_record(online_command_ack_names[slot], &ack, sizeof(ack)) &&
            online_command_ack_matches(&ack, &online_pending_command)) {
            online_command_pending_slots &= ~(1u << slot);
            continue;
        }
        OnlineBattleCommit frame = online_pending_command;
        frame.pose.peer = slot ? online_extra_actors[slot - 1] : online_peer_actor;
        WCHAR temporary[MAX_PATH];
        wsprintfW(temporary, L"%s.tmp", online_command_out_names[slot]);
        write_online_frame(online_command_out_names[slot], temporary, &frame, sizeof(frame));
    }
    return !online_command_pending_slots;
}

typedef struct OnlineEncounterSequence {
    DWORD scope, last;
} OnlineEncounterSequence;

static BOOL online_encounter_sequence_valid(const OnlineEncounterSequence *record, DWORD scope) {
    return scope && record->scope == scope && record->last && record->last <= 0xffff;
}

static BOOL restore_online_encounter_sequence(void) {
    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(L"reverie_online_encounter_sequence.bin", path)) return FALSE;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    OnlineEncounterSequence record;
    DWORD read;
    const BOOL ok = ReadFile(file, &record, sizeof(record), &read, NULL) &&
        read == sizeof(record) && GetFileSize(file, NULL) == sizeof(record);
    CloseHandle(file);
    if (!ok || !online_encounter_sequence_valid(&record, online_room_scope)) return FALSE;
    online_encounter_seq = (WORD)record.last;
    return TRUE;
}

static BOOL advance_online_encounter_sequence(void) {
    if (online_encounter_seq == 0xffff) return FALSE;
    const OnlineEncounterSequence record = {online_room_scope, (DWORD)online_encounter_seq + 1};
    if (!write_online_frame(L"reverie_online_encounter_sequence.bin", L"reverie_online_encounter_sequence.tmp",
                            &record, sizeof(record))) return FALSE;
    online_encounter_seq = (WORD)record.last;
    return TRUE;
}

static void write_online_slot_pose(const OnlinePose *pose, unsigned slot) {
    write_online_frame(online_output_names[slot], online_temporary_names[slot], pose, sizeof(*pose));
}

static void write_online_pose(const OnlinePose *pose) {
    write_online_slot_pose(pose, 0);
}

static void write_online_host_event(const OnlinePose *pose) {
    write_online_pose(pose);
    if (!online_host_actions) return;
    for (unsigned i = 0; i < ARRAYSIZE(online_extra_actors); ++i) {
        if (online_extra_actors[i] == 0xffff) continue;
        OnlinePose guest_pose = *pose;
        guest_pose.peer = online_extra_actors[i];
        if (!is_online_pad_pose(pose))
            guest_pose.recall = online_guest_actions_by_slot[i + 1].recall_ack;
        write_online_slot_pose(&guest_pose, i + 1);
    }
}

static BOOL online_enemy(unsigned char *field, WORD enemy_id) {
    if (enemy_id == 0xffff) return FALSE;
    unsigned char *enemy = find_field_actor(field, enemy_id);
    BYTE kind;
    DWORD groups;
    void *group;
    SHORT group_id;
    return enemy != NULL &&
        read_process_memory(enemy + REVERIE_FIELD_ACTOR_KIND_OFFSET, &kind, sizeof(kind)) &&
        kind == REVERIE_FIELD_ENEMY_ACTOR_KIND &&
        read_process_memory(enemy + REVERIE_FIELD_ENEMY_GROUP_COUNT_OFFSET, &groups, sizeof(groups)) &&
        (groups & 0x7fffffffu) != 0 &&
        read_pointer(enemy + REVERIE_FIELD_ENEMY_GROUP_OFFSET, &group) && group != NULL &&
        read_process_memory(group, &group_id, sizeof(group_id)) && group_id >= 0;
}

enum {
    REVERIE_ENEMY_FIELD_REACTION_OFFSET = 0x2edc,
    REVERIE_ENEMY_FIELD_REQUEST_OFFSET = 0x2ede,
    REVERIE_ENEMY_FIELD_DURATION_OFFSET = 0x2ef0,
    REVERIE_ENEMY_FIELD_REACTION_RVA = 0x25e270
};

typedef struct OnlineFieldHit {
    DWORD scene, serial, duration_ms;
    WORD actor, reaction;
    ULONGLONG at;
} OnlineFieldHit;
static OnlineFieldHit online_field_hits[4];
static OnlineFieldHit online_applied_hits[8];
static DWORD online_hit_serial;
static const char online_battle_end_magic[8] = {'R','V','P','O','S','E','1','3'};
static const char online_story_magic[8] = {'R','V','P','O','S','E','1','4'};
enum { ONLINE_STORY_SECOND_ONLY = 0x10000, ONLINE_CHEST_OPEN_FLAG = 0x20000 };
enum { ONLINE_PROGRESS_HISTORY = 256, ONLINE_PROGRESS_SCENES = 1024 };
typedef struct OnlineStoryMarker {
    DWORD scene, serial, payload;
    ULONGLONG until;
} OnlineStoryMarker;
static OnlineStoryMarker online_story_markers[ONLINE_PROGRESS_HISTORY];
static unsigned online_story_cursor[3];
static BOOL online_story_next[3];
static DWORD online_story_serial, online_story_seen;
static uint64_t online_story_seen_bits;
typedef struct OnlineProgressRecord {
    DWORD scene, serial, payload;
} OnlineProgressRecord;
typedef struct OnlineProgressJournal {
    DWORD scope, count;
    OnlineProgressRecord records[ONLINE_PROGRESS_HISTORY];
} OnlineProgressJournal;
typedef struct OnlineProgressFrame {
    DWORD scope;
    OnlineProgressRecord record;
} OnlineProgressFrame;
typedef struct OnlineProgressAck {
    DWORD scope, scene, scene_serial, reward_serial;
} OnlineProgressAck;
typedef struct OnlineProgressCursor {
    DWORD scene, serial;
} OnlineProgressCursor;
static OnlineProgressCursor online_progress_cursors[ONLINE_PROGRESS_SCENES];
static DWORD online_progress_reward_serial;
static DWORD online_battle_inventory_serial;
static DWORD online_inventory_snapshot_scope, online_inventory_snapshot_serial;
static OnlineProgressAck online_progress_sent_ack;
static BOOL online_progress_dirty;
_Static_assert(sizeof(OnlineProgressFrame) == 16 && sizeof(OnlineProgressAck) == 16 &&
               sizeof(OnlineProgressJournal) == 8 + ONLINE_PROGRESS_HISTORY * 12,
               "Progress files must match the LAN launcher");
enum {
    ONLINE_OUTCOME_UNKNOWN = 0,
    ONLINE_OUTCOME_VICTORY = 2,
    ONLINE_OUTCOME_DEFEAT = 3,
    ONLINE_OUTCOME_ESCAPE = 4,
    REVERIE_BATTLE_ACTIVE_PHASE = 2,
    REVERIE_BATTLE_SELECT_TURN_SUBPHASE = 4,
    REVERIE_BATTLE_ESCAPE_PHASE = 7,
    REVERIE_BATTLE_RESULT_MANAGER_OFFSET = 0x68,
    REVERIE_BATTLE_CHECK_RESULT_OFFSET = 0x398
};
static DWORD online_completed_encounter;
static DWORD online_completed_outcome, online_pending_outcome;
static DWORD online_guest_completed_encounter;
static DWORD online_guest_completed_outcome;
static ULONGLONG online_guest_battle_contact_at;
static unsigned char *online_guest_result_battle;
static unsigned char *online_guest_escape_battle;
static ULONGLONG online_guest_escape_until;
static ULONGLONG online_completion_until;
static ULONGLONG online_completion_sent_at, online_battle_sent_at;
static unsigned online_hit_cursor[3];
static BOOL online_sent_completion[3];

static BOOL valid_online_outcome(DWORD outcome) {
    return outcome == ONLINE_OUTCOME_UNKNOWN ||
        (outcome >= ONLINE_OUTCOME_VICTORY && outcome <= ONLINE_OUTCOME_ESCAPE);
}

static DWORD classify_online_outcome(DWORD phase, DWORD check_result, DWORD tick_result) {
    if (phase == 5 && tick_result == ONLINE_OUTCOME_VICTORY) return ONLINE_OUTCOME_VICTORY;
    if (phase == 6 && check_result == ONLINE_OUTCOME_DEFEAT) return ONLINE_OUTCOME_DEFEAT;
    if (phase == 7 && tick_result == ONLINE_OUTCOME_ESCAPE) return ONLINE_OUTCOME_ESCAPE;
    return ONLINE_OUTCOME_UNKNOWN;
}

static void set_online_completion(OnlinePose *pose, DWORD token, DWORD outcome) {
    CopyMemory(pose->magic, online_battle_end_magic, sizeof(pose->magic));
    pose->encounter = 0;
    pose->battle_turn = token;
    pose->remaining_ms = outcome;
}

static void persist_online_completion(const OnlinePose *pose) {
    for (unsigned slot = 0; slot < ARRAYSIZE(online_result_names); ++slot) {
        OnlinePose result = *pose;
        if (slot) {
            result.peer = online_extra_actors[slot - 1];
            if (result.peer == 0xffff) continue;
            result.recall = online_guest_actions_by_slot[slot].recall_ack;
        }
        write_online_frame(online_result_names[slot], online_result_temporary_names[slot],
                           &result, sizeof(result));
    }
}

static void accept_online_completion(const OnlinePose *pose, DWORD encounter) {
    if (!encounter ||
        (online_guest_completed_encounter == encounter &&
         (online_guest_completed_outcome || !pose->remaining_ms)) ||
        pose->battle_turn != encounter ||
        memcmp(pose->magic, online_battle_end_magic, sizeof(pose->magic)) != 0) return;
    online_guest_completed_encounter = encounter;
    online_guest_completed_outcome = pose->remaining_ms;
    online_guest_escape_until = pose->remaining_ms == ONLINE_OUTCOME_ESCAPE
        ? GetTickCount64() + 8000 : 0;
    WCHAR status[MAX_PATH];
    if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
        const WCHAR *outcome = L"unknown";
        switch (pose->remaining_ms) {
            case ONLINE_OUTCOME_VICTORY: outcome = L"victory"; break;
            case ONLINE_OUTCOME_DEFEAT: outcome = L"defeat"; break;
            case ONLINE_OUTCOME_ESCAPE: outcome = L"escape"; break;
        }
        WritePrivateProfileStringW(L"online", L"host_battle_outcome", outcome, status);
    }
}

static BOOL online_field_hit_valid(DWORD serial, DWORD payload) {
    const DWORD reaction = (payload >> 16) & 7;
    const DWORD duration = payload >> 19;
    return serial && (WORD)payload != 0xffff && (reaction == 6 || reaction == 7) &&
        duration && duration <= 3000;
}

#define ONLINE_ITEM_FLAG 0x20000000u
#define ONLINE_ITEM_ID_MASK 0x1fffu
#define ONLINE_SEPITH_FLAG 0x40000000u
#define ONLINE_SEPITH_AMOUNT_MASK 0x1ffffu
enum { ONLINE_SEPITH_MAX = 99999, REVERIE_SEPITH_RVA = 0x3f7bd0,
       REVERIE_SEPITH_OFFSET = 0x7b2b78 };

#define ONLINE_QUARTZ_EXP_FLAG 0x80000000u
#define ONLINE_QUARTZ_EXP_MASK 0x00ffffffu

static BOOL online_quartz_id_valid(WORD id) {
    return id >= 0xdf2 && id <= 0xe69;
}

static BOOL online_item_id_valid(DWORD id) {
    return id > 0 && id < 5000 && (id < 0x136 || id > 0x13d);
}

static BOOL online_story_event_valid(DWORD serial, DWORD payload) {
    const WORD event = (WORD)payload;
    const DWORD kind = payload >> 16;
    if (!serial) return FALSE;
    if (payload & ONLINE_QUARTZ_EXP_FLAG)
        return online_quartz_id_valid((WORD)(0xdf2 + ((payload >> 24) & 0x7f)));
    if (payload & ONLINE_SEPITH_FLAG)
        return (payload & 0x3ff00000u) == 0 && (payload & ONLINE_SEPITH_AMOUNT_MASK) <= ONLINE_SEPITH_MAX;
    if (payload & ONLINE_ITEM_FLAG)
        return online_item_id_valid(payload & ONLINE_ITEM_ID_MASK);
    if (!event || event == 0xffff) return FALSE;
    if (kind <= 2) return kind != 2 || !(event & 1);
    return kind >= 0x11 && kind <= 0x1f && online_quartz_id_valid(event);
}

static BOOL online_progress_is_reward(DWORD payload) {
    return (payload >> 16) > 2;
}

static BOOL restore_online_progress_journal(const OnlineProgressJournal *journal, DWORD scope) {
    if (!scope || journal->scope != scope || journal->count > ARRAYSIZE(journal->records))
        return FALSE;
    DWORD last = 0;
    for (DWORD i = 0; i < ARRAYSIZE(journal->records); ++i) {
        const OnlineProgressRecord *record = &journal->records[i];
        if (i >= journal->count) {
            if (record->scene || record->serial || record->payload) return FALSE;
        } else {
            if (!online_story_event_valid(record->serial, record->payload) ||
                record->serial <= last ||
                record->serial - journal->records[0].serial >= ONLINE_PROGRESS_HISTORY ||
                (record->scene == 0) != online_progress_is_reward(record->payload)) return FALSE;
            last = record->serial;
        }
    }

    ZeroMemory(online_story_markers, sizeof(online_story_markers));
    for (DWORD i = 0; i < journal->count; ++i) {
        const OnlineProgressRecord *record = &journal->records[i];
        online_story_markers[record->serial % ONLINE_PROGRESS_HISTORY] =
            (OnlineStoryMarker){record->scene, record->serial, record->payload, 0};
    }
    online_story_serial = last;
    return TRUE;
}

static void restore_online_host_progress(void) {
    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(L"reverie_online_progress_out.bin", path)) return;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    OnlineProgressJournal journal;
    DWORD read;
    const BOOL ok = ReadFile(file, &journal, sizeof(journal), &read, NULL) &&
        read == sizeof(journal) && GetFileSize(file, NULL) == sizeof(journal);
    CloseHandle(file);
    if (ok) restore_online_progress_journal(&journal, online_room_scope);
}

static void flush_online_progress(void) {
    if (!online_progress_dirty) return;
    OnlineProgressJournal journal = {.scope = online_room_scope};
    for (unsigned i = 1; i <= ARRAYSIZE(online_story_markers); ++i) {
        const OnlineStoryMarker *marker =
            &online_story_markers[(online_story_serial + i) % ARRAYSIZE(online_story_markers)];
        if (marker->serial)
            journal.records[journal.count++] = (OnlineProgressRecord){
                .scene = online_progress_is_reward(marker->payload) ? 0 : marker->scene,
                .serial = marker->serial, .payload = marker->payload
            };
    }
    if (write_online_frame(L"reverie_online_progress_out.bin", L"reverie_online_progress_out.tmp",
                           &journal, sizeof(journal))) online_progress_dirty = FALSE;
}

static BOOL set_online_story_frame(OnlinePose *pose, const OnlineStoryMarker *marker, ULONGLONG now) {
    if (pose->encounter || pose->battle_flags || pose->scene != marker->scene ||
        now >= marker->until || !online_story_event_valid(marker->serial, marker->payload))
        return FALSE;
    CopyMemory(pose->magic, online_story_magic, sizeof(pose->magic));
    pose->battle_turn = marker->serial;
    pose->remaining_ms = marker->payload;
    return TRUE;
}

static BOOL online_story_already_seen(DWORD serial) {
    if (!online_story_seen || (LONG)(serial - online_story_seen) > 0) return FALSE;
    const DWORD age = online_story_seen - serial;
    return age >= 64 || (online_story_seen_bits & (UINT64_C(1) << age)) != 0;
}

static void remember_online_story_marker(DWORD serial) {
    const DWORD advance = serial - online_story_seen;
    if (!online_story_seen || (LONG)advance > 0) {
        online_story_seen_bits = advance < 64 ? (online_story_seen_bits << advance) | UINT64_C(1) : UINT64_C(1);
        online_story_seen = serial;
    } else {
        const DWORD age = online_story_seen - serial;
        if (age < 64) online_story_seen_bits |= UINT64_C(1) << age;
    }
}

enum {
    REVERIE_STORY_TABLE_OFFSET = 0x6e068,
    REVERIE_STORY_ACTIVE_MAP_OFFSET = 0x260c,
    REVERIE_STORY_FIND_EVENT_RVA = 0x2fa4f0,
    REVERIE_STORY_MARK_FIRST_RVA = 0x2f1100,
    REVERIE_STORY_MARK_SECOND_RVA = 0x2f1170,
    REVERIE_SET_PROGRESS_FLAG_RVA = 0x33a7f0,
    REVERIE_CHEST_COUNT_OFFSET = 0x1048,
    REVERIE_CHEST_TABLE_OFFSET = 0x1050,
    REVERIE_CHEST_FLAG_OFFSET = 0x7b4
};
typedef void (*StoryMarkerFn)(void *, WORD);
static StoryMarkerFn original_story_marker;
static StoryMarkerFn original_chest_marker;

static BOOL story_event_on_map(const unsigned char *base, const unsigned char *field, WORD id) {
    void *table, *owner, *event_map;
    char name[32], current[32];
    if (!read_pointer(field + REVERIE_STORY_TABLE_OFFSET, &table) || !table ||
        !read_pointer(field + REVERIE_FIELD_PARTY_OWNER_OFFSET, &owner) || !owner)
        return FALSE;
    typedef const unsigned char *(*FindStoryEventFn)(void *, WORD);
    FindStoryEventFn find = (FindStoryEventFn)(base + REVERIE_STORY_FIND_EVENT_RVA);
    const unsigned char *entry = find(table, id);
    return entry && read_pointer(entry + 0x20, &event_map) && event_map &&
        read_process_memory(event_map, name, sizeof(name)) &&
        read_process_memory((unsigned char *)owner + REVERIE_STORY_ACTIVE_MAP_OFFSET, current, sizeof(current)) &&
        name[0] && memchr(name, 0, sizeof(name)) && strncmp(name, current, sizeof(name)) == 0;
}

static void publish_online_progress_marker(DWORD payload) {
    if (!online_scene || online_host_pose.scene != online_scene ||
        !online_story_event_valid(1, payload)) return;
    if (++online_story_serial == 0) ++online_story_serial;
    if (online_encounter_token && online_host_in_battle && (payload & 0xe0000000u) == ONLINE_ITEM_FLAG)
        online_battle_inventory_serial = online_story_serial;
    const ULONGLONG now = GetTickCount64();
    OnlineStoryMarker *marker = &online_story_markers[online_story_serial % ARRAYSIZE(online_story_markers)];
    *marker = (OnlineStoryMarker){online_scene, online_story_serial,
                                  payload, now + (payload >> 16 > 2 ? 60000 : 5000)};
    online_progress_dirty = TRUE;
    flush_online_progress();
    if (online_encounter_token) return;
    OnlinePose pose = online_host_pose;
    pose.time = online_time();
    pose.encounter = 0;
    if (set_online_story_frame(&pose, marker, now)) write_online_host_event(&pose);
}

static void publish_online_story_marker(void *map, WORD id, BOOL second_only) {
    original_story_marker(map, id);
    if (!online_host_actions || !coop_is_enabled() || map != online_map ||
        !story_event_on_map((const unsigned char *)GetModuleHandleW(NULL), map, id)) return;
    publish_online_progress_marker(id | (second_only ? ONLINE_STORY_SECOND_ONLY : 0));
}

static BOOL chest_on_map(const unsigned char *field, WORD flag) {
    void *table;
    DWORD count;
    if (!read_process_memory(field + REVERIE_CHEST_COUNT_OFFSET, &count, sizeof(count)) ||
        !read_pointer(field + REVERIE_CHEST_TABLE_OFFSET, &table) || !table) return FALSE;
    count &= 0x7fffffffu;
    if (count > 512) return FALSE;
    for (DWORD i = 0; i < count; ++i) {
        void *chest;
        WORD candidate;
        if (read_pointer((unsigned char *)table + i * 0x20 + 0x18, &chest) && chest &&
            read_process_memory((unsigned char *)chest + REVERIE_CHEST_FLAG_OFFSET,
                                &candidate, sizeof(candidate)) && candidate == flag) return TRUE;
    }
    return FALSE;
}

static void capture_online_chest_marker(void *owner, WORD flag) {
    original_chest_marker(owner, flag);
    void *live_owner;
    unsigned char *field = current_field_map();
    if (!online_host_actions || !coop_is_enabled() || !field || field != online_map ||
        !read_pointer(field + REVERIE_FIELD_PARTY_OWNER_OFFSET, &live_owner) || live_owner != owner ||
        !chest_on_map(field, flag)) return;
    publish_online_progress_marker(flag | ONLINE_CHEST_OPEN_FLAG);
}

static void capture_online_story_marker(void *map, WORD id) {
    publish_online_story_marker(map, id, FALSE);
}

static void capture_online_story_finish(void *map, WORD id) {
    publish_online_story_marker(map, id, TRUE);
}

enum { REVERIE_QUARTZ_LEVEL_RVA = 0x3feac0, REVERIE_QUARTZ_EXP_RVA = 0x3fec80, REVERIE_SAVE_ROOT_RVA = 0xe7cfe0 };
typedef void (*QuartzLevelFn)(void *, WORD, BYTE, BYTE);
static QuartzLevelFn original_quartz_level;
typedef void (*QuartzExpFn)(void *, WORD, DWORD, BYTE);
static QuartzExpFn original_quartz_exp;

static void capture_online_quartz_level(void *owner, WORD id, BYTE level, BYTE update_exp) {
    original_quartz_level(owner, id, level, update_exp);
    if (!online_host_actions || !coop_is_enabled() || !online_encounter_token ||
        !online_host_in_battle || current_field_map() != online_map ||
        update_exp || !online_quartz_id_valid(id) || level < 1 || level > 15) return;
    publish_online_progress_marker(id | ((0x10u + level) << 16));
}

static void capture_online_quartz_exp(void *owner, WORD id, DWORD exp, BYTE update_level) {
    original_quartz_exp(owner, id, exp, update_level);
    if (!online_host_actions || !coop_is_enabled() || !online_encounter_token ||
        !online_host_in_battle || current_field_map() != online_map ||
        !online_quartz_id_valid(id) || exp > ONLINE_QUARTZ_EXP_MASK) return;
    publish_online_progress_marker(ONLINE_QUARTZ_EXP_FLAG | ((DWORD)(id - 0xdf2) << 24) | exp);
}

static DWORD online_quartz_offset(WORD id) {
    return id >= 0xe42 ? 0x7c7014 + id * 16u : (id + 0x7ac1bu) * 16u;
}

static BOOL apply_online_quartz_exp(const unsigned char *base, DWORD payload) {
    static const BYTE signature[] = {0x40, 0x57, 0x48, 0x83, 0xec, 0x20, 0x0f, 0xb7, 0xfa};
    void *save;
    BYTE level;
    DWORD current;
    const WORD id = (WORD)(0xdf2 + ((payload >> 24) & 0x7f));
    const DWORD exp = payload & ONLINE_QUARTZ_EXP_MASK;
    if (memcmp(base + REVERIE_QUARTZ_EXP_RVA, signature, sizeof(signature)) ||
        !read_pointer(base + REVERIE_SAVE_ROOT_RVA, &save) || !save) return FALSE;
    const unsigned char *entry = (const unsigned char *)save + online_quartz_offset(id);
    if (!read_process_memory(entry, &level, sizeof(level)) || !level ||
        !read_process_memory(entry + 4, &current, sizeof(current))) return FALSE;
    if (current < exp)
        ((QuartzExpFn)(base + REVERIE_QUARTZ_EXP_RVA))((unsigned char *)save + 0x7b2af0, id, exp, 1);
    return TRUE;
}

static BOOL apply_online_quartz_level(const unsigned char *base, WORD id, BYTE level) {
    static const BYTE signature[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x0f, 0xb7, 0xda};
    void *save;
    BYTE current;
    if (memcmp(base + REVERIE_QUARTZ_LEVEL_RVA, signature, sizeof(signature)) ||
        !read_pointer(base + REVERIE_SAVE_ROOT_RVA, &save) || !save) return FALSE;
    const DWORD offset = online_quartz_offset(id);
    if (!read_process_memory((unsigned char *)save + offset, &current, sizeof(current))) return FALSE;
    if (current && current < level)
        ((QuartzLevelFn)(base + REVERIE_QUARTZ_LEVEL_RVA))((unsigned char *)save + 0x7b2af0, id, level, 0);
    return current != 0;
}

typedef void (*SepithAdjustFn)(void *, DWORD, DWORD);
static SepithAdjustFn original_sepith_adjust;

static BOOL read_online_sepith(const unsigned char *base, DWORD kind, DWORD *amount) {
    void *save;
    return kind < 8 && read_pointer(base + REVERIE_SAVE_ROOT_RVA, &save) && save &&
        read_process_memory((unsigned char *)save + REVERIE_SEPITH_OFFSET + kind * sizeof(DWORD),
                            amount, sizeof(*amount)) && *amount <= ONLINE_SEPITH_MAX;
}

static void capture_online_sepith(void *owner, DWORD kind, DWORD amount) {
    original_sepith_adjust(owner, kind, amount);
    if (!online_host_actions || !coop_is_enabled() || !online_encounter_token ||
        !online_host_in_battle || current_field_map() != online_map) return;
    DWORD balance;
    if (read_online_sepith((const unsigned char *)GetModuleHandleW(NULL), kind, &balance))
        publish_online_progress_marker(ONLINE_SEPITH_FLAG | (kind << 17) | balance);
}

static BOOL apply_online_sepith(const unsigned char *base, DWORD payload) {
    static const BYTE signature[] = {0x40, 0x53, 0x48, 0x81, 0xec, 0x20, 0x04, 0x00, 0x00};
    const DWORD kind = (payload >> 17) & 7;
    const DWORD balance = payload & ONLINE_SEPITH_AMOUNT_MASK;
    DWORD current;
    if (memcmp(base + REVERIE_SEPITH_RVA, signature, sizeof(signature)) ||
        !read_online_sepith(base, kind, &current)) return FALSE;
    if (balance > current)
        ((SepithAdjustFn)(base + REVERIE_SEPITH_RVA))(NULL, kind, balance - current);
    return TRUE;
}

enum { REVERIE_INVENTORY_OFFSET = 0x7b2af8, REVERIE_CHEST_GRANT_RVA = 0x3eed20,
       REVERIE_ITEM_GRANT_RVA = 0x3eef60, REVERIE_ITEM_REMOVE_RVA = 0x3ef140 };
typedef DWORD (*ChestGrantFn)(void *, WORD, DWORD, void *, BYTE, BYTE, BYTE, WORD *);
typedef DWORD (*ItemGrantFn)(void *, WORD, DWORD, void *, BYTE, BYTE, BYTE);
typedef void (*ItemRemoveFn)(void *, WORD, DWORD, void *, BYTE);
static ItemRemoveFn original_battle_item_remove;
static ChestGrantFn original_chest_grant;

static unsigned char *online_inventory(const unsigned char *base) {
    void *save;
    if (!read_pointer(base + REVERIE_SAVE_ROOT_RVA, &save) || !save) return NULL;
    return (unsigned char *)save + REVERIE_INVENTORY_OFFSET;
}

static BOOL online_inventory_count(const unsigned char *inventory, WORD id, DWORD *quantity) {
    DWORD count;
    const unsigned char *entries;
    if (!inventory || !read_process_memory(inventory, &count, sizeof(count))) return FALSE;
    count &= 0x7fffffffu;
    *quantity = 0;
    if (!count) return TRUE;
    if (count > 5000 || !read_pointer(inventory + 8, (void **)&entries) || !entries) return FALSE;
    for (DWORD i = 0; i < count; ++i) {
        struct { WORD id, reserved; DWORD quantity; } entry;
        if (!read_process_memory(entries + i * 16, &entry, sizeof(entry))) return FALSE;
        if (entry.id == id) {
            *quantity = entry.quantity;
            return TRUE;
        }
    }
    return TRUE;
}

static void publish_online_inventory_item(void *inventory, WORD id) {
    if (!online_host_actions || !coop_is_enabled() || !online_map ||
        current_field_map() != online_map || !online_item_id_valid(id)) return;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    DWORD quantity;
    if (inventory == online_inventory(base) && online_inventory_count(inventory, id, &quantity) &&
        quantity && quantity <= 0xffff)
        publish_online_progress_marker(ONLINE_ITEM_FLAG | (quantity << 13) | id);
}

static DWORD capture_online_chest_item(void *owner, WORD id, DWORD amount, void *inventory,
                                      BYTE refresh, BYTE notify, BYTE option, WORD *failure) {
    const DWORD granted = original_chest_grant(owner, id, amount, inventory, refresh, notify, option, failure);
    if (granted) publish_online_inventory_item(inventory, id);
    return granted;
}

static ItemGrantFn original_battle_item_grant;

static void capture_online_battle_item_remove(void *owner, WORD id, DWORD amount,
                                              void *inventory, BYTE cleanup) {
    original_battle_item_remove(owner, id, amount, inventory, cleanup);
    unsigned char *field = current_field_map();
    void *battle;
    DWORD quantity;
    if (!online_host_actions || !coop_is_enabled() || !online_encounter_token ||
        !online_host_in_battle || !field || field != online_map || !online_item_id_valid(id) ||
        !read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) || !battle ||
        inventory != (unsigned char *)battle + 0x1b8 ||
        !online_inventory_count(inventory, id, &quantity) || quantity > 0xffff) return;
    publish_online_progress_marker(ONLINE_ITEM_FLAG | (quantity << 13) | id);
}

static DWORD capture_online_battle_item(void *owner, WORD id, DWORD amount, void *inventory,
                                       BYTE preview, BYTE notify, BYTE option) {
    const DWORD granted = original_battle_item_grant(owner, id, amount, inventory, preview, notify, option);
    if (granted && !preview && online_encounter_token && online_host_in_battle)
        publish_online_inventory_item(inventory, id);
    return granted;
}

static BOOL restore_online_item_count(void *inventory, WORD id, DWORD quantity,
                                      ItemGrantFn grant, ItemRemoveFn remove) {
    DWORD current;
    if (!online_inventory_count(inventory, id, &current)) return FALSE;
    if (quantity == current) return TRUE;
    if (quantity < current) remove(NULL, id, current - quantity, inventory, 1);
    else grant(NULL, id, quantity - current, inventory, 0, 0, 0);
    return online_inventory_count(inventory, id, &current) && current == quantity;
}

typedef struct OnlineItemStage {
    OnlineBattleAck key;
    void *inventory[2]; /* global, battle; compare to current owners before use */
    DWORD before[2], staged[2];
    WORD id;
    BOOL reverting;
} OnlineItemStage;

static OnlineItemStage online_item_stage;

/* Undo only quantities this preparation actually wrote. If the engine or a
   newer host update changed a count, that newer count takes precedence. */
static BOOL undo_online_item_stage(OnlineItemStage *stage, void *global, void *battle_items,
                                   ItemGrantFn grant, ItemRemoveFn remove) {
    if (!stage->id) return TRUE;
    if (stage->inventory[0] != global || stage->inventory[1] != battle_items) return FALSE;
    stage->reverting = TRUE;
    BOOL done = TRUE;
    for (int i = 1; i >= 0; --i) {
        if (stage->before[i] == stage->staged[i]) continue;
        DWORD current;
        if (!online_inventory_count(stage->inventory[i], stage->id, &current)) {
            done = FALSE;
            continue;
        }
        if (current == stage->staged[i] && !restore_online_item_count(stage->inventory[i], stage->id,
                stage->before[i], grant, remove)) {
            done = FALSE;
            continue;
        }
        stage->staged[i] = stage->before[i];
    }
    if (done) *stage = (OnlineItemStage){0};
    return done;
}

static BOOL stage_online_item_pair(OnlineItemStage *stage, void *global, void *battle_items,
                                   WORD id, DWORD quantity, ItemGrantFn grant, ItemRemoveFn remove) {
    DWORD before[2];
    if (stage->id || !global || !battle_items || !online_item_id_valid(id) || quantity > 65535 ||
        !online_inventory_count(global, id, &before[0]) || before[0] > 65535 ||
        !online_inventory_count(battle_items, id, &before[1]) || before[1] > 65535) return FALSE;
    *stage = (OnlineItemStage){.inventory = {global, battle_items}, .id = id,
        .before = {before[0], before[1]}, .staged = {before[0], before[1]}};
    for (unsigned i = 0; i < 2; ++i) {
        if (!restore_online_item_count(stage->inventory[i], id, quantity, grant, remove)) {
            /* Native grant may clamp the quantity despite reporting success. */
            if (!online_inventory_count(stage->inventory[i], id, &stage->staged[i]))
                stage->staged[i] = quantity;
            undo_online_item_stage(stage, global, battle_items, grant, remove);
            return FALSE;
        }
        stage->staged[i] = quantity;
    }
    return TRUE;
}

static BOOL cancel_online_item_stage(unsigned char *battle) {
    if (!online_item_stage.id) return TRUE;
    if (!battle || online_item_stage.key.scope != online_room_scope ||
        online_item_stage.key.encounter != online_guest_active_encounter ||
        online_item_stage.inventory[1] != battle + 0x1b8) return FALSE;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    return undo_online_item_stage(&online_item_stage, online_inventory(base), battle + 0x1b8,
        (ItemGrantFn)(base + REVERIE_ITEM_GRANT_RVA), (ItemRemoveFn)(base + REVERIE_ITEM_REMOVE_RVA));
}

static BOOL apply_online_item(const unsigned char *base, DWORD payload) {
    static const BYTE signature[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10};
    static const BYTE remove_signature[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10};
    const WORD id = (WORD)(payload & ONLINE_ITEM_ID_MASK);
    const DWORD quantity = (payload >> 13) & 0xffff;
    unsigned char *inventory = online_inventory(base);
    DWORD current;
    if (memcmp(base + REVERIE_ITEM_GRANT_RVA, signature, sizeof(signature)) ||
        !online_inventory_count(inventory, id, &current)) return FALSE;
    if (quantity == current) return TRUE;
    if (quantity < current &&
        memcmp(base + REVERIE_ITEM_REMOVE_RVA, remove_signature, sizeof(remove_signature))) return FALSE;
    return restore_online_item_count(inventory, id, quantity, (ItemGrantFn)(base + REVERIE_ITEM_GRANT_RVA),
                                     (ItemRemoveFn)(base + REVERIE_ITEM_REMOVE_RVA));
}

static BOOL apply_online_progress_payload(unsigned char *field, const unsigned char *base, DWORD payload) {
    const WORD id = (WORD)payload;
    const DWORD kind = payload >> 16;
    if (payload & ONLINE_QUARTZ_EXP_FLAG) {
        return apply_online_quartz_exp(base, payload);
    } else if (payload & ONLINE_SEPITH_FLAG) {
        return apply_online_sepith(base, payload);
    } else if (payload & ONLINE_ITEM_FLAG) {
        return apply_online_item(base, payload);
    } else if (kind > 2) {
        return apply_online_quartz_level(base, id, (BYTE)(kind - 0x10));
    } else if (kind == 2) {
        void *owner;
        if (!chest_on_map(field, id) ||
            !read_pointer(field + REVERIE_FIELD_PARTY_OWNER_OFFSET, &owner) || !owner) return FALSE;
        ((StoryMarkerFn)(base + REVERIE_SET_PROGRESS_FLAG_RVA))(owner, id);
    } else {
        if (!story_event_on_map(base, field, id)) return FALSE;
        if (!(payload & ONLINE_STORY_SECOND_ONLY))
            ((StoryMarkerFn)(base + REVERIE_STORY_MARK_FIRST_RVA))(field, id);
        ((StoryMarkerFn)(base + REVERIE_STORY_MARK_SECOND_RVA))(field, id);
    }
    return TRUE;
}

static BOOL apply_online_battle_inventory(const unsigned char *base, DWORD payload, unsigned char *battle) {
    if ((payload & 0xe0000000u) != ONLINE_ITEM_FLAG) return FALSE;
    static const BYTE grant[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10};
    static const BYTE remove[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10};
    if (memcmp(base + REVERIE_ITEM_GRANT_RVA, grant, sizeof(grant)) ||
        memcmp(base + REVERIE_ITEM_REMOVE_RVA, remove, sizeof(remove))) return FALSE;
    const WORD id = (WORD)(payload & ONLINE_ITEM_ID_MASK);
    const DWORD quantity = (payload >> 13) & 0xffff;
    if (online_item_stage.id == id && !cancel_online_item_stage(battle)) return FALSE;
    OnlineItemStage change = {0};
    return stage_online_item_pair(&change, online_inventory(base), battle + 0x1b8, id, quantity,
        (ItemGrantFn)(base + REVERIE_ITEM_GRANT_RVA), (ItemRemoveFn)(base + REVERIE_ITEM_REMOVE_RVA));
}

static void apply_online_story_marker(unsigned char *field, const unsigned char *base, const OnlinePose *pose) {
    if (memcmp(pose->magic, online_story_magic, sizeof(pose->magic)) == 0 &&
        online_story_event_valid(pose->battle_turn, pose->remaining_ms) &&
        !online_story_already_seen(pose->battle_turn) &&
        apply_online_progress_payload(field, base, pose->remaining_ms))
        remember_online_story_marker(pose->battle_turn);
}

static BOOL online_progress_frame_valid(const OnlineProgressFrame *frame, DWORD scope, DWORD scene) {
    const OnlineProgressRecord *record = &frame->record;
    return scene && frame->scope == scope &&
        online_story_event_valid(record->serial, record->payload) &&
        record->scene == (online_progress_is_reward(record->payload) ? 0 : scene);
}

static void exchange_online_progress(unsigned char *field, const unsigned char *base, unsigned char *battle) {
    OnlineProgressCursor *cursor = NULL;
    for (unsigned i = 0; i < ARRAYSIZE(online_progress_cursors); ++i) {
        OnlineProgressCursor *entry = &online_progress_cursors[i];
        if (!entry->scene || entry->scene == online_scene) {
            cursor = entry;
            break;
        }
    }
    if (!cursor) return;
    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(L"reverie_online_progress_in.bin", path)) return;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        OnlineProgressFrame frames[2];
        DWORD read;
        const BOOL ok = ReadFile(file, frames, sizeof(frames), &read, NULL) &&
            read == sizeof(frames) && GetFileSize(file, NULL) == sizeof(frames);
        CloseHandle(file);
        if (ok) {
            for (unsigned i = 0; i < ARRAYSIZE(frames); ++i) {
                const OnlineProgressFrame *frame = &frames[i];
                const OnlineProgressRecord *record = &frame->record;
                if (!online_progress_frame_valid(frame, online_room_scope, online_scene)) continue;
                DWORD *serial = record->scene ? &cursor->serial : &online_progress_reward_serial;
                const BOOL covered_item = online_inventory_snapshot_scope == online_room_scope &&
                    (record->payload & 0xe0000000u) == ONLINE_ITEM_FLAG &&
                    record->serial <= online_inventory_snapshot_serial;
                if (record->serial > *serial &&
                    (covered_item ||
                     (battle ? !record->scene && apply_online_battle_inventory(base, record->payload, battle)
                             : apply_online_progress_payload(field, base, record->payload)))) {
                    if (record->scene) cursor->scene = record->scene;
                    *serial = record->serial;
                }
            }
        }
    }
    const OnlineProgressAck ack = {online_room_scope, online_scene, cursor->serial, online_progress_reward_serial};
    if (memcmp(&ack, &online_progress_sent_ack, sizeof(ack)) != 0 &&
        write_online_frame(L"reverie_online_progress_ack.bin", L"reverie_online_progress_ack.tmp", &ack, sizeof(ack)))
        online_progress_sent_ack = ack;
}

__attribute__((used, noinline))
static void capture_online_field_hit(void *actor) {
    const unsigned char *enemy = actor;
    unsigned char *field = current_field_map();
    WORD id, reaction;
    float seconds;
    if (!online_host_actions || !coop_is_enabled() || !field || field != online_map || !online_scene ||
        !enemy || !read_process_memory(enemy + REVERIE_CHARACTER_ID_OFFSET, &id, sizeof(id)) ||
        !read_process_memory(enemy + REVERIE_ENEMY_FIELD_REACTION_OFFSET, &reaction, sizeof(reaction)) ||
        (reaction != 6 && reaction != 7) ||
        !read_process_memory(enemy + REVERIE_ENEMY_FIELD_DURATION_OFFSET, &seconds, sizeof(seconds)) ||
        !(seconds >= 0.001f && seconds <= 3.0f) || find_field_actor(field, id) != actor ||
        !online_enemy(field, id)) return;
    if (++online_hit_serial == 0) ++online_hit_serial;
    online_field_hits[online_hit_serial % ARRAYSIZE(online_field_hits)] = (OnlineFieldHit){
        .scene = online_scene, .serial = online_hit_serial, .duration_ms = (DWORD)(seconds * 1000.0f),
        .actor = id, .reaction = reaction, .at = GetTickCount64()
    };
}

static BOOL attach_online_progress_event(OnlinePose *pose, ULONGLONG now, unsigned slot) {
    for (unsigned i = 0; i < ARRAYSIZE(online_story_markers); ++i) {
        unsigned *cursor = &online_story_cursor[slot];
        const OnlineStoryMarker *marker = &online_story_markers[*cursor];
        *cursor = (*cursor + 1) % ARRAYSIZE(online_story_markers);
        if (set_online_story_frame(pose, marker, now)) return TRUE;
    }
    return FALSE;
}

static void attach_online_field_event(OnlinePose *pose, ULONGLONG now, unsigned slot) {
    const BOOL completion_due = !pose->encounter && online_completed_encounter &&
        now < online_completion_until;
    if (completion_due && !online_sent_completion[slot]) {
        set_online_completion(pose, online_completed_encounter, online_completed_outcome);
        online_sent_completion[slot] = TRUE;
        return;
    }
    online_sent_completion[slot] = FALSE;
    if (online_story_next[slot]) {
        online_story_next[slot] = FALSE;
        if (attach_online_progress_event(pose, now, slot)) return;
    }
    for (unsigned i = 0; i < ARRAYSIZE(online_field_hits); ++i) {
        unsigned *cursor = &online_hit_cursor[slot];
        const OnlineFieldHit *hit = &online_field_hits[*cursor];
        *cursor = (*cursor + 1) % ARRAYSIZE(online_field_hits);
        const ULONGLONG age = now - hit->at;
        if (hit->scene != pose->scene || !hit->serial || age >= 500 || age >= hit->duration_ms) continue;
        CopyMemory(pose->magic, online_field_hit_magic, sizeof(online_field_hit_magic));
        pose->battle_turn = hit->serial;
        pose->remaining_ms = hit->actor | ((DWORD)hit->reaction << 16) |
            ((hit->duration_ms - (DWORD)age) << 19);
        online_story_next[slot] = TRUE;
        return;
    }
    attach_online_progress_event(pose, now, slot);
}

static OnlineFieldHit *online_hit_seen_slot(DWORD scene, WORD actor) {
    OnlineFieldHit *oldest = &online_applied_hits[0];
    for (unsigned i = 0; i < ARRAYSIZE(online_applied_hits); ++i) {
        OnlineFieldHit *seen = &online_applied_hits[i];
        if (seen->scene == scene && seen->actor == actor) return seen;
        if (seen->at < oldest->at) oldest = seen;
    }
    return oldest;
}

static void apply_online_field_hit(unsigned char *field, const unsigned char *base, const OnlinePose *pose) {
    if (!online_guest_actions || pose->scene != online_scene || pose->battle_flags ||
        memcmp(pose->magic, online_field_hit_magic, sizeof(pose->magic)) != 0 ||
        !online_field_hit_valid(pose->battle_turn, pose->remaining_ms)) return;
    const WORD id = (WORD)pose->remaining_ms;
    OnlineFieldHit *seen = online_hit_seen_slot(pose->scene, id);
    if (seen->scene == pose->scene && seen->actor == id &&
        (LONG)(pose->battle_turn - seen->serial) <= 0) return;
    if (!online_enemy(field, id)) return;
    unsigned char *enemy = find_field_actor(field, id);
    WORD reaction;
    if (!enemy || !read_process_memory(enemy + REVERIE_ENEMY_FIELD_REACTION_OFFSET, &reaction, sizeof(reaction)) ||
        reaction > 7) return;
    const WORD next = (pose->remaining_ms >> 16) & 7;
    const float seconds = (pose->remaining_ms >> 19) / 1000.0f;
    typedef void (*EnemyReactionFn)(void *, WORD, BYTE);
    const unsigned char *entry = base + REVERIE_ENEMY_FIELD_REACTION_RVA;
    static const BYTE expected[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x0f, 0xb7, 0x81, 0xde, 0x2e, 0, 0};
    if (memcmp(entry, expected, sizeof(expected)) != 0) return;
    CopyMemory(enemy + REVERIE_ENEMY_FIELD_REQUEST_OFFSET, &next, sizeof(next));
    ((EnemyReactionFn)entry)(enemy, next, 1);
    CopyMemory(enemy + REVERIE_ENEMY_FIELD_DURATION_OFFSET, &seconds, sizeof(seconds));
    *seen = (OnlineFieldHit){.scene = pose->scene, .actor = id, .serial = pose->battle_turn,
                            .at = GetTickCount64()};
}

static void publish_online_encounter(void) {
    ULONGLONG now = GetTickCount64();
    if (online_host_in_battle || !online_encounter_token || now >= online_encounter_until ||
        !online_host_pose.scene || now - online_encounter_sent_at < 50) return;
    online_encounter_sent_at = now;
    online_host_pose.time = online_time();
    online_host_pose.encounter = online_encounter_token;
    online_host_pose.attack = online_encounter_from_attack;
    write_online_host_event(&online_host_pose);
}

static WORD online_actor_for_slot(unsigned slot) {
    return slot == 0 ? online_peer_actor : online_extra_actors[slot - 1];
}

static unsigned online_field_participants(void) {
    unsigned participants = 0;
    for (unsigned slot = 0; slot < ARRAYSIZE(online_guest_actions_by_slot); ++slot) {
        const WORD actor = online_actor_for_slot(slot);
        OnlinePose pose;
        if (actor != 0xffff && read_online_slot_pose(&pose, slot, actor, FALSE) && !pose.battle_flags)
            participants |= 1u << slot;
    }
    return participants;
}

__attribute__((used, noinline))
static void capture_online_encounter(unsigned char *field) {
    WORD enemy;
    if (!online_host_actions || !coop_is_enabled() || field != online_map || !online_scene ||
        !read_process_memory(field + REVERIE_FIELD_ENCOUNTER_ENEMY_OFFSET, &enemy, sizeof(enemy))) return;
    if (enemy == 0xffff) online_last_pending = enemy;
    if (enemy == online_last_pending || !field_battle_clear(field) || !online_enemy(field, enemy)) return;
    online_last_pending = enemy;
    if (!advance_online_encounter_sequence()) return;
    online_battle_readiness = (OnlineBattleReadiness){.participants = online_field_participants()};
    online_encounter_token = ((DWORD)online_encounter_seq << 16) | enemy;
    BYTE attack_mode = 0;
    online_encounter_from_attack =
        read_process_memory(field + REVERIE_FIELD_ENCOUNTER_ATTACK_OFFSET, &attack_mode, sizeof(attack_mode)) &&
        attack_mode == 1;
    online_pending_outcome = ONLINE_OUTCOME_UNKNOWN;
    online_completion_sent_at = 0;
    online_encounter_until = GetTickCount64() + 5000;
    publish_online_encounter();
    WCHAR status[MAX_PATH], value[16];
    if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
        wsprintfW(value, L"%u", (unsigned)enemy);
        WritePrivateProfileStringW(L"online", L"host_encounter", value, status);
    }
}

static BOOL online_encounter_queue_matches(WORD enemy, WORD pending, WORD retry) {
    return (pending == 0xffff || pending == enemy) && (retry == 0xffff || retry == enemy);
}

static BYTE online_encounter_attack_mode(const OnlinePose *pose) {
    return pose->encounter && (pose->battle_flags == 0 || pose->battle_flags == ONLINE_BATTLE) &&
        pose->attack == 1;
}

static BOOL queue_guest_encounter(unsigned char *field, const OnlinePose *pose) {
    const DWORD token = pose->encounter;
    WORD enemy = (WORD)token;
    WORD pending, retry;
    DWORD event_lock;
    /* A pending field collision can be cancelled by the native host. */
    if (!(pose->battle_flags & ONLINE_BATTLE) || (token >> 16) == 0 ||
        token == online_guest_encounter ||
        !online_enemy(field, enemy) ||
        !read_process_memory(field + REVERIE_FIELD_EVENT_LOCK_OFFSET, &event_lock, sizeof(event_lock)) ||
        event_lock != 0 ||
        !read_process_memory(field + REVERIE_FIELD_ENCOUNTER_ENEMY_OFFSET, &pending, sizeof(pending)) ||
        !read_process_memory(field + REVERIE_FIELD_ENCOUNTER_RETRY_ENEMY_OFFSET, &retry, sizeof(retry)) ||
        !online_encounter_queue_matches(enemy, pending, retry)) return FALSE;
    /* Mirror the encounter mode before the stock field update consumes the queue. */
    const BYTE attack_mode = online_encounter_attack_mode(pose);
    CopyMemory(field + REVERIE_FIELD_ENCOUNTER_ATTACK_OFFSET, &attack_mode, sizeof(attack_mode));
    if (pending == 0xffff && retry == 0xffff)
        CopyMemory(field + REVERIE_FIELD_ENCOUNTER_ENEMY_OFFSET, &enemy, sizeof(enemy));
    online_guest_encounter = token;
    online_guest_queued_at = GetTickCount64();
    WCHAR status[MAX_PATH], value[16];
    if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
        wsprintfW(value, L"%u", (unsigned)enemy);
        WritePrivateProfileStringW(L"online", L"guest_encounter", value, status);
    }
    return TRUE;
}

static BOOL valid_online_battle(const OnlinePose *pose) {
    const DWORD flags = pose->battle_flags;
    if (!flags) {
        if (memcmp(pose->magic, online_story_magic, sizeof(pose->magic)) == 0)
            return !pose->encounter && pose->battle_fighter <= ONLINE_FIELD_ASSAULT &&
                online_story_event_valid(pose->battle_turn, pose->remaining_ms);
        if (memcmp(pose->magic, online_battle_end_magic, sizeof(pose->magic)) == 0)
            return !pose->encounter && valid_online_outcome(pose->remaining_ms) &&
                pose->battle_fighter <= ONLINE_FIELD_ASSAULT &&
                (pose->battle_turn >> 16) && (WORD)pose->battle_turn != 0xffff;
        if (memcmp(pose->magic, online_field_hit_magic, sizeof(pose->magic)) == 0)
            return pose->battle_fighter <= ONLINE_FIELD_ASSAULT &&
                online_field_hit_valid(pose->battle_turn, pose->remaining_ms);
        const BOOL gait_frame = memcmp(pose->magic, online_gait_magic, sizeof(pose->magic)) == 0;
        return !pose->battle_turn && !pose->remaining_ms &&
            (gait_frame ? pose->battle_fighter >= ONLINE_GAIT_IDLE && pose->battle_fighter <= ONLINE_FIELD_ASSAULT
                        : pose->battle_fighter == ONLINE_GAIT_UNKNOWN);
    }
    if (flags == (ONLINE_BATTLE | ONLINE_READY)) {
        return pose->encounter && pose->battle_turn && pose->battle_fighter < 0xffff &&
            pose->remaining_ms == 0;
    }
    if (!(flags & ONLINE_BATTLE) || (flags & ~(ONLINE_BATTLE | ONLINE_CLOCK | ONLINE_PAUSED | ONLINE_TIMEOUT)) ||
        (flags & ONLINE_PAUSED && !(flags & ONLINE_CLOCK)) ||
        (flags & ONLINE_TIMEOUT && flags & ONLINE_CLOCK) ||
        pose->remaining_ms > ONLINE_MAX_TURN_MS) return FALSE;
    if (flags & (ONLINE_CLOCK | ONLINE_TIMEOUT)) {
        return pose->encounter && pose->battle_turn && pose->battle_fighter < 0xffff &&
            (!(flags & ONLINE_TIMEOUT) || pose->remaining_ms == 0);
    }
    return !(pose->battle_turn || pose->battle_fighter || pose->remaining_ms);
}

static DWORD online_remaining_ms(const OnlinePose *pose, ULONGLONG now) {
    if (pose->battle_flags & ONLINE_PAUSED || now <= pose->time) return pose->remaining_ms;
    const ULONGLONG elapsed = (now - pose->time) / 10000;
    return elapsed >= pose->remaining_ms ? 0 : pose->remaining_ms - (DWORD)elapsed;
}

static BOOL read_online_slot_pose(OnlinePose *pose, unsigned slot, WORD peer_actor, BOOL relayed_guest) {
    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(online_input_names[slot], path)) return FALSE;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    DWORD read = 0;
    BOOL ok = ReadFile(file, pose, sizeof(*pose), &read, NULL) &&
        read == sizeof(*pose) && GetFileSize(file, NULL) == sizeof(*pose);
    CloseHandle(file);
    ULONGLONG now = online_time();
    if (!ok || pose->scene != online_scene) return FALSE;
    if (relayed_guest) {
        if (pose->actor == 0xffff || pose->actor == online_local_actor || pose->actor == online_peer_actor ||
            pose->peer != online_peer_actor || pose->battle_flags || pose->encounter ||
            pose->attack || pose->interact || pose->recall) return FALSE;
    } else if (pose->actor != peer_actor || pose->peer != online_local_actor) {
        return FALSE;
    }
    const BOOL combat_pad = is_online_pad_pose(pose);
    const float menu = pose->orientation[3];
    if (combat_pad && (!(menu >= 2.0f && menu <= 25.0f) || menu != floorf(menu) ||
        !is_turn_menu((DWORD)menu) || (pose->attack & (0xffffu ^ ONLINE_PAD_BUTTONS)) ||
        (online_host_actions ? pose->battle_flags != (ONLINE_BATTLE | ONLINE_READY)
                             : (pose->battle_flags != (ONLINE_BATTLE | ONLINE_CLOCK) &&
                                pose->battle_flags != (ONLINE_BATTLE | ONLINE_CLOCK | ONLINE_PAUSED))))) return FALSE;
    if (combat_pad) {
        for (unsigned i = 0; i < 2; ++i) {
            const float part = pose->position[i];
            if (!(part >= 0 && part <= 255) || part != floorf(part)) return FALSE;
        }
        const DWORD owner = (DWORD)pose->position[0] | ((DWORD)pose->position[1] << 8);
        if (!owner || (online_pad_has_revision(pose) && !online_pad_revision(pose)) ||
            ((pose->battle_flags & ONLINE_READY) && owner != (DWORD)pose->actor + 1) ||
            ((pose->battle_flags & ONLINE_PAUSED) && (pose->attack || pose->interact || pose->recall)))
            return FALSE;
        if (online_move_pose(pose)) {
            if (menu != 21 || (pose->battle_flags & ONLINE_READY)) return FALSE;
        } else {
            for (unsigned i = 0; i < 3; ++i) {
                const float part = pose->orientation[i];
                if (!(part >= 0 && part <= (i == 2 ? 31 : 63)) || part != floorf(part)) return FALSE;
            }
            if (online_ability_pose(pose) &&
                (menu != 23 || pose->battle_flags != (ONLINE_BATTLE | ONLINE_CLOCK) ||
                 pose->position[3] < 0 || pose->position[3] > 16777215 ||
                 pose->position[3] != floorf(pose->position[3]) || (DWORD)pose->position[3] >> 8 == 65535)) return FALSE;
            const float kind = online_ability_pose(pose) ? online_target_action_kind(pose) : pose->position[3];
            if (online_ability_pose(pose) && !(kind >= 20 && kind <= 23) && kind != 30 && kind < 128) return FALSE;
            if (!(kind >= 0 && kind <= 255) || kind != floorf(kind)) return FALSE;
            const DWORD target = (DWORD)pose->orientation[0] | ((DWORD)pose->orientation[1] << 6) |
                                 ((DWORD)pose->orientation[2] << 12);
            if (target == 65536 || (online_ground_pose(pose) && target) ||
                (!target && kind && !online_ground_pose(pose)) ||
                ((pose->battle_flags & (ONLINE_READY | ONLINE_PAUSED)) && target))
                return FALSE;
        }
    }
    return (combat_pad || memcmp(pose->magic, online_magic, sizeof(online_magic)) == 0 ||
        (online_guest_actions && !relayed_guest && !pose->battle_flags &&
         (memcmp(pose->magic, online_field_hit_magic, sizeof(pose->magic)) == 0 ||
          memcmp(pose->magic, online_story_magic, sizeof(pose->magic)) == 0 ||
          memcmp(pose->magic, online_battle_end_magic, sizeof(pose->magic)) == 0)) ||
        (!pose->battle_flags && memcmp(pose->magic, online_gait_magic, sizeof(online_gait_magic)) == 0)) &&
        (!pose->encounter || ((online_guest_actions ||
          ((pose->battle_flags == ONLINE_BATTLE || pose->battle_flags == (ONLINE_BATTLE | ONLINE_READY)) &&
           pose->encounter == online_encounter_token)) && (pose->encounter >> 16) != 0 &&
          (WORD)pose->encounter != 0xffff)) && pose->time <= now &&
        now - pose->time <= 5000000 && valid_online_pose(pose) && valid_online_battle(pose) &&
        (online_guest_actions ? !(pose->battle_flags & ONLINE_READY) :
         (!pose->battle_flags || pose->battle_flags == ONLINE_BATTLE ||
          pose->battle_flags == (ONLINE_BATTLE | ONLINE_READY)));
}

static BOOL read_online_pose(OnlinePose *pose) {
    return read_online_slot_pose(pose, 0, online_peer_actor, FALSE);
}

static void choose_online_leader(unsigned char *field, unsigned char *leader,
                                 void *controller, const unsigned char *base) {
    typedef BYTE (*ChangeLeaderFn)(void *, DWORD, WORD);
    WORD current, party[4];
    if (online_leader_attempted || !field_battle_clear(field) ||
        !field_steering_allowed(field, controller) ||
        !read_process_memory(leader + REVERIE_CHARACTER_ID_OFFSET, &current, sizeof(current)) ||
        current == online_local_actor ||
        !find_loaded_companion(field, leader, base, online_local_actor)) return;

    const DWORD count = read_ordered_party(field, party);
    for (DWORD i = 0; i < count; ++i) {
        if (party[i] == online_local_actor) {
            /* The same entry point as the game's free-field leader switch. */
            online_leader_attempted = TRUE;
            ((ChangeLeaderFn)(base + REVERIE_FIELD_CHANGE_LEADER_RVA))(field, 1, online_local_actor);
            return;
        }
    }
}

static void sample_online_actions(void) {
    XINPUT_STATE pad = {0};
    WCHAR path[MAX_PATH];
    BOOL connected = get_physical_state(0, &pad, get_test_input_path(path) ? path : NULL) == ERROR_SUCCESS;
    if (consume_press(connected && (pad.gamepad.buttons & REVERIE_FIELD_ATTACK_BUTTON),
                      &online_attack_down)) ++online_attack_seq;
    if (consume_press(connected && (pad.gamepad.buttons & REVERIE_FIELD_INTERACT_BUTTON),
                      &online_interact_down)) ++online_interact_seq;
    const BOOL recall = consume_press(connected && pad_value(&pad.gamepad, PAD_LB) >= 30,
                                      &online_recall_down);
    if (companion_recall_pressed(GetTickCount()) || recall) ++online_recall_seq;
}

static void queue_online_actions(OnlineGuestActions *guest, const OnlinePose *pose, ULONGLONG now) {
    if (now >= guest->attack_until) guest->attack = 0;
    const DWORD attack_delta = pose->attack - guest->seen_attack;
    if (!guest->baselined || (LONG)attack_delta > 0) {
        guest->seen_attack = pose->attack;
        if (guest->baselined) {
            /* At most the initial press and one combo press. */
            guest->attack = guest->attack || attack_delta >= 2 ? 2 : 1;
            guest->attack_until = now + 300;
        }
    }
    if (guest->baselined) {
        if (pose->interact != guest->seen_interact) {
            guest->interact = TRUE;
            guest->interact_until = now + 300;
        }
        guest->recall |= pose->recall != guest->seen_recall;
    }
    guest->seen_interact = pose->interact;
    guest->seen_recall = pose->recall;
    guest->baselined = TRUE;
}

static BOOL take_online_interaction(OnlineGuestActions *guest, ULONGLONG now) {
    return take_online_action(&guest->interact) && now < guest->interact_until;
}

static void reset_guest_input(OnlineGuestActions *guest) {
    const DWORD recall_ack = guest->recall_ack;
    *guest = (OnlineGuestActions){.recall_ack = recall_ack};
}

typedef struct OnlineMotion {
    unsigned char *field;
    unsigned char *actor;
    OnlinePose from, target;
    ULONGLONG started, received, moving_until;
    DWORD duration_ms;
} OnlineMotion;

enum {
    ONLINE_FIELD_SNAPSHOT_MS = 33,
    ONLINE_MOTION_MIN_MS = ONLINE_FIELD_SNAPSHOT_MS,
    ONLINE_MOTION_MAX_MS = 120,
    ONLINE_MOTION_RESET_MS = 250,
    ONLINE_MOTION_EXPIRE_MS = 500
};

static OnlineMotion online_motion;
static OnlineMotion online_extra_motion[ARRAYSIZE(online_extra_actors)];
static ULONGLONG online_extra_next_update;

static float online_distance_squared(const OnlinePose *first, const OnlinePose *second) {
    float x = second->position[0] - first->position[0];
    float y = second->position[1] - first->position[1];
    float z = second->position[2] - first->position[2];
    return x * x + y * y + z * z;
}

static OnlinePose interpolate_online_pose(const OnlineMotion *motion, ULONGLONG now) {
    OnlinePose pose = motion->target;
    if (motion->duration_ms == 0 || now >= motion->started + motion->duration_ms) return pose;
    if (now <= motion->started) return motion->from;
    const float progress = (float)(now - motion->started) / motion->duration_ms;
    for (unsigned i = 0; i < 4; ++i) {
        pose.position[i] = motion->from.position[i] +
            (motion->target.position[i] - motion->from.position[i]) * progress;
        const float turn = remainderf(motion->target.orientation[i] - motion->from.orientation[i],
                                     6.283185307f);
        pose.orientation[i] = motion->from.orientation[i] + turn * progress;
    }
    return pose;
}

static void accept_online_motion(OnlineMotion *motion, unsigned char *field, unsigned char *actor,
                                 const OnlinePose *incoming, ULONGLONG now) {
    const BOOL same_actor = motion->field == field && motion->actor == actor &&
        motion->target.time && motion->target.scene == incoming->scene &&
        motion->target.actor == incoming->actor && motion->target.peer == incoming->peer;
    if (same_actor && incoming->time <= motion->target.time) return;

    const ULONGLONG gap = now - motion->received;
    const float distance = online_distance_squared(&motion->target, incoming);
    if (same_actor && gap < ONLINE_MOTION_RESET_MS && distance <= 16.0f) {
        if (memcmp(motion->target.position, incoming->position, sizeof(incoming->position)) != 0 ||
            memcmp(motion->target.orientation, incoming->orientation, sizeof(incoming->orientation)) != 0) {
            motion->from = interpolate_online_pose(motion, now);
            motion->started = now;
            motion->duration_ms = gap < ONLINE_MOTION_MIN_MS ? ONLINE_MOTION_MIN_MS :
                gap > ONLINE_MOTION_MAX_MS ? ONLINE_MOTION_MAX_MS : (DWORD)gap;
        }
        if (distance > 0.0009f) motion->moving_until = now + 130;
    } else {
        /* A new actor, a teleport or a long gap invalidates the old trajectory. */
        motion->from = *incoming;
        motion->started = now;
        motion->duration_ms = 0;
        motion->moving_until = 0;
    }
    motion->field = field;
    motion->actor = actor;
    motion->target = *incoming;
    motion->received = now;
}

static BOOL online_motion_current(const OnlineMotion *motion, const void *field,
                                  const void *actor, ULONGLONG now) {
    return motion->field == field && motion->actor == actor && motion->target.time &&
        now - motion->received < ONLINE_MOTION_EXPIRE_MS;
}

static void reset_online_actions(void) {
    online_ack_baselined = FALSE;
    reset_guest_input(&online_guest_actions_by_slot[0]);
    ZeroMemory(&online_motion, sizeof(online_motion));
}

static BOOL bind_online_map(unsigned char *field, DWORD scene) {
    if (online_map == field && online_scene == scene) return scene != 0;

    online_map = field;
    online_scene = scene;
    online_leader_attempted = FALSE;
    online_next_update = 0;
    online_primary_last_seen = 0;
    online_completed_encounter = 0;
    online_completed_outcome = online_pending_outcome = ONLINE_OUTCOME_UNKNOWN;
    online_completion_sent_at = 0;
    online_guest_completed_encounter = 0;
    online_guest_completed_outcome = ONLINE_OUTCOME_UNKNOWN;
    online_guest_battle_contact_at = 0;
    online_story_seen = online_story_seen_bits = 0;
    ZeroMemory(online_story_cursor, sizeof(online_story_cursor));
    ZeroMemory(online_story_next, sizeof(online_story_next));
    online_guest_result_battle = NULL;
    online_guest_escape_battle = NULL;
    online_guest_escape_until = 0;
    ZeroMemory(online_sent_completion, sizeof(online_sent_completion));
    online_completion_until = 0;
    ZeroMemory(online_field_hits, sizeof(online_field_hits));
    ZeroMemory(online_applied_hits, sizeof(online_applied_hits));
    reset_online_actions();
    for (unsigned i = 1; i < ARRAYSIZE(online_guest_actions_by_slot); ++i)
        reset_guest_input(&online_guest_actions_by_slot[i]);
    ZeroMemory(online_extra_motion, sizeof(online_extra_motion));
    online_extra_next_update = 0;
    bind_companion_input(NULL, NULL);
    online_attack_down = online_interact_down = online_recall_down = FALSE;
    online_host_pose = (OnlinePose){0};
    online_local_pose = (OnlinePose){0};
    online_host_in_battle = FALSE;
    online_encounter_token = online_guest_encounter = online_guest_active_encounter = 0;
    online_battle_inventory_serial = 0;
    online_opening_closed_encounter = online_opening_applied_encounter = 0;
    online_battle_readiness = (OnlineBattleReadiness){0};
    online_guest_queued_at = online_encounter_until = online_timeout_until = 0;
    online_last_pending = 0xffff;
    WCHAR outgoing[MAX_PATH];
    for (unsigned slot = 0; slot < ARRAYSIZE(online_output_names); ++slot) {
        if (slot && online_extra_actors[slot - 1] == 0xffff) continue;
        if (get_adjacent_path(online_output_names[slot], outgoing)) DeleteFileW(outgoing);
    }
    return scene != 0;
}

static unsigned char *exchange_online_pose(unsigned char *field, unsigned char *leader,
                                            void *controller, const unsigned char *base,
                                            OnlinePose *incoming) {
    if (!field_battle_clear(field) || !field_steering_allowed(field, controller)) {
        reset_online_actions();
        report_online_status(ONLINE_WAITING_FIELD);
        return NULL;
    }
    online_guest_result_battle = NULL;
    if (online_guest_actions && online_guest_active_encounter) {
        online_guest_active_encounter = 0;
        online_guest_queued_at = 0;
    }
    WORD local_id;
    if (!read_process_memory(leader + REVERIE_CHARACTER_ID_OFFSET, &local_id, sizeof(local_id)) ||
        local_id != online_local_actor) {
        reset_online_actions();
        report_online_status(ONLINE_WAITING_LEADER);
        return NULL;
    }
    if (online_guest_actions) sample_online_actions();
    if (GetTickCount64() < online_next_update) return NULL;
    online_next_update = GetTickCount64() + ONLINE_FIELD_SNAPSHOT_MS;
    if (online_guest_actions) exchange_online_progress(field, base, NULL);
    if (online_host_actions) flush_online_progress();

    OnlinePose outgoing = {.time = online_time(), .scene = online_scene, .actor = local_id,
                           .peer = online_peer_actor, .attack = online_attack_seq,
                           .interact = online_interact_seq,
                           .recall = online_host_actions ? online_guest_actions_by_slot[0].recall_ack
                                                         : online_recall_seq};
    CopyMemory(outgoing.magic, online_magic, sizeof(online_magic));
    if (read_process_memory(leader + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                            outgoing.position, sizeof(outgoing.position)) &&
        read_process_memory(leader + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET,
                            outgoing.orientation, sizeof(outgoing.orientation)) &&
        valid_online_pose(&outgoing)) {
        online_local_pose = outgoing;
        if (online_host_actions) {
            if (online_host_in_battle) {
                online_host_in_battle = FALSE;
                online_completed_encounter = online_encounter_token;
                online_completed_outcome = online_pending_outcome;
                online_pending_outcome = ONLINE_OUTCOME_UNKNOWN;
                online_completion_until = GetTickCount64() + 5000;
                ZeroMemory(online_sent_completion, sizeof(online_sent_completion));
                online_encounter_until = online_timeout_until = 0;
                online_encounter_token = 0;
                online_last_pending = 0xffff;
            }
            online_host_pose = outgoing;
            if (GetTickCount64() < online_encounter_until) {
                outgoing.encounter = online_encounter_token;
                outgoing.attack = online_encounter_from_attack;
            }
        }
        const DWORD gait = sample_online_field_clip(leader);
        if (gait != ONLINE_GAIT_UNKNOWN) {
            CopyMemory(outgoing.magic, online_gait_magic, sizeof(online_gait_magic));
            outgoing.battle_fighter = gait;
        }
        if (online_host_actions) attach_online_field_event(&outgoing, GetTickCount64(), 0);
        write_online_pose(&outgoing);
    }
    if (!read_online_pose(incoming)) {
        reset_online_actions();
        report_online_status(ONLINE_WAITING_SNAPSHOT);
        return NULL;
    }
    online_primary_last_seen = GetTickCount64();
    if (online_guest_actions) {
        accept_online_completion(incoming, online_guest_encounter);
        apply_online_story_marker(field, base, incoming);
        apply_online_field_hit(field, base, incoming);
    }
    if (online_guest_actions && incoming->encounter &&
        incoming->encounter != online_guest_encounter &&
        queue_guest_encounter(field, incoming)) return NULL;
    if (incoming->battle_flags) {
        reset_online_actions();
        return NULL;
    }
    unsigned char *peer = find_loaded_companion(field, leader, base, online_peer_actor);
    if (!peer) {
        reset_online_actions();
        report_online_status(ONLINE_WAITING_PEER);
    }
    return peer;
}

static void render_online_motion(unsigned char *field, const unsigned char *base,
                                 const WCHAR *config, const OnlineMotion *motion,
                                 ULONGLONG hold_until) {
    unsigned char *peer = field_spawn_actor;
    DWORD flags;
    if (field != field_spawn_map || !peer || companion_attacking_actor == peer ||
        !read_process_memory(peer + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) ||
        !field_companion_is_active(flags) || (flags & REVERIE_ACTOR_TRANSITION_FLAG)) return;
    const ULONGLONG now = GetTickCount64();
    const BOOL valid = online_motion_current(motion, field, peer, now) && now >= hold_until;
    if (valid) {
        const OnlinePose pose = interpolate_online_pose(motion, now);
        _Alignas(16) float position[4], orientation[4];
        CopyMemory(position, pose.position, sizeof(position));
        CopyMemory(orientation, pose.orientation, sizeof(orientation));
        ((SetActorVectorFn)(base + REVERIE_FIELD_ACTOR_SET_ORIENTATION_RVA))(peer, orientation);
        ((SetActorVectorFn)(base + REVERIE_FIELD_ACTOR_SET_POSITION_RVA))(peer, position);
        report_online_status(ONLINE_RECEIVING);
    }
    if (GetPrivateProfileIntW(L"field", L"companion_animation", 1, config) != 0) {
        const DWORD gait = valid ? motion->target.battle_fighter : ONLINE_GAIT_IDLE;
        if (online_clip_is_attack(gait) && online_guest_actions) {
            play_online_attack_clip(base, peer, gait);
            return;
        }
        FieldCompanionState *slot = &field_companions[field_companion_index];
        slot->slot_online_visual_actor = NULL;
        slot->slot_online_visual_clip = ONLINE_GAIT_UNKNOWN;
        const BOOL moving = gait == ONLINE_GAIT_UNKNOWN ? now < motion->moving_until
                                                       : gait >= ONLINE_GAIT_WALK && gait <= ONLINE_GAIT_DASH;
        update_field_animation(base, field, peer, moving,
            moving && gait >= ONLINE_GAIT_RUN, gait == ONLINE_GAIT_DASH);
    }
}

static void release_companion(unsigned char *field) {
    field_companions[field_companion_index].slot_online_visual_actor = NULL;
    field_companions[field_companion_index].slot_online_visual_clip = ONLINE_GAIT_UNKNOWN;
    unsigned char *actor = field == activated_field ? activated_companion : field_spawn_actor;
    void *leader, *vtable;
    DWORD flags;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    if (field && field == field_spawn_map) {
        MinimapMarkerTemplate marker;
        if (find_companion_minimap_template(field, 0, 0, &marker) != MINIMAP_MARKER_MISSING &&
            marker.entry != NULL) {
            const WORD no_character = 0xffff;
            CopyMemory(marker.entry + 0x10, &no_character, sizeof(no_character));
        }
    }
    if (field != NULL && (field == field_spawn_map || field == activated_field) && actor != NULL &&
        field_contains_actor(field, actor) &&
        read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader) && leader != actor &&
        read_pointer(actor, &vtable) && vtable == base + REVERIE_FIELD_ACTOR_VTABLE_RVA &&
        read_process_memory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) &&
        field_companion_is_active(flags) && (flags & REVERIE_ACTOR_TRANSITION_FLAG) == 0) {
        if (companion_attacking_actor == actor) stop_companion_attack(base, actor);
        _Alignas(16) const float stopped[4] = {0};
        ((SetActorMovementFn)(base + REVERIE_FIELD_ACTOR_SET_MOVEMENT_RVA))(actor, stopped, 0.0f);
        if (field == activated_field && actor == activated_companion) {
            ((SetActorVectorFn)(base + REVERIE_FIELD_ACTOR_SET_ORIENTATION_RVA))(actor, parked_orientation);
            ((SetActorVectorFn)(base + REVERIE_FIELD_ACTOR_SET_POSITION_RVA))(actor, parked_position);
            flags = REVERIE_COMPANION_INACTIVE_FLAGS;
            CopyMemory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags));
        } else {
            update_field_animation(base, field, actor, FALSE, FALSE, FALSE);
        }
    }
    activated_field = NULL;
    activated_companion = NULL;
    bind_companion_input(NULL, NULL);
    field_spawn_map = NULL;
    field_spawn_actor = NULL;
    if (actor != NULL && companion_interaction_actor == actor) {
        companion_interaction_map = NULL;
        companion_interaction_actor = NULL;
        companion_interaction_until = 0;
    }
    if (field_companion_index == 0) InterlockedExchange(&field_move_active, 0);
}

/* Release a lower-priority assignment before handing its actor to another pad. */
static void reclaim_field_actor(unsigned char *field, unsigned char *actor) {
    if (!actor) return;
    const unsigned owner = field_companion_index;
    for (unsigned i = owner + 1; i < ARRAYSIZE(field_companions); ++i) {
        FieldCompanionState *slot = &field_companions[i];
        if ((slot->slot_field_spawn_map == field && slot->slot_field_spawn_actor == actor) ||
            (slot->slot_activated_field == field && slot->slot_activated_companion == actor)) {
            field_companion_index = i;
            release_companion(field);
            *slot = (FieldCompanionState){0};
        }
    }
    field_companion_index = owner;
}

static CompanionCameraRequest companion_camera_request;
static SRWLOCK companion_camera_lock = SRWLOCK_INIT;
static BOOL companion_inset_enabled, companion_scene_hook_installed;

/* The field update publishes the requested view to the render thread. */
static CompanionCameraRequest update_companion_camera_request(unsigned char *field, BOOL allowed,
                                                               const WCHAR *config, float delta) {
    static CompanionCameraInput input;
    static CompanionCameraOrbit orbits[COMPANION_CAMERA_COUNT];
    static const void *orbit_actors[COMPANION_CAMERA_COUNT];
    static const void *orbit_field;
    static unsigned orbit_mode;
    LocalSettings options = {0};
    configured_local_settings(&options);
    allowed = allowed && companion_scene_hook_installed &&
        (options.camera ? options.camera == 2 : companion_inset_enabled);
    if (field != orbit_field || options.camera_angle != orbit_mode) {
        ZeroMemory(orbits, sizeof(orbits));
        ZeroMemory(orbit_actors, sizeof(orbit_actors));
        orbit_field = field;
        orbit_mode = options.camera_angle;
    }
    SHORT stick_x[COMPANION_CAMERA_COUNT] = {0}, stick_y[COMPANION_CAMERA_COUNT] = {0};
    static int last_owner = COMPANION_CAMERA_NO_OWNER;
    static const void *last_actor;
    unsigned held = 0, available = 0;
    int owner = COMPANION_CAMERA_NO_OWNER;
    const void *actor = NULL;
    CompanionCameraView view = {0};
    float position[3] = {0};
    float yaw = 0.0f;
    if (allowed) {
        for (unsigned i = 0; i < COMPANION_CAMERA_COUNT; ++i) {
            const DWORD port = field_companion_pad(i);
            const FieldCompanionState *slot = &field_companions[i];
            XINPUT_STATE pad;
            if (port >= 4 || get_physical_state(port, &pad, NULL) != ERROR_SUCCESS) continue;
            const PadLayout layout = pad_layout_for_port(port);
            const unsigned threshold = (input.held & (1u << i)) ? 24 : 36;
            if (pad_value(&pad.gamepad, pad_source(&layout, PAD_FIELD_CAMERA, PAD_RT)) >= threshold)
                held |= 1u << i;
            pad_remap_sticks(&layout, &pad.gamepad);
            stick_x[i] = pad.gamepad.thumb_rx;
            stick_y[i] = pad.gamepad.thumb_ry;
            unsigned char *member = slot->slot_field_spawn_actor;
            DWORD flags;
            if (slot->slot_field_spawn_map == field && field_contains_actor(field, member) &&
                read_process_memory(member + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) &&
                field_companion_is_active(flags) && !(flags & REVERIE_ACTOR_TRANSITION_FLAG))
                available |= 1u << i;
        }
        owner = companion_camera_owner(&input, held, available);
    } else {
        input = (CompanionCameraInput){0};
    }
    if (owner != COMPANION_CAMERA_NO_OWNER) {
        actor = field_companions[owner].slot_field_spawn_actor;
        const unsigned char *member = actor;
        float orientation[2], offset[3];
        float aim_height = 0.0f, leader_y, aim[3], eye[3];
        const unsigned char *leader;
        if (read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, (void **)&leader) && leader &&
            read_process_memory(leader + REVERIE_FIELD_ACTOR_POSITION_OFFSET + sizeof(float),
                                &leader_y, sizeof(leader_y)) &&
            read_process_memory(field + 0xa00, aim, sizeof(aim)))
            aim_height = aim[1] - leader_y;
        if (!read_process_memory(member + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position)) ||
            !read_process_memory(member + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, orientation, sizeof(orientation)) ||
            !read_process_memory(field + REVERIE_FIELD_CAMERA_VECTOR_OFFSET, offset, sizeof(offset))) {
            owner = COMPANION_CAMERA_NO_OWNER;
            actor = NULL;
        } else {
            yaw = orientation[1];
            if (options.camera_angle == 0) {
                if (aim_height >= 1.25f && aim_height <= 2.5f &&
                    read_process_memory(field + 0xa10, eye, sizeof(eye))) {
                    float native_offset[3] = {eye[0] - aim[0], eye[1] - aim[1], eye[2] - aim[2]};
                    const float length = hypotf(hypotf(native_offset[0], native_offset[2]), native_offset[1]);
                    if (length > 0.1f && length < 30.0f)
                        CopyMemory(offset, native_offset, sizeof(offset));
                }
                yaw = atan2f(-offset[0], -offset[2]);
            }
            if (orbit_actors[owner] != actor) {
                orbits[owner] = (CompanionCameraOrbit){0};
                orbit_actors[owner] = actor;
            }
            /* Keep the inset's heading fixed as either actor turns, so stick input cannot steer its own basis. */
            companion_camera_anchor(&orbits[owner], yaw, offset);
            companion_camera_orbit(&orbits[owner], stick_x[owner], stick_y[owner], delta, &yaw, offset);
            if (!companion_camera_view(&view, position, yaw, offset, aim_height)) {
                owner = COMPANION_CAMERA_NO_OWNER;
                actor = NULL;
            }
        }
    }
    const CompanionCameraRequest request = {
        .field = actor ? field : NULL, .actor = actor, .view = view,
        .actor_position = {position[0], position[1], position[2]}, .updated = GetTickCount64()
    };
    AcquireSRWLockExclusive(&companion_camera_lock);
    companion_camera_request = request;
    ReleaseSRWLockExclusive(&companion_camera_lock);
    if ((owner != last_owner || actor != last_actor) &&
        GetPrivateProfileIntW(L"field", L"camera_diagnostics", 0, config) == 1) {
        WCHAR status[MAX_PATH], player[8];
        if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
            wsprintfW(player, L"%d", owner == COMPANION_CAMERA_NO_OWNER ? 0 : owner + 2);
            WritePrivateProfileStringW(L"camera", L"requested_player", player, status);
            WCHAR pose[128] = L"";
            if (owner != COMPANION_CAMERA_NO_OWNER)
                swprintf(pose, ARRAYSIZE(pose), L"%.3g %.3g %.3g / %.3g %.3g %.3g",
                         view.eye[0], view.eye[1], view.eye[2], view.target[0], view.target[1], view.target[2]);
            WritePrivateProfileStringW(L"camera", L"view_on_selection", pose, status);
        }
    }
    last_owner = owner;
    last_actor = actor;
    return request;
}

static void update_online_extra_guests(void *controller, float delta_seconds, unsigned char *field,
                                       unsigned char *leader, const unsigned char *base,
                                       const WCHAR *config) {
    if (!online_guest_actions &&
        (!online_host_actions || (online_extra_actors[0] == 0xffff && online_extra_actors[1] == 0xffff)))
        return;
    WORD leader_id;
    if (!read_process_memory(leader + REVERIE_CHARACTER_ID_OFFSET, &leader_id, sizeof(leader_id)) ||
        leader_id != online_local_actor) return;

    const ULONGLONG now = GetTickCount64();
    OnlinePose outgoing = {.time = online_time(), .scene = online_scene, .actor = leader_id};
    const BOOL exchange = now >= online_extra_next_update &&
        (online_guest_actions || (read_process_memory(leader + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                            outgoing.position, sizeof(outgoing.position)) &&
        read_process_memory(leader + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET,
                            outgoing.orientation, sizeof(outgoing.orientation)) && valid_online_pose(&outgoing)));
    if (exchange) {
        online_extra_next_update = now + ONLINE_FIELD_SNAPSHOT_MS;
        if (online_host_actions) {
            outgoing.battle_fighter = sample_online_field_clip(leader);
            CopyMemory(outgoing.magic, outgoing.battle_fighter ? online_gait_magic : online_magic,
                       sizeof(outgoing.magic));
        }
    }
    for (unsigned i = 0; i < ARRAYSIZE(online_extra_actors); ++i) {
        const WORD peer = online_extra_actors[i];
        if (online_host_actions && peer == 0xffff) continue;
        field_companion_index = i + 1;
        OnlineMotion *motion = &online_extra_motion[i];
        OnlineGuestActions *guest = &online_guest_actions_by_slot[i + 1];
        if (exchange) {
            OnlinePose incoming;
            if (online_host_actions) {
                outgoing.peer = peer;
                outgoing.recall = guest->recall_ack;
                if (now < online_encounter_until) {
                    outgoing.encounter = online_encounter_token;
                    outgoing.attack = online_encounter_from_attack;
                }
                OnlinePose slot_pose = outgoing;
                attach_online_field_event(&slot_pose, now, i + 1);
                write_online_slot_pose(&slot_pose, i + 1);
            }
            if (read_online_slot_pose(&incoming, i + 1, peer, online_guest_actions) && !incoming.battle_flags) {
                unsigned char *actor = find_loaded_companion(field, leader, base, incoming.actor);
                if (actor) {
                    if (field_spawn_map == field && field_spawn_actor && field_spawn_actor != actor)
                        release_companion(field);
                    probe_field_spawn(controller, field, leader, actor, TRUE);
                    if (field_spawn_map == field && field_spawn_actor == actor) {
                        accept_online_motion(motion, field, actor, &incoming, now);
                        if (online_host_actions) queue_online_actions(guest, &incoming, now);
                        ensure_companion_minimap_marker(base, field, leader, actor, config);
                    }
                }
            }
        }
        if (online_motion_current(motion, field, field_spawn_actor, now)) {
            render_online_motion(field, base, config, motion, guest->hold_until);
            if (online_host_actions) {
                update_companion_field(controller, delta_seconds, field, leader,
                                       field_spawn_actor, TRUE, config, TRUE, FALSE, NULL);
                check_companion_encounter(controller);
            }
        } else if (field_spawn_map == field && field_spawn_actor) {
            release_companion(field);
            ZeroMemory(motion, sizeof(*motion));
            reset_guest_input(guest);
        }
        if (current_field_map() != field || !field_battle_clear(field)) break;
    }
    field_companion_index = 0;
}

static void field_update_hook_mode0(void *controller, float delta_seconds) {
    unsigned char *field = current_field_map();
    if (!coop_is_enabled()) {
        WCHAR config[MAX_PATH];
        if (local_build && get_adjacent_path(L"reverie_coop.ini", config))
            update_companion_camera_request(NULL, FALSE, config, 0.0f);
        if (field != NULL && controller == field + REVERIE_FIELD_CONTROLLER_OFFSET) {
            for (field_companion_index = 0; field_companion_index < ARRAYSIZE(field_companions);
                 ++field_companion_index) {
                if (field_spawn_actor || activated_companion) release_companion(field);
            }
            field_companion_index = 0;
        }
        if (online_field_enabled) reset_online_actions();
        original_field_update_mode0(controller, delta_seconds);
        return;
    }
    if (online_guest_actions) maintain_online_guest_ack(GetTickCount64());
    if (field != activated_field) {
        activated_field = NULL;
        activated_companion = NULL;
    }
    if (online_host_actions && field && field == online_map && online_scene &&
        read_online_scene(field) == online_scene) {
        capture_online_encounter(field);
        publish_online_encounter();
    }
    WCHAR path[MAX_PATH], config[MAX_PATH];
    if (InterlockedCompareExchange(&field_mode0_seen, 1, 0) == 0 &&
        get_adjacent_path(L"reverie_coop_status.ini", path)) {
        WritePrivateProfileStringW(L"field", L"mode0_invoked", L"1", path);
    }
    original_field_update_mode0(controller, delta_seconds);
    field = current_field_map();
    unsigned char *leader = NULL, *companion = NULL;
    BOOL ordered = FALSE;
    if (field != NULL && controller == field + REVERIE_FIELD_CONTROLLER_OFFSET &&
        get_adjacent_path(L"reverie_coop.ini", config) &&
        read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, (void **)&leader) &&
        field_contains_actor(field, leader)) {
        ordered = GetPrivateProfileIntW(L"field", L"ordered_coop", 0, config) == 1;
        const unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
        if (online_field_enabled) {
            if (!bind_online_map(field, read_online_scene(field))) {
                report_online_status(ONLINE_WAITING_MAP_NAME);
                return;
            }
            choose_online_leader(field, leader, controller, base);
            if (!read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, (void **)&leader) ||
                !field_contains_actor(field, leader)) return;
            OnlinePose incoming;
            OnlineGuestActions *guest = &online_guest_actions_by_slot[0];
            companion = exchange_online_pose(field, leader, controller, base, &incoming);
            if (companion) {
                probe_field_spawn(controller, field, leader, companion, TRUE);
                const ULONGLONG now = GetTickCount64();
                if (now >= guest->hold_until && companion_attacking_actor != companion) {
                    accept_online_motion(&online_motion, field, companion, &incoming, now);
                } else {
                    ZeroMemory(&online_motion, sizeof(online_motion));
                }
            }
            const BOOL may_render = field_battle_clear(field) &&
                field_steering_allowed(field, controller);
            if (may_render && field_spawn_map == field && field_spawn_actor &&
                GetTickCount64() - online_primary_last_seen >= ONLINE_MOTION_EXPIRE_MS) {
                release_companion(field);
            } else if (may_render) {
                render_online_motion(field, base, config, &online_motion, guest->hold_until);
            }
            if (companion) {
                if (online_host_actions) {
                    queue_online_actions(guest, &incoming, GetTickCount64());
                    update_companion_field(controller, delta_seconds, field, leader,
                                           companion, TRUE, config, TRUE,
                                           companion_recall_pressed(GetTickCount()), NULL);
                } else if (online_guest_actions) {
                    if (online_ack_baselined && incoming.recall != online_seen_ack &&
                        field_spawn_map == field && field_spawn_actor == companion) {
                        recall_companion(base, companion, leader);
                    }
                    online_seen_ack = incoming.recall;
                    online_ack_baselined = TRUE;
                }
            }
            if (may_render && online_host_actions &&
                online_motion_current(&online_motion, field, field_spawn_actor, GetTickCount64())) {
                check_companion_encounter(controller);
            }
            if (may_render && current_field_map() == field && field_battle_clear(field))
                update_online_extra_guests(controller, delta_seconds, field, leader, base, config);
            return;
        }
        if (ordered || GetPrivateProfileIntW(L"field", L"probe_spawn_mode0", 0, config) == 1) {
            companion = find_field_companion(field, leader, base, ordered);
            LocalSettings settings;
            if (configured_local_settings(&settings) && companion && field_spawn_map == field &&
                field_spawn_actor != companion && field_battle_clear(field) &&
                field_steering_allowed(field, controller)) {
                release_companion(field);
                next_field_spawn_attempt = 0;
            }
        }
    }
    if (companion == NULL && field_spawn_map != NULL) {
        field_spawn_map = NULL;
        field_spawn_actor = NULL;
        field_animated_actor = NULL;
    }
    if (local_build && companion && field_battle_clear(field) && field_steering_allowed(field, controller))
        reclaim_field_actor(field, companion);
    probe_field_spawn(controller, field, leader, companion, ordered);
    CompanionCameraRequest camera = {0};
    if (local_build && field && leader && current_field_map() == field)
        camera = update_companion_camera_request(field, ordered && field_battle_clear(field) &&
            field_steering_allowed(field, controller) && foreground_game_thread() != 0, config, delta_seconds);
    /* Read the keyboard edge once so every local companion receives it. */
    const BOOL keyboard_recall = companion_recall_pressed(GetTickCount());
    update_companion_field(controller, delta_seconds, field, leader, companion,
                           ordered, config, FALSE, keyboard_recall, &camera);
    check_companion_encounter(controller);
    if (local_build && ordered && field && leader && current_field_map() == field) {
        for (field_companion_index = 1; field_companion_index < ARRAYSIZE(field_companions);
             ++field_companion_index) {
            if (current_field_map() != field) break;
            if (field_spawn_map != field && activated_field != field)
                field_companions[field_companion_index] = (FieldCompanionState){0};
            unsigned char *actor = field_companion_pad(field_companion_index) < 4
                ? find_field_companion(field, leader, (const unsigned char *)GetModuleHandleW(NULL), TRUE)
                : NULL;
            if (field_spawn_actor && field_spawn_actor != actor) {
                if (!field_battle_clear(field) || !field_steering_allowed(field, controller)) continue;
                release_companion(field);
                next_field_spawn_attempt = 0;
            }
            if (!actor || current_field_map() != field) continue;
            if (field_battle_clear(field) && field_steering_allowed(field, controller))
                reclaim_field_actor(field, actor);
            probe_field_spawn(controller, field, leader, actor, TRUE);
            update_companion_field(controller, delta_seconds, field, leader, actor,
                                   TRUE, config, FALSE, keyboard_recall, &camera);
            check_companion_encounter(controller);
        }
        field_companion_index = 0;
    }
}

static BYTE field_encounter_contact_hook(void *map, void *first, void *second) {
    unsigned char *field = (unsigned char *)map;
    void *player;
    if (field == NULL || first == NULL || second == NULL ||
        !read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &player)) {
        return 0;
    }

    BYTE first_kind, second_kind;
    void *companion = NULL;
    if (read_process_memory((const unsigned char *)first + REVERIE_FIELD_ACTOR_KIND_OFFSET,
                            &first_kind, sizeof(first_kind)) &&
        read_process_memory((const unsigned char *)second + REVERIE_FIELD_ACTOR_KIND_OFFSET,
                            &second_kind, sizeof(second_kind))) {
        if (first_kind == REVERIE_FIELD_ENEMY_ACTOR_KIND && field_companion_for(field, second))
            companion = second;
        else if (second_kind == REVERIE_FIELD_ENEMY_ACTOR_KIND && field_companion_for(field, first))
            companion = first;
    }
    BOOL use_companion = (!online_field_enabled || online_host_actions) && coop_is_enabled() && companion != NULL && (first == companion || second == companion) &&
        first != player && second != player &&
        field == current_field_map() &&
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) == 0;
    if (use_companion) {
        BYTE mode;
        DWORD flags;
        use_companion = read_process_memory(field + REVERIE_FIELD_MODE_OFFSET, &mode, sizeof(mode)) &&
            mode == 0 && read_process_memory(
                (unsigned char *)companion + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)
            ) && field_companion_is_active(flags);
    }
    if (online_guest_actions && field == online_map && online_primary_last_seen &&
        GetTickCount64() - online_primary_last_seen < ONLINE_MOTION_EXPIRE_MS && coop_is_enabled() &&
        (first == player || second == player) && read_online_scene(field) == online_scene) return FALSE;
    BYTE contact = original_encounter_contact(map, first, second, use_companion ? companion : player);
    if (contact && online_host_actions && field == online_map && online_scene &&
        read_online_scene(field) == online_scene) {
        capture_online_encounter(field);
    }
    if (use_companion && contact) {
        WCHAR status[MAX_PATH];
        if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
            WritePrivateProfileStringW(L"field", L"companion_encounter", L"contact", status);
        }
    }
    return contact;
}

static unsigned char *allocate_near_main_module(SIZE_T size) {
    SYSTEM_INFO info;
    uintptr_t module = (uintptr_t)GetModuleHandleW(NULL);
    uintptr_t granularity;
    uintptr_t delta;
    GetSystemInfo(&info);
    granularity = info.dwAllocationGranularity;
    for (delta = 0x02000000u; delta < 0x70000000u; delta += granularity) {
        uintptr_t high = (module + delta) & ~(granularity - 1);
        void *allocation = VirtualAlloc(
            (void *)high,
            size,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_EXECUTE_READWRITE
        );
        if (allocation != NULL) {
            return (unsigned char *)allocation;
        }
        if (module > delta) {
            uintptr_t low = (module - delta) & ~(granularity - 1);
            allocation = VirtualAlloc(
                (void *)low,
                size,
                MEM_RESERVE | MEM_COMMIT,
                PAGE_EXECUTE_READWRITE
            );
            if (allocation != NULL) {
                return (unsigned char *)allocation;
            }
        }
    }
    return NULL;
}

static void write_absolute_jump(unsigned char *relay, uintptr_t target) {
    relay[0] = 0x48;
    relay[1] = 0xb8;
    CopyMemory(relay + 2, &target, sizeof(target));
    relay[10] = 0xff;
    relay[11] = 0xe0;
}

static BOOL write_code(unsigned char *address, const void *bytes, SIZE_T size) {
    DWORD old_protect;
    DWORD ignored;
    if (!VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &old_protect)) {
        return FALSE;
    }
    CopyMemory(address, bytes, size);
    FlushInstructionCache(GetCurrentProcess(), address, size);
    VirtualProtect(address, size, old_protect, &ignored);
    return TRUE;
}

static BOOL patch_relative_call(
    unsigned char *call_site,
    unsigned char *relay
) {
    int64_t displacement = (int64_t)(uintptr_t)relay - (int64_t)(uintptr_t)(call_site + 5);
    int32_t relative;
    unsigned char patch[5];
    if (displacement < INT32_MIN || displacement > INT32_MAX) {
        return FALSE;
    }
    relative = (int32_t)displacement;
    patch[0] = 0xe8;
    CopyMemory(patch + 1, &relative, sizeof(relative));
    return write_code(call_site, patch, sizeof(patch));
}

static void maybe_install_online_story_marker(void) {
    static BOOL attempted;
    if (!online_host_actions || attempted) return;
    attempted = TRUE;
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    original_story_marker = (StoryMarkerFn)(base + REVERIE_STORY_MARK_SECOND_RVA);
    original_chest_marker = (StoryMarkerFn)(base + REVERIE_SET_PROGRESS_FLAG_RVA);
    original_quartz_level = (QuartzLevelFn)(base + REVERIE_QUARTZ_LEVEL_RVA);
    original_quartz_exp = (QuartzExpFn)(base + REVERIE_QUARTZ_EXP_RVA);
    original_sepith_adjust = (SepithAdjustFn)(base + REVERIE_SEPITH_RVA);
    original_chest_grant = (ChestGrantFn)(base + REVERIE_CHEST_GRANT_RVA);
    original_battle_item_grant = (ItemGrantFn)(base + REVERIE_ITEM_GRANT_RVA);
    original_battle_item_remove = (ItemRemoveFn)(base + REVERIE_ITEM_REMOVE_RVA);
    const struct { DWORD rva; BYTE call[5]; uintptr_t replacement; } sites[] = {
        {0x2f04d5, {0xe8, 0x96, 0x0c, 0, 0}, (uintptr_t)capture_online_story_marker},
        {0x375753, {0xe8, 0x18, 0xba, 0xf7, 0xff}, (uintptr_t)capture_online_story_finish},
        {0x2ebfb6, {0xe8, 0x35, 0xe8, 0x04, 0}, (uintptr_t)capture_online_chest_marker},
        {0x2ec02c, {0xe8, 0xbf, 0xe7, 0x04, 0}, (uintptr_t)capture_online_chest_marker},
        {0x18bcc3, {0xe8, 0xf8, 0x2d, 0x27, 0x00}, (uintptr_t)capture_online_quartz_level},
        {0x18bf90, {0xe8, 0x2b, 0x2b, 0x27, 0x00}, (uintptr_t)capture_online_quartz_level},
        {0x16bbc4, {0xe8, 0xb7, 0x30, 0x29, 0x00}, (uintptr_t)capture_online_quartz_exp},
        {0x164c6b, {0xe8, 0x60, 0x2f, 0x29, 0x00}, (uintptr_t)capture_online_sepith},
        {0x2ec002, {0xe8, 0x19, 0x2d, 0x10, 0x00}, (uintptr_t)capture_online_chest_item},
        {0x17ab46, {0xe8, 0x15, 0x44, 0x27, 0x00}, (uintptr_t)capture_online_battle_item},
        {0x17ab81, {0xe8, 0xda, 0x43, 0x27, 0x00}, (uintptr_t)capture_online_battle_item},
        {0x0cd7cb, {0xe8, 0x70, 0x19, 0x32, 0x00}, (uintptr_t)capture_online_battle_item_remove},
        {0x1645c6, {0xe8, 0x75, 0xab, 0x28, 0x00}, (uintptr_t)capture_online_battle_item_remove}
    };
    BOOL installed = FALSE;
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        unsigned char *call = base + sites[i].rva;
        if (memcmp(call, sites[i].call, sizeof(sites[i].call)) != 0) continue;
        unsigned char *stub = relay + i * 16;
        write_absolute_jump(stub, (uintptr_t)sites[i].replacement);
        FlushInstructionCache(GetCurrentProcess(), stub, 12);
        installed |= patch_relative_call(call, stub);
    }
    if (!installed) {
        original_story_marker = NULL;
        original_chest_marker = NULL;
        VirtualFree(relay, 0, MEM_RELEASE);
    }
}

typedef DWORD (*OnlineBattleTickFn)(unsigned char *, float);
static OnlineBattleTickFn original_online_battle_tick;
static BOOL online_tick_continue_verified;
static DWORD run_online_guest_tick(unsigned char *battle, float delta_seconds);
static void finish_online_escape(unsigned char *battle, DWORD tick_result);
static void publish_online_battle(DWORD flags, DWORD remaining_ms, WORD fighter, DWORD menu);
static void publish_online_opening_queue(const unsigned char *battle, DWORD encounter, BOOL guest, BOOL early);
typedef DWORD (*OnlineBattleCheckFn)(unsigned char *);
static OnlineBattleCheckFn original_online_battle_check;
typedef struct OnlineAtCandidates OnlineAtCandidates;
typedef BYTE (*OnlineAtCandidatesFn)(void *, OnlineAtCandidates *, BYTE);
static OnlineAtCandidatesFn original_online_at_candidates;
static const unsigned char *online_guest_tick_battle, *online_random_tick_battle;
static BYTE online_at_candidates_hook(void *manager, OnlineAtCandidates *candidates, BYTE sort);
static void bind_online_guest_turn_context(const void *battle, DWORD encounter);
typedef BYTE (*OnlineMoveCursorFn)(void *, void *, float);
typedef BYTE (*OnlineMovePointFn)(void *, void *, float *, float);
typedef BYTE (*OnlineGroundCursorFn)(void *, float);
static OnlineGroundCursorFn original_online_ground_cursor;
static BYTE online_ground_cursor_hook(void *battle, float delta);
typedef void (*OnlineBattleCommitFn)(void *);
typedef void *(*OnlineAttackLookupFn)(void *, WORD);
typedef void *(*OnlineAttackRecordFn)(void *);
static OnlineMoveCursorFn original_online_move_cursor;
static OnlineMovePointFn original_online_move_point;
static OnlineBattleCommitFn original_online_command_commit;
static OnlineAttackLookupFn original_online_attack_lookup;
static OnlineAttackRecordFn original_online_attack_record;
typedef int (*OnlineAbilityListFn)(void *, DWORD, void *);
static OnlineAbilityListFn original_online_ability_list;
static struct { void *battle, *descriptor; DWORD category; int row; } online_ability_list;
static int online_ability_list_hook(void *battle, DWORD category, void *descriptor);
static void make_relative_jump(unsigned char *bytes, const unsigned char *site, const unsigned char *target);
static uintptr_t online_ability_metadata_hook(void *menu);
static BOOL online_prepare_item_count(void *battle, const OnlineBattleCommit *frame);
typedef void *(*OnlineAtFactoryFn)(void *, const void *, const void *, const void *, void *, BYTE);
static OnlineAtFactoryFn original_online_at_factory;
static AtUiApi online_at_ui_api;

static void configure_online_at_ui_api(unsigned char *base) {
    static const BYTE constructor[] = {0x48,0x8b,0xc4,0x48,0x89,0x58,0x10};
    static const BYTE allocate[] = {0xff,0x15,0xa1,0xb0,0xb0,0x00};
    static const BYTE release[] = {0xff,0x15,0x0f,0x69,0xb0,0x00};
    static const BYTE width[] = {0xf3,0x44,0x0f,0x11,0x4f,0x40};
    static const BYTE append[] = {0x48,0x89,0x5c,0x24,0x08,0x57};
    void *allocate_fn, *free_fn;
    online_at_ui_api = (AtUiApi){0};
    if (memcmp(base + 0xd9290, constructor, sizeof(constructor)) ||
        memcmp(base + 0xda969, allocate, sizeof(allocate)) || memcmp(base + 0xdf0f3, release, sizeof(release)) ||
        memcmp(base + 0xd95cb, width, sizeof(width)) || memcmp(base + 0x706c0, append, sizeof(append)) ||
        !read_pointer(base + 0xbe5a10, &allocate_fn) || !allocate_fn ||
        !read_pointer(base + 0xbe5a08, &free_fn) || !free_fn) return;
    online_at_ui_api = (AtUiApi){.root_slot = base + REVERIE_ROOT_POINTER_RVA,
        .allocate = (void *(*)(size_t))allocate_fn,
        .construct = (void *(*)(void *,void *,void *,void *))(base + 0xd9290),
        .append = (DWORD (*)(void *,const void *))(base + 0x706c0),
        .destroy = (void (*)(void **))(base + 0xdf070)};
}
static void *online_at_factory_hook(void *container, const void *first, const void *second, const void *third, void *fighter, BYTE role);
static BOOL online_command_hooks_installed, online_move_publishing;
static DWORD online_move_clock_flags, online_move_remaining_ms;
static const void *online_move_waiting_battle;
static BYTE online_move_cursor_hook(void *cursor, void *actor, float delta);
static BYTE online_move_point_hook(void *cursor, void *actor, float *point, float delta);
static void online_command_commit_hook(void *queue);
static void *online_attack_lookup_hook(void *queue, WORD identifier);
static void *online_attack_record_hook(void *action);

static DWORD online_battle_check_result(DWORD native_result, DWORD host_result, BOOL host_still_fighting) {
    /* Leave script transitions, reinforcements, and other special states to the game. */
    if (native_result < 1 || native_result > 3) return native_result;
    if (host_result == ONLINE_OUTCOME_VICTORY || host_result == ONLINE_OUTCOME_DEFEAT)
        return host_result;
    return host_still_fighting ? 1 : native_result;
}

static BOOL online_guest_can_bind_battle(DWORD phase, ULONGLONG queued_at, ULONGLONG now) {
    return phase && phase <= REVERIE_BATTLE_ACTIVE_PHASE && queued_at &&
        now >= queued_at && now - queued_at < ONLINE_GUEST_ENCOUNTER_START_MS;
}

static BOOL online_guest_awaits_battle_outcome(DWORD encounter, DWORD completion, ULONGLONG seen, ULONGLONG now) {
    /* The lobby retries after 1, 2 and 4 seconds. Preserve the active battle
       while those retries still have a chance to deliver the host result. */
    return encounter && completion != encounter && seen && now >= seen && now - seen < 10000;
}

static void observe_online_host_battle(const OnlinePose *pose, DWORD encounter, ULONGLONG now) {
    if (encounter && pose->encounter == encounter && (pose->battle_flags & ONLINE_BATTLE))
        online_guest_battle_contact_at = now;
}

static DWORD online_battle_check_hook(unsigned char *battle) {
    const DWORD native_result = original_online_battle_check(battle);
    if (!coop_is_enabled()) return native_result;
    const DWORD encounter = online_guest_active_encounter;
    const ULONGLONG now = GetTickCount64();
    OnlinePose pose;
    const BOOL has_host_pose = encounter && read_online_pose(&pose);
    if (has_host_pose) {
        observe_online_host_battle(&pose, encounter, now);
        accept_online_completion(&pose, encounter);
        if (online_guest_completed_encounter == encounter) online_guest_result_battle = battle;
    }
    const BOOL host_still_fighting = online_guest_awaits_battle_outcome(
        encounter, online_guest_completed_encounter, online_guest_battle_contact_at, now);
    const DWORD host_result = online_guest_result_battle == battle
        ? online_guest_completed_outcome : ONLINE_OUTCOME_UNKNOWN;
    const DWORD result = online_battle_check_result(native_result, host_result, host_still_fighting);
    if (online_guest_result_battle == battle &&
        (result == ONLINE_OUTCOME_VICTORY || result == ONLINE_OUTCOME_DEFEAT))
        online_guest_result_battle = NULL;
    return result;
}

static DWORD online_battle_tick_hook(unsigned char *battle, float delta_seconds) {
    unsigned char *field = current_field_map();
    void *active_battle;
    const DWORD token = online_encounter_token;
    const BOOL current = online_scene &&
        coop_is_enabled() && field && field == online_map &&
        read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &active_battle) && active_battle == battle;
    const BOOL tracked = current && online_host_actions && token && online_host_pose.scene == online_scene;
    DWORD phase = 0, check = 0;
    if (current) read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase));
    if (tracked && phase && (phase == 1 || !online_host_in_battle))
        publish_online_battle(0, 0, 0xffff, 0);
    if (current && online_guest_actions && online_guest_queued_at && phase) {
        const ULONGLONG queued_at = online_guest_queued_at;
        online_guest_queued_at = 0;
        if (online_guest_can_bind_battle(phase, queued_at, GetTickCount64())) {
            online_guest_active_encounter = online_guest_encounter;
            online_guest_battle_contact_at = GetTickCount64();
            publish_online_battle(0, 0, 0xffff, 0);
        }
    }
    if (current && online_guest_actions && online_item_stage.id) {
        if (online_item_stage.key.scope != online_room_scope ||
            online_item_stage.key.encounter != online_guest_active_encounter ||
            online_item_stage.inventory[1] != battle + 0x1b8) {
            /* Old battle storage is no longer safe to access. */
            online_item_stage = (OnlineItemStage){0};
        } else if (online_item_stage.reverting || phase > REVERIE_BATTLE_ACTIVE_PHASE ||
                   online_guest_completed_encounter == online_guest_active_encounter) {
            cancel_online_item_stage(battle);
        }
    }
    if (tracked && !online_pending_outcome && phase == 6) {
        void *manager;
        if (read_pointer(battle + REVERIE_BATTLE_RESULT_MANAGER_OFFSET, &manager) && manager)
            read_process_memory((unsigned char *)manager + REVERIE_BATTLE_CHECK_RESULT_OFFSET, &check, sizeof(check));
    }
    if (online_combat_input) {
        if (tracked && (phase == 1 || phase == REVERIE_BATTLE_ACTIVE_PHASE))
            publish_online_opening_queue(battle, token, FALSE, phase == 1);
        else if (current && phase == REVERIE_BATTLE_ACTIVE_PHASE &&
                 online_guest_actions && online_guest_active_encounter)
            publish_online_opening_queue(battle, online_guest_active_encounter, TRUE, FALSE);
    }
    const unsigned char *previous_random_battle = online_random_tick_battle;
    online_random_tick_battle = current && online_combat_input && online_reliable_commands &&
        ((online_host_actions && token) || (online_guest_actions && online_guest_active_encounter)) ? battle : NULL;
    const unsigned char *previous_guest_battle = online_guest_tick_battle;
    online_guest_tick_battle = current && online_guest_actions && online_combat_input &&
        online_guest_active_encounter ? battle : NULL;
    if (online_guest_tick_battle) bind_online_guest_turn_context(battle, online_guest_active_encounter);
    online_move_waiting_battle = online_guest_tick_battle;
    online_guest_command_battle = NULL;
    online_host_attack_candidate.scope = 0;
    online_move_clock_flags = 0;
    const DWORD result = online_guest_tick_battle && online_tick_continue_verified ?
        run_online_guest_tick(battle, delta_seconds) : original_online_battle_tick(battle, delta_seconds);
    if (online_guest_actions) maintain_online_guest_ack(GetTickCount64());
    online_random_tick_battle = previous_random_battle;
    online_guest_tick_battle = previous_guest_battle;
    if (online_guest_escape_battle == battle) finish_online_escape(battle, result);
    if (current && online_guest_actions && online_guest_active_encounter && phase &&
        GetTickCount64() - online_battle_sent_at >= 150)
        publish_online_battle(0, 0, 0xffff, 0);
    if (!tracked || online_map != field || online_encounter_token != token) return result;
    flush_online_progress();
    if (!online_pending_outcome) online_pending_outcome = classify_online_outcome(phase, check, result);
    const ULONGLONG now = GetTickCount64();
    if (online_pending_outcome && now - online_completion_sent_at >= 50) {
        online_host_in_battle = TRUE;
        online_completion_sent_at = now;
        OnlinePose completion = online_host_pose;
        completion.time = online_time();
        set_online_completion(&completion, token, online_pending_outcome);
        persist_online_completion(&completion);
        write_online_host_event(&completion);
    } else if (!online_pending_outcome && phase && now - online_battle_sent_at >= 150) {
        /* Keep the encounter visible during animations without replacing fresh menu frames. */
        publish_online_battle(0, 0, 0xffff, 0);
    }
    return result;
}

static void maybe_install_online_battle_outcome(void) {
    static BOOL attempted;
    if ((!online_host_actions && !online_guest_actions) || attempted) return;
    attempted = TRUE;
    /* FieldMap's call, with the stock BattleProc pointer and frame delta. */
    static const BYTE expected[] = {0xe8, 0x90, 0xd3, 0xe7, 0xff};
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    unsigned char *call = base + 0x2e17fb;
    if (memcmp(call, expected, sizeof(expected)) != 0) return;
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    write_absolute_jump(relay, (uintptr_t)online_battle_tick_hook);
    FlushInstructionCache(GetCurrentProcess(), relay, 12);
    /* FieldMap stores EAX and takes its ongoing-battle branch only for 1. */
    static const BYTE continuing[] = {0x89,0x83,0x78,0xcb,0x06,0x00,0x83,0xf8,0x01,0x74,0x0d};
    online_tick_continue_verified = !memcmp(call + 5, continuing, sizeof(continuing));
    original_online_battle_tick = (OnlineBattleTickFn)(base + 0x15eb90);
    if (!patch_relative_call(call, relay)) {
        original_online_battle_tick = NULL;
        VirtualFree(relay, 0, MEM_RELEASE);
        return;
    }
    /* Move's outer call precedes Confirm; the inner call precedes path building. */
    static const BYTE move_cursor_expected[] = {0xe8, 0x55, 0x2d, 0xfe, 0xff};
    static const BYTE move_point_expected[] = {0xe8, 0x67, 0x09, 0x00, 0x00};
    static const BYTE move_commit_expected[] = {0xe8, 0xda, 0x3b, 0xf7, 0xff};
    static const BYTE attack_lookup_expected[] = {0xe8, 0xa5, 0x7b, 0xf7, 0xff};
    static const BYTE attack_record_expected[] = {0xe8, 0x7e, 0xad, 0xf3, 0xff};
    static const BYTE attack_entry_expected[] = {0xe8, 0x40, 0xf1, 0xff, 0xff};
    static const BYTE mark_command_expected[] = {0xc6, 0x81, 0x84, 0, 0, 0, 1, 0xc3};
    static const BYTE move_entry_expected[] = {0x41, 0xc7, 0x86, 0xe4, 0x81, 0, 0, 0x14, 0, 0, 0};
    unsigned char *move_cursor_call = base + 0x151f16;
    unsigned char *move_point_call = base + 0x134cf4;
    unsigned char *move_commit_call = base + 0x152f31;
    unsigned char *attack_lookup_call = base + 0x150e56;
    unsigned char *attack_record_call = base + 0x152bcd;
    if (memcmp(move_cursor_call, move_cursor_expected, 5) == 0 &&
        memcmp(move_point_call, move_point_expected, 5) == 0 &&
        memcmp(move_commit_call, move_commit_expected, 5) == 0 &&
        memcmp(attack_lookup_call, attack_lookup_expected, 5) == 0 &&
        memcmp(attack_record_call, attack_record_expected, 5) == 0 &&
        memcmp(base + 0x150ddb, attack_entry_expected, sizeof(attack_entry_expected)) == 0 &&
        memcmp(base + 0x0c6b10, mark_command_expected, sizeof(mark_command_expected)) == 0 &&
        memcmp(base + 0x150f74, move_entry_expected, sizeof(move_entry_expected)) == 0 &&
        *(DWORD *)(base + 0x154d04 + 21 * 4) == 0x151e25) {
        write_absolute_jump(relay + 48, (uintptr_t)online_move_cursor_hook);
        write_absolute_jump(relay + 64, (uintptr_t)online_move_point_hook);
        write_absolute_jump(relay + 80, (uintptr_t)online_command_commit_hook);
        write_absolute_jump(relay + 96, (uintptr_t)online_attack_lookup_hook);
        write_absolute_jump(relay + 112, (uintptr_t)online_attack_record_hook);
        FlushInstructionCache(GetCurrentProcess(), relay + 48, 76);
        original_online_move_cursor = (OnlineMoveCursorFn)(base + 0x134c70);
        original_online_move_point = (OnlineMovePointFn)(base + 0x135660);
        original_online_command_commit = (OnlineBattleCommitFn)(base + 0x0c6b10);
        original_online_attack_lookup = (OnlineAttackLookupFn)(base + 0x0c8a00);
        original_online_attack_record = (OnlineAttackRecordFn)(base + 0x08d950);
        if (patch_relative_call(move_cursor_call, relay + 48)) {
            if (patch_relative_call(move_point_call, relay + 64)) {
                if (patch_relative_call(move_commit_call, relay + 80)) {
                    if (patch_relative_call(attack_lookup_call, relay + 96)) {
                        if (patch_relative_call(attack_record_call, relay + 112)) online_command_hooks_installed = TRUE;
                        else write_code(attack_lookup_call, attack_lookup_expected, 5);
                    }
                    if (!online_command_hooks_installed) write_code(move_commit_call, move_commit_expected, 5);
                }
                if (!online_command_hooks_installed) write_code(move_point_call, move_point_expected, 5);
            }
            if (!online_command_hooks_installed) write_code(move_cursor_call, move_cursor_expected, 5);
        }
    }
    if (online_command_hooks_installed) {
        static const DWORD sites[] = {0x151a73,0x151b1c,0x151d30,0x1522bc,0x152632,0x1586bf,0xda8dd,0xda8fe};
        static const BYTE expected[][5] = {{0xe8,0x88,0x42,0,0},{0xe8,0xdf,0x41,0,0},
            {0xe8,0xcb,0x3f,0,0},{0xe8,0x3f,0x5d,0,0},{0xe8,0xc9,0x59,0,0},{0xe8,0x9c,0xcf,0xfd,0xff},{0xe8,0x4e,0xaf,0xff,0xff},{0xe8,0x2d,0xaf,0xff,0xff}};
        static const BYTE metadata_expected[] = {0xff,0x90,0x30,0x01,0,0};
        BOOL valid = !memcmp(base + 0x155d5c, metadata_expected, 6);
        for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) valid &= !memcmp(base + sites[i], expected[i], 5);
        if (valid) {
            write_absolute_jump(relay + 128, (uintptr_t)online_ability_list_hook);
            write_absolute_jump(relay + 144, (uintptr_t)online_ability_metadata_hook);
            write_absolute_jump(relay + 160, (uintptr_t)online_ground_cursor_hook);
            write_absolute_jump(relay + 176, (uintptr_t)online_at_factory_hook);
            FlushInstructionCache(GetCurrentProcess(), relay + 128, 60);
            original_online_at_factory = (OnlineAtFactoryFn)(base + 0xd5830);
            original_online_ability_list = (OnlineAbilityListFn)(base + 0x155d00);
            original_online_ground_cursor = (OnlineGroundCursorFn)(base + 0x158000);
            BYTE patch[6]; make_relative_jump(patch, base + 0x155d5c, relay + 144); patch[0] = 0xe8; patch[5] = 0x90;
            unsigned patched = 0;
            for (; patched < ARRAYSIZE(sites); ++patched)
                if (!patch_relative_call(base + sites[patched], relay + (patched < 3 ? 128 : patched < 5 ? 160 : patched == 5 ? 64 : 176))) break;
            valid = patched == ARRAYSIZE(sites) && write_code(base + 0x155d5c, patch, 6);
            if (!valid) {
                for (unsigned i = 0; i < patched; ++i) write_code(base + sites[i], expected[i], 5);
            }
        }
        if (valid) configure_online_at_ui_api(base);
        if (!valid) {
            online_command_hooks_installed = FALSE;
            write_code(move_cursor_call, move_cursor_expected, 5);
            write_code(move_point_call, move_point_expected, 5);
            write_code(move_commit_call, move_commit_expected, 5);
            write_code(attack_lookup_call, attack_lookup_expected, 5);
            write_code(attack_record_call, attack_record_expected, 5);
        }
    }
    if (!online_guest_actions && !(online_host_actions && online_reliable_commands)) return;
    static const BYTE selected_owner[] = {0x48,0x8b,0x54,0x24,0x38,0x48,0x8b,0x02,0x48,0x8b,0x88,
        0x48,0x03,0x00,0x00,0x49,0x89,0x8f,0x58,0x03,0x00,0x00};
    static const BYTE candidates_expected[] = {0xe8, 0x63, 0xe1, 0xff, 0xff};
    unsigned char *candidates_call = base + 0x0de218;
    if (memcmp(candidates_call, candidates_expected, sizeof(candidates_expected)) == 0 &&
        !memcmp(base + 0xde22a, selected_owner, sizeof(selected_owner))) {
        write_absolute_jump(relay + 32, (uintptr_t)online_at_candidates_hook);
        FlushInstructionCache(GetCurrentProcess(), relay + 32, 12);
        original_online_at_candidates = (OnlineAtCandidatesFn)(base + 0x0dc380);
        if (!patch_relative_call(candidates_call, relay + 32)) original_online_at_candidates = NULL;
    }
    if (!online_guest_actions) return;
    static const BYTE check_expected[] = {0xe8, 0x69, 0xdd, 0xff, 0xff};
    unsigned char *check_call = base + 0x15b082;
    if (memcmp(check_call, check_expected, sizeof(check_expected)) != 0) return;
    write_absolute_jump(relay + 16, (uintptr_t)online_battle_check_hook);
    FlushInstructionCache(GetCurrentProcess(), relay + 16, 12);
    original_online_battle_check = (OnlineBattleCheckFn)(base + 0x158df0);
    if (!patch_relative_call(check_call, relay + 16)) original_online_battle_check = NULL;
}

static float field_proximity_distance(const void *actor, const float target[3], BOOL enemy) {
    float position[3];
    if (!actor || !read_process_memory((const unsigned char *)actor + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                                       position, sizeof(position))) return INFINITY;
    const float dx = position[0] - target[0], dy = position[1] - target[1], dz = position[2] - target[2];
    if (!isfinite(dx) || !isfinite(dy) || !isfinite(dz)) return INFINITY;
    if (enemy && fabsf(dy) >= 1.2f) return INFINITY;
    return dx * dx + dz * dz + (enemy ? 0.0f : dy * dy);
}

static BOOL companion_pose_current(const void *field, const void *actor, ULONGLONG now) {
    if (!online_field_enabled) return TRUE;
    if (online_motion_current(&online_motion, field, actor, now)) return TRUE;
    for (unsigned i = 0; i < ARRAYSIZE(online_extra_motion); ++i)
        if (online_motion_current(&online_extra_motion[i], field, actor, now)) return TRUE;
    return FALSE;
}

static BOOL companion_is_current_for_proximity(const void *field, const void *actor) {
    return (!online_field_enabled || online_host_actions) &&
        companion_pose_current(field, actor, GetTickCount64());
}

/* These call sites only need the actor whose position feeds the stock proximity test. */
__attribute__((used, noinline))
static void *select_field_proximity_actor(unsigned char *field, const unsigned char *object, BOOL enemy) {
    void *leader = NULL;
    if (!read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader) ||
        !leader || !object || !coop_is_enabled() || current_field_map() != field ||
        !field_battle_clear(field)) return leader;
    float target[3];
    if (!read_process_memory(object + (enemy ? 0x3c10 : 0xc0), target, sizeof(target))) return leader;
    void *selected = leader;
    float best = field_proximity_distance(leader, target, enemy);
    for (unsigned i = 0; i < ARRAYSIZE(field_companions); ++i) {
        FieldCompanionState *slot = &field_companions[i];
        unsigned char *actor = slot->slot_field_spawn_actor;
        DWORD flags;
        if (slot->slot_field_spawn_map != field || !actor || actor == leader ||
            !companion_is_current_for_proximity(field, actor) ||
            !field_contains_actor(field, actor) ||
            !read_process_memory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) ||
            !field_companion_is_active(flags) || (flags & REVERIE_ACTOR_TRANSITION_FLAG)) continue;
        const float distance = field_proximity_distance(actor, target, enemy);
        if (distance < best) {
            selected = actor;
            best = distance;
        }
    }
    return selected;
}

__attribute__((used, noinline))
static void *select_door_actor(unsigned char *field, unsigned char *door, BOOL require_contact) {
    typedef BYTE (*ModelsOverlapFn)(void *, void *);
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    ModelsOverlapFn overlap = (ModelsOverlapFn)(base + 0x5529e0);
    void *leader = NULL;
    if (!read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader) ||
        !leader || !door || !coop_is_enabled() || current_field_map() != field ||
        !field_battle_clear(field)) return leader;
    if (require_contact && overlap(leader, door)) return leader;
    float position[3];
    if (!read_process_memory(door + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position))) return leader;
    float best = require_contact ? INFINITY : field_proximity_distance(leader, position, FALSE);
    const ULONGLONG now = GetTickCount64();
    void *selected = leader;
    for (unsigned i = 0; i < ARRAYSIZE(field_companions); ++i) {
        FieldCompanionState *slot = &field_companions[i];
        unsigned char *actor = slot->slot_field_spawn_actor;
        DWORD flags;
        if (slot->slot_field_spawn_map != field || !actor || actor == leader ||
            !companion_pose_current(field, actor, now) ||
            !field_contains_actor(field, actor) ||
            !read_process_memory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) ||
            !field_companion_is_active(flags) || (flags & REVERIE_ACTOR_TRANSITION_FLAG)) continue;
        const float distance = field_proximity_distance(actor, position, FALSE);
        if (distance < best && (!require_contact || overlap(actor, door))) {
            best = distance;
            selected = actor;
        }
    }
    return selected;
}

__attribute__((used, noinline))
static void *select_enemy_aggro_target(const unsigned char *enemy, void *leader) {
    unsigned char *field = current_field_map();
    if (!field || !leader || !coop_is_enabled() || !field_battle_clear(field)) return leader;
    float position[3];
    if (!read_process_memory(enemy + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position)))
        return leader;
    void *target = leader;
    float distance = field_proximity_distance(leader, position, FALSE);
    for (unsigned i = 0; i < ARRAYSIZE(field_companions); ++i) {
        const FieldCompanionState *slot = &field_companions[i];
        unsigned char *actor = slot->slot_field_spawn_actor;
        DWORD flags;
        if (slot->slot_field_spawn_map != field || !actor || actor == leader ||
            !companion_is_current_for_proximity(field, actor) ||
            !field_contains_actor(field, actor) ||
            !read_process_memory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) ||
            !field_companion_is_active(flags) || (flags & REVERIE_ACTOR_TRANSITION_FLAG)) continue;
        const float candidate = field_proximity_distance(actor, position, FALSE);
        if (candidate < distance) {
            distance = candidate;
            target = actor;
        }
    }
    return target;
}

static void update_enemy_aggro(void *enemy, void *leader, float delta_seconds) {
    typedef void (*EnemyUpdateFn)(void *, void *, float);
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    EnemyUpdateFn update = (EnemyUpdateFn)(base + 0x25d240);
    update(enemy, select_enemy_aggro_target(enemy, leader), delta_seconds);
}

/* Restore all live volatile state except the destination of the replaced MOV. */
#define PROXIMITY_RELAY(arguments, callback, result, finish) \
    "pushfq; push %rax; push %rcx; push %rdx; push %r8; push %r9; push %r10; push %r11;" \
    "sub $0x98, %rsp;" \
    "movaps %xmm0, 0x20(%rsp); movaps %xmm1, 0x30(%rsp); movaps %xmm2, 0x40(%rsp);" \
    "movaps %xmm3, 0x50(%rsp); movaps %xmm4, 0x60(%rsp); movaps %xmm5, 0x70(%rsp);" \
    "mov %rbx, %rcx;" arguments "call " callback ";" result \
    "movaps 0x20(%rsp), %xmm0; movaps 0x30(%rsp), %xmm1; movaps 0x40(%rsp), %xmm2;" \
    "movaps 0x50(%rsp), %xmm3; movaps 0x60(%rsp), %xmm4; movaps 0x70(%rsp), %xmm5;" \
    "add $0x98, %rsp; pop %r11; pop %r10; pop %r9; pop %r8; pop %rdx; pop %rcx; pop %rax; popfq;" finish "ret"

__attribute__((naked)) static void enemy_proximity_relay(void) {
    __asm__(PROXIMITY_RELAY("mov %r8, %rdx; mov $1, %r8d;", "select_field_proximity_actor",
                            "mov %rax, 0xb8(%rsp);", ""));
}

__attribute__((naked)) static void event_proximity_relay(void) {
    __asm__(PROXIMITY_RELAY("mov %rdi, %rdx; xor %r8d, %r8d;", "select_field_proximity_actor",
                            "mov %rax, 0xc8(%rsp);", ""));
}

static BOOL field_box_contains(const float transform[16], const float point[4]) {
    for (unsigned axis = 0; axis < 3; ++axis) {
        const float coordinate = point[0] * transform[axis] + point[1] * transform[4 + axis] +
            point[2] * transform[8 + axis] + transform[12 + axis];
        if (!(coordinate > -0.5f && coordinate < 0.5f)) return FALSE;
    }
    return TRUE;
}

__attribute__((used, noinline))
static void field_box_sample(unsigned char *field, const unsigned char *event, float point[4]) {
    DWORD flags;
    float transform[16], leader[3];
    const unsigned char *actor;
    if (!coop_is_enabled() || current_field_map() != field || !field_battle_clear(field) ||
        !read_process_memory(event + 0x70, &flags, sizeof(flags)) || (flags & 8) ||
        !read_process_memory(event + 0x80, transform, sizeof(transform)) ||
        field_box_contains(transform, point) ||
        !read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, (void **)&actor) || !actor ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_POSITION_OFFSET, leader, sizeof(leader))) return;
    for (unsigned i = 0; i < ARRAYSIZE(field_companions); ++i) {
        FieldCompanionState *slot = &field_companions[i];
        unsigned char *member = slot->slot_field_spawn_actor;
        DWORD actor_flags;
        float candidate[4];
        if (slot->slot_field_spawn_map != field || !member || member == actor ||
            !companion_is_current_for_proximity(field, member) ||
            !field_contains_actor(field, member) ||
            !read_process_memory(member + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &actor_flags, sizeof(actor_flags)) ||
            !field_companion_is_active(actor_flags) || (actor_flags & REVERIE_ACTOR_TRANSITION_FLAG) ||
            !read_process_memory(member + REVERIE_FIELD_ACTOR_POSITION_OFFSET, candidate, sizeof(candidate))) continue;
        for (unsigned axis = 0; axis < 3; ++axis) candidate[axis] += point[axis] - leader[axis];
        if (field_box_contains(transform, candidate)) {
            CopyMemory(point, candidate, 3 * sizeof(float));
            return;
        }
    }
}

__attribute__((naked)) static void field_box_sample_relay(void) {
    __asm__(PROXIMITY_RELAY(
        "mov %rdi, %rdx; lea 0x80(%rsp), %r8; movaps %xmm15, (%r8);",
        "field_box_sample", "movaps 0x80(%rsp), %xmm15;",
        "movaps %xmm15, %xmm3; shufps $0, %xmm15, %xmm3;"));
}

__attribute__((naked)) static void field_box_restore_relay(void) {
    __asm__("movaps 0x48(%rsp), %xmm15; mov 0x18460(%rbx), %ecx; ret");
}

__attribute__((naked)) static void door_contact_input_relay(void) {
    __asm__(PROXIMITY_RELAY("mov %rdi, %rcx; mov %rbx, %rdx; mov $1, %r8d;",
                            "select_door_actor", "mov %rax, 0xc0(%rsp);", ""));
}

__attribute__((naked)) static void door_contact_actor_relay(void) {
    __asm__(PROXIMITY_RELAY("mov %rdi, %rcx; mov %rbx, %rdx; mov $1, %r8d;",
                            "select_door_actor", "mov %rax, 0xc8(%rsp);", ""));
}

__attribute__((naked)) static void door_distance_actor_relay(void) {
    __asm__(PROXIMITY_RELAY("mov %rdi, %rcx; mov %rbx, %rdx; xor %r8d, %r8d;",
                            "select_door_actor", "mov %rax, 0xc8(%rsp);", ""));
}

__attribute__((naked)) static void door_direction_actor_relay(void) {
    __asm__(PROXIMITY_RELAY("mov %rdi, %rcx; mov %rbx, %rdx; xor %r8d, %r8d;",
                            "select_door_actor", "mov %rax, 0xb0(%rsp);", ""));
}

__attribute__((used, noinline))
static BOOL door_actor_holds_open(unsigned char *field, unsigned char *actor) {
    void *leader;
    if (!read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader)) return FALSE;
    if (actor && actor == leader) return TRUE;
    DWORD flags;
    return coop_is_enabled() && current_field_map() == field &&
        field_companion_for(field, actor) != NULL &&
        companion_pose_current(field, actor, GetTickCount64()) &&
        read_process_memory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) &&
        field_companion_is_active(flags) && !(flags & REVERIE_ACTOR_TRANSITION_FLAG);
}

__attribute__((naked)) static void door_hold_open_relay(void) {
    /* The following JNE reads only ZF. Update that bit in the saved flags. */
    __asm__(PROXIMITY_RELAY("mov %rdi, %rcx;", "door_actor_holds_open",
                            "test %eax, %eax; setne %al; movzbl %al, %eax;"
                            "shl $6, %eax; andq $-65, 0xd0(%rsp); orq %rax, 0xd0(%rsp);", ""));
}

__attribute__((naked)) static void enemy_aggro_distance_relay(void) {
    /* Feed the same target into the stock distance check before the AI update. */
    __asm__(PROXIMITY_RELAY("mov %rbx, %rcx; mov %rsi, %rdx;", "select_enemy_aggro_target",
                            "movups 0x380(%rax), %xmm2; movaps %xmm2, 0x40(%rsp);", ""));
}

__attribute__((naked)) static void field_hit_relay(void) {
    __asm__("movss %xmm10, 0x2ef0(%rbx);"
            PROXIMITY_RELAY("", "capture_online_field_hit", "", ""));
}

__attribute__((naked)) static void field_attack_encounter_relay(void) {
    __asm__("mov %ax, 0x6e38e(%rbx); movb $1, 0x6e618(%rbx);"
            PROXIMITY_RELAY("", "capture_online_encounter", "", ""));
}
#undef PROXIMITY_RELAY

static void install_online_field_store_relay(DWORD rva, const BYTE *expected, size_t length, uintptr_t target) {
    unsigned char *site = (unsigned char *)GetModuleHandleW(NULL) + rva;
    if (memcmp(site, expected, length) != 0) return;
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    /* The original store preserves RAX, so the call relay must preserve it too. */
    const BYTE jump[] = {0xff, 0x25, 0, 0, 0, 0};
    CopyMemory(relay, jump, sizeof(jump));
    CopyMemory(relay + sizeof(jump), &target, sizeof(target));
    FlushInstructionCache(GetCurrentProcess(), relay, sizeof(jump) + sizeof(target));
    const intptr_t displacement = (intptr_t)relay - (intptr_t)(site + 5);
    if (displacement < INT32_MIN || displacement > INT32_MAX) {
        VirtualFree(relay, 0, MEM_RELEASE);
        return;
    }
    const int32_t relative = (int32_t)displacement;
    BYTE call[14];
    FillMemory(call, sizeof(call), 0x90);
    call[0] = 0xe8;
    CopyMemory(call + 1, &relative, sizeof(relative));
    if (!write_code(site, call, length)) VirtualFree(relay, 0, MEM_RELEASE);
}

static void maybe_install_online_field_hit(void) {
    static BOOL attempted;
    if (!online_host_actions || attempted) return;
    attempted = TRUE;
    static const BYTE hit[] = {0xf3, 0x44, 0x0f, 0x11, 0x93, 0xf0, 0x2e, 0, 0};
    static const BYTE encounter[] = {0x66, 0x89, 0x83, 0x8e, 0xe3, 0x06, 0,
                                     0xc6, 0x83, 0x18, 0xe6, 0x06, 0, 1};
    install_online_field_store_relay(0x2f477b, hit, sizeof(hit), (uintptr_t)field_hit_relay);
    install_online_field_store_relay(0x2e456d, encounter, sizeof(encounter),
                                     (uintptr_t)field_attack_encounter_relay);
}

enum {
    FIRST_DOOR_PROXIMITY_RELAY = 4,
    LAST_DOOR_PROXIMITY_RELAY = 8
};

static BOOL field_proximity_site_enabled(unsigned relay, BOOL doors_only) {
    return !doors_only || (relay >= FIRST_DOOR_PROXIMITY_RELAY && relay <= LAST_DOOR_PROXIMITY_RELAY);
}

static void maybe_install_field_proximity(void) {
    static BOOL attempted;
    if ((!local_build && !online_host_actions && !online_guest_actions) || attempted) return;
    attempted = TRUE;
    const BOOL doors_only = online_guest_actions;
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    static const struct {
        DWORD rva;
        BYTE size, relay_index, bytes[9];
    } sites[] = {
        {0x2e8661, 7, 0, {0x48, 0x8b, 0x93, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e8911, 7, 0, {0x48, 0x8b, 0x93, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e8bd1, 7, 0, {0x48, 0x8b, 0x93, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e93e3, 7, 1, {0x48, 0x8b, 0x83, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e91d4, 9, 2, {0x41, 0x0f, 0x28, 0xdf, 0x41, 0x0f, 0xc6, 0xdf, 0x00}},
        {0x2e944b, 6, 3, {0x8b, 0x8b, 0x60, 0x84, 0x01, 0x00}},
        {0x2e7318, 7, 4, {0x48, 0x8b, 0x8f, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e732f, 7, 5, {0x48, 0x8b, 0x87, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e7b7c, 7, 6, {0x48, 0x8b, 0x87, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e7be0, 7, 6, {0x48, 0x8b, 0x87, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e7bff, 7, 6, {0x48, 0x8b, 0x87, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e7d57, 7, 7, {0x4c, 0x8b, 0x87, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e7f11, 7, 8, {0x48, 0x3b, 0x97, 0xa8, 0x85, 0x01, 0x00}},
        {0x2e7f5e, 7, 8, {0x48, 0x3b, 0x97, 0xa8, 0x85, 0x01, 0x00}},
        {0x312306, 7, 9, {0x0f, 0x10, 0x96, 0x80, 0x03, 0x00, 0x00}},
        {0x3123d7, 5, 10, {0xe8, 0x64, 0xae, 0xf4, 0xff}}
    };
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i)
        if (field_proximity_site_enabled(sites[i].relay_index, doors_only) &&
            memcmp(base + sites[i].rva, sites[i].bytes, sites[i].size) != 0) return;
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    /* An indirect RIP jump preserves RAX until the relay saves it. */
    const uintptr_t targets[] = {(uintptr_t)enemy_proximity_relay, (uintptr_t)event_proximity_relay,
        (uintptr_t)field_box_sample_relay, (uintptr_t)field_box_restore_relay,
        (uintptr_t)door_contact_input_relay, (uintptr_t)door_contact_actor_relay,
        (uintptr_t)door_distance_actor_relay, (uintptr_t)door_direction_actor_relay,
        (uintptr_t)door_hold_open_relay, (uintptr_t)enemy_aggro_distance_relay,
        (uintptr_t)update_enemy_aggro};
    for (unsigned i = 0; i < ARRAYSIZE(targets); ++i) {
        const BYTE jump[6] = {0xff, 0x25, 0, 0, 0, 0};
        uintptr_t target = (uintptr_t)targets[i];
        CopyMemory(relay + i * 16, jump, sizeof(jump));
        CopyMemory(relay + i * 16 + sizeof(jump), &target, sizeof(target));
    }
    FlushInstructionCache(GetCurrentProcess(), relay, 16 * ARRAYSIZE(targets));
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (!field_proximity_site_enabled(sites[i].relay_index, doors_only)) continue;
        unsigned char *site = base + sites[i].rva;
        const int32_t relative = (intptr_t)(relay + 16 * sites[i].relay_index) - (intptr_t)(site + 5);
        BYTE call[9] = {0xe8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
        CopyMemory(call + 1, &relative, sizeof(relative));
        if (!write_code(site, call, sites[i].size)) {
            while (i > 0) {
                --i;
                if (field_proximity_site_enabled(sites[i].relay_index, doors_only))
                    write_code(base + sites[i].rva, sites[i].bytes, sites[i].size);
            }
            return;
        }
    }
}

static void preserve_companion_run(void *actor, int track, const char *name, BYTE mode,
                                   BYTE flags, BYTE loop, DWORD options, float blend,
                                   float rate, float start, DWORD extra) {
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    const unsigned char *field = current_field_map();
    FieldCompanionState *slot = field_companion_for(field, actor);
    if (slot && coop_is_enabled() && slot->slot_field_animated_actor == actor &&
        slot->slot_field_animation_running && !slot->slot_companion_attacking_actor &&
        GetTickCount() - (DWORD)InterlockedCompareExchange(&field_move_tick, 0, 0) < 150) {
        name = (const char *)(base + (slot->slot_field_animation_dashing
            ? REVERIE_FIELD_DASH_ANIMATION_RVA : REVERIE_FIELD_RUN_ANIMATION_RVA));
        if (field_actor_animation_matches(actor, name)) return;
    }
    ((PlayActorAnimationFn)(base + REVERIE_FIELD_PLAY_ANIMATION_RVA))(
        actor, track, name, mode, flags, loop, options, blend, rate, start, extra);
}

static void maybe_install_companion_run_guard(void) {
    static BOOL attempted;
    if (attempted) return;
    attempted = TRUE;
    static const struct { DWORD rva; BYTE bytes[5]; } sites[] = {
        {0x30bf98, {0xe8, 0xc3, 0xf6, 0xf4, 0xff}},
        {0x30bfa9, {0xe8, 0xb2, 0xf6, 0xf4, 0xff}},
        {0x30c00c, {0xe8, 0x4f, 0xf6, 0xf4, 0xff}},
        {0x30c18d, {0xe8, 0xce, 0xf4, 0xf4, 0xff}}
    };
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i)
        if (memcmp(base + sites[i].rva, sites[i].bytes, 5) != 0) return;
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    write_absolute_jump(relay, (uintptr_t)preserve_companion_run);
    FlushInstructionCache(GetCurrentProcess(), relay, 16);
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (!patch_relative_call(base + sites[i].rva, relay)) {
            while (i > 0) {
                --i;
                write_code(base + sites[i].rva, sites[i].bytes, 5);
            }
            return;
        }
    }
}

typedef void (*FieldSceneDrawFn)(void *, void *, BYTE, BYTE, BYTE);

/* Native capture (0x31ff70) uses the same texture wrapper and size fields. */
static BOOL read_scene_target_size(const unsigned char *wrapper, DWORD size[2]) {
    BYTE kind;
    const unsigned char *texture;
    return wrapper &&
        read_process_memory(wrapper + 0x10, &kind, sizeof(kind)) && kind == 0 &&
        read_pointer(wrapper, (void **)&texture) && texture &&
        read_process_memory(texture + 0x28, size, 2 * sizeof(*size)) &&
        size[0] > 0 && size[0] <= 16384 && size[1] > 0 && size[1] <= 16384;
}

typedef struct CaptureTargetEntry {
    uint64_t flags;
    void *target;
} CaptureTargetEntry;

static void release_camera_target(const unsigned char *base, unsigned char *owner, const void *target) {
    DWORD count;
    CaptureTargetEntry *entries;
    if (!read_process_memory(owner + 0x4760, &count, sizeof(count)) ||
        !read_pointer(owner + 0x4768, (void **)&entries) || !entries) return;
    count &= 0x7fffffffu;
    if (!count || count > 64) return;
    for (DWORD i = 0; i < count; ++i) {
        if (entries[i].target != target) continue;
        const CaptureTargetEntry first = entries[i];
        entries[i] = entries[count - 1];
        entries[count - 1] = first;
        ((void (*)(void *, DWORD))(base + 0x377340))(owner + 0x4760, count - 1);
        return;
    }
}

static void draw_companion_camera(unsigned char *field) {
    static CompanionCameraPacer pacer;
    static LARGE_INTEGER clock_frequency;
    static const void *camera_actor, *camera_field;
    const void *active_field = current_field_map();
    if (!active_field || !coop_is_enabled()) {
        pacer.deadline = 0;
        hud_frame_camera(NULL, NULL, 0);
        return;
    }
    if (field != active_field) return;
    AcquireSRWLockShared(&companion_camera_lock);
    const CompanionCameraRequest request = companion_camera_request;
    ReleaseSRWLockShared(&companion_camera_lock);
    const ULONGLONG now = GetTickCount64();
    if (request.field != field || now - request.updated >= 150 || !field_battle_clear(field)) {
        pacer.deadline = 0;
        hud_frame_camera(NULL, NULL, 0);
        return;
    }
    if (camera_field != field || camera_actor != request.actor) {
        pacer.deadline = 0;
        camera_field = field;
        camera_actor = request.actor;
        hud_frame_camera(NULL, NULL, 0);
    }
    if (!clock_frequency.QuadPart && !QueryPerformanceFrequency(&clock_frequency)) return;
    LARGE_INTEGER ticks;
    if (!QueryPerformanceCounter(&ticks) ||
        !companion_camera_frame_due(&pacer, hud_frame_present_count(),
                                    ticks.QuadPart, clock_frequency.QuadPart)) return;
    if (!field_contains_actor(field, request.actor)) {
        hud_frame_camera(NULL, NULL, 0);
        return;
    }

    typedef void *(*ReserveTargetFn)(void *, int);
    typedef void (*CaptureSceneFn)(void *, void *, uintptr_t, uintptr_t, uintptr_t,
                                   const float *, const float *, float, float, float, float);
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    unsigned char *owner;
    HWND window = GetForegroundWindow();
    DWORD pid;
    if (!window || !GetWindowThreadProcessId(window, &pid) || pid != GetCurrentProcessId() ||
        !read_pointer(field + REVERIE_FIELD_PARTY_OWNER_OFFSET, (void **)&owner) || !owner) return;

    float saved_position[8], projection[2], aspect, fov;
    if (!read_process_memory(field + 0xa00, saved_position, sizeof(saved_position)) ||
        !read_process_memory(field + 0xd8, projection, sizeof(projection)) ||
        !read_process_memory(field + 0x140, &aspect, sizeof(aspect)) ||
        !read_process_memory(field + 0xa48, &fov, sizeof(fov))) return;
    const float dx = request.view.eye[0] - request.view.target[0];
    const float dy = request.view.eye[1] - request.view.target[1];
    const float dz = request.view.eye[2] - request.view.target[2];
    const float horizontal = hypotf(dx, dz);
    const float distance = hypotf(horizontal, dy);
    if (!(distance > 0.1f && distance < 100.0f)) return;
    const float capture_fov = fov > 0.1f && fov < 2.5f ? fov : 0.5235988f;
    const float near_plane = distance * 0.5f;
    float actor_position[3];
    if (!read_process_memory((const unsigned char *)request.actor + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                             actor_position, sizeof(actor_position))) return;
    if (!isfinite(actor_position[0]) || !isfinite(actor_position[1]) || !isfinite(actor_position[2])) return;
    _Alignas(16) const float position[4] = {
        actor_position[0], actor_position[1] + (request.view.target[1] - request.actor_position[1]),
        actor_position[2], 1.0f
    };
    _Alignas(16) const float angles[4] = {atan2f(dy, horizontal), atan2f(dx, dz), 0.0f, 0.0f};
    unsigned char *target = ((ReserveTargetFn)(base + 0x33e670))(owner, 1);
    if (!target) return;
    DWORD size[2];
    if (read_scene_target_size(target, size)) {
        ((CaptureSceneFn)(base + 0x31ff70))(field, target, 0, 0, 0, position, angles,
                                          distance, capture_fov, near_plane, near_plane + 300.0f);
        CopyMemory(field + 0xa00, saved_position, sizeof(saved_position));
        CopyMemory(field + 0xd8, projection, sizeof(projection));
        CopyMemory(field + 0x140, &aspect, sizeof(aspect));
        CopyMemory(field + 0xa48, &fov, sizeof(fov));
        const unsigned char *descriptor;
        DWORD resources;
        struct ID3D11Texture2D *texture;
        if (read_pointer(target, (void **)&descriptor) && descriptor &&
            read_process_memory(descriptor + 0x30, &resources, sizeof(resources)) &&
            (resources & 0x7fffffffu) == 1 &&
            read_pointer(descriptor + 0x38, (void **)&texture) && texture) {
            hud_frame_copy_camera(window, texture, GetTickCount64() + 150);
        }
    }
    release_camera_target(base, owner, target);
}

static BOOL trace_camera_enabled;

static void trace_field_scene(unsigned site, void *field, void *render_state,
                              BYTE a, BYTE b, BYTE c) {
    static volatile LONG reported;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    if (site != 1 && render_state && !b) {
        LocalSettings settings = {0};
        const BOOL configured = configured_local_settings(&settings) && settings.camera;
        hud_frame_camera_style(settings.camera_corner, settings.camera_opacity);
        hud_frame_camera_layout(&settings.camera_window);
        if (configured ? settings.camera == 2 : companion_inset_enabled)
            draw_companion_camera(field);
        else
            hud_frame_camera(NULL, NULL, 0);
    }
    ((FieldSceneDrawFn)(base + 0x3177e0))(field, render_state, a, b, c);
    if (!trace_camera_enabled || !render_state || field == NULL || current_field_map() != field ||
        !field_battle_clear(field)) return;
    const LONG bit = 1L << site;
    if (InterlockedOr(&reported, bit) & bit) return;
    WCHAR path[MAX_PATH], key[24], value[64];
    if (get_adjacent_path(L"reverie_coop_status.ini", path)) {
        DWORD size[2];
        wsprintfW(key, L"field_draw_site_%u", site + 1);
        if (read_scene_target_size(render_state, size))
            wsprintfW(value, L"flags=%u,%u,%u target=%lux%lu", (unsigned)a, (unsigned)b,
                      (unsigned)c, (unsigned long)size[0], (unsigned long)size[1]);
        else
            wsprintfW(value, L"flags=%u,%u,%u target=unknown", (unsigned)a, (unsigned)b, (unsigned)c);
        WritePrivateProfileStringW(L"camera", key, value, path);
    }
}

#define FIELD_SCENE_TRACE(index) \
    static void field_scene_trace_##index(void *field, void *render_state, BYTE a, BYTE b, BYTE c) { \
        trace_field_scene(index, field, render_state, a, b, c); \
    }
FIELD_SCENE_TRACE(0)
FIELD_SCENE_TRACE(1)
FIELD_SCENE_TRACE(2)
FIELD_SCENE_TRACE(3)
#undef FIELD_SCENE_TRACE

static void maybe_install_field_scene_trace(void) {
    static BOOL attempted;
    if (!local_build || attempted) return;
    attempted = TRUE;
    WCHAR config[MAX_PATH];
    if (!get_adjacent_path(L"reverie_coop.ini", config)) return;
    trace_camera_enabled = GetPrivateProfileIntW(L"field", L"camera_diagnostics", 0, config) == 1;
    companion_inset_enabled = GetPrivateProfileIntW(L"field", L"companion_camera", 0, config) == 1;
    static const struct { DWORD rva; BYTE original[5]; FieldSceneDrawFn trace; } sites[] = {
        {0x31575b, {0xe8, 0x80, 0x20, 0, 0}, field_scene_trace_0},
        {0x320182, {0xe8, 0x59, 0x76, 0xff, 0xff}, field_scene_trace_1},
        {0x340fdc, {0xe8, 0xff, 0x67, 0xfd, 0xff}, field_scene_trace_2},
        {0x34108d, {0xe8, 0x4e, 0x67, 0xfd, 0xff}, field_scene_trace_3},
    };
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i)
        if (memcmp(base + sites[i].rva, sites[i].original, 5) != 0) return;
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i)
        write_absolute_jump(relay + i * 16, (uintptr_t)sites[i].trace);
    FlushInstructionCache(GetCurrentProcess(), relay, 16 * ARRAYSIZE(sites));
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (!patch_relative_call(base + sites[i].rva, relay + i * 16)) {
            while (i > 0) {
                --i;
                write_code(base + sites[i].rva, sites[i].original, 5);
            }
            return;
        }
    }
    companion_scene_hook_installed = TRUE;
}

static void maybe_install_companion_minimap_rotation(void) {
    static BOOL attempted;
    static const unsigned char icon_expected[5] = {0xe8, 0xf8, 0x01, 0x00, 0x00};
    static const unsigned char arrow_expected[5] = {0xe8, 0xd9, 0x01, 0x00, 0x00};
    WCHAR status[MAX_PATH];
    if (!local_build || attempted) return;
    attempted = TRUE;
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    unsigned char *icon_call = base + REVERIE_FIELD_MINIMAP_ICON_CALL_RVA;
    unsigned char *arrow_call = base + REVERIE_FIELD_MINIMAP_ARROW_CALL_RVA;
    const WCHAR *result = L"signature-mismatch";
    if (memcmp(icon_call, icon_expected, sizeof(icon_expected)) == 0 &&
        memcmp(arrow_call, arrow_expected, sizeof(arrow_expected)) == 0) {
        unsigned char *relay = allocate_near_main_module(0x1000);
        result = L"relay-allocation-failed";
        if (relay != NULL) {
            write_absolute_jump(relay, (uintptr_t)minimap_icon_hook);
            write_absolute_jump(relay + 16, (uintptr_t)minimap_arrow_hook);
            FlushInstructionCache(GetCurrentProcess(), relay, 32);
            original_minimap_icon = (MinimapIconFn)(base + REVERIE_FIELD_MINIMAP_ICON_RVA);
            original_minimap_arrow = (MinimapArrowFn)(base + REVERIE_FIELD_MINIMAP_ARROW_RVA);
            if (patch_relative_call(icon_call, relay) &&
                patch_relative_call(arrow_call, relay + 16)) {
                result = L"installed";
            } else {
                write_code(icon_call, icon_expected, sizeof(icon_expected));
                write_code(arrow_call, arrow_expected, sizeof(arrow_expected));
                original_minimap_icon = NULL;
                original_minimap_arrow = NULL;
                result = L"call-site-write-failed";
            }
        }
    }
    if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
        WritePrivateProfileStringW(L"field", L"companion_minimap_rotation", result, status);
    }
}

static void maybe_install_hud_compositor(void) {
    static BOOL attempted;
    static const struct {
        DWORD rva;
        unsigned char original[9];
    } sites[] = {
        {0x736bba, {0x48, 0x8b, 0x01, 0x0f, 0xb6, 0xd2, 0xff, 0x50, 0x40}},
        {0x7733db, {0x0f, 0xb6, 0xd2, 0x48, 0x8b, 0x01, 0xff, 0x50, 0x40}}
    };
    if (attempted) return;
    attempted = TRUE;
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (memcmp(base + sites[i].rva, sites[i].original, sizeof(sites[i].original)) != 0) return;
    }

    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    write_absolute_jump(relay, (uintptr_t)hud_frame_present);
    FlushInstructionCache(GetCurrentProcess(), relay, 12);
    unsigned installed = 0;
    for (; installed < ARRAYSIZE(sites); ++installed) {
        unsigned char *site = base + sites[installed].rva;
        const int64_t relative = (int64_t)(uintptr_t)relay - (int64_t)(uintptr_t)(site + 5);
        const int32_t displacement = (int32_t)relative;
        unsigned char patch[sizeof(sites[0].original)] = {0xe8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
        CopyMemory(patch + 1, &displacement, sizeof(displacement));
        if (relative != displacement || !write_code(site, patch, sizeof(patch))) break;
    }
    if (installed == ARRAYSIZE(sites)) {
        hud_frame_enable();
    } else {
        BOOL restored = TRUE;
        for (unsigned i = 0; i < installed; ++i) {
            restored &= write_code(base + sites[i].rva, sites[i].original, sizeof(sites[i].original));
        }
        if (restored) VirtualFree(relay, 0, MEM_RELEASE);
    }
    WCHAR status[MAX_PATH];
    if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
        WritePrivateProfileStringW(L"battle", L"hud_render", installed == ARRAYSIZE(sites) ? L"frame-installed" : L"window", status);
    }
}

enum {
    REVERIE_BATTLE_TARGET_FILTER_RVA = 0x12b0a0,
    REVERIE_BATTLE_PICKER_BUILD_RVA = 0x14a4a0,
    REVERIE_BATTLE_PICKER_CURSOR_OFFSET = 0x81ec,
    REVERIE_BATTLE_SET_TARGET_RVA = 0xc5200,
    REVERIE_BATTLE_ACTION_FLAGS_OFFSET = 0x20,
    REVERIE_BATTLE_ACTION_KIND_OFFSET = 0x26,
    REVERIE_BATTLE_ACTION_OWNER_OFFSET = 0xb8,
    REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET = 0xc0,
    REVERIE_BATTLE_ENTRY_SIDE_OFFSET = 0x420,
    REVERIE_BATTLE_ENTRY_HP_OFFSET = 0x424,
    REVERIE_BATTLE_ENTRY_BATTLE_OFFSET = 0x10,
    REVERIE_BATTLE_ACTION_TARGETS_OFFSET = 0x108,
    REVERIE_BATTLE_ENTRY_ACTION_OFFSET = 0x4f0,
    REVERIE_BATTLE_BASIC_ATTACK = 1,
    REVERIE_BATTLE_ITEM = 4,
    REVERIE_BATTLE_CRAFT = 30,
    REVERIE_BATTLE_TARGET_ALLY = 1,
    REVERIE_BATTLE_TARGET_ENEMY = 2
};

typedef BYTE (*BattleTargetFilterFn)(void *, void *, DWORD, BYTE);
static BattleTargetFilterFn original_battle_target_filter;
static volatile LONG friendly_fire_install_attempted;
static BOOL friendly_fire_diagnostics;
static volatile LONG friendly_fire_logged_ally;
static BOOL basic_attack_target_tracking;

static BOOL battle_target_side(const void *target, BYTE *side) {
    return target && read_process_memory((const unsigned char *)target + REVERIE_BATTLE_ENTRY_SIDE_OFFSET,
                                         side, sizeof(*side));
}

static DWORD basic_attack_target_flags(DWORD flags, const void *target) {
    BYTE side;
    if (!(flags & REVERIE_BATTLE_TARGET_ENEMY)) return flags;
    if (battle_target_side(target, &side) && !(side & 1)) return flags | REVERIE_BATTLE_TARGET_ALLY;
    return flags & ~REVERIE_BATTLE_TARGET_ALLY;
}

static BOOL is_basic_attack(const void *context) {
    BYTE kind;
    return context && read_process_memory((const unsigned char *)context + REVERIE_BATTLE_ACTION_KIND_OFFSET,
                                          &kind, sizeof(kind)) && kind == REVERIE_BATTLE_BASIC_ATTACK;
}

static BOOL is_player_offensive_action(const unsigned char *context, DWORD flags) {
    BYTE action_kind, side;
    unsigned char *field = current_field_map();
    void *owner, *live_action, *battle, *manager, *active_turn;

    return (flags & (REVERIE_BATTLE_TARGET_ALLY | REVERIE_BATTLE_TARGET_ENEMY)) ==
            REVERIE_BATTLE_TARGET_ENEMY &&
        context != NULL &&
        read_process_memory(context + REVERIE_BATTLE_ACTION_KIND_OFFSET, &action_kind, sizeof(action_kind)) &&
        (action_kind == REVERIE_BATTLE_BASIC_ATTACK ||
         action_kind == REVERIE_BATTLE_ITEM ||
         action_kind == REVERIE_BATTLE_CRAFT) &&
        read_pointer(context + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &owner) && owner != NULL &&
        read_process_memory((unsigned char *)owner + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, sizeof(side)) &&
        (side & 1) == 0 &&
        read_pointer((unsigned char *)owner + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &live_action) &&
        live_action == context &&
        field != NULL &&
        read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) && battle != NULL &&
        read_pointer((unsigned char *)battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &manager) && manager != NULL &&
        read_pointer((unsigned char *)manager + REVERIE_CURRENT_TURN_OFFSET, &active_turn) &&
        active_turn == owner;
}

static BYTE friendly_fire_target_filter(void *context, void *target, DWORD flags, BYTE preview) {
    const BOOL tracks_target = basic_attack_target_tracking && is_basic_attack(context);
    const DWORD eligibility_flags = tracks_target ? flags & ~REVERIE_BATTLE_TARGET_ALLY : flags;
    const BOOL allow_ally = !online_field_enabled && coop_is_enabled() &&
        is_player_offensive_action(context, eligibility_flags);
    if (allow_ally) {
        unsigned char *action_flags = (unsigned char *)context + REVERIE_BATTLE_ACTION_FLAGS_OFFSET;
        void *selected = NULL;
        if (!tracks_target ||
            (target && read_pointer((unsigned char *)context + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET,
                                    &selected) && target == selected)) {
            DWORD live_flags;
            CopyMemory(&live_flags, action_flags, sizeof(live_flags));
            /* Single attacks follow the committed target. Other offensive
               actions can affect enemies and allies in the same area. */
            live_flags = tracks_target ? basic_attack_target_flags(live_flags, selected)
                                       : live_flags | REVERIE_BATTLE_TARGET_ALLY;
            CopyMemory(action_flags, &live_flags, sizeof(live_flags));
        }
        /* Candidate eligibility is independent of the current target's side. */
        flags |= REVERIE_BATTLE_TARGET_ALLY;
    }
    BYTE allowed = original_battle_target_filter(context, target, flags, preview);
    BYTE target_side;
    if (allow_ally && allowed && friendly_fire_diagnostics &&
        InterlockedCompareExchange(&friendly_fire_logged_ally, 0, 0) == 0 &&
        battle_target_side(target, &target_side) &&
        (target_side & 1) == 0 &&
        InterlockedCompareExchange(&friendly_fire_logged_ally, 1, 0) == 0) {
        WCHAR status[MAX_PATH];
        if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
            WritePrivateProfileStringW(L"battle", L"friendly_fire_ally", L"selectable", status);
        }
    }
    return allowed;
}

typedef struct BattleTargetList {
    DWORD count;
    void **entries;
} BattleTargetList;

typedef struct BattlePickerQuery {
    void *owner;
    DWORD flags;
} BattlePickerQuery;

typedef void (*BattlePickerBuildFn)(void *, BattleTargetList *, const BattlePickerQuery *);
static BattlePickerBuildFn original_battle_picker_build;
static WORD online_battle_fighter(const unsigned char *turn);

typedef struct OnlineTargetPicker {
    const void *battle, *owner, *action;
    DWORD keys[64];
    void *entries[64];
    DWORD count;
    BYTE kind;
} OnlineTargetPicker;
static OnlineTargetPicker online_target_picker;

static DWORD online_target_key(const void *battle, const void *entry) {
    BYTE side;
    const WORD character = online_battle_fighter(entry);
    if (character == 0xffff || !battle_target_side(entry, &side)) return 0;
    if ((side & 1) && online_reliable_commands) {
        DWORD count;
        void *entries, *roster[64];
        if (!battle || !read_process_memory((const unsigned char *)battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET,
                                           &count, sizeof(count)) ||
            !read_pointer((const unsigned char *)battle + REVERIE_BATTLE_ENTRIES_OFFSET, &entries)) return 0;
        count &= 0x7fffffffu;
        if (!count || count > ARRAYSIZE(roster) ||
            !read_process_memory(entries, roster, count * sizeof(*roster))) return 0;
        DWORD key = 0;
        for (DWORD i = 0; i < count; ++i) {
            if (roster[i] != entry) continue;
            if (key) return 0;
            key = 0x10000 | (i + 1);
        }
        return key;
    }
    return (DWORD)(character + 1) | ((DWORD)(side & 1) << 16);
}

static int online_target_index(const OnlineTargetPicker *picker, DWORD key) {
    int match = -1;
    if (!key) return match;
    for (DWORD i = 0; i < picker->count; ++i) {
        if (picker->keys[i] != key) continue;
        if (match >= 0) return -1;
        match = (int)i;
    }
    return match;
}

static void capture_online_picker(void *battle, const BattleTargetList *list, const BattlePickerQuery *query) {
    OnlineTargetPicker *picker = &online_target_picker;
    picker->count = 0;
    if (!list || !query || !query->owner) return;
    const DWORD count = list->count & 0x7fffffffu;
    void *action;
    if (!count || count > ARRAYSIZE(picker->entries) || !list->entries ||
        !read_pointer((const unsigned char *)query->owner + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) ||
        !action || !read_process_memory((const unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET,
                                        &picker->kind, sizeof(picker->kind)) ||
        !read_process_memory(list->entries, picker->entries, count * sizeof(*picker->entries))) return;
    for (DWORD i = 0; i < count; ++i) picker->keys[i] = online_target_key(battle, picker->entries[i]);
    picker->battle = battle;
    picker->owner = query->owner;
    picker->action = action;
    picker->count = count;
}

static BOOL prioritize_enemy_targets(BattleTargetList *list, DWORD *cursor) {
    void *entries[64], *ordered[64];
    BYTE sides[64];
    const DWORD count = list->count & 0x7fffffffu;
    if (count < 2 || count > ARRAYSIZE(entries) || !list->entries ||
        !read_process_memory(list->entries, entries, count * sizeof(*entries))) return FALSE;
    DWORD enemies = 0;
    DWORD selected_enemy = 0;
    for (DWORD i = 0; i < count; ++i) {
        if (!entries[i] || !read_process_memory((unsigned char *)entries[i] + REVERIE_BATTLE_ENTRY_SIDE_OFFSET,
                                                &sides[i], sizeof(sides[i]))) return FALSE;
        if (sides[i] & 1) {
            if (*cursor == i) selected_enemy = enemies;
            ordered[enemies++] = entries[i];
        }
    }
    if (enemies == 0 || enemies == count) return FALSE;
    DWORD next = enemies;
    for (DWORD i = 0; i < count; ++i) {
        if (!(sides[i] & 1)) ordered[next++] = entries[i];
    }
    CopyMemory(list->entries, ordered, count * sizeof(*ordered));
    *cursor = selected_enemy;
    return TRUE;
}

static void build_enemy_first_picker(void *battle, BattleTargetList *list, const BattlePickerQuery *query) {
    void *context;
    BYTE kind;
    const BOOL basic_attack = !online_field_enabled && coop_is_enabled() && query && query->owner &&
        read_pointer((unsigned char *)query->owner + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &context) && context &&
        read_process_memory((unsigned char *)context + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, sizeof(kind)) &&
        kind == REVERIE_BATTLE_BASIC_ATTACK &&
        is_player_offensive_action(context, query->flags & ~REVERIE_BATTLE_TARGET_ALLY);

    original_battle_picker_build(battle, list, query);
    if (online_combat_input && coop_is_enabled()) capture_online_picker(battle, list, query);
    if (basic_attack) {
        /* Only the native command setup calls are hooked. Cursor movement
           and confirmation operate normally on the reordered target list. */
        DWORD *cursor = (DWORD *)((unsigned char *)battle + REVERIE_BATTLE_PICKER_CURSOR_OFFSET);
        prioritize_enemy_targets(list, cursor);
    }
}

static BOOL install_enemy_first_picker(unsigned char *base, unsigned char *relay) {
    static const struct {
        DWORD rva;
        unsigned char original[5];
    } sites[] = {
        {0x152239, {0xe8, 0x62, 0x82, 0xff, 0xff}},
        {0x1523d6, {0xe8, 0xc5, 0x80, 0xff, 0xff}},
        {0x152475, {0xe8, 0x26, 0x80, 0xff, 0xff}}
    };
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (memcmp(base + sites[i].rva, sites[i].original, sizeof(sites[i].original)) != 0) return FALSE;
    }
    original_battle_picker_build = (BattlePickerBuildFn)(base + REVERIE_BATTLE_PICKER_BUILD_RVA);
    write_absolute_jump(relay, (uintptr_t)build_enemy_first_picker);
    FlushInstructionCache(GetCurrentProcess(), relay, 12);
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (!patch_relative_call(base + sites[i].rva, relay)) {
            for (unsigned j = 0; j < i; ++j) {
                write_code(base + sites[j].rva, sites[j].original, sizeof(sites[j].original));
            }
            return FALSE;
        }
    }
    return TRUE;
}

static void maybe_install_online_target_picker(void) {
    static BOOL attempted;
    if (!online_combat_input || attempted) return;
    attempted = TRUE;
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (relay) install_enemy_first_picker((unsigned char *)GetModuleHandleW(NULL), relay);
}

typedef void (*BattleSetTargetFn)(void *, void *);
static BattleSetTargetFn original_battle_set_target;

static void set_battle_command_target(void *context, void *target) {
    original_battle_set_target(context, target);
    if (!basic_attack_target_tracking || online_field_enabled || !coop_is_enabled() || !is_basic_attack(context)) {
        return;
    }

    DWORD *flags = (DWORD *)((unsigned char *)context + REVERIE_BATTLE_ACTION_FLAGS_OFFSET);
    if (is_player_offensive_action(context, *flags & ~REVERIE_BATTLE_TARGET_ALLY)) {
        *flags = basic_attack_target_flags(*flags, target);
    }
}

static BOOL install_basic_attack_target_tracking(unsigned char *base, unsigned char *relay) {
    static const struct {
        DWORD rva;
        unsigned char original[5];
    } sites[] = {
        {0x152243, {0xe8, 0xb8, 0x2f, 0xf7, 0xff}},
        {0x1522ce, {0xe8, 0x2d, 0x2f, 0xf7, 0xff}},
        {0x1523e0, {0xe8, 0x1b, 0x2e, 0xf7, 0xff}},
        {0x1524e3, {0xe8, 0x18, 0x2d, 0xf7, 0xff}},
        {0x1526e4, {0xe8, 0x17, 0x2b, 0xf7, 0xff}},
        {0x1549f1, {0xe8, 0x0a, 0x08, 0xf7, 0xff}}
    };
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (memcmp(base + sites[i].rva, sites[i].original, sizeof(sites[i].original)) != 0) return FALSE;
    }
    original_battle_set_target = (BattleSetTargetFn)(base + REVERIE_BATTLE_SET_TARGET_RVA);
    write_absolute_jump(relay, (uintptr_t)set_battle_command_target);
    FlushInstructionCache(GetCurrentProcess(), relay, 12);
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        if (!patch_relative_call(base + sites[i].rva, relay)) {
            for (unsigned j = 0; j < i; ++j) {
                write_code(base + sites[j].rva, sites[j].original, sizeof(sites[j].original));
            }
            return FALSE;
        }
    }
    return TRUE;
}

static void maybe_install_friendly_fire(void) {
    static const unsigned char expected[] = {0x48, 0x89, 0x5c, 0x24, 0x18};
    WCHAR config[MAX_PATH], status[MAX_PATH];
    if (InterlockedCompareExchange(&friendly_fire_install_attempted, 1, 0) != 0 ||
        !get_adjacent_path(L"reverie_coop.ini", config) ||
        GetPrivateProfileIntW(L"battle", L"friendly_fire", 0, config) != 1) {
        return;
    }

    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    unsigned char *native = base + REVERIE_BATTLE_TARGET_FILTER_RVA;
    const WCHAR *result = L"entry-mismatch";
    if (memcmp(native, expected, sizeof(expected)) == 0) {
        unsigned char *relay = allocate_near_main_module(0x1000);
        result = L"relay-allocation-failed";
        if (relay != NULL) {
            unsigned char *original = relay + 16;
            unsigned char patch[5] = {0xe9};
            int32_t displacement = (int32_t)((int64_t)(uintptr_t)relay -
                (int64_t)(uintptr_t)(native + sizeof(patch)));
            CopyMemory(patch + 1, &displacement, sizeof(displacement));
            write_absolute_jump(relay, (uintptr_t)friendly_fire_target_filter);
            CopyMemory(original, expected, sizeof(expected));
            write_absolute_jump(original + sizeof(expected), (uintptr_t)(native + sizeof(expected)));
            FlushInstructionCache(GetCurrentProcess(), relay, 16 + sizeof(expected) + 12);
            original_battle_target_filter = (BattleTargetFilterFn)original;
            friendly_fire_diagnostics = GetPrivateProfileIntW(L"battle", L"diagnostics", 0, config) != 0;
            BOOL installed = write_code(native, patch, sizeof(patch));
            result = installed ? L"installed" : L"write-failed";
            if (installed) {
                const BOOL priority = !online_combat_input && install_enemy_first_picker(base, relay + 64);
                basic_attack_target_tracking = install_basic_attack_target_tracking(base, relay + 96);
                if (friendly_fire_diagnostics && get_adjacent_path(L"reverie_coop_status.ini", status)) {
                    WritePrivateProfileStringW(L"battle", L"enemy_target_priority",
                                               priority ? L"installed" : L"unavailable", status);
                    WritePrivateProfileStringW(L"battle", L"target_cursor_colors",
                                               basic_attack_target_tracking ? L"installed" : L"unavailable", status);
                }
            }
            if (!installed) {
                VirtualFree(relay, 0, MEM_RELEASE);
                original_battle_target_filter = NULL;
            }
        }
    }

    if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
        WritePrivateProfileStringW(L"battle", L"friendly_fire_hook", result, status);
    }
}


enum {
    REVERIE_TURN_DISPATCH_RVA = 0x1502e0,
    REVERIE_TURN_DISPATCH_CONTINUE_RVA = 0x1502e9,
    REVERIE_TURN_SKIP_RVA = 0x15035b,
    REVERIE_TURN_DISPATCH_END_RVA = 0x154cd8,
    REVERIE_BATTLE_COMMAND_RVA = 0x14ff20,
    REVERIE_BATTLE_LIST_POLL_RVA = 0x155d42,
    REVERIE_INPUT_ACTION_RVA = 0x08f6c0,
    REVERIE_BATTLE_COMMAND_STATE_OFFSET = 0x81e4,
    REVERIE_BATTLE_COMMAND_WHEEL_OFFSET = 0x8170,
    REVERIE_COMMAND_WHEEL_POSITION_OFFSET = 0x70,
    REVERIE_BATTLE_ENTRY_TURN_FLAGS_OFFSET = 0x270,
    REVERIE_BATTLE_S_BREAK_PENDING = 0x10,
    REVERIE_BATTLE_S_CRAFT_KIND = 31,
    REVERIE_BATTLE_INPUT_FLAGS_OFFSET = 0x48,
    REVERIE_BATTLE_MAIN_MENU = 2,
    REVERIE_BATTLE_CANCEL_COMMAND = 3
};

static DWORD turn_limit_ms;
static BOOL turn_limit_diagnostics;
static BOOL turn_limit_visible;
static volatile LONG turn_limit_install_attempted;
static unsigned char *timed_battle;
static void *timed_actor;
static ULONGLONG turn_started;
static ULONGLONG turn_input_locked_at;
static unsigned char *cancelling_battle;

typedef struct OnlineCommandMenu {
    DWORD revision;
    BOOL main;
} OnlineCommandMenu;

typedef struct OnlineAppliedResources {
    const void *battle;
    DWORD scene, encounter, turn, revision;
} OnlineAppliedResources;

static OnlineCommandMenu online_host_menu;
static OnlineAppliedResources online_applied_resources;

static BOOL observe_online_command_menu(OnlineCommandMenu *menu, DWORD state) {
    const BOOL main = state == REVERIE_BATTLE_MAIN_MENU;
    const BOOL returned = main && !menu->main;
    menu->main = main;
    if (returned && menu->revision < ONLINE_MENU_REVISION_MAX) {
        ++menu->revision;
        return TRUE;
    }
    return FALSE;
}

static BOOL is_turn_menu(DWORD state) {
    return (state >= REVERIE_BATTLE_MAIN_MENU && state <= 11) ||
        state == 21 || state == 23 || state == 25;
}

static void draw_turn_clock(const unsigned char *battle, DWORD state, DWORD remaining_ms) {
    void *wheel;
    float wheel_ndc[2];
    if (turn_limit_visible && state == REVERIE_BATTLE_MAIN_MENU &&
        read_pointer(battle + REVERIE_BATTLE_COMMAND_WHEEL_OFFSET, &wheel) && wheel != NULL &&
        read_process_memory((unsigned char *)wheel + REVERIE_COMMAND_WHEEL_POSITION_OFFSET,
                            wheel_ndc, sizeof(wheel_ndc))) {
        battle_turn_hud_draw(remaining_ms, wheel_ndc);
    } else {
        battle_turn_hud_hide();
    }
}

static WORD online_battle_fighter(const unsigned char *turn) {
    void *actor;
    WORD id;
    if (turn && read_pointer(turn + REVERIE_CURRENT_ACTOR_OFFSET, &actor) && actor &&
        read_process_memory((unsigned char *)actor + REVERIE_CHARACTER_ID_OFFSET, &id, sizeof(id))) {
        return id;
    }
    return 0xffff;
}

static DWORD read_active_battle_entries(const unsigned char *battle, const void *slots[4]);
static int active_battle_slot(const unsigned char *battle, const void *turn);

typedef struct OnlineBattleSeats {
    const void *battle;
    DWORD encounter;
    WORD owners[4];
} OnlineBattleSeats;
static OnlineBattleSeats online_battle_seats;
static WORD online_current_turn_owner;

static WORD participant_turn_owner(WORD owner) {
    for (unsigned slot = 0; slot < ARRAYSIZE(online_guest_actions_by_slot); ++slot)
        if (((online_battle_readiness.participants & ~online_battle_readiness.expired) & (1u << slot)) && online_actor_for_slot(slot) == owner)
            return owner;
    return online_local_actor;
}

static WORD online_owner_for_battle_position(const unsigned char *battle, const void *actor, WORD fighter) {
    OnlineBattleSeats *seats = &online_battle_seats;
    if (seats->battle != battle || seats->encounter != online_encounter_token) {
        const void *entries[4];
        const DWORD count = read_active_battle_entries(battle, entries);
        if (!count) return participant_turn_owner(fighter);
        *seats = (OnlineBattleSeats){.battle = battle, .encounter = online_encounter_token};
        for (unsigned slot = 0; slot < count; ++slot)
            seats->owners[slot] = online_battle_fighter(entries[slot]);
        for (unsigned slot = count; slot < ARRAYSIZE(seats->owners); ++slot)
            seats->owners[slot] = online_local_actor;
    }
    const int slot = active_battle_slot(battle, actor);
    return participant_turn_owner(slot >= 0 ? seats->owners[slot] : fighter);
}

static BOOL online_guest_ready(const OnlinePose *pose, DWORD encounter, DWORD turn, WORD fighter) {
    return encounter && turn && fighter != 0xffff &&
        pose->battle_flags == (ONLINE_BATTLE | ONLINE_READY) &&
        pose->encounter == encounter && pose->battle_turn == turn &&
        pose->battle_fighter == fighter;
}

static BOOL online_guest_ready_for_menu(const OnlinePose *pose, DWORD encounter, DWORD turn, WORD fighter,
                                         DWORD revision) {
    return online_guest_ready(pose, encounter, turn, fighter) && online_pad_revision(pose) == revision;
}

static SRWLOCK online_pad_lock = SRWLOCK_INIT;
static XINPUT_STATE online_routed_pad;
static ULONGLONG online_pad_until;

static void route_online_pad(const XINPUT_GAMEPAD *pad) {
    AcquireSRWLockExclusive(&online_pad_lock);
    const XINPUT_GAMEPAD neutral = {0};
    const XINPUT_GAMEPAD *next = pad ? pad : &neutral;
    if (memcmp(&online_routed_pad.gamepad, next, sizeof(*next)) != 0) {
        online_routed_pad.gamepad = *next;
        ++online_routed_pad.packet_number;
    }
    online_pad_until = pad ? GetTickCount64() + ONLINE_PAD_EXPIRY_MS : 0;
    ReleaseSRWLockExclusive(&online_pad_lock);
}

static BOOL copy_routed_online_pad(XINPUT_STATE *state) {
    AcquireSRWLockShared(&online_pad_lock);
    const BOOL active = GetTickCount64() < online_pad_until;
    if (active) *state = online_routed_pad;
    ReleaseSRWLockShared(&online_pad_lock);
    return active;
}

static XINPUT_GAMEPAD sample_online_pad(void) {
    XINPUT_STATE state = {0};
    WCHAR path[MAX_PATH];
    const WCHAR *test = get_test_input_path(path) ? path : NULL;
    if ((test || foreground_game_thread()) &&
        get_physical_state(local_pad_index(0), &state, test) == ERROR_SUCCESS) {
        state.gamepad.buttons &= ONLINE_PAD_BUTTONS;
        return state.gamepad;
    }
    return (XINPUT_GAMEPAD){0};
}

static void encode_online_pad(OnlinePose *pose, const XINPUT_GAMEPAD *pad, DWORD menu, WORD owner) {
    CopyMemory(pose->magic, online_pad_magic, sizeof(pose->magic));
    CopyMemory(&pose->attack, pad, sizeof(*pad));
    const DWORD owner_code = (DWORD)owner + 1;
    pose->position[0] = (float)(owner_code & 255);
    pose->position[1] = (float)(owner_code >> 8);
    pose->position[3] = 0;
    pose->orientation[0] = pose->orientation[1] = pose->orientation[2] = 0;
    pose->orientation[3] = (float)menu;
}

static void set_online_pad_revision(OnlinePose *pose, DWORD revision) {
    if (!revision) return;
    CopyMemory(pose->magic, online_revision_pad_magic, sizeof(pose->magic));
    pose->position[2] = (float)revision;
}

static WORD online_pad_owner(const OnlinePose *pose) {
    if (!is_online_pad_pose(pose)) return 0xffff;
    return (WORD)(((DWORD)pose->position[0] | ((DWORD)pose->position[1] << 8)) - 1);
}

static BOOL online_picker_matches(const OnlineTargetPicker *picker, const void *battle,
                                  const void *actor, DWORD menu) {
    void *action;
    BYTE kind;
    return menu != REVERIE_BATTLE_MAIN_MENU && picker->count && picker->battle == battle &&
        picker->owner == actor && actor &&
        read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) &&
        action && picker->action == action &&
        read_process_memory((const unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET,
                            &kind, sizeof(kind)) && kind == picker->kind;
}

static void encode_online_target(OnlinePose *pose, DWORD key, BYTE kind) {
    pose->position[3] = kind;
    for (unsigned i = 0; i < 3; ++i)
        pose->orientation[i] = (float)((key >> (i * 6)) & 63);
}

static DWORD decode_online_target(const OnlinePose *pose) {
    if (online_move_pose(pose)) return 0;
    return (DWORD)pose->orientation[0] | ((DWORD)pose->orientation[1] << 6) |
           ((DWORD)pose->orientation[2] << 12);
}

static BOOL read_online_move_point(const void *actor, float point[4]) {
    void *action, *owner;
    if (!actor || !read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) ||
        !action || !read_pointer((unsigned char *)action + 0xb8, &owner) || owner != actor ||
        !read_process_memory((unsigned char *)action + 0xd0, point, sizeof(float) * 4)) return FALSE;
    for (unsigned i = 0; i < 4; ++i)
        if (!isfinite(point[i]) || fabsf(point[i]) > 10000.0f) return FALSE;
    return TRUE;
}

static void publish_online_move_point(OnlinePose *pose, const void *actor, DWORD menu) {
    float point[4];
    if (menu != 21 || !online_pad_revision(pose) || !read_online_move_point(actor, point)) return;
    CopyMemory(pose->magic, online_move_pad_magic, sizeof(pose->magic));
    CopyMemory(pose->orientation, point, sizeof(float) * 3);
    pose->position[3] = point[3];
}

static BOOL read_online_selected_ability(const void *actor, WORD *identifier) {
    void *queue, *record, *action;
    BYTE kind;
    if (actor && read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) && action &&
        read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, 1) && kind >= 128)
        return read_process_memory((unsigned char *)action + 8, identifier, sizeof(*identifier)) && online_item_id_valid(*identifier);
    return actor && read_pointer((const unsigned char *)actor + 0x4f8, &queue) && queue &&
        read_pointer((unsigned char *)queue + 0x58, &record) && record &&
        read_process_memory(record, identifier, sizeof(*identifier)) && *identifier != 0xffff;
}

static BOOL read_online_target_geometry(const void *battle, const void *actor, OnlineBattleCommit *frame) {
    void *action, *entries, *targets;
    DWORD count, size;
    BYTE mode;
    if (!actor || !read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) || !action ||
        !read_process_memory((unsigned char *)action + 0x90, &mode, 1) ||
        !read_process_memory((unsigned char *)action + 0x108, &size, sizeof(size)) ||
        !read_pointer((unsigned char *)action + 0x110, &targets) || !targets ||
        !read_process_memory((const unsigned char *)battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, sizeof(count)) ||
        !read_pointer((const unsigned char *)battle + REVERIE_BATTLE_ENTRIES_OFFSET, &entries) || !entries) return FALSE;
    size &= 0x7fffffff; count &= 0x7fffffff;
    if (!count || count > 64 || !size || size > count) return FALSE;
    frame->targets = 0;
    frame->target_mode = mode;
    ZeroMemory(frame->point, sizeof(frame->point));
    if (online_ground_target_mode(mode)) {
        if (!read_online_move_point(actor, frame->point)) return FALSE;
        frame->target_mode |= 256;
    }
    for (DWORD i = 0; i < size; ++i) {
        void *target;
        if (!read_pointer((unsigned char *)targets + i * sizeof(void *), &target) || !target) return FALSE;
        DWORD found = 64;
        for (DWORD j = 0; j < count; ++j) {
            void *entry;
            if (!read_pointer((unsigned char *)entries + j * sizeof(void *), &entry)) return FALSE;
            if (entry == target) { if (found != 64) return FALSE; found = j; }
        }
        if (found == 64 || (frame->targets & (1ull << found))) return FALSE;
        frame->targets |= 1ull << found;
    }
    return TRUE;
}

static void publish_online_picker_target(OnlinePose *pose, const void *battle, const void *actor, DWORD menu) {
    const OnlineTargetPicker *picker = &online_target_picker;
    void *action;
    BYTE mode, kind;
    WORD identifier;
    if (menu == 23 && online_pad_revision(pose) && actor &&
        read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) && action &&
        read_process_memory((unsigned char *)action + 0x90, &mode, 1) && online_ground_target_mode(mode) &&
        read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, 1) &&
        ((kind >= 20 && kind <= 23) || kind == 30 || kind >= 128) && read_online_selected_ability(actor, &identifier)) {
        CopyMemory(pose->magic, online_ground_pad_magic, 8);
        encode_online_target(pose, 0, kind);
        pose->position[3] = (float)(((DWORD)identifier << 8) | kind);
        return;
    }
    if (!online_picker_matches(picker, battle, actor, menu)) return;
    DWORD cursor;
    void *selected;
    if (!read_process_memory((const unsigned char *)battle + REVERIE_BATTLE_PICKER_CURSOR_OFFSET,
                             &cursor, sizeof(cursor)) || cursor >= picker->count ||
        !read_pointer((const unsigned char *)picker->action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET,
                       &selected) || selected != picker->entries[cursor]) return;
    const DWORD key = online_target_key(battle, selected);
    if (online_target_index(picker, key) == (int)cursor) {
        encode_online_target(pose, key, picker->kind);
        WORD identifier;
        if (menu == 23 && online_pad_revision(pose) &&
            ((picker->kind >= 20 && picker->kind <= 23) || picker->kind == 30 || picker->kind >= 128) &&
            read_online_selected_ability(actor, &identifier)) {
            CopyMemory(pose->magic, online_ability_pad_magic, 8);
            pose->position[3] = (float)(((DWORD)identifier << 8) | picker->kind);
        }
    }
}

static BOOL apply_online_picker_target(const OnlinePose *pose, void *battle, const void *actor, DWORD menu) {
    const DWORD key = decode_online_target(pose);
    if (!key) return TRUE;
    const OnlineTargetPicker *picker = &online_target_picker;
    if (!online_picker_matches(picker, battle, actor, menu) || picker->kind != online_target_action_kind(pose))
        return FALSE;
    if (online_ability_pose(pose)) {
        WORD identifier;
        if (!read_online_selected_ability(actor, &identifier) || identifier != (DWORD)pose->position[3] >> 8)
            return FALSE;
    }
    const int index = online_target_index(picker, key);
    if (index < 0 || online_target_key(battle, picker->entries[index]) != key) return FALSE;
    unsigned char *cursor_address = (unsigned char *)battle + REVERIE_BATTLE_PICKER_CURSOR_OFFSET;
    DWORD cursor;
    void *selected;
    if (!read_process_memory(cursor_address, &cursor, sizeof(cursor)) || cursor >= picker->count ||
        !read_pointer((const unsigned char *)picker->action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET,
                      &selected) || selected != picker->entries[cursor]) return FALSE;
    if (cursor != (DWORD)index) {
        DWORD next = (DWORD)index;
        CopyMemory(cursor_address, &next, sizeof(next));
        const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
        ((BattleSetTargetFn)(base + REVERIE_BATTLE_SET_TARGET_RVA))((void *)picker->action, picker->entries[index]);
    }
    return TRUE;
}

static BOOL decode_online_pad(const OnlinePose *pose, XINPUT_GAMEPAD *pad, DWORD menu) {
    if (!is_online_pad_pose(pose) ||
        !is_turn_menu(menu) || pose->orientation[3] != (float)menu ||
        online_time() - pose->time >= ONLINE_PAD_EXPIRY_MS * 10000ull) return FALSE;
    CopyMemory(pad, &pose->attack, sizeof(*pad));
    return TRUE;
}

static BOOL online_command_frame_changed(const OnlinePose *previous, const OnlinePose *next) {
    /* Compare controller state, selected target, action kind, owner and menu.
       Timestamps and the countdown still use the periodic refresh. */
    return memcmp(previous->magic, next->magic, sizeof(next->magic)) ||
        previous->scene != next->scene || previous->actor != next->actor ||
        previous->peer != next->peer ||
        memcmp(previous->position, next->position, sizeof(next->position)) ||
        memcmp(previous->orientation, next->orientation, sizeof(next->orientation)) ||
        memcmp(&previous->attack, &next->attack, sizeof(XINPUT_GAMEPAD)) ||
        previous->encounter != next->encounter ||
        previous->battle_flags != next->battle_flags ||
        previous->battle_turn != next->battle_turn ||
        previous->battle_fighter != next->battle_fighter;
}

enum { ONLINE_BUTTON_MIN_MS = 100 };
typedef struct OnlineButtonPulse {
    DWORD scene, encounter, turn, menu, revision;
    WORD owner, physical;
    ULONGLONG until[16];
} OnlineButtonPulse;

static XINPUT_GAMEPAD sustain_online_buttons(OnlineButtonPulse *pulse, XINPUT_GAMEPAD pad,
                                             DWORD scene, DWORD encounter, DWORD turn, DWORD menu,
                                             DWORD revision, WORD owner, BOOL active, ULONGLONG now) {
    if (!active) {
        *pulse = (OnlineButtonPulse){0};
        return (XINPUT_GAMEPAD){0};
    }
    if (pulse->scene != scene || pulse->encounter != encounter || pulse->turn != turn ||
        pulse->menu != menu || pulse->revision != revision || pulse->owner != owner)
        *pulse = (OnlineButtonPulse){
            .scene = scene, .encounter = encounter, .turn = turn, .menu = menu,
            .revision = revision, .owner = owner
        };
    const WORD physical = pad.buttons;
    for (unsigned index = 0; index < ARRAYSIZE(pulse->until); ++index) {
        const WORD bit = (WORD)(1u << index);
        if ((physical & bit) && !(pulse->physical & bit))
            pulse->until[index] = now + ONLINE_BUTTON_MIN_MS;
        if (now < pulse->until[index]) pad.buttons |= bit;
    }
    pulse->physical = physical;
    return pad;
}

static XINPUT_GAMEPAD online_host_turn_pad(WORD owner, WORD fighter, DWORD menu) {
    for (unsigned slot = 0; slot < ARRAYSIZE(online_guest_actions_by_slot); ++slot) {
        if (!(online_battle_readiness.participants & (1u << slot)) ||
            online_actor_for_slot(slot) != owner) continue;
        OnlinePose guest;
        XINPUT_GAMEPAD pad = {0};
        if (read_online_slot_pose(&guest, slot, owner, FALSE) &&
            online_pad_owner(&guest) == owner &&
            online_guest_ready_for_menu(&guest, online_encounter_token, online_clock_turn, fighter,
                                        online_host_menu.revision)) {
            decode_online_pad(&guest, &pad, menu);
        }
        return pad;
    }
    return sample_online_pad();
}

static BOOL accept_online_battle_readiness(OnlineBattleReadiness *readiness, ULONGLONG now) {
    const unsigned missing = readiness->participants & ~readiness->expired & ~readiness->ready;
    if (!readiness->started) {
        if (missing && now < readiness->deadline) return FALSE;
        readiness->expired = missing;
        readiness->started = TRUE;
        return TRUE;
    }

    if (missing && !readiness->recovery_started && readiness->recovery_remaining)
        readiness->recovery_started = now;
    if (readiness->recovery_started) {
        const ULONGLONG elapsed = now - readiness->recovery_started;
        if (missing && elapsed < readiness->recovery_remaining) return FALSE;
        readiness->recovery_remaining = elapsed < readiness->recovery_remaining
            ? readiness->recovery_remaining - (DWORD)elapsed : 0;
        readiness->recovery_started = 0;
    }
    readiness->expired |= missing;
    return TRUE;
}

static BOOL online_battle_guests_ready(WORD fighter, ULONGLONG now) {
    OnlineBattleReadiness *readiness = &online_battle_readiness;
    if (!online_encounter_token || fighter == 0xffff || !readiness->participants ||
        (!online_combat_input && readiness->started)) return online_commands_acknowledged();
    if (now >= readiness->next_poll) {
        readiness->next_poll = now + ONLINE_BATTLE_READY_POLL_MS;
        readiness->ready = 0;
        const unsigned expected = readiness->participants & ~readiness->expired;
        for (unsigned slot = 0; slot < ARRAYSIZE(online_guest_actions_by_slot); ++slot) {
            const unsigned bit = 1u << slot;
            if (!(expected & bit)) continue;
            OnlinePose guest;
            if (read_online_slot_pose(&guest, slot, online_actor_for_slot(slot), FALSE) &&
                online_guest_ready_for_menu(&guest, online_encounter_token, online_clock_turn, fighter,
                                            online_host_menu.revision))
                readiness->ready |= bit;
        }
    }
    const BOOL ready = accept_online_battle_readiness(readiness, now);
    return online_commands_acknowledged() && ready;
}

static void publish_online_ready(const OnlinePose *host, DWORD menu) {
    static ULONGLONG last_sent;
    static DWORD last_encounter, last_turn, last_menu, last_revision;
    static XINPUT_GAMEPAD last_pad;
    static OnlineButtonPulse buttons;
    const ULONGLONG now = GetTickCount64();
    if (!online_local_pose.scene) return;
    const BOOL owns_turn = online_combat_input && online_pad_owner(host) == online_local_actor;
    const DWORD revision = online_combat_input ? online_pad_revision(host) : 0;
    const BOOL active = owns_turn && !(host->battle_flags & ONLINE_PAUSED);
    const XINPUT_GAMEPAD pad = sustain_online_buttons(&buttons,
        active ? sample_online_pad() : (XINPUT_GAMEPAD){0}, host->scene, host->encounter,
        host->battle_turn, menu, revision, online_local_actor, active, now);
    if (now - last_sent < 50 && last_encounter == host->encounter &&
        last_turn == host->battle_turn && last_menu == menu &&
        !memcmp(&last_pad, &pad, sizeof(pad)) &&
        last_revision == revision) return;
    OnlinePose ready = online_local_pose;
    ready.time = online_time();
    ready.encounter = host->encounter;
    ready.battle_flags = ONLINE_BATTLE | ONLINE_READY;
    ready.battle_turn = host->battle_turn;
    ready.battle_fighter = host->battle_fighter;
    ready.remaining_ms = 0;
    if (owns_turn || revision) {
        encode_online_pad(&ready, &pad, menu, online_local_actor);
        set_online_pad_revision(&ready, revision);
    }
    if (!write_online_frame(online_output_names[0], online_temporary_names[0], &ready, sizeof(ready))) return;
    online_battle_sent_at = now;
    last_sent = now;
    last_encounter = ready.encounter;
    last_turn = ready.battle_turn;
    last_menu = menu;
    last_revision = revision;
    last_pad = pad;
}

static void publish_online_resources(const OnlinePose *pose, const unsigned char *battle);
static BOOL online_resources_allow_turn(const OnlinePose *pose, const unsigned char *battle);

static void publish_online_battle(DWORD flags, DWORD remaining_ms, WORD fighter, DWORD menu) {
    static ULONGLONG last_sent;
    static DWORD last_flags, last_turn, last_encounter, last_menu, last_revision;
    static OnlinePose last_command_frame;
    static OnlineButtonPulse buttons;
    OnlinePose pose = online_host_actions ? online_host_pose : online_local_pose;
    if (!pose.scene) return;
    const ULONGLONG now = GetTickCount64();
    if (online_host_actions) {
        if (!online_encounter_token || online_pending_outcome) return;
        online_host_in_battle = TRUE;
        pose.encounter = online_encounter_token;
        pose.attack = online_encounter_from_attack;
        if (fighter != 0xffff && (flags & (ONLINE_CLOCK | ONLINE_TIMEOUT))) {
            pose.battle_turn = online_clock_turn;
            pose.battle_fighter = fighter;
            pose.remaining_ms = remaining_ms;
        } else {
            flags = 0;
        }
    } else if (online_guest_actions) {
        pose.encounter = online_guest_active_encounter;
    }
    pose.battle_flags = ONLINE_BATTLE | flags;
    if (flags & ONLINE_TIMEOUT) {
        online_timeout_pose = pose;
        online_timeout_until = now + 1000;
    } else if (online_host_actions && now < online_timeout_until &&
               online_timeout_pose.encounter == pose.encounter) {
        if (!flags || online_timeout_until - now > 840) {
            pose = online_timeout_pose;
        } else {
            /* Once a newer command is visible, idle frames cannot revive the old timeout. */
            online_timeout_until = 0;
        }
    }
    const DWORD revision = online_combat_input && online_host_actions &&
        (pose.battle_flags & ONLINE_CLOCK) ? online_host_menu.revision : 0;
    if (online_combat_input && online_host_actions) {
        const BOOL clock = (pose.battle_flags & ONLINE_CLOCK) && is_turn_menu(menu);
        if (clock) bind_online_random_turn(timed_battle, timed_actor, &pose, FALSE);
        const BOOL running = clock && !(pose.battle_flags & ONLINE_PAUSED);
        const XINPUT_GAMEPAD raw = running ? online_host_turn_pad(online_current_turn_owner,
                                                                  (WORD)pose.battle_fighter, menu)
                                          : (XINPUT_GAMEPAD){0};
        const XINPUT_GAMEPAD pad = sustain_online_buttons(&buttons, raw, pose.scene,
            pose.encounter, pose.battle_turn, menu, revision, online_current_turn_owner, running, now);
        route_online_pad(pose.battle_turn ? &pad : NULL);
        if (clock) {
            encode_online_pad(&pose, &pad, menu, online_current_turn_owner);
            set_online_pad_revision(&pose, revision);
            if (running) publish_online_picker_target(&pose, timed_battle, timed_actor, menu);
            publish_online_move_point(&pose, timed_actor, menu);
        }
    }
    /* Publish Move only after the engine has accepted/clamped its destination. */
    if (online_host_actions && online_combat_input && online_command_hooks_installed &&
        menu == 21 && (pose.battle_flags & ONLINE_CLOCK) && !online_move_publishing) {
        online_move_clock_flags = pose.battle_flags & ~ONLINE_BATTLE;
        online_move_remaining_ms = pose.remaining_ms;
        return;
    }
    if ((online_move_publishing && online_move_pose(&pose)) ||
        (online_host_actions && menu == 23 && (pose.position[3] == REVERIE_BATTLE_BASIC_ATTACK || online_ability_pose(&pose)))) {
        online_last_command_pose = pose;
        online_last_command_pose.time = online_time();
    }
    if (now - last_sent < 50 && last_flags == pose.battle_flags && last_revision == revision &&
        last_turn == pose.battle_turn && last_encounter == pose.encounter &&
        last_menu == menu && !online_command_frame_changed(&last_command_frame, &pose)) return;
    last_command_frame = pose;
    last_sent = now;
    online_battle_sent_at = now;
    last_flags = pose.battle_flags;
    last_turn = pose.battle_turn;
    last_encounter = pose.encounter;
    last_menu = menu;
    last_revision = revision;
    pose.time = online_time();
    if (online_combat_input && online_host_actions &&
        (menu == REVERIE_BATTLE_MAIN_MENU || (!revision && is_turn_menu(menu))) &&
        (pose.battle_flags & ONLINE_CLOCK)) publish_online_resources(&pose, timed_battle);
    write_online_host_event(&pose);
}

static BOOL online_clock_matches(const OnlinePose *pose, DWORD encounter, WORD fighter) {
    return encounter && pose->encounter == encounter &&
        (pose->battle_flags & ONLINE_CLOCK) && pose->battle_fighter == fighter;
}

static BOOL online_resources_same_turn(const OnlineAppliedResources *applied,
                                       const OnlinePose *pose, const void *battle) {
    return battle == applied->battle && pose->scene == applied->scene &&
        pose->encounter == applied->encounter && pose->battle_turn == applied->turn;
}

static BOOL online_menu_applied(const OnlineAppliedResources *applied,
                                const OnlinePose *pose, const void *battle) {
    return online_resources_same_turn(applied, pose, battle) &&
        applied->revision == online_pad_revision(pose);
}

static BOOL online_menu_snapshot_needed(const OnlineAppliedResources *applied,
                                        const OnlinePose *pose, const void *battle, DWORD menu) {
    const DWORD revision = online_pad_revision(pose);
    if (menu != REVERIE_BATTLE_MAIN_MENU ||
        (revision && pose->orientation[3] != (float)REVERIE_BATTLE_MAIN_MENU)) return FALSE;
    return !online_resources_same_turn(applied, pose, battle) || revision > applied->revision;
}

static BOOL online_guest_menu_needs_cancel(const OnlineAppliedResources *applied,
                                            const OnlinePose *pose, const void *battle, DWORD menu) {
    return is_turn_menu(menu) && menu != REVERIE_BATTLE_MAIN_MENU &&
        pose->orientation[3] == (float)REVERIE_BATTLE_MAIN_MENU &&
        online_resources_same_turn(applied, pose, battle) && online_pad_revision(pose) > applied->revision;
}

typedef struct GuestTurn {
    const void *battle, *actor;
    DWORD encounter, armed_turn, retired_turn, preferred_turn, scope, opening_turn;
} GuestTurn;

static GuestTurn guest_turn;

static void bind_online_guest_turn(GuestTurn *turn, const void *battle, DWORD encounter, DWORD scope) {
    if (turn->battle != battle || turn->encounter != encounter || turn->scope != scope)
        *turn = (GuestTurn){.battle = battle, .encounter = encounter, .scope = scope};
}

static void bind_online_guest_turn_context(const void *battle, DWORD encounter) {
    bind_online_guest_turn(&guest_turn, battle, encounter, online_room_scope);
}

static BOOL online_move_points_match(const float a[4], const float b[4]) {
    for (unsigned i = 0; i < 4; ++i)
        if (!isfinite(a[i]) || !isfinite(b[i]) || fabsf(a[i] - b[i]) > 0.001f) return FALSE;
    return TRUE;
}

static BOOL online_command_frame_matches(const OnlinePose *pose, const void *battle, const void *actor) {
    XINPUT_GAMEPAD pad;
    const DWORD menu = online_move_pose(pose) ? 21 : 23;
    return is_online_pad_pose(pose) && pose->scene == online_scene &&
        pose->battle_flags == (ONLINE_BATTLE | ONLINE_CLOCK) &&
        online_clock_matches(pose, online_guest_active_encounter, online_battle_fighter(actor)) &&
        guest_turn.battle == battle && guest_turn.actor == actor &&
        guest_turn.armed_turn == pose->battle_turn && online_pad_owner(pose) != 0xffff &&
        online_menu_applied(&online_applied_resources, pose, battle) &&
        decode_online_pad(pose, &pad, menu);
}

static BOOL online_move_frame_matches(const OnlinePose *pose, const void *battle, const void *actor) {
    return online_move_pose(pose) && online_command_frame_matches(pose, battle, actor);
}

static BOOL online_basic_attack_id(WORD identifier) {
    return identifier == 0 || identifier == 0x3a98 || identifier == 0x3aca;
}

static BOOL online_basic_attack_commit(const OnlineBattleCommit *frame) {
    const DWORD key = decode_online_target(&frame->pose);
    return (frame->ability_code & 0xc000) == ONLINE_COMMAND_BASIC_ATTACK && frame->ability_code >> 16 &&
        online_basic_attack_id((WORD)(frame->ability_code & ONLINE_COMMAND_ID_MASK)) &&
        !online_move_pose(&frame->pose) && frame->pose.orientation[3] == 23 &&
        frame->pose.position[3] == REVERIE_BATTLE_BASIC_ATTACK && key &&
        (key & 0x10000 ? (key & 0xffff) <= 64 : key == frame->ability_code >> 16);
}

static BOOL online_ability_commit(const OnlineBattleCommit *frame) {
    const DWORD code = frame->ability_code & 0xffff, key = decode_online_target(&frame->pose);
    const BOOL ground = online_ground_pose(&frame->pose), item = code == (ONLINE_COMMAND_ABILITY | 2);
    const DWORD identifier = (DWORD)frame->pose.position[3] >> 8;
    const BOOL cost = item ? (frame->reserved >= 1 && frame->reserved <= 65535 &&
        online_target_action_kind(&frame->pose) >= 128 && online_item_id_valid((WORD)identifier)) :
        (!frame->reserved && online_target_action_kind(&frame->pose) < 128);
    return (code == (ONLINE_COMMAND_ABILITY | 1) || code == (ONLINE_COMMAND_ABILITY | 5) || item) &&
        !!(frame->ability_code >> 16) != ground && online_ability_pose(&frame->pose) &&
        frame->pose.orientation[3] == 23 &&
        (ground ? !key : (key && (key & 0x10000 ? (key & 0xffff) <= 64 : key == frame->ability_code >> 16))) &&
        frame->targets && cost && frame->target_mode <= 511 &&
        !!(frame->target_mode & 256) == ground && online_ground_target_mode((BYTE)frame->target_mode) == ground;
}

static BOOL online_item_count_matches(const void *battle, const OnlineBattleCommit *frame) {
    if ((frame->ability_code & 0xffff) != (ONLINE_COMMAND_ABILITY | 2)) return TRUE;
    DWORD quantity;
    return online_ability_commit(frame) && online_inventory_count((const unsigned char *)battle + 0x1b8,
        (WORD)((DWORD)frame->pose.position[3] >> 8), &quantity) && quantity == frame->reserved;
}

static BOOL online_command_geometry_valid(const OnlineBattleCommit *frame) {
    for (unsigned i = 0; i < 4; ++i)
        if (!isfinite(frame->point[i]) || fabsf(frame->point[i]) > 10000 ||
            (!online_ground_pose(&frame->pose) && frame->point[i] != 0)) return FALSE;
    return online_ability_pose(&frame->pose) ? online_ability_commit(frame) :
        (!frame->targets && !frame->target_mode && !frame->reserved);
}

static BOOL select_online_command(OnlinePose *pose, const void *battle, const void *actor) {
    OnlineBattleCommit frame;
    OnlineBattleAck ack;
    if (!online_reliable_commands || !read_online_record(L"reverie_online_command_in.bin", &frame, sizeof(frame)) ||
        frame.scope != online_room_scope || !frame.scope ||
        !valid_online_pose(&frame.pose) || !valid_online_battle(&frame.pose) ||
        !online_command_geometry_valid(&frame) ||
        !(online_move_pose(&frame.pose) ? frame.ability_code == 0 : (online_basic_attack_commit(&frame) || online_ability_commit(&frame))) ||
        frame.pose.actor != online_peer_actor || frame.pose.peer != online_local_actor ||
        !online_command_frame_matches(&frame.pose, battle, actor) ||
        online_guest_already_accepted(&online_guest_accepted_turn, &frame) ||
        (read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &frame)))
        return FALSE;
    *pose = frame.pose;
    pose->attack = pose->interact = pose->recall = 0;
    online_guest_command = frame;
    online_guest_command_battle = battle;
    return TRUE;
}

static BOOL online_host_command_can_commit(const void *battle) {
    const OnlinePose *pose = &online_last_command_pose;
    if (online_move_pose(pose)) {
        void *queue, *record;
        WORD identifier;
        if (!timed_actor || !read_pointer((unsigned char *)timed_actor + 0x4f8, &queue) || !queue ||
            !read_pointer((unsigned char *)queue + 0x58, &record) || !record ||
            !read_process_memory(record, &identifier, sizeof(identifier)) || identifier != 1) return FALSE;
    }
    return online_command_hooks_installed && timed_battle == battle && timed_actor &&
        (online_move_pose(pose) || (pose->orientation[3] == 23 &&
                                  (pose->position[3] == REVERIE_BATTLE_BASIC_ATTACK || online_ability_pose(pose)))) && pose->scene == online_scene &&
        pose->encounter == online_encounter_token && pose->battle_turn == online_clock_turn &&
        pose->battle_flags == (ONLINE_BATTLE | ONLINE_CLOCK) &&
        online_pad_revision(pose) == online_host_menu.revision &&
        pose->time <= online_time() && online_time() - pose->time < ONLINE_PAD_EXPIRY_MS * 10000ull &&
        online_commands_acknowledged();
}

static BOOL special_battle_confirmation(const unsigned char *actor);

static BOOL stage_online_committed_move(unsigned char *battle, const void *actor) {
    DWORD state;
    BYTE flags;
    if (online_guest_command_battle != battle || !online_move_pose(&online_guest_command.pose) || guest_turn.actor != actor ||
        !read_process_memory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state)) ||
        state != REVERIE_BATTLE_MAIN_MENU ||
        !read_process_memory(battle + REVERIE_BATTLE_INPUT_FLAGS_OFFSET, &flags, sizeof(flags)) || (flags & 0x80) ||
        special_battle_confirmation(actor)) return FALSE;
    /* Stock's radial Move selection sets state 20. Its handler prepares the
       action and route before state 21; never jump straight to the cursor. */
    const DWORD prepare_move = 20;
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &prepare_move, sizeof(prepare_move));
    route_online_pad(&(const XINPUT_GAMEPAD){0});
    return TRUE;
}

static BOOL read_online_attack_identity(const void *battle, const void *actor, DWORD *key, WORD *identifier,
                                       WORD *target_character) {
    void *action, *owner, *target;
    BYTE kind;
    if (!actor || !read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) ||
        !action || !read_pointer((unsigned char *)action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &owner) || owner != actor ||
        !read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, sizeof(kind)) ||
        (kind != REVERIE_BATTLE_BASIC_ATTACK && !(kind >= 20 && kind <= 23) && kind != 30 && kind < 128) ||
        !online_picker_matches(&online_target_picker, battle, actor, 23) ||
        !read_pointer((unsigned char *)action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &target) ||
        !target || !(*key = online_target_key(battle, target)) || online_target_index(&online_target_picker, *key) < 0 ||
        !read_online_selected_ability(actor, identifier) || *identifier == 0xffff ||
        (kind == REVERIE_BATTLE_BASIC_ATTACK && !online_basic_attack_id(*identifier))) return FALSE;
    const int index = online_target_index(&online_target_picker, *key);
    if (online_target_picker.entries[index] != target) return FALSE;
    *target_character = online_battle_fighter(target);
    return *target_character != 0xffff;
}

static BOOL read_online_ability_identity(const void *battle, const void *actor, DWORD *key,
                                         WORD *identifier, WORD *target_character) {
    void *action, *owner;
    BYTE mode, kind;
    if (!actor || !read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) || !action ||
        !read_pointer((unsigned char *)action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &owner) || owner != actor ||
        !read_process_memory((unsigned char *)action + 0x90, &mode, 1)) return FALSE;
    if (!online_ground_target_mode(mode)) return read_online_attack_identity(battle, actor, key, identifier, target_character);
    if (!read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, 1) ||
        !((kind >= 20 && kind <= 23) || kind == 30 || kind >= 128) || !read_online_selected_ability(actor, identifier)) return FALSE;
    *key = 0; *target_character = 0xffff;
    return TRUE;
}

static BOOL capture_online_host_attack(OnlineBattleCommit *frame) {
    DWORD key;
    WORD identifier, target_character;
    if (!online_host_command_can_commit(timed_battle) || online_last_command_pose.orientation[3] != 23 ||
        !read_online_ability_identity(timed_battle, timed_actor, &key, &identifier, &target_character)) return FALSE;
    *frame = (OnlineBattleCommit){.scope = online_room_scope, .pose = online_last_command_pose};
    void *action;
    BYTE kind;
    if (!read_pointer((unsigned char *)timed_actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) || !action ||
        !read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, 1)) return FALSE;
    if (kind == REVERIE_BATTLE_BASIC_ATTACK) {
        frame->ability_code = ((DWORD)(target_character + 1) << 16) | ONLINE_COMMAND_BASIC_ATTACK | identifier;
        CopyMemory(frame->pose.magic, online_revision_pad_magic, 8);
        encode_online_target(&frame->pose, key, kind);
    } else {
        DWORD source;
        if (!online_ability_pose(&frame->pose) || !read_process_memory(
                (const unsigned char *)timed_battle + 0x81e8, &source, sizeof(source)) ||
            (source != 5 && source != 7 && source != 9) || (source == 9) != (kind >= 128)) return FALSE;
        frame->ability_code = ((DWORD)(target_character + 1) << 16) | ONLINE_COMMAND_ABILITY | (source == 5 ? 5 : source == 9 ? 2 : 1);
        if (source == 9 && (!online_item_id_valid(identifier) ||
            !online_inventory_count((unsigned char *)timed_battle + 0x1b8, identifier, &frame->reserved) ||
            !frame->reserved || frame->reserved > 65535)) return FALSE;
        encode_online_target(&frame->pose, key, kind);
        frame->pose.position[3] = (float)(((DWORD)identifier << 8) | kind);
        if (!read_online_target_geometry(timed_battle, timed_actor, frame) || !online_command_geometry_valid(frame)) return FALSE;
    }
    return TRUE;
}

static BOOL online_guest_attack_matches(const void *battle);
static BOOL online_guest_ability_matches(const void *battle);

static BOOL capture_online_guest_acceptance(void *action) {
    online_guest_acceptance.valid = FALSE;
    const void *battle = online_guest_command_battle, *actor = guest_turn.actor;
    void *current, *queue;
    if (!online_reliable_commands || !online_guest_actions || !online_combat_input || !coop_is_enabled() ||
        !online_dispatch_generation || online_guest_command.scope != online_room_scope ||
        !battle || battle != online_dispatched_battle || actor != online_dispatched_actor ||
        !actor || !read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &current) ||
        current != action || !read_pointer((const unsigned char *)actor + 0x4f8, &queue) || !queue ||
        !online_command_frame_matches(&online_guest_command.pose, battle, actor) ||
        !(online_basic_attack_commit(&online_guest_command) ? online_guest_attack_matches(battle) :
          online_guest_ability_matches(battle))) return FALSE;
    online_guest_acceptance = (OnlineCommandAcceptance){.command = online_guest_command,
        .battle = battle, .actor = actor, .queue = queue, .action = action,
        .generation = online_dispatch_generation, .thread = GetCurrentThreadId(), .valid = TRUE};
    return TRUE;
}

static BOOL online_guest_acceptance_matches(const void *battle, const void *actor, const void *queue) {
    const OnlineCommandAcceptance *accepted = &online_guest_acceptance;
    void *action;
    return accepted->valid && accepted->generation == online_dispatch_generation &&
        accepted->thread == GetCurrentThreadId() && accepted->command.scope == online_room_scope &&
        accepted->command.pose.scene == online_scene && accepted->command.pose.encounter == online_guest_active_encounter &&
        accepted->command.pose.battle_turn == guest_turn.armed_turn &&
        accepted->battle == battle && accepted->actor == actor &&
        accepted->queue == queue && battle == online_dispatched_battle && actor == online_dispatched_actor &&
        online_guest_command_battle == battle &&
        !memcmp(&accepted->command, &online_guest_command, sizeof(online_guest_command)) &&
        read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) && action == accepted->action;
}

static void *online_attack_record_hook(void *action) {
    if (online_guest_actions) capture_online_guest_acceptance(action);
    if (online_reliable_commands && online_host_actions && coop_is_enabled()) {
        void *current = NULL;
        OnlineBattleCommit candidate = {0};
        if (timed_battle == online_dispatched_battle && timed_actor == online_dispatched_actor && timed_actor &&
            read_pointer((unsigned char *)timed_actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &current) &&
            current == action && capture_online_host_attack(&candidate)) online_host_attack_candidate = candidate;
        else online_host_attack_candidate = (OnlineBattleCommit){0};
    }
    return original_online_attack_record(action);
}

static void *online_attack_lookup_hook(void *queue, WORD identifier) {
    void *expected = NULL;
    if (online_reliable_commands && online_guest_actions && online_guest_command_battle &&
        online_basic_attack_commit(&online_guest_command) && guest_turn.actor &&
        read_pointer((const unsigned char *)guest_turn.actor + 0x4f8, &expected) && expected == queue) {
        void *record = original_online_attack_lookup(queue,
            (WORD)(online_guest_command.ability_code & ONLINE_COMMAND_ID_MASK));
        if (record) return record;
        /* Preserve the native fallback if this actor lacks the host variant.
           Confirmation remains blocked until its actual ability ID matches. */
    }
    return original_online_attack_lookup(queue, identifier);
}

static BOOL online_guest_attack_matches(const void *battle) {
    DWORD key;
    WORD identifier, target_character;
    return online_guest_command_battle == battle && online_basic_attack_commit(&online_guest_command) &&
        read_online_attack_identity(battle, guest_turn.actor, &key, &identifier, &target_character) &&
        key == decode_online_target(&online_guest_command.pose) &&
        identifier == (WORD)(online_guest_command.ability_code & ONLINE_COMMAND_ID_MASK) &&
        (DWORD)(target_character + 1) == online_guest_command.ability_code >> 16;
}

static BOOL online_guest_ability_matches(const void *battle) {
    DWORD key;
    WORD identifier, target_character;
    OnlineBattleCommit actual = {0};
    void *action;
    BYTE kind;
    return battle && online_guest_command_battle == battle && online_guest_command.scope == online_room_scope &&
        online_ability_commit(&online_guest_command) &&
        online_command_frame_matches(&online_guest_command.pose, battle, guest_turn.actor) &&
        read_online_ability_identity(battle, guest_turn.actor, &key, &identifier, &target_character) &&
        read_pointer((unsigned char *)guest_turn.actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) && action &&
        read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, 1) &&
        kind == online_target_action_kind(&online_guest_command.pose) &&
        key == decode_online_target(&online_guest_command.pose) &&
        identifier == (DWORD)online_guest_command.pose.position[3] >> 8 &&
        (online_ground_pose(&online_guest_command.pose) || (DWORD)(target_character + 1) == online_guest_command.ability_code >> 16) &&
        read_online_target_geometry(battle, guest_turn.actor, &actual) &&
        actual.targets == online_guest_command.targets && actual.target_mode == online_guest_command.target_mode &&
        online_item_count_matches(battle, &online_guest_command) && online_move_points_match(actual.point, online_guest_command.point);
}

/* Resolve the host ID against native list metadata, including stock availability flags.
   The UI row's +8 is a descriptor index, not its visible row number. */
static int online_ability_row(void *menu, const void *descriptor, WORD identifier) {
    DWORD count;
    WORD rows;
    void *records, *entries;
    if (!descriptor || !menu || !read_process_memory(descriptor, &count, sizeof(count)) ||
        (count & 0x7fffffff) > 1024 ||
        !read_pointer((const unsigned char *)descriptor + 8, &records) || !records ||
        !read_process_memory((unsigned char *)menu + 0x1c0, &rows, sizeof(rows)) || rows > 1024 ||
        !read_pointer((unsigned char *)menu + 0x258, &entries) || !entries) return -1;
    count &= 0x7fffffff;
    int found = -1;
    for (WORD i = 0; i < rows; ++i) {
        const unsigned char *row = (unsigned char *)entries + i * 0x38;
        uintptr_t index;
        DWORD flags;
        WORD id;
        if (!read_process_memory(row + 8, &index, sizeof(index)) || index >= count ||
            !read_process_memory(row + 0x18, &flags, sizeof(flags)) || flags ||
            !read_process_memory((unsigned char *)records + index * 16 + 2, &id, sizeof(id)) || id != identifier) continue;
        if (found >= 0) return -1; /* Ambiguous descriptor identity must not choose arbitrarily. */
        found = (int)index;
    }
    return found;
}

static BOOL online_ability_list_pending(const void *battle) {
    return battle && online_reliable_commands && online_guest_actions && online_combat_input && coop_is_enabled() &&
        online_guest_command_battle == battle && online_guest_command.scope == online_room_scope &&
        online_ability_commit(&online_guest_command) &&
        online_command_frame_matches(&online_guest_command.pose, battle, guest_turn.actor);
}

static int online_ability_list_hook(void *battle, DWORD category, void *descriptor) {
    void *previous_battle = online_ability_list.battle, *previous_descriptor = online_ability_list.descriptor;
    const DWORD previous_category = online_ability_list.category;
    const int previous_row = online_ability_list.row;
    online_ability_list.battle = battle; online_ability_list.descriptor = descriptor;
    online_ability_list.category = category; online_ability_list.row = -1;
    const int result = original_online_ability_list(battle, category, descriptor);
    online_ability_list.battle = previous_battle; online_ability_list.descriptor = previous_descriptor;
    online_ability_list.category = previous_category; online_ability_list.row = previous_row;
    return result;
}

static uintptr_t online_ability_metadata_hook(void *menu) {
    if (online_ability_list_pending(online_ability_list.battle) && online_ability_list.row >= 0)
        return (uintptr_t)online_ability_list.row;
    typedef uintptr_t (*MetadataFn)(void *);
    const uintptr_t *methods = *(const uintptr_t **)menu;
    return ((MetadataFn)methods[0x130 / sizeof(uintptr_t)])(menu);
}

static BOOL stage_online_committed_ability(unsigned char *battle, const void *actor, DWORD state) {
    if (!online_ability_list_pending(battle) || guest_turn.actor != actor ||
        state != REVERIE_BATTLE_MAIN_MENU || special_battle_confirmation(actor)) return FALSE;
    BYTE flags;
    if (!read_process_memory(battle + REVERIE_BATTLE_INPUT_FLAGS_OFFSET, &flags, sizeof(flags)) || flags & 0x80) return FALSE;
    const DWORD category = online_guest_command.ability_code & 0x7fff;
    const DWORD prepare = category == 5 ? 5 : category == 2 ? 9 : 7;
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &prepare, sizeof(prepare));
    route_online_pad(&(const XINPUT_GAMEPAD){0});
    return TRUE;
}

static void online_command_commit_hook(void *queue) {
    void *battle = online_host_actions ? timed_battle : (void *)online_guest_tick_battle;
    const void *actor = online_host_actions ? timed_actor : guest_turn.actor;
    void *expected = NULL;
    const BOOL current = battle && actor &&
        read_pointer((const unsigned char *)actor + 0x4f8, &expected) && expected == queue;
    const BOOL host = current && online_reliable_commands && online_host_actions && coop_is_enabled() &&
        online_combat_input && online_host_command_can_commit(battle);
    const BOOL guest = online_guest_actions && coop_is_enabled() && online_combat_input &&
        current && online_guest_command_battle == battle &&
        (online_move_pose(&online_guest_command.pose) || online_guest_acceptance_matches(battle, actor, queue)) &&
        (!online_move_pose(&online_guest_command.pose) || online_move_waiting_battle != battle);
    const OnlineBattleCommit completed = online_guest_command;
    online_guest_acceptance.valid = FALSE; /* A native marker can consume this acceptance once. */
    OnlineBattleCommit accepted = online_move_pose(&online_last_command_pose)
        ? (OnlineBattleCommit){.scope = online_room_scope, .pose = online_last_command_pose}
        : online_host_attack_candidate;
    BYTE previous_ready = 0xff, ready = 0;
    const BOOL was_unmarked = read_process_memory((unsigned char *)queue + 0x84, &previous_ready, sizeof(previous_ready)) && !previous_ready;
    original_online_command_commit(queue);
    const BOOL marked = was_unmarked && read_process_memory((unsigned char *)queue + 0x84, &ready, sizeof(ready)) && ready == 1;
    if (host && marked && valid_online_pose(&accepted.pose) && valid_online_battle(&accepted.pose) &&
        online_command_geometry_valid(&accepted) &&
        (online_move_pose(&accepted.pose) || online_basic_attack_commit(&accepted) || online_ability_commit(&accepted)) &&
        accepted.scope == online_room_scope &&
        accepted.pose.encounter == online_encounter_token && accepted.pose.battle_turn == online_clock_turn) {
        online_pending_command = accepted;
        bind_online_random_turn(battle, actor, &accepted.pose, TRUE);
        online_command_pending_slots = online_battle_readiness.participants;
        online_commands_acknowledged();
    }
    if (guest && marked) {
        bind_online_random_turn(battle, actor, &completed.pose, TRUE);
        const OnlineBattleAck ack = {completed.scope, completed.pose.encounter, completed.pose.battle_turn};
        /* From this point on the stock executor owns item consumption. */
        if (online_command_ack_matches(&online_item_stage.key, &completed))
            online_item_stage = (OnlineItemStage){0};
        online_guest_accepted_turn = ack;
        online_guest_ack_check_at = 0;
        maintain_online_guest_ack(GetTickCount64());
        online_guest_command_battle = NULL;
    }
}

static struct {
    const void *cursor, *actor;
    BOOL active, valid;
    float point[4];
} online_move_context;

static BYTE online_move_point_hook(void *cursor, void *actor, float *point, float delta) {
    float previous[4];
    CopyMemory(previous, point, sizeof(previous));
    const BYTE result = original_online_move_point(cursor, actor, point, delta);
    if (!online_move_context.active || online_move_context.cursor != cursor ||
        online_move_context.actor != actor) return result;
    /* The stock helper may read a local stick. Replace its proposal before range/path checks. */
    CopyMemory(point, online_move_context.valid ? online_move_context.point : previous, sizeof(previous));
    return !online_move_points_match(previous, point);
}

static BYTE online_move_cursor_hook(void *cursor, void *actor, float delta) {
    void *battle = NULL, *expected_cursor = NULL;
    unsigned char *field = current_field_map();
    DWORD menu = 0;
    const BOOL current = coop_is_enabled() && online_combat_input && field && field == online_map &&
        read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) && battle &&
        read_pointer((unsigned char *)battle + 0x58, &expected_cursor) && expected_cursor == cursor &&
        read_process_memory((unsigned char *)battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &menu, sizeof(menu)) &&
        menu == 21;
    const BOOL guest = current && online_guest_actions && online_guest_tick_battle == battle;
    if (guest) online_move_waiting_battle = battle;
    OnlinePose pose;
    online_move_context.active = guest;
    online_move_context.cursor = cursor;
    online_move_context.actor = actor;
    const BOOL committed = guest && select_online_command(&pose, battle, actor) && online_move_pose(&pose);
    online_move_context.valid = guest && (committed ||
        (read_online_pose(&pose) && online_move_frame_matches(&pose, battle, actor)));
    if (online_move_context.valid) {
        CopyMemory(online_move_context.point, pose.orientation, sizeof(float) * 3);
        online_move_context.point[3] = pose.position[3];
    }
    const BYTE result = original_online_move_cursor(cursor, actor, delta);
    online_move_context.active = FALSE;
    if (guest && online_move_context.valid) {
        float accepted[4];
        if (read_online_move_point(actor, accepted) && online_move_points_match(accepted, online_move_context.point))
            online_move_waiting_battle = NULL;
    }
    if (current && online_host_actions && timed_battle == battle && timed_actor == actor && online_move_clock_flags) {
        online_move_publishing = TRUE;
        publish_online_battle(online_move_clock_flags, online_move_remaining_ms, online_battle_fighter(actor), 21);
        online_move_publishing = FALSE;
    }
    return result;
}

static BYTE online_ground_cursor_hook(void *battle, float delta) {
    void *cursor = NULL;
    const BOOL guest = online_guest_actions && online_combat_input && coop_is_enabled() &&
        online_guest_tick_battle == battle;
    const void *previous_cursor = online_move_context.cursor, *previous_actor = online_move_context.actor;
    const BOOL previous_active = online_move_context.active, previous_valid = online_move_context.valid;
    float previous_point[4]; CopyMemory(previous_point, online_move_context.point, sizeof(previous_point));
    online_move_context.active = guest;
    online_move_context.valid = guest && online_ability_list_pending(battle) && online_ground_pose(&online_guest_command.pose);
    read_pointer((unsigned char *)battle + 0x58, &cursor);
    online_move_context.cursor = cursor; online_move_context.actor = guest_turn.actor;
    if (online_move_context.valid) CopyMemory(online_move_context.point, online_guest_command.point, sizeof(online_move_context.point));
    const BYTE result = original_online_ground_cursor(battle, delta);
    online_move_context.cursor = previous_cursor; online_move_context.actor = previous_actor;
    online_move_context.active = previous_active; online_move_context.valid = previous_valid;
    CopyMemory(online_move_context.point, previous_point, sizeof(previous_point));
    return result;
}

static BOOL online_guest_expects_next_turn(const GuestTurn *turn, const OnlinePose *pose) {
    const DWORD previous = turn->armed_turn > turn->retired_turn ? turn->armed_turn : turn->retired_turn;
    return turn->encounter && turn->encounter == pose->encounter &&
        previous && pose->battle_turn > previous && pose->battle_turn - previous == 1 &&
        turn->preferred_turn != pose->battle_turn &&
        pose->battle_flags == (ONLINE_BATTLE | ONLINE_CLOCK | ONLINE_PAUSED) &&
        is_online_pad_pose(pose) &&
        pose->orientation[3] == (float)REVERIE_BATTLE_MAIN_MENU;
}

static BOOL online_guest_expects_opening_turn(const GuestTurn *turn, const OnlinePose *pose) {
    /* Host turn IDs are session-wide, not restarted at 1 for each encounter.
       Latch the first validated paused turn before any local actor is armed. */
    return turn->battle && turn->encounter && turn->encounter == pose->encounter &&
        !turn->actor && !turn->armed_turn && !turn->retired_turn && !turn->preferred_turn && pose->battle_turn &&
        (!turn->opening_turn || turn->opening_turn == pose->battle_turn) &&
        pose->battle_flags == (ONLINE_BATTLE | ONLINE_CLOCK | ONLINE_PAUSED) &&
        is_online_pad_pose(pose) && pose->orientation[3] == (float)REVERIE_BATTLE_MAIN_MENU;
}


/* One deterministic turn identity per player actor; preview/cache rolls and actual
   damage use separate scopes, so a cached critical roll cannot consume a hit's stream. */
typedef struct OnlineRandomLane {
    DWORD target, ability, option, force, rate, flags, calls;
} OnlineRandomLane;
typedef struct OnlineRandomTurn {
    const void *battle, *actor, *action;
    DWORD scope, scene, encounter, turn, fighter, seed, lane_count;
    OnlineRandomLane lanes[256];
} OnlineRandomTurn;
static OnlineRandomTurn online_random_turns[8];
/* Enemy ordinals are local to one roster slot between confirmed player
   actions. Never use engine pointers, elapsed frames or global RNG as seeds. */
typedef struct OnlineEnemyRolls {
    const void *battle, *manager;
    DWORD scope, scene, encounter, anchor, key, ordinals[64], calls[3];
    OnlineRandomTurn active;
} OnlineEnemyRolls;
static OnlineEnemyRolls online_enemy_rolls;
static BOOL online_enemy_roll_matches(const OnlineEnemyRolls *rolls, const void *action,
                                      const void *owner, const void *target);
static SRWLOCK online_random_lock = SRWLOCK_INIT;
static BOOL online_random_hooks_installed;
typedef void (*OnlineDamageRollFn)(void *, void *, BYTE, float, float, BYTE, BYTE);
typedef BYTE (*OnlineHitRollFn)(void *, void *, void *);
static OnlineDamageRollFn original_online_damage_roll;
static OnlineHitRollFn original_online_hit_roll;

static void bind_online_random_turn(const void *battle, const void *actor, const OnlinePose *pose, BOOL accepted) {
    void *action;
    if (!online_random_hooks_installed || !online_reliable_commands || !coop_is_enabled() ||
        !battle || !actor || pose->scene != online_scene || !pose->encounter || !pose->battle_turn ||
        online_battle_fighter(actor) != pose->battle_fighter ||
        !read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) || !action) return;
    AcquireSRWLockExclusive(&online_random_lock);
    OnlineRandomTurn *slot = NULL;
    for (unsigned i = 0; i < ARRAYSIZE(online_random_turns); ++i) {
        if (online_random_turns[i].actor == actor) { slot = &online_random_turns[i]; break; }
    }
    if (!slot) {
        for (unsigned i = 0; i < ARRAYSIZE(online_random_turns); ++i) {
            if (!online_random_turns[i].actor || online_random_turns[i].scope != online_room_scope ||
                online_random_turns[i].scene != pose->scene || online_random_turns[i].battle != battle ||
                online_random_turns[i].encounter != pose->encounter) { slot = &online_random_turns[i]; break; }
        }
    }
    if (slot) {
        if (slot->battle != battle || slot->action != action || slot->scope != online_room_scope ||
            slot->scene != pose->scene || slot->encounter != pose->encounter || slot->turn != pose->battle_turn ||
            slot->fighter != pose->battle_fighter) {
            DWORD seed = battle_random_mix(online_room_scope);
            seed = battle_random_mix(seed ^ pose->scene);
            seed = battle_random_mix(seed ^ pose->encounter);
            seed = battle_random_mix(seed ^ pose->battle_turn);
            seed = battle_random_mix(seed ^ pose->battle_fighter);
            *slot = (OnlineRandomTurn){.battle = battle, .actor = actor, .action = action, .scope = online_room_scope,
                .scene = pose->scene, .encounter = pose->encounter, .turn = pose->battle_turn,
                .fighter = pose->battle_fighter, .seed = seed};
        }
        if (accepted) { slot->lane_count = 0; ZeroMemory(slot->lanes, sizeof(slot->lanes)); }
    }
    ReleaseSRWLockExclusive(&online_random_lock);
}

/* One damage record identifies an actual invocation, not a command to
   subtract HP. A replayed record cannot produce an extra damage call. */
typedef struct OnlineDamageRow {
    DWORD anchor, turn, source, actor, skill, target, victim, option, force, rate, flags, hit;
    DWORD hp, maximum, amount;
} OnlineDamageRow;
typedef struct OnlineDamageFrame {
    char magic[8];
    DWORD scope, scene, encounter, count;
    OnlineDamageRow rows[32];
} OnlineDamageFrame;
_Static_assert(sizeof(OnlineDamageFrame) == 1944, "damage wire format");
typedef struct OnlineDamageContext {
    const void *action, *target;
    DWORD scope, scene, encounter;
    OnlineDamageRow row;
} OnlineDamageContext;
static _Thread_local OnlineDamageContext *online_damage_context;
static OnlineDamageFrame damage_history;
static SRWLOCK damage_lock = SRWLOCK_INIT;
static void (*original_regular_hp)(void *, int);

static BOOL same_damage_hit(const OnlineDamageRow *a, const OnlineDamageRow *b) {
    return !memcmp(a, b, offsetof(OnlineDamageRow, hp));
}

static BOOL valid_damage_row(const OnlineDamageRow *r) {
    return r->turn && r->hit && r->hp && r->hp <= r->maximum && r->maximum <= MAXLONG &&
        r->amount && r->amount <= MAXLONG && r->option <= 255 && r->flags <= 65535 &&
        r->skill <= 0xffffff && (WORD)r->skill != 65535 && r->actor < 65535 && r->victim < 65535 &&
        ((r->source == r->actor + 1 && r->anchor == r->turn) || (r->source > 65536 && r->source <= 65600)) &&
        (r->target == r->victim + 1 || (r->target > 65536 && r->target <= 65600)) &&
        (r->force & 0x7f800000) != 0x7f800000 && (r->rate & 0x7f800000) != 0x7f800000;
}

static void publish_damage_hit(const OnlineDamageContext *ctx) {
    OnlineDamageFrame *frame = &damage_history;
    AcquireSRWLockExclusive(&damage_lock);
    if (frame->scope != ctx->scope || frame->scene != ctx->scene || frame->encounter != ctx->encounter) {
        *frame = (OnlineDamageFrame){.scope = ctx->scope,
            .scene = ctx->scene, .encounter = ctx->encounter};
        CopyMemory(frame->magic, "RVDM0001", sizeof(frame->magic));
    }
    for (DWORD i = 0; i < frame->count; ++i) {
        if (same_damage_hit(&frame->rows[i], &ctx->row)) {
            ReleaseSRWLockExclusive(&damage_lock);
            return;
        }
    }
    if (frame->count == ARRAYSIZE(frame->rows)) {
        --frame->count;
        memmove(frame->rows, frame->rows + 1, frame->count * sizeof(ctx->row));
    }
    frame->rows[frame->count++] = ctx->row;
    write_online_frame(L"reverie_online_damage_out.bin", L"reverie_online_damage_out.tmp", frame, sizeof(*frame));
    ReleaseSRWLockExclusive(&damage_lock);
}

static int resolve_damage_hit(const OnlineDamageContext *ctx, int local) {
    OnlineDamageFrame frame;
    if (!read_online_record(L"reverie_online_damage_in.bin", &frame, sizeof(frame)) ||
        memcmp(frame.magic, "RVDM0001", 8) || frame.scope != ctx->scope || frame.scene != ctx->scene ||
        frame.encounter != ctx->encounter || !frame.count || frame.count > ARRAYSIZE(frame.rows)) return local;
    int amount = local;
    const OnlineDamageRow empty = {0};
    for (DWORD i = 0; i < ARRAYSIZE(frame.rows); ++i) {
        const OnlineDamageRow *r = frame.rows + i;
        if (i >= frame.count) {
            if (memcmp(r, &empty, sizeof(empty))) return local;
            continue;
        }
        if (!valid_damage_row(r)) return local;
        for (DWORD j = 0; j < i; ++j) if (same_damage_hit(r, frame.rows + j)) return local;
        if (same_damage_hit(r, &ctx->row) && r->hp == ctx->row.hp && r->maximum == ctx->row.maximum)
            amount = (int)r->amount;
    }
    return amount;
}

static int online_regular_hp_hook(void *target, int amount, const void *action) {
    OnlineDamageContext *ctx = online_damage_context;
    if (ctx && ctx->action == action && ctx->target == target) {
        online_damage_context = NULL;
        ctx->row.amount = (DWORD)amount;
        if (amount > 0 && ctx->scope && ctx->scope == online_room_scope && ctx->scene == online_scene &&
            online_host_actions != online_guest_actions &&
            ctx->encounter == (online_host_actions ? online_encounter_token : online_guest_active_encounter) &&
            read_process_memory((BYTE *)target + REVERIE_BATTLE_ENTRY_HP_OFFSET, &ctx->row.hp, sizeof(DWORD) * 2) &&
            valid_damage_row(&ctx->row)) {
            if (online_host_actions) publish_damage_hit(ctx);
            else amount = resolve_damage_hit(ctx, amount);
        }
    }
    original_regular_hp(target, amount);
    return amount;
}

static BOOL online_random_seed(const void *action, const void *source, const void *target,
                               DWORD family, const OnlineRandomLane *parameters, DWORD *seed, OnlineDamageContext *damage) {
    if (!online_random_hooks_installed || !online_reliable_commands || !coop_is_enabled() || !action || !target)
        return FALSE;
    void *owner, *queue, *record;
    BYTE kind;
    WORD ability;
    if (!read_pointer((const unsigned char *)action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &owner) ||
        !owner || (source && source != owner) ||
        !read_process_memory((const unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, sizeof(kind)) ||
        !read_pointer((unsigned char *)owner + 0x4f8, &queue) || !queue ||
        !read_pointer((unsigned char *)queue + 0x58, &record) || !record ||
        !read_process_memory(record, &ability, sizeof(ability))) return FALSE;
    BOOL found = FALSE;
    AcquireSRWLockExclusive(&online_random_lock);
    for (unsigned i = 0; i <= ARRAYSIZE(online_random_turns); ++i) {
        const BOOL enemy = i == ARRAYSIZE(online_random_turns);
        OnlineRandomTurn *turn = enemy ? &online_enemy_rolls.active : &online_random_turns[i];
        const DWORD encounter = online_host_actions ? online_encounter_token : online_guest_active_encounter;
        if (turn->actor != owner || turn->fighter != online_battle_fighter(owner) ||
            turn->scope != online_room_scope || turn->scene != online_scene ||
            turn->encounter != encounter || !encounter) continue;
        if (enemy ? !online_enemy_roll_matches(&online_enemy_rolls, action, owner, target)
                  : turn->action != action) continue;
        const DWORD key = online_target_key(turn->battle, target);
        if (!key) break;
        DWORD ordinal = 0;
        OnlineRandomLane lane = parameters ? *parameters : (OnlineRandomLane){0};
        lane.target = key; lane.ability = ((DWORD)kind << 16) | ability;
        if (family == 2) {
            OnlineRandomLane *current = NULL;
            for (DWORD j = 0; j < turn->lane_count; ++j)
                if (!memcmp(&turn->lanes[j], &lane, offsetof(OnlineRandomLane, calls))) { current = &turn->lanes[j]; break; }
            if (!current && turn->lane_count < ARRAYSIZE(turn->lanes)) {
                current = &turn->lanes[turn->lane_count++]; *current = lane;
            }
            if (!current || current->calls == MAXDWORD) break;
            ordinal = current->calls++;
            if (damage) {
                *damage = (OnlineDamageContext){.action = action, .target = target, .scope = turn->scope,
                    .scene = turn->scene, .encounter = encounter,
                    .row = {.anchor = enemy ? online_enemy_rolls.anchor : turn->turn, .turn = turn->turn,
                        .source = enemy ? online_enemy_rolls.key : turn->fighter + 1, .actor = turn->fighter,
                        .skill = lane.ability, .target = key, .victim = online_battle_fighter(target),
                        .option = lane.option, .force = lane.force, .rate = lane.rate,
                        .flags = lane.flags, .hit = ordinal + 1}};
            }
        }
        DWORD value = turn->seed ^ battle_random_mix(family) ^ battle_random_mix(ordinal);
        DWORD parts[6];
        CopyMemory(parts, &lane, sizeof(parts));
        for (unsigned j = 0; j < ARRAYSIZE(parts); ++j)
            value = battle_random_mix(value ^ parts[j]);
        *seed = value;
        found = TRUE;
        break;
    }
    ReleaseSRWLockExclusive(&online_random_lock);
    return found;
}

static void online_damage_roll_hook(void *action, void *target, BYTE option, float force, float rate,
                                   BYTE applying, BYTE extra) {
    OnlineRandomLane parameters = {.option = option, .flags = applying | ((DWORD)extra << 8)};
    CopyMemory(&parameters.force, &force, sizeof(force));
    CopyMemory(&parameters.rate, &rate, sizeof(rate));
    DWORD seed;
    BattleRandomScope scope = {0};
    OnlineDamageContext damage = {0};
    OnlineDamageContext *previous = online_damage_context;
    if (isfinite(force) && isfinite(rate) && online_random_seed(action, NULL, target, 2, &parameters, &seed, &damage))
        battle_random_enter(&scope, seed);
    online_damage_context = damage.action ? &damage : NULL;
    original_online_damage_roll(action, target, option, force, rate, applying, extra);
    online_damage_context = previous;
    battle_random_leave(&scope);
}

static BYTE online_hit_roll_hook(void *action, void *source, void *target) {
    DWORD seed;
    BattleRandomScope scope = {0};
    if (online_random_seed(action, source, target, 1, NULL, &seed, NULL)) battle_random_enter(&scope, seed);
    const BYTE result = original_online_hit_roll(action, source, target);
    battle_random_leave(&scope);
    return result;
}

static void make_relative_jump(unsigned char *bytes, const unsigned char *site, const unsigned char *target);

typedef WORD (*OnlineAlgoFn)(void *queue);
static OnlineAlgoFn original_online_algo;

/* Both callers pass the actor's queue in RCX and consume AX. Scope the
   synchronous AlgoScript evaluation, not the whole AI tick or the camera.
   Re-evaluation of the same decision must not advance damage/hit streams. */
typedef struct OnlineAiRow {
    DWORD anchor, key, fighter, ordinal, phase, call, choice, selector;
    WORD targets[4];
} OnlineAiRow;
typedef struct OnlineAiFrame {
    char magic[8];
    DWORD scope, scene, encounter, count;
    OnlineAiRow rows[16];
} OnlineAiFrame;
_Static_assert(sizeof(OnlineAiFrame) == 664, "AI frame layout");
static OnlineAiFrame online_ai_history;

static BOOL same_ai_call(const OnlineAiRow *a, const OnlineAiRow *b) {
    return !memcmp(a, b, 6 * sizeof(DWORD));
}

/* Both engine consumers search the local descriptor table by its first WORD.
   Never substitute a missing or ambiguous descriptor from another process. */
static BOOL online_ai_available(const BYTE *queue, WORD choice) {
    DWORD count;
    void **table;
    if (choice == 0xffff || !read_process_memory(queue + 8, &count, sizeof(count)) ||
        !(count &= 0x7fffffffu) || count > 1024 ||
        !read_pointer(queue + 0x10, (void **)&table) || !table) return FALSE;
    unsigned matches = 0;
    for (DWORD i = 0; i < count; ++i) {
        void *descriptor;
        WORD id;
        if (!read_pointer(table + i, &descriptor) || !descriptor ||
            !read_process_memory(descriptor, &id, sizeof(id))) return FALSE;
        if (id == choice) ++matches;
    }
    return matches == 1;
}

static BOOL read_online_ai(OnlineAiFrame *out, DWORD scope, DWORD scene, DWORD encounter) {
    OnlineAiFrame frame;
    if (!online_guest_actions || !read_online_record(L"reverie_online_ai_in.bin", &frame, sizeof(frame)) ||
        memcmp(frame.magic, "RVAI0003", 8) || frame.scope != scope || frame.scene != scene ||
        frame.encounter != encounter || !frame.count || frame.count > ARRAYSIZE(frame.rows)) return FALSE;
    for (DWORD i = 0; i < ARRAYSIZE(frame.rows); ++i) {
        const OnlineAiRow *r = frame.rows + i;
        if (i >= frame.count) {
            const OnlineAiRow empty = {0};
            if (memcmp(r, &empty, sizeof(empty))) return FALSE;
            continue;
        }
        if (r->key <= 65536 || r->key > 65600 || r->fighter >= 65535 || !r->ordinal ||
            !r->call) return FALSE;
        if ((r->phase >> 24) == 1) {
            if (!(r->phase & 0xff00) || !(WORD)r->choice || (r->choice >> 16) == 65535 ||
                !r->selector || r->selector > 256) return FALSE;
            BOOL centered = FALSE;
            for (DWORD k = 0; k < ARRAYSIZE(r->targets); ++k) {
                if (!r->targets[k]) continue;
                if (k && !r->targets[k - 1]) return FALSE;
                for (DWORD j = 0; j < k; ++j) if (r->targets[j] == r->targets[k]) return FALSE;
                if (r->targets[k] == (WORD)r->choice) centered = TRUE;
            }
            if (!centered) return FALSE;
        } else {
            if ((r->phase != 6 && r->phase != 10) || r->choice >= 65535 || r->selector) return FALSE;
            for (DWORD k = 0; k < ARRAYSIZE(r->targets); ++k) if (r->targets[k]) return FALSE;
        }
        for (DWORD j = 0; j < i; ++j)
            if (same_ai_call(r, frame.rows + j)) return FALSE;
    }
    *out = frame;
    return TRUE;
}

static void publish_online_ai(OnlineAiFrame *request, DWORD choice) {
    OnlineAiRow *row = request->rows;
    if (online_host_actions) {
        OnlineAiFrame *history = &online_ai_history;
        AcquireSRWLockExclusive(&online_random_lock);
        if (memcmp(history, request, 20)) *history = *request;
        for (DWORD i = 0; i < history->count; ++i) {
            if (same_ai_call(&history->rows[i], row)) {
                ReleaseSRWLockExclusive(&online_random_lock);
                return;
            }
        }
        if (history->count == ARRAYSIZE(history->rows)) {
            --history->count;
            memmove(history->rows, history->rows + 1, history->count * sizeof(*row));
        }
        row->choice = choice;
        history->rows[history->count++] = *row;
        write_online_frame(L"reverie_online_ai_out.bin", L"reverie_online_ai_out.tmp", history, sizeof(*history));
        ReleaseSRWLockExclusive(&online_random_lock);
        return;
    }
}

static WORD online_ai_choice(void *queue, OnlineAiFrame *request, WORD local) {
    OnlineAiRow *row = request->rows;
    if (!row->call || !online_ai_available(queue, local)) return local;
    if (online_host_actions) {
        publish_online_ai(request, local);
        return local;
    }
    OnlineAiFrame frame;
    if (!read_online_ai(&frame, request->scope, request->scene, request->encounter)) return local;
    WORD result = local;
    for (DWORD i = 0; i < frame.count; ++i)
        if (same_ai_call(&frame.rows[i], row)) result = (WORD)frame.rows[i].choice;
    return result != local && online_ai_available(queue, result) ? result : local;
}

static BOOL online_decision_seed(void *queue, const void *expected_actor, DWORD domain, DWORD *seed, DWORD phase, OnlineAiFrame *request) {
    void *owner, *current_queue, *active;
    BOOL matched = FALSE;
    if (queue && online_reliable_commands && online_random_hooks_installed && coop_is_enabled() &&
        online_random_tick_battle && read_pointer((unsigned char *)queue + 0x50, &owner) && owner &&
        (!expected_actor || expected_actor == owner) &&
        read_pointer((unsigned char *)owner + 0x4f8, &current_queue) && current_queue == queue) {
        const DWORD encounter = online_host_actions ? online_encounter_token : online_guest_active_encounter;
        OnlineEnemyRolls *rolls = &online_enemy_rolls;
        AcquireSRWLockExclusive(&online_random_lock);
        if (rolls->active.actor == owner && rolls->battle == online_random_tick_battle &&
            rolls->scope == online_room_scope && rolls->scene == online_scene &&
            encounter && rolls->encounter == encounter && rolls->manager &&
            read_pointer(online_random_tick_battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &active) &&
            active == rolls->manager &&
            read_pointer((const unsigned char *)rolls->manager + REVERIE_CURRENT_TURN_OFFSET, &active) &&
            active == owner && online_battle_fighter(owner) == rolls->active.fighter &&
            online_target_key(rolls->battle, owner) == rolls->key) {
            *seed = battle_random_mix(rolls->active.seed ^ domain);
            if (request) {
                DWORD *call = &rolls->calls[phase >= 0x1000000 ? 2 : phase == 10];
                if (*call != MAXDWORD) {
                    memcpy(request->magic, "RVAI0003", 8);
                    request->scope = rolls->scope;
                    request->scene = rolls->scene;
                    request->encounter = encounter;
                    request->rows[0] = (OnlineAiRow){rolls->anchor, rolls->key, rolls->active.fighter,
                        rolls->active.turn, phase, ++*call, 0, 0, {0}};
                }
            }
            matched = TRUE;
        }
        ReleaseSRWLockExclusive(&online_random_lock);
    }
    return matched;
}

static WORD online_algo_decide(void *queue, DWORD phase) {
    BattleRandomScope scope = {0};
    OnlineAiFrame request = {0};
    DWORD seed;
    if (online_decision_seed(queue, NULL, 0x414c474fu, &seed, phase, &request))
        battle_random_enter(&scope, seed);
    const WORD result = original_online_algo(queue);
    battle_random_leave(&scope);
    return online_ai_choice(queue, &request, result);
}

static WORD online_algo_hook(void *queue) { return online_algo_decide(queue, 6); }
static WORD online_algo_second_hook(void *queue) { return online_algo_decide(queue, 10); }

typedef BYTE (*OnlineEnemyTargetsFn)(void *, void *, void *, BYTE, BYTE, BYTE);
static OnlineEnemyTargetsFn original_enemy_targets;

/* 0xc81eb runs after the shuffle but before native range/eligibility checks.
   Reorder only engine candidates. Never inject a pointer or a position. */
typedef struct OnlineAiTarget {
    void *action;
    const BYTE *battle;
    WORD ability;
    DWORD selector;
    BOOL direct;
    OnlineAiRow host;
    void *candidates[4];
    DWORD candidate_count;
} OnlineAiTarget;
static _Thread_local OnlineAiTarget *online_ai_target;
typedef uintptr_t (*OnlineAiSetupFn)(void *, void *, BYTE);
static OnlineAiSetupFn original_ai_setup;
static BOOL reaction_healthy_ally(const unsigned char *entry);

static WORD online_ai_party_key(const BYTE *battle, const BYTE *entry) {
    void *parent;
    if (!reaction_healthy_ally(entry) ||
        !read_pointer(entry + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &parent) || parent != battle ||
        active_battle_slot(battle, entry) < 0) return 0;
    return (WORD)online_target_key(battle, entry);
}

static uintptr_t online_ai_setup_hook(void *action, void *descriptor, BYTE reset, BattleTargetList *list) {
    OnlineAiTarget *target = online_ai_target;
    WORD id;
    BYTE type;
    if (target && action == target->action && reset && descriptor &&
        read_process_memory(descriptor, &id, sizeof(id)) && id == target->ability &&
        read_process_memory((BYTE *)descriptor + 0x88, &type, 1) &&
        !(type <= 0x35 && ((1ull << type) & 0x200001a0020000ull))) {
        const DWORD count = list->count & 0x7fffffffu;
        void *nodes[64];
        if (count && count <= ARRAYSIZE(nodes) && list->entries &&
            read_process_memory(list->entries, nodes, count * sizeof(void *))) {
            target->selector = (DWORD)type + 1;
            target->direct = type <= 0x34 && ((1ull << type) & 0x1c000000083c00ull);
            DWORD index = 0, matches = 0;
            for (DWORD i = 0; i < count; ++i) {
                const WORD key = online_ai_party_key(target->battle, nodes[i]);
                if (!key) continue;
                if (target->candidate_count == ARRAYSIZE(target->candidates)) {
                    target->selector = 0;
                    return original_ai_setup(action, descriptor, reset);
                }
                target->candidates[target->candidate_count++] = nodes[i];
                if (key == (WORD)target->host.choice) {
                    ++matches;
                    index = i;
                }
            }
            if (target->host.selector == target->selector) {
                if (matches == 1 && index) {
                    CopyMemory(list->entries + 1, nodes, index * sizeof(void *));
                    list->entries[0] = nodes[index];
                }
            }
        }
    }
    return original_ai_setup(action, descriptor, reset);
}

/* For position-based attacks the engine copies candidate->model->position
   into action + 0xd0. An unrelated ground point has no unambiguous party key. */
static WORD online_ai_center(const OnlineAiTarget *target, void *actor) {
    const BYTE *action = target->action;
    void *selected;
    float point[4];
    if (!read_pointer(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &selected)) return 0;
    if (!target->direct && (selected || !read_online_move_point(actor, point))) return 0;
    WORD key = 0;
    for (DWORD i = 0; i < target->candidate_count; ++i) {
        const BYTE *entry = target->candidates[i];
        if (target->direct) {
            if (entry != selected) continue;
        } else {
            void *model;
            float position[3];
            if (!read_pointer(entry + REVERIE_CURRENT_ACTOR_OFFSET, &model) || !model ||
                !read_process_memory((BYTE *)model + REVERIE_FIELD_ACTOR_POSITION_OFFSET,
                                     position, sizeof(position))) return 0;
            if (memcmp(position, point, sizeof(position))) continue;
        }
        if (key || !(key = online_ai_party_key(target->battle, entry))) return 0;
    }
    return key;
}

static void sync_online_ai_group(const OnlineAiTarget *target, void *actor, OnlineAiFrame *request) {
    const BYTE *action = target->action;
    void *owner, *current, *members[4], *ordered[4];
    BattleTargetList list;
    if (!target->selector || !target->candidate_count ||
        (!online_host_actions && target->host.selector != target->selector) ||
        !read_pointer((BYTE *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &current) || current != action ||
        !read_pointer(action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &owner) || owner != actor ||
        !read_process_memory(action + REVERIE_BATTLE_ACTION_TARGETS_OFFSET, &list, sizeof(list))) return;
    const DWORD count = list.count & 0x7fffffffu;
    if (!count || count > ARRAYSIZE(members) || !list.entries ||
        !read_process_memory(list.entries, members, count * sizeof(void *))) return;
    const WORD center = online_ai_center(target, actor);
    if (!center) return;
    OnlineAiRow *row = request->rows;
    row->selector = target->selector;
    BOOL included = FALSE;
    for (DWORD i = 0; i < count; ++i) {
        const WORD key = online_ai_party_key(target->battle, members[i]);
        if (!key) return;
        for (DWORD j = 0; j < i; ++j) if (row->targets[j] == key) return;
        row->targets[i] = key;
        if (key == center) included = TRUE;
    }
    if (!included) return;
    if (online_host_actions) {
        publish_online_ai(request, ((DWORD)target->ability << 16) | center);
        return;
    }
    /* No change to membership, capacity or count. Require the exact same set. */
    if (!online_guest_actions || count < 2 || center != (WORD)target->host.choice ||
        (count < 4 && target->host.targets[count])) return;
    for (DWORD i = 0; i < count; ++i) {
        DWORD j = 0;
        while (j < count && row->targets[j] != target->host.targets[i]) ++j;
        if (j == count) return;
        ordered[i] = members[j];
    }
    if (memcmp(ordered, members, count * sizeof(void *)))
        CopyMemory(list.entries, ordered, count * sizeof(void *));
}

static BYTE online_enemy_targets_hook(void *queue, void *actor, void *descriptor,
                                      BYTE mode, BYTE check, BYTE extra) {
    BattleRandomScope scope = {0};
    OnlineAiFrame request = {0};
    OnlineAiTarget target = {.battle = online_random_tick_battle};
    DWORD seed;
    const DWORD args = mode | ((DWORD)check << 8) | ((DWORD)extra << 16);
    const BOOL tracked = actor && descriptor && online_decision_seed(queue, actor, 0x54475400u ^ args,
        &seed, 0x1000000u | args, check ? &request : NULL);
    const OnlineAiRow *call = request.rows;
    if (call->call && read_process_memory(descriptor, &target.ability, 2) && target.ability != 0xffff &&
        read_pointer((BYTE *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &target.action) && target.action) {
        OnlineAiFrame frame;
        if (online_guest_actions && read_online_ai(&frame, request.scope, request.scene, request.encounter)) {
            for (DWORD i = 0; i < frame.count; ++i) {
                const OnlineAiRow *row = frame.rows + i;
                if (same_ai_call(row, call) && row->choice >> 16 == target.ability)
                    target.host = *row;
            }
        }
    }
    OnlineAiTarget *previous = online_ai_target;
    online_ai_target = target.action ? &target : NULL;
    if (tracked) battle_random_enter(&scope, seed);
    const BYTE result = original_enemy_targets(queue, actor, descriptor, mode, check, extra);
    battle_random_leave(&scope);
    online_ai_target = previous;
    if (result && target.action) sync_online_ai_group(&target, actor, &request);
    return result;
}

static void write_online_hp_relay(BYTE *relay) {
    /* Native continuation uses R12D for the attacker's statistics and
       damage number. Keep both consistent with the actual HP call. */
    const uintptr_t callback = (uintptr_t)online_regular_hp_hook;
    BYTE code[] = {0x48,0x83,0xec,0x28, 0x4d,0x89,0xf0, 0x48,0xb8,0,0,0,0,0,0,0,0,
                   0xff,0xd0, 0x41,0x89,0xc4, 0x48,0x83,0xc4,0x28, 0xc3};
    CopyMemory(code + 9, &callback, sizeof(callback));
    CopyMemory(relay, code, sizeof(code));
}

static void maybe_install_online_battle_random(void) {
    static BOOL attempted;
    if (attempted || local_build || !online_reliable_commands || !online_combat_input ||
        (!online_host_actions && !online_guest_actions)) return;
    attempted = TRUE;
    static const BYTE algo_call[] = {0x48,0x8d,0x15,0x5d,0xd8,0xb4,0,0x44,0x0f,0xb7,0x88,0xe0,9,0,0,
                                    0xe8,0x38,8,0x4d,0};
    const struct { DWORD rva; BYTE original[5]; BYTE kind; } calls[] = {
        {0x119a58, {0xe8,0x53,0x50,0xfd,0xff}, 6},
        {0xc81eb, {0xe8,0xa0,0x5d,0x04,0x00}, 5},
        {0xcc78a, {0xe8, 0xc1, 0xa3, 0xff, 0xff}, 3},
        {0xd0045, {0xe8, 0x06, 0x6b, 0xff, 0xff}, 3},
        {0xd1e83, {0xe8, 0xc8, 0x4c, 0xff, 0xff}, 3},
        {0xd1fd5, {0xe8, 0x76, 0x4b, 0xff, 0xff}, 3},
        {0xd2863, {0xe8, 0xe8, 0x42, 0xff, 0xff}, 3},
        {0xd38b4, {0xe8, 0x97, 0x32, 0xff, 0xff}, 3},
        {0xe7754, {0xe8, 0xf7, 0xf3, 0xfd, 0xff}, 3},
        {0x0d1d5a, {0xe8,0x31,0xfc,0xff,0xff}, 2}, {0x0d2754, {0xe8,0x37,0xf2,0xff,0xff}, 4},
        {0x1038d4, {0xe8,0xb7,0x1c,0x01,0x00}, 1}, {0x159494, {0xe8,0xf7,0xc0,0xfb,0xff}, 1},
        {0x1594b9, {0xe8,0xd2,0xc0,0xfb,0xff}, 1}, {0x168548, {0xe8,0x43,0xd0,0xfa,0xff}, 1},
        {0x1c621c, {0xe8,0x6f,0xf3,0xf4,0xff}, 1}, {0x5bccc4, {0xe8,0xc7,0x88,0xb5,0xff}, 1},
        {0x5bcfde, {0xe8,0xad,0x85,0xb5,0xff}, 1}, {0x0cda79, {0xe8,0x32,0xf3,0x05,0x00}, 0},
        {0x11580b, {0xe8,0xa0,0x75,0x01,0x00}, 0}, {0x12f67f, {0xe8,0x2c,0xd7,0xff,0xff}, 0},
        {0x5bd9d3, {0xe8,0xd8,0xf3,0xb6,0xff}, 0}, {0x5c0d13, {0xe8,0x98,0xc0,0xb6,0xff}, 0},
        {0x5c0f3d, {0xe8,0x6e,0xbe,0xb6,0xff}, 0}
    };
    BYTE *base = (BYTE *)GetModuleHandleW(NULL);
    static const BYTE stack[] = {0x48,0x81,0xec,0x68,1,0,0};
    static const BYTE vector[] = {0x48,0x8b,0x44,0x24,0x38,0x48,0x8b,0x1c,0xc8};
    static const BYTE count[] = {0x8b,0x44,0x24,0x30};
    if (memcmp(base + 0xc6b74, stack, sizeof(stack)) ||
        memcmp(base + 0xc830a, vector, sizeof(vector)) ||
        memcmp(base + 0xc82e8, count, sizeof(count)) ||
        memcmp(base + 0xd19b4, algo_call, sizeof(algo_call)) ||
        memcmp(base + 0xc1f218, "AlgoScript", sizeof("AlgoScript"))) return;
    for (unsigned i = 0; i < ARRAYSIZE(battle_random_sites); ++i)
        if (memcmp(base + battle_random_sites[i].rva, battle_random_sites[i].original, battle_random_sites[i].size)) return;
    for (unsigned i = 0; i < ARRAYSIZE(calls); ++i)
        if (memcmp(base + calls[i].rva, calls[i].original, 5)) return;
    if (!battle_random_initialize()) return;
    const SIZE_T call_offset = ARRAYSIZE(battle_random_sites) * 256;
    BYTE *relays = allocate_near_main_module(call_offset + ARRAYSIZE(calls) * 32);
    if (!relays) return;
    original_online_damage_roll = (OnlineDamageRollFn)(base + 0x115590);
    original_online_hit_roll = (OnlineHitRollFn)(base + 0x12cdb0);
    original_online_algo = (OnlineAlgoFn)(base + 0xd1990);
    original_regular_hp = (void (*)(void *, int))(base + 0xeeab0);
    original_ai_setup = (OnlineAiSetupFn)(base + 0x10df90);
    original_enemy_targets = (OnlineEnemyTargetsFn)(base + 0xc6b50);
    for (unsigned i = 0; i < ARRAYSIZE(battle_random_sites); ++i)
        if (!battle_random_relay(relays + i * 256, 256, (DWORD *)(base + REVERIE_RANDOM_COUNTER_RVA),
                                battle_random_sites[i].reg, battle_random_sites[i].writing)) {
            VirtualFree(relays, 0, MEM_RELEASE); return;
        }
    for (unsigned i = 0; i < ARRAYSIZE(calls); ++i) {
        BYTE *relay = relays + call_offset + i * 32;
        if (calls[i].kind == 6) {
            write_online_hp_relay(relay);
            continue;
        }
        if (calls[i].kind == 5) {
            /* r9 = caller rsp + 0x30, plus 8 for our return address. */
            const BYTE vector_arg[] = {0x4c,0x8d,0x4c,0x24,0x38};
            CopyMemory(relay, vector_arg, sizeof(vector_arg));
            write_absolute_jump(relay + sizeof(vector_arg), (uintptr_t)online_ai_setup_hook);
            continue;
        }
        write_absolute_jump(relay,
            calls[i].kind == 4 ? (uintptr_t)online_algo_second_hook :
            calls[i].kind == 3 ? (uintptr_t)online_enemy_targets_hook :
            calls[i].kind == 2 ? (uintptr_t)online_algo_hook :
            calls[i].kind == 1 ? (uintptr_t)online_damage_roll_hook : (uintptr_t)online_hit_roll_hook);
    }
    FlushInstructionCache(GetCurrentProcess(), relays, call_offset + ARRAYSIZE(calls) * 32);
    unsigned patched = 0, called = 0;
    for (; patched < ARRAYSIZE(battle_random_sites); ++patched) {
        const BattleRandomSite *site = &battle_random_sites[patched];
        const int64_t displacement = (int64_t)(uintptr_t)(relays + patched * 256) -
            (int64_t)(uintptr_t)(base + site->rva + 5);
        if (displacement < INT32_MIN || displacement > INT32_MAX) break;
        BYTE patch[7]; memset(patch, 0x90, sizeof(patch));
        make_relative_jump(patch, base + site->rva, relays + patched * 256); patch[0] = 0xe8;
        if (!write_code(base + site->rva, patch, site->size)) break;
    }
    if (patched == ARRAYSIZE(battle_random_sites)) {
        for (; called < ARRAYSIZE(calls); ++called)
            if (!patch_relative_call(base + calls[called].rva, relays + call_offset + called * 32)) break;
    }
    if (called == ARRAYSIZE(calls)) online_random_hooks_installed = TRUE;
    else {
        BOOL restored = TRUE;
        for (unsigned i = 0; i < called; ++i) restored &= write_code(base + calls[i].rva, calls[i].original, 5);
        for (unsigned i = 0; i < patched; ++i)
            restored &= write_code(base + battle_random_sites[i].rva, battle_random_sites[i].original, battle_random_sites[i].size);
        if (restored) VirtualFree(relays, 0, MEM_RELEASE);
    }
}

static BOOL online_command_preparation(DWORD state) {
    return state == 1 || state == 20 || state == 22;
}

static void track_online_guest_turn(GuestTurn *turn, const void *battle, const void *actor,
                                    DWORD encounter, DWORD state) {
    bind_online_guest_turn(turn, battle, encounter, online_room_scope);
    if (turn->actor != actor || (!online_command_preparation(state) && !is_turn_menu(state))) {
        if (turn->armed_turn) turn->retired_turn = turn->armed_turn;
        turn->armed_turn = 0;
    }
    turn->actor = actor;
}

static BOOL accept_guest_timeout(GuestTurn *turn, const OnlinePose *pose, WORD fighter) {
    if (!turn->encounter || !turn->actor || pose->encounter != turn->encounter ||
        pose->battle_fighter != fighter || pose->battle_turn <= turn->retired_turn) return FALSE;
    if (pose->battle_flags & ONLINE_CLOCK) {
        if (pose->battle_turn >= turn->armed_turn) turn->armed_turn = pose->battle_turn;
        return FALSE;
    }
    return (pose->battle_flags & ONLINE_TIMEOUT) && pose->battle_turn == turn->armed_turn;
}

static BOOL special_battle_confirmation(const unsigned char *actor) {
    DWORD turn_flags;
    void *action;
    BYTE kind;
    return (read_process_memory(actor + REVERIE_BATTLE_ENTRY_TURN_FLAGS_OFFSET,
                               &turn_flags, sizeof(turn_flags)) &&
            (turn_flags & REVERIE_BATTLE_S_BREAK_PENDING) != 0) ||
        (read_pointer(actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) && action != NULL &&
         read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET,
                             &kind, sizeof(kind)) && kind == REVERIE_BATTLE_S_CRAFT_KIND);
}

static BOOL online_escape_command_phase(DWORD phase) {
    return phase == REVERIE_BATTLE_ACTIVE_PHASE || phase == 3;
}

static BOOL online_escape_can_apply(DWORD outcome, DWORD phase, DWORD state,
                                    DWORD actor_flags, BYTE input_flags, BOOL special) {
    return outcome == ONLINE_OUTCOME_ESCAPE && online_escape_command_phase(phase) &&
        state == REVERIE_BATTLE_MAIN_MENU &&
        !(actor_flags & 1) && !(input_flags & 0x80) && !special;
}

static BOOL wait_for_online_escape(unsigned char *battle, unsigned char *actor, DWORD state) {
    DWORD phase, actor_flags;
    BYTE input_flags;
    if (!original_online_battle_tick || GetTickCount64() >= online_guest_escape_until ||
        !read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase)) ||
        !phase || phase > 4) return FALSE;
    /* Successful ordinary Run sets phase 7 and leaves cleanup to its handler. */
    static const BYTE stock[] = {0x41, 0xc7, 0x46, 0x14, 0x07, 0x00, 0x00, 0x00};
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    if (memcmp(base + 0x1532f5, stock, sizeof(stock)) != 0) return FALSE;
    if (online_escape_command_phase(phase) && actor && read_process_memory(battle + REVERIE_BATTLE_INPUT_FLAGS_OFFSET, &input_flags, sizeof(input_flags)) &&
        read_process_memory(actor + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &actor_flags, sizeof(actor_flags))) {
        const BOOL special = special_battle_confirmation(actor);
        if (online_escape_can_apply(online_guest_completed_outcome, phase, state, actor_flags,
                                    input_flags, special))
            online_guest_escape_battle = battle;
        else if (is_turn_menu(state) && state != REVERIE_BATTLE_MAIN_MENU &&
                 !(actor_flags & 1) && !(input_flags & 0x80) && !special)
            cancelling_battle = battle;
    }
    return TRUE;
}

static void finish_online_escape(unsigned char *battle, DWORD tick_result) {
    online_guest_escape_battle = NULL;
    DWORD phase, state;
    if (tick_result != 1 ||
        !read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase)) ||
        !online_escape_command_phase(phase) ||
        !read_process_memory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state)) ||
        state != REVERIE_BATTLE_MAIN_MENU) return;
    const DWORD escape_phase = REVERIE_BATTLE_ESCAPE_PHASE;
    CopyMemory(battle + REVERIE_BATTLE_PHASE_OFFSET, &escape_phase, sizeof(escape_phase));
    online_guest_escape_until = 0;
    online_guest_active_encounter = 0;
    online_guest_queued_at = 0;
    timed_battle = NULL;
    timed_actor = NULL;
    if (online_combat_input) route_online_pad(NULL);
}

static BYTE update_online_guest_clock(unsigned char *battle, unsigned char *actor, DWORD state) {
    static DWORD opening_wait_encounter;
    static ULONGLONG opening_wait_deadline;
    OnlinePose pose;
    DWORD actor_flags;
    const DWORD encounter = online_guest_active_encounter;
    const WORD fighter = online_battle_fighter(actor);
    if (state == REVERIE_BATTLE_MAIN_MENU) online_target_picker.count = 0;
    track_online_guest_turn(&guest_turn, battle, actor, encounter, state);
    BOOL has_host_pose = read_online_pose(&pose);
    const BOOL committed_command = online_combat_input && is_turn_menu(state) &&
        select_online_command(&pose, battle, actor);
    if (committed_command) has_host_pose = TRUE;
    else online_guest_command_battle = NULL;
    if (online_item_stage.id && !online_command_preparation(state) &&
        (!committed_command || !online_command_ack_matches(&online_item_stage.key, &online_guest_command)) &&
        !cancel_online_item_stage(battle)) {
        online_guest_command_battle = NULL;
        route_online_pad(&(const XINPUT_GAMEPAD){0});
        return FALSE;
    }
    if (has_host_pose) {
        observe_online_host_battle(&pose, encounter, GetTickCount64());
        accept_online_completion(&pose, encounter);
    }
    if (encounter && online_guest_completed_encounter == encounter) {
        online_guest_command_battle = NULL;
        if (online_item_stage.id && !cancel_online_item_stage(battle)) {
            route_online_pad(&(const XINPUT_GAMEPAD){0});
            return FALSE;
        }
        if (online_guest_completed_outcome == ONLINE_OUTCOME_UNKNOWN) {
            /* Keep this encounter bound while waiting for the confirmed result. */
            if (online_combat_input) route_online_pad(NULL);
            publish_online_battle(0, 0, 0xffff, 0);
            battle_turn_hud_hide();
            return FALSE;
        }
        if (online_guest_completed_outcome == ONLINE_OUTCOME_VICTORY ||
            online_guest_completed_outcome == ONLINE_OUTCOME_DEFEAT)
            online_guest_result_battle = battle;
        if (wait_for_online_escape(battle, actor, state)) {
            if (online_combat_input) route_online_pad(&(const XINPUT_GAMEPAD){0});
            battle_turn_hud_hide();
            return FALSE;
        }
        /* The host stopped publishing turn input. Let a guest still in the
           native battle finish it with local controls and the local clock. */
        online_guest_active_encounter = 0;
        online_guest_queued_at = 0;
        timed_battle = NULL;
        timed_actor = NULL;
        if (online_combat_input) route_online_pad(NULL);
        battle_turn_hud_hide();
        return FALSE;
    }
    if (!encounter || !actor || fighter == 0xffff || !is_turn_menu(state) ||
        !read_process_memory(actor + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &actor_flags, sizeof(actor_flags)) ||
        (actor_flags & 1) || special_battle_confirmation(actor) ||
        !has_host_pose || pose.encounter != encounter ||
        !(pose.battle_flags & ONLINE_BATTLE)) {
        if (online_combat_input)
            route_online_pad(is_turn_menu(state) ? &(const XINPUT_GAMEPAD){0} : NULL);
        publish_online_battle(0, 0, 0xffff, 0);
        battle_turn_hud_hide();
        return FALSE;
    }

    if (committed_command && !online_prepare_item_count(battle, &online_guest_command)) {
        online_guest_command_battle = NULL;
        route_online_pad(&(const XINPUT_GAMEPAD){0});
        battle_turn_hud_hide();
        return FALSE;
    }
    if (committed_command && (stage_online_committed_move(battle, actor) ||
                              stage_online_committed_ability(battle, actor, state))) {
        battle_turn_hud_hide();
        return FALSE;
    }
    if (committed_command && state == 23 && online_ability_commit(&online_guest_command)) {
        WORD selected;
        if (!read_online_selected_ability(actor, &selected) ||
            selected != (DWORD)pose.position[3] >> 8 ||
            (!online_ground_pose(&pose) && online_target_picker.kind != online_target_action_kind(&pose))) {
            if (online_item_stage.id) {
                online_guest_command_battle = NULL;
                cancel_online_item_stage(battle);
            }
            cancelling_battle = battle;
            route_online_pad(&(const XINPUT_GAMEPAD){0});
            battle_turn_hud_hide();
            return FALSE;
        }
    }
    if (committed_command && state != REVERIE_BATTLE_MAIN_MENU &&
        state != (online_move_pose(&pose) ? 21u : 23u) &&
        !(online_ability_commit(&online_guest_command) &&
          ((online_guest_command.ability_code & 0x7fff) == 5 ? (state == 5 || state == 6) :
           (online_guest_command.ability_code & 0x7fff) == 2 ? (state == 9 || state == 10) : (state == 7 || state == 8)))) {
        if (online_item_stage.id) {
            online_guest_command_battle = NULL;
            cancel_online_item_stage(battle);
        }
        cancelling_battle = battle;
        route_online_pad(&(const XINPUT_GAMEPAD){0});
        battle_turn_hud_hide();
        return FALSE;
    }
    if (accept_guest_timeout(&guest_turn, &pose, fighter)) {
        online_opening_closed_encounter = encounter;
        BYTE input_flags;
        if (online_combat_input) route_online_pad(&(const XINPUT_GAMEPAD){0});
        publish_online_battle(0, 0, 0xffff, 0);
        battle_turn_hud_hide();
        if (!read_process_memory(battle + REVERIE_BATTLE_INPUT_FLAGS_OFFSET, &input_flags, sizeof(input_flags)) ||
            (input_flags & 0x80)) return FALSE;
        if (state != REVERIE_BATTLE_MAIN_MENU) {
            cancelling_battle = battle;
            return FALSE;
        }
        guest_turn.retired_turn = pose.battle_turn;
        guest_turn.armed_turn = 0;
        if (turn_limit_visible) battle_turn_hud_timeout();
        return TRUE;
    }

    XINPUT_GAMEPAD pad = {0};
    if (online_clock_matches(&pose, encounter, fighter) && pose.battle_turn == guest_turn.armed_turn) {
        BYTE flags;
        if (read_process_memory(battle + REVERIE_BATTLE_INPUT_FLAGS_OFFSET, &flags, sizeof(flags)) && !(flags & 0x80)) {
            const DWORD revision = online_pad_revision(&pose);
            if (online_combat_input && state == REVERIE_BATTLE_MAIN_MENU &&
                pose.orientation[3] == (float)REVERIE_BATTLE_MAIN_MENU)
                exchange_online_progress(online_map, (const unsigned char *)GetModuleHandleW(NULL), battle);
            const BOOL resources_match = !online_combat_input ||
                (!revision && state != REVERIE_BATTLE_MAIN_MENU) ||
                online_menu_applied(&online_applied_resources, &pose, battle) ||
                (online_menu_snapshot_needed(&online_applied_resources, &pose, battle, state) &&
                 online_resources_allow_turn(&pose, battle));
            BOOL waiting_for_opening = FALSE;
            if (resources_match && online_combat_input && state == REVERIE_BATTLE_MAIN_MENU &&
                (pose.battle_flags & ONLINE_PAUSED) && online_opening_closed_encounter != encounter) {
                publish_online_opening_queue(battle, encounter, TRUE, FALSE);
                const ULONGLONG now = GetTickCount64();
                if (opening_wait_encounter != encounter) {
                    opening_wait_encounter = encounter;
                    opening_wait_deadline = now + 250;
                }
                waiting_for_opening = online_opening_applied_encounter != encounter && now < opening_wait_deadline;
            }
            if (resources_match && !waiting_for_opening) {
                bind_online_random_turn(battle, actor, &pose, FALSE);
                online_opening_closed_encounter = encounter;
                publish_online_ready(&pose, state);
                if (online_combat_input && !(pose.battle_flags & ONLINE_PAUSED) &&
                    decode_online_pad(&pose, &pad, state) &&
                    !apply_online_picker_target(&pose, battle, actor, state)) pad = (XINPUT_GAMEPAD){0};
                /* Run rolls independently in the stock clients. Send the original
                   input to the host, but wait for its result on guests. */
                if (state == REVERIE_BATTLE_MAIN_MENU)
                    pad.buttons &= (WORD)~pad_button_masks[PAD_DOWN];
            } else {
                if (online_combat_input &&
                    online_guest_menu_needs_cancel(&online_applied_resources, &pose, battle, state))
                    cancelling_battle = battle;
                publish_online_battle(0, 0, 0xffff, 0);
            }
        } else {
            publish_online_battle(0, 0, 0xffff, 0);
        }
        if (pose.remaining_ms) draw_turn_clock(battle, state, online_remaining_ms(&pose, online_time()));
        else battle_turn_hud_hide();
    } else {
        publish_online_battle(0, 0, 0xffff, 0);
        battle_turn_hud_hide();
    }
    if (online_combat_input) route_online_pad(&pad);
    return FALSE;
}

/* Called on the game's battle update thread before the native menu dispatch. */
static BYTE battle_turn_timed_out(unsigned char *battle, unsigned char *actor) {
    begin_online_command_dispatch(battle, actor);
    DWORD state;
    DWORD actor_flags;
    BYTE battle_flags;
    cancelling_battle = NULL;
    if (!battle) {
        if (online_combat_input) route_online_pad(NULL);
        online_target_picker.count = 0;
        timed_battle = NULL;
        timed_actor = NULL;
        battle_turn_hud_hide();
        return FALSE;
    }
    if (local_build) {
        if (InterlockedCompareExchange(&local_menu_open, 0, 0)) return FALSE;
        const DWORD pause = InterlockedExchange(&local_menu_pause_ms, 0);
        LocalSettings settings;
        if (configured_local_settings(&settings)) {
            const DWORD duration = settings.seconds * 1000;
            if (duration != turn_limit_ms) {
                timed_battle = NULL;
                timed_actor = NULL;
                turn_limit_ms = duration;
            }
            turn_limit_visible = settings.visible;
        }
        if (timed_battle == battle && timed_actor == actor && !turn_input_locked_at) turn_started += pause;
    }
    if (online_guest_actions && coop_is_enabled()) {
        if (online_guest_active_encounter) {
            if (!read_process_memory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state))) {
                if (online_combat_input) route_online_pad(NULL);
                publish_online_battle(0, 0, 0xffff, 0);
                battle_turn_hud_hide();
                return FALSE;
            }
            return update_online_guest_clock(battle, actor, state);
        }
    }
    if ((online_host_actions && (!online_encounter_token || !online_scene)) ||
        !coop_is_enabled() || (!turn_limit_ms && !online_host_actions) || actor == NULL ||
        !read_process_memory(actor + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &actor_flags, sizeof(actor_flags)) ||
        (actor_flags & 1) != 0 ||
        !read_process_memory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state))) {
        if (online_combat_input) route_online_pad(NULL);
        if (online_host_actions && coop_is_enabled()) publish_online_battle(0, 0, 0xffff, 0);
        timed_battle = NULL;
        timed_actor = NULL;
        battle_turn_hud_hide();
        return FALSE;
    }

    const WORD fighter = online_host_actions ? online_battle_fighter(actor) : 0xffff;
    if (state == REVERIE_BATTLE_MAIN_MENU) online_target_picker.count = 0;
    /* Keep S-Break and S-Craft confirmation out of the regular timeout. */
    if (special_battle_confirmation(actor)) {
        if (timed_battle == battle && turn_input_locked_at == 0) {
            turn_input_locked_at = GetTickCount64();
        }
        if (online_host_actions) publish_online_battle(0, 0, 0xffff, 0);
        battle_turn_hud_hide();
        return FALSE;
    }
    if (!is_turn_menu(state)) {
        if (online_host_actions) publish_online_battle(0, 0, 0xffff, 0);
        /* State 1 rebuilds the radial menu after a stock list cancellation. */
        if (!online_command_preparation(state) || timed_battle != battle || timed_actor != actor) {
            timed_battle = NULL;
            timed_actor = NULL;
        } else if (online_host_actions && online_combat_input) {
            observe_online_command_menu(&online_host_menu, state);
        }
        battle_turn_hud_hide();
        return FALSE;
    }

    ULONGLONG now = GetTickCount64();
    if (timed_battle != battle || timed_actor != actor) {
        timed_battle = battle;
        timed_actor = actor;
        turn_started = now;
        turn_input_locked_at = 0;
        if (online_host_actions) {
            if (++online_clock_turn == 0) ++online_clock_turn;
            online_host_menu = (OnlineCommandMenu){0};
            online_battle_readiness = (OnlineBattleReadiness){
                .participants = online_battle_readiness.participants,
                .deadline = now + ONLINE_BATTLE_READY_MS,
                .recovery_remaining = ONLINE_BATTLE_RECOVERY_MS
            };
        }
    }
    if (online_host_actions && online_combat_input && observe_online_command_menu(&online_host_menu, state)) {
        online_battle_readiness.next_poll = 0;
        online_battle_readiness.ready = 0;
    }
    if (online_host_actions && online_combat_input && online_encounter_token &&
        state == REVERIE_BATTLE_MAIN_MENU)
        publish_online_opening_queue(battle, online_encounter_token, FALSE, FALSE);
    const BOOL guest_ready = !online_host_actions || online_battle_guests_ready(fighter, now);
    if (online_host_actions && online_combat_input)
        online_current_turn_owner = online_owner_for_battle_position(battle, actor, fighter);
    if (!guest_ready ||
        !read_process_memory(battle + REVERIE_BATTLE_INPUT_FLAGS_OFFSET, &battle_flags, sizeof(battle_flags)) ||
        (battle_flags & 0x80) != 0) {
        if (turn_input_locked_at == 0) {
            turn_input_locked_at = now;
        }
        ULONGLONG elapsed = turn_input_locked_at - turn_started;
        DWORD remaining = elapsed < turn_limit_ms ? turn_limit_ms - (DWORD)elapsed : 0;
        if (online_host_actions) publish_online_battle(ONLINE_CLOCK | ONLINE_PAUSED, remaining, fighter, state);
        if (turn_limit_ms) draw_turn_clock(battle, state, remaining);
        else battle_turn_hud_hide();
        /* Result 2 leaves this dispatcher through its normal end, rather than
           processing any keyboard/widget command while Move awaits ACK. */
        if (online_host_actions && online_reliable_commands && online_command_pending_slots) return 2;
        return FALSE;
    }
    if (online_host_actions) online_opening_closed_encounter = online_encounter_token;
    if (turn_input_locked_at != 0) {
        turn_started += now - turn_input_locked_at;
        turn_input_locked_at = 0;
    }
    ULONGLONG elapsed = now - turn_started;
    if (!turn_limit_ms || elapsed < turn_limit_ms) {
        DWORD remaining = turn_limit_ms ? turn_limit_ms - (DWORD)elapsed : 0;
        if (online_host_actions) publish_online_battle(ONLINE_CLOCK, remaining, fighter, state);
        if (turn_limit_ms) draw_turn_clock(battle, state, remaining);
        else battle_turn_hud_hide();
        return FALSE;
    }
    battle_turn_hud_hide();
    if (state != REVERIE_BATTLE_MAIN_MENU) {
        if (online_host_actions) publish_online_battle(ONLINE_CLOCK | ONLINE_PAUSED, 0, fighter, state);
        cancelling_battle = battle;
        return FALSE;
    }

    if (online_host_actions) publish_online_battle(ONLINE_TIMEOUT, 0, fighter, state);
    timed_battle = NULL;
    timed_actor = NULL;
    if (turn_limit_visible) {
        battle_turn_hud_timeout();
    }
    if (turn_limit_diagnostics) {
        WCHAR status[MAX_PATH], value[16];
        static unsigned int expired_turns;
        if (get_adjacent_path(L"reverie_coop_status.ini", status)) {
            wsprintfW(value, L"%u", ++expired_turns);
            WritePrivateProfileStringW(L"battle", L"turn_timeouts", value, status);
        }
    }
    return TRUE;
}

typedef BYTE (*BattleCommandFn)(void *, DWORD, DWORD, BYTE);

static BOOL online_is_basic_attack(const void *actor) {
    void *action;
    BYTE kind;
    return actor && read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) &&
        action && read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET,
                                      &kind, sizeof(kind)) && kind == REVERIE_BATTLE_BASIC_ATTACK;
}

static BOOL online_force_attack_entry(const void *battle, DWORD state, uintptr_t caller) {
    return online_guest_command_battle == battle && state == REVERIE_BATTLE_MAIN_MENU &&
        online_basic_attack_commit(&online_guest_command) &&
        caller == (uintptr_t)GetModuleHandleW(NULL) + 0x150de0;
}

__attribute__((noinline))
static BYTE battle_command_with_timeout(unsigned char *battle, DWORD command, DWORD mode, BYTE ignored) {
    (void)ignored;
    if ((battle[REVERIE_BATTLE_INPUT_FLAGS_OFFSET] & 0x80) != 0) {
        return FALSE;
    }
    if (battle == cancelling_battle) {
        return command == REVERIE_BATTLE_CANCEL_COMMAND;
    }
    const DWORD state = *(DWORD *)(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET);
    if (coop_is_enabled() && online_combat_input && online_reliable_commands) {
        if (online_guest_actions && online_basic_attack_commit(&online_guest_command) &&
            online_guest_command_battle == battle && state == REVERIE_BATTLE_MAIN_MENU)
            return online_force_attack_entry(battle, state, (uintptr_t)__builtin_return_address(0));
        if (command == 2 && state == 23) {
            const void *actor = online_host_actions ? timed_actor : guest_turn.actor;
            void *action;
            BYTE kind;
            if (actor && read_pointer((const unsigned char *)actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) &&
                action && read_process_memory((unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, 1) &&
                ((kind >= 20 && kind <= 23) || kind == 30 || kind >= 128)) {
                if (online_guest_actions && online_guest_active_encounter) return online_guest_ability_matches(battle);
                OnlineBattleCommit candidate;
                if (online_host_actions && !capture_online_host_attack(&candidate)) return FALSE;
            }
        }
        if (command == 2 && state == 23 &&
            online_is_basic_attack(online_host_actions ? timed_actor : guest_turn.actor)) {
            if (online_guest_actions && online_guest_active_encounter) return online_guest_attack_matches(battle);
            OnlineBattleCommit candidate;
            if (online_host_actions && !capture_online_host_attack(&candidate)) return FALSE;
        }
    }
    if (coop_is_enabled() && online_combat_input && command == 2 &&
        state == 21) {
        if (online_guest_actions && online_guest_active_encounter) {
            if (battle == online_move_waiting_battle) return FALSE;
            if (online_reliable_commands) return battle == online_guest_command_battle;
        }
        if (online_reliable_commands && online_host_actions && !online_host_command_can_commit(battle)) return FALSE;
    }
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    BattleCommandFn stock = (BattleCommandFn)(base + REVERIE_INPUT_ACTION_RVA);
    return stock(battle, command, mode, 1);
}

static int battle_list_with_timeout(void *menu, unsigned char *battle) {
    typedef int (*PollListFn)(void *);
    typedef void (*CloseListFn)(void *, float);
    typedef void (*HideListFn)(void *);
    const uintptr_t *methods = *(const uintptr_t **)menu;
    if (battle != cancelling_battle) {
        if (online_ability_list_pending(battle) && online_ability_list.battle == battle) {
            online_ability_list.row = -1;
            const DWORD category = online_guest_command.ability_code & 0x7fff;
            if (category != online_ability_list.category) return -1;
            online_ability_list.row = online_ability_row(menu, online_ability_list.descriptor,
                (WORD)((DWORD)online_guest_command.pose.position[3] >> 8));
            return online_ability_list.row >= 0 ? 0 : -1;
        }
        return ((PollListFn)methods[0x128 / sizeof(uintptr_t)])(menu);
    }

    /* Close the widget before returning the same result as stock Cancel.
       The native caller clears the pending action and restores the radial menu. */
    ((CloseListFn)methods[0x18 / sizeof(uintptr_t)])(menu, 0.0f);
    ((HideListFn)methods[0x20 / sizeof(uintptr_t)])(menu);
    return -2;
}

static void make_relative_jump(unsigned char *bytes, const unsigned char *site, const unsigned char *target) {
    int32_t displacement = (int32_t)((int64_t)(uintptr_t)target - (int64_t)(uintptr_t)(site + 5));
    bytes[0] = 0xe9;
    CopyMemory(bytes + 1, &displacement, sizeof(displacement));
}

static BOOL install_battle_turn_timer(unsigned char *base) {
    static const unsigned char expected_dispatch[] = {0x48, 0x85, 0xf6, 0x0f, 0x84, 0xef, 0x49, 0x00, 0x00};
    static const unsigned char expected_command[] = {0xf6, 0x41, 0x48, 0x80, 0x74, 0x03};
    static const unsigned char expected_list_poll[] = {0xff, 0x90, 0x28, 0x01, 0x00, 0x00};
    /* The stock S-Break failure plays its notification immediately before
       this turn transition. Enter here only for a timer-driven skip. */
    static const unsigned char expected_skip[] = {
        0xe8, 0xe5, 0xed, 0x04, 0x00, /* call the S-Break failure effect */
        0xba, 0x04, 0x00, 0x00, 0x00, /* mov edx, 4 */
        0x48, 0x8b, 0x8e, 0xf8, 0x04, 0x00, 0x00 /* mov rcx, [rsi+0x4f8] */
    };
    unsigned char *dispatch = base + REVERIE_TURN_DISPATCH_RVA;
    unsigned char *list_poll = base + REVERIE_BATTLE_LIST_POLL_RVA;
    unsigned char *command = base + REVERIE_BATTLE_COMMAND_RVA;
    unsigned char *skip = base + REVERIE_TURN_SKIP_RVA;
    if (memcmp(skip - 5, expected_skip, sizeof(expected_skip)) != 0 ||
        memcmp(dispatch, expected_dispatch, sizeof(expected_dispatch)) != 0 ||
        memcmp(command, expected_command, sizeof(expected_command)) != 0 ||
        memcmp(list_poll, expected_list_poll, sizeof(expected_list_poll)) != 0) {
        return FALSE;
    }

    /*
     * The dispatcher keeps BattleProc in r14, the actor in rsi and the game's
     * input object in r10. The switch overwrites other volatile registers.
     */
    static const unsigned char dispatch_relay[] = {
        0x48, 0x83, 0xec, 0x30,             /* sub rsp, 0x30 */
        0x4c, 0x89, 0x54, 0x24, 0x20,       /* mov [rsp+0x20], r10 */
        0x49, 0x8b, 0xce,                   /* mov rcx, r14 */
        0x48, 0x8b, 0xd6,                   /* mov rdx, rsi */
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, /* mov rax, callback */
        0xff, 0xd0,                         /* call rax */
        0x4c, 0x8b, 0x54, 0x24, 0x20,       /* mov r10, [rsp+0x20] */
        0x48, 0x83, 0xc4, 0x30,             /* add rsp, 0x30 */
        0x3c, 0x02,                         /* cmp al, 2: network wait */
        0x74, 0x0f,                         /* je no_actor / native end */
        0, 0, 0, 0, 0,                      /* jump to ordinary result decision */
        0x48, 0x85, 0xf6,                   /* check_actor: test rsi, rsi */
        0x74, 0x05,                         /* jz no_actor */
        0, 0, 0, 0, 0,                      /* jump to state switch */
        0, 0, 0, 0, 0                       /* no_actor: jump to end */
    };
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (relay == NULL) {
        return FALSE;
    }
    unsigned char *command_relay = relay + 64;
    uintptr_t callback = (uintptr_t)battle_turn_timed_out;
    CopyMemory(relay, dispatch_relay, sizeof(dispatch_relay));
    CopyMemory(relay + 17, &callback, sizeof(callback));
    make_relative_jump(relay + 40, relay + 40, relay + 112);
    make_relative_jump(relay + 50, relay + 50, base + REVERIE_TURN_DISPATCH_CONTINUE_RVA);
    make_relative_jump(relay + 55, relay + 55, base + REVERIE_TURN_DISPATCH_END_RVA);
    write_absolute_jump(command_relay, (uintptr_t)battle_command_with_timeout);
    unsigned char *list_relay = relay + 80;
    const unsigned char pass_battle[] = {0x48, 0x8b, 0xd7}; /* mov rdx, rdi */
    CopyMemory(list_relay, pass_battle, sizeof(pass_battle));
    write_absolute_jump(list_relay + sizeof(pass_battle), (uintptr_t)battle_list_with_timeout);
    const unsigned char result_decision[] = {
        0x84, 0xc0,                         /* test al, al */
        0x74, 0x05,                         /* zero: continue dispatch */
        0, 0, 0, 0, 0,                      /* nonzero: native timeout skip */
        0, 0, 0, 0, 0                       /* zero: actor check */
    };
    CopyMemory(relay + 112, result_decision, sizeof(result_decision));
    make_relative_jump(relay + 116, relay + 116, skip);
    make_relative_jump(relay + 121, relay + 121, relay + 45);
    FlushInstructionCache(GetCurrentProcess(), relay, 126);

    unsigned char dispatch_patch[sizeof(expected_dispatch)];
    unsigned char command_patch[sizeof(expected_command)];
    unsigned char list_patch[sizeof(expected_list_poll)];
    memset(dispatch_patch, 0x90, sizeof(dispatch_patch));
    memset(command_patch, 0x90, sizeof(command_patch));
    make_relative_jump(dispatch_patch, dispatch, relay);
    make_relative_jump(command_patch, command, command_relay);
    make_relative_jump(list_patch, list_poll, list_relay);
    list_patch[0] = 0xe8;
    list_patch[5] = 0x90;
    if (!write_code(command, command_patch, sizeof(command_patch))) {
        VirtualFree(relay, 0, MEM_RELEASE);
        return FALSE;
    }
    if (!write_code(list_poll, list_patch, sizeof(list_patch))) {
        if (write_code(command, expected_command, sizeof(expected_command))) {
            VirtualFree(relay, 0, MEM_RELEASE);
        }
        return FALSE;
    }
    if (!write_code(dispatch, dispatch_patch, sizeof(dispatch_patch))) {
        BOOL command_restored = write_code(command, expected_command, sizeof(expected_command));
        BOOL list_restored = write_code(list_poll, expected_list_poll, sizeof(expected_list_poll));
        if (command_restored && list_restored) {
            VirtualFree(relay, 0, MEM_RELEASE);
        }
        return FALSE;
    }
    return TRUE;
}

static void maybe_install_battle_turn_timer(void) {
    WCHAR config[MAX_PATH], status[MAX_PATH];
    if (InterlockedCompareExchange(&turn_limit_install_attempted, 1, 0) != 0 ||
        !get_adjacent_path(L"reverie_coop.ini", config)) {
        return;
    }
    DWORD seconds = GetPrivateProfileIntW(L"battle", L"turn_seconds", 0, config);
    if (seconds > 600) seconds = 0;
    if (seconds == 0 && !local_build && !online_host_actions && !online_guest_actions) return;
    turn_limit_ms = seconds * 1000;
    turn_limit_diagnostics = GetPrivateProfileIntW(L"battle", L"diagnostics", 0, config) != 0;
    turn_limit_visible = GetPrivateProfileIntW(L"battle", L"turn_timer_visible", 1, config) != 0;
    BOOL installed = install_battle_turn_timer((unsigned char *)GetModuleHandleW(NULL));
    if (turn_limit_diagnostics && get_adjacent_path(L"reverie_coop_status.ini", status)) {
        WritePrivateProfileStringW(L"battle", L"turn_timer", installed ? L"installed" : L"unavailable", status);
        WritePrivateProfileStringW(L"battle", L"turn_timeouts", L"0", status);
    }
}


static BOOL install_companion_attack_effect(unsigned char *base, unsigned char *relay) {
    static const unsigned char expected[] = {0x48, 0x8d, 0x05, 0x3d, 0x78, 0xd3, 0xff};
    unsigned char *site = base + REVERIE_FIELD_ATTACK_EFFECT_CALLBACK_RVA;
    unsigned char patch[sizeof(expected)];
    int64_t displacement = (int64_t)(uintptr_t)relay -
        (int64_t)(uintptr_t)(site + sizeof(patch));
    if (memcmp(site, expected, sizeof(expected)) != 0 ||
        displacement < INT32_MIN || displacement > INT32_MAX) {
        return FALSE;
    }

    /* Redirect only this callback registration, keeping all stock effects. */
    CopyMemory(patch, expected, sizeof(patch));
    int32_t relative = (int32_t)displacement;
    CopyMemory(patch + 3, &relative, sizeof(relative));
    write_absolute_jump(relay, (uintptr_t)companion_attack_effect_hook);
    FlushInstructionCache(GetCurrentProcess(), relay, 16);
    original_field_attack_effect = (FieldAttackEffectFn)(base + REVERIE_FIELD_ATTACK_EFFECT_RVA);
    return write_code(site, patch, sizeof(patch));
}

static BOOL install_companion_encounters(unsigned char *base, unsigned char *relay) {
    static const unsigned char entry[] = {0x48, 0x8b, 0xc4, 0x48, 0x89, 0x58, 0x08};
    static const unsigned char primary_checks[][7] = {
        {0x4c, 0x3b, 0x81, 0xa8, 0x85, 0x01, 0x00},
        {0x48, 0x3b, 0x91, 0xa8, 0x85, 0x01, 0x00}
    };
    static const unsigned char explicit_checks[][7] = {
        {0x4d, 0x39, 0xc8, 0x90, 0x90, 0x90, 0x90}, /* cmp r8, r9 */
        {0x4c, 0x39, 0xca, 0x90, 0x90, 0x90, 0x90}  /* cmp rdx, r9 */
    };
    static const unsigned char check_offsets[] = {0x39, 0x4d};
    static const unsigned char reject_branches[][2] = {{0x21, 0x84}, {0x2a, 0x84}, {0x54, 0x85}};
    const size_t prefix_size = 0x5a;
    unsigned char *native = base + REVERIE_FIELD_ENCOUNTER_CONTACT_RVA;
    unsigned char *prefix = relay + 16;
    unsigned char *reject = native + 0x1a4;
    if (memcmp(native, entry, sizeof(entry)) != 0) {
        return FALSE;
    }

    /* Reuse the game's contact logic with an explicit actor in R9. Only the
       initial identity checks are copied. The original collision and battle
       path continues after them, with the field's primary actor untouched. */
    CopyMemory(prefix, native, prefix_size);
    for (size_t i = 0; i < sizeof(check_offsets); ++i) {
        size_t offset = check_offsets[i];
        if (memcmp(native + offset, primary_checks[i], sizeof(primary_checks[i])) != 0) {
            return FALSE;
        }
        CopyMemory(prefix + offset, explicit_checks[i], sizeof(explicit_checks[i]));
    }
    for (size_t i = 0; i < sizeof(reject_branches) / sizeof(reject_branches[0]); ++i) {
        size_t offset = reject_branches[i][0];
        int32_t old_jump;
        CopyMemory(&old_jump, native + offset + 2, sizeof(old_jump));
        if (native[offset] != 0x0f || native[offset + 1] != reject_branches[i][1] ||
            native + offset + 6 + old_jump != reject) {
            return FALSE;
        }
        int32_t new_jump = (int32_t)((uintptr_t)reject - (uintptr_t)(prefix + offset + 6));
        CopyMemory(prefix + offset + 2, &new_jump, sizeof(new_jump));
    }
    /* The tail and the overwritten entry each use a five-byte relative jump. */
    unsigned char resume[5] = {0xe9};
    unsigned char detour[5] = {0xe9};
    int32_t resume_jump = (int32_t)((uintptr_t)(native + prefix_size) -
                                    (uintptr_t)(prefix + prefix_size + sizeof(resume)));
    int32_t detour_jump = (int32_t)((uintptr_t)relay - (uintptr_t)(native + sizeof(detour)));
    CopyMemory(resume + 1, &resume_jump, sizeof(resume_jump));
    CopyMemory(detour + 1, &detour_jump, sizeof(detour_jump));
    CopyMemory(prefix + prefix_size, resume, sizeof(resume));
    write_absolute_jump(relay, (uintptr_t)field_encounter_contact_hook);
    FlushInstructionCache(GetCurrentProcess(), relay, 16 + prefix_size + sizeof(resume));
    original_encounter_contact = (FieldEncounterContactFn)prefix;
    return write_code(native, detour, sizeof(detour));
}

static void write_field_hook_status(BOOL installed, const WCHAR *error) {
    WCHAR config_path[MAX_PATH];
    WCHAR status_path[MAX_PATH];
    if (!get_adjacent_path(L"reverie_coop.ini", config_path) ||
        GetPrivateProfileIntW(L"field", L"diagnostics", 0, config_path) == 0 ||
        !get_adjacent_path(L"reverie_coop_status.ini", status_path)) {
        return;
    }
    WritePrivateProfileStringW(
        L"field",
        L"hooks_installed",
        installed ? L"1" : L"0",
        status_path
    );
    WritePrivateProfileStringW(
        L"field",
        L"hook_error",
        error,
        status_path
    );
    if (installed) {
        WritePrivateProfileStringW(
            L"field",
            L"hook_invoked",
            L"0",
            status_path
        );
        WritePrivateProfileStringW(
            L"field",
            L"hook_variant",
            L"",
            status_path
        );
    }
}


static BOOL player_one_field_confirm_down(void) {
    WCHAR path[MAX_PATH];
    XINPUT_STATE p1 = {0};
    const DWORD port = local_pad_index(0);
    const PadLayout layout = pad_layout_for_port(port);
    return get_physical_state(port, &p1, get_test_input_path(path) ? path : NULL) == ERROR_SUCCESS &&
        pad_value(&p1.gamepad, pad_source(&layout, PAD_A - 1, PAD_A)) >= 30;
}

static BOOL field_interaction_allowed(const unsigned char *field) {
    BYTE mode;
    DWORD event_lock;
    return field_battle_clear(field) &&
        read_process_memory(field + REVERIE_FIELD_MODE_OFFSET, &mode, sizeof(mode)) && mode == 0 &&
        read_process_memory(field + REVERIE_FIELD_EVENT_LOCK_OFFSET, &event_lock, sizeof(event_lock)) &&
        event_lock == 0 && field_steering_allowed(field, field + REVERIE_FIELD_CONTROLLER_OFFSET);
}

static void companion_interaction_scan(void *map, float delta_seconds) {
    unsigned char *field = map;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    PlayerControllerUpdateFn scan = (PlayerControllerUpdateFn)(base + REVERIE_FIELD_INTERACT_SCAN_RVA);
    WCHAR test_path[MAX_PATH];
    const WCHAR *test = get_test_input_path(test_path) ? test_path : NULL;
    unsigned char *requested_actor = NULL;
    ULONGLONG requested_until = 0;
    if (!online_field_enabled) {
        for (unsigned i = 0; i < ARRAYSIZE(field_companions); ++i) {
            FieldCompanionState *slot = &field_companions[i];
            const DWORD port = field_companion_pad(i);
            const PadLayout layout = pad_layout_for_port(port);
            XINPUT_STATE pad = {0};
            const BOOL down = port < 4 && get_physical_state(port, &pad, test) == ERROR_SUCCESS &&
                pad_value(&pad.gamepad, pad_source(&layout, PAD_FIELD_INTERACT, PAD_A)) >= 30;
            if (consume_press(down, &slot->slot_companion_interact_was_down) &&
                !requested_actor && slot->slot_field_spawn_map == field)
                requested_actor = slot->slot_field_spawn_actor;
        }
    }
    static unsigned char *queued_field;
    static unsigned next_guest;
    ULONGLONG now = GetTickCount64();
    if (online_host_actions &&
        (queued_field != field || now >= companion_interaction_until || companion_interaction_consumed) &&
        coop_is_enabled() && field == current_field_map() &&
        field_interaction_allowed(field) && !player_one_field_confirm_down()) {
        for (unsigned offset = 0; offset < ARRAYSIZE(field_companions); ++offset) {
            const unsigned i = (next_guest + offset) % ARRAYSIZE(field_companions);
            FieldCompanionState *candidate = &field_companions[i];
            if (candidate->slot_field_spawn_map == field && candidate->slot_field_spawn_actor &&
                companion_is_current_for_proximity(field, candidate->slot_field_spawn_actor) &&
                take_online_interaction(&online_guest_actions_by_slot[i], now)) {
                requested_actor = candidate->slot_field_spawn_actor;
                requested_until = online_guest_actions_by_slot[i].interact_until;
                next_guest = (i + 1) % ARRAYSIZE(field_companions);
                break;
            }
        }
    }
    unsigned char *actor = requested_actor ? requested_actor : companion_interaction_actor;
    FieldCompanionState *slot = field_companion_for(field, actor);
    companion_interaction_map = NULL;
    if (requested_actor) {
        queued_field = field;
        companion_interaction_actor = actor;
        companion_interaction_until = requested_until ? requested_until : now + 300;
        companion_interaction_consumed = FALSE;
        companion_interaction_targets[0] = 0xffff;
        companion_interaction_targets[1] = 0xffff;
    }

    void *leader;
    WORD original_actor, original_event;
    BYTE grounded;
    WORD action;
    DWORD flags;
    if ((online_field_enabled && !online_host_actions) || !coop_is_enabled() || queued_field != field || now >= companion_interaction_until || companion_interaction_consumed ||
        field != current_field_map() || !slot ||
        actor == slot->slot_companion_attacking_actor ||
        !field_interaction_allowed(field) ||
        !read_pointer(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader) ||
        leader == NULL || leader == actor ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_FLAGS_OFFSET, &flags, sizeof(flags)) ||
        !field_companion_is_active(flags) || (flags & REVERIE_ACTOR_TRANSITION_FLAG) != 0 ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_GROUNDED_OFFSET, &grounded, sizeof(grounded)) ||
        grounded == 0 ||
        !read_process_memory(actor + REVERIE_FIELD_ACTOR_ACTION_OFFSET, &action, sizeof(action)) ||
        action == REVERIE_FIELD_ACTION_ATTACK ||
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) != 0 ||
        !read_process_memory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET, &original_actor, sizeof(original_actor)) ||
        !read_process_memory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET, &original_event, sizeof(original_event))) {
        queued_field = NULL;
        scan(map, delta_seconds);
        return;
    }
    if (player_one_field_confirm_down()) {
        queued_field = NULL;
        scan(map, delta_seconds);
        return;
    }

    /* Keep P2's target IDs separate between frames. The native prompt
       still determines when the command is ready for confirmation. */
    CopyMemory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET, &companion_interaction_targets[0], sizeof(WORD));
    CopyMemory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET, &companion_interaction_targets[1], sizeof(WORD));
    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &actor, sizeof(actor));
    scan(map, delta_seconds);
    if (current_field_map() != field) {
        queued_field = NULL;
        return;
    }
    CopyMemory(field + REVERIE_FIELD_PRIMARY_ACTOR_OFFSET, &leader, sizeof(leader));

    BOOL found = read_process_memory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET,
                                    &companion_interaction_targets[0], sizeof(WORD)) &&
        read_process_memory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET,
                            &companion_interaction_targets[1], sizeof(WORD)) &&
        (companion_interaction_targets[0] != 0xffff || companion_interaction_targets[1] != 0xffff);
    CopyMemory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET, &original_actor, sizeof(original_actor));
    CopyMemory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET, &original_event, sizeof(original_event));
    if (found) {
        companion_interaction_map = field;
    }
}

static void field_command_with_companion(void *map, float delta_seconds) {
    unsigned char *field = map;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    PlayerControllerUpdateFn update = (PlayerControllerUpdateFn)(base + REVERIE_FIELD_COMMAND_UPDATE_RVA);
    WORD original_actor, original_event;
    BOOL requested = field && (!online_field_enabled || online_host_actions) && coop_is_enabled() &&
        companion_interaction_map == field && current_field_map() == field &&
        field_companion_for(field, companion_interaction_actor) &&
        GetTickCount64() < companion_interaction_until &&
        !player_one_field_confirm_down() &&
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) == 0 &&
        field_interaction_allowed(field) &&
        read_process_memory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET, &original_actor, sizeof(original_actor)) &&
        read_process_memory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET, &original_event, sizeof(original_event));
    companion_interaction_map = NULL;
    companion_interaction_input = requested;
    if (requested) {
        CopyMemory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET, &companion_interaction_targets[0], sizeof(WORD));
        CopyMemory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET, &companion_interaction_targets[1], sizeof(WORD));
    }
    update(map, delta_seconds);
    companion_interaction_input = FALSE;
    if (!requested) {
        return;
    }
    if (!companion_interaction_consumed && current_field_map() == field) {
        WORD observed_actor, observed_event;
        if (read_process_memory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET, &observed_actor, sizeof(observed_actor)) &&
            read_process_memory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET, &observed_event, sizeof(observed_event)) &&
            observed_actor == companion_interaction_targets[0] && observed_event == companion_interaction_targets[1]) {
            CopyMemory(field + REVERIE_FIELD_INTERACT_ACTOR_OFFSET, &original_actor, sizeof(original_actor));
            CopyMemory(field + REVERIE_FIELD_INTERACT_EVENT_OFFSET, &original_event, sizeof(original_event));
        }
    } else if (companion_interaction_consumed) {
        WCHAR config[MAX_PATH];
        if (get_adjacent_path(L"reverie_coop.ini", config)) {
            note_companion_action(config, L"companion_interaction", L"confirmed");
        }
    }
}

static BYTE field_confirm_with_companion(void *input, DWORD action, DWORD mode) {
    typedef BYTE (*FieldInputQueryFn)(void *, DWORD, DWORD);
    if (companion_interaction_input && action == 2 && mode == 0) {
        companion_interaction_input = FALSE;
        companion_interaction_consumed = TRUE;
        return TRUE;
    }
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    return ((FieldInputQueryFn)(base + REVERIE_FIELD_INPUT_QUERY_RVA))(input, action, mode);
}

static BOOL install_companion_interactions(unsigned char *base, unsigned char *relay) {
    static const unsigned char expected_scan[] = {0xe8, 0x3e, 0x85, 0x00, 0x00};
    static const unsigned char expected_update[] = {0xe8, 0x2d, 0xf1, 0x01, 0x00};
    static const unsigned char expected_query[] = {0xe8, 0xe3, 0x57, 0x55, 0x00};
    unsigned char *scan = base + REVERIE_FIELD_INTERACT_SCAN_CALL_RVA;
    unsigned char *update = base + REVERIE_FIELD_COMMAND_UPDATE_CALL_RVA;
    unsigned char *query = base + REVERIE_FIELD_CONFIRM_QUERY_CALL_RVA;
    if (memcmp(scan, expected_scan, sizeof(expected_scan)) != 0 ||
        memcmp(update, expected_update, sizeof(expected_update)) != 0 ||
        memcmp(query, expected_query, sizeof(expected_query)) != 0) {
        return FALSE;
    }
    write_absolute_jump(relay, (uintptr_t)companion_interaction_scan);
    write_absolute_jump(relay + 16, (uintptr_t)field_command_with_companion);
    write_absolute_jump(relay + 32, (uintptr_t)field_confirm_with_companion);
    FlushInstructionCache(GetCurrentProcess(), relay, 48);
    if (!patch_relative_call(query, relay + 32) ||
        !patch_relative_call(update, relay + 16) ||
        !patch_relative_call(scan, relay)) {
        write_code(query, expected_query, sizeof(expected_query));
        write_code(update, expected_update, sizeof(expected_update));
        write_code(scan, expected_scan, sizeof(expected_scan));
        return FALSE;
    }
    return TRUE;
}


static BOOL install_leader_cycle_gate(unsigned char *site, unsigned char *relay) {
    static const unsigned char expected[] = {0xe8, 0xea, 0x3b, 0xfd, 0xff};
    if (memcmp(site, expected, sizeof(expected)) != 0) return FALSE;

    /* Enter via a jump. Preserve flags and RAX for either original path. */
    unsigned char code[] = {
        0x9c, 0x50,                         /* pushfq; push rax */
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, /* mov rax, &coop_enabled */
        0x83, 0x38, 0x00,                   /* cmp dword ptr [rax], 0 */
        0x74, 0x07,                         /* je stock */
        0x58, 0x9d,                         /* pop rax; popfq */
        0, 0, 0, 0, 0,                      /* jump to the no-switch branch */
        0x58, 0x9d,                         /* stock: pop rax; popfq */
        0, 0, 0, 0, 0,                      /* call original leader selector */
        0, 0, 0, 0, 0                       /* jump back after the original call */
    };
    uintptr_t enabled_address = (uintptr_t)&coop_enabled;
    int32_t stock_displacement;
    CopyMemory(&stock_displacement, expected + 1, sizeof(stock_displacement));
    CopyMemory(code + 4, &enabled_address, sizeof(enabled_address));
    make_relative_jump(code + 19, relay + 19, site + 5 - 0x16b);
    make_relative_jump(code + 26, relay + 26, site + 5 + stock_displacement);
    code[26] = 0xe8;
    make_relative_jump(code + 31, relay + 31, site + 5);
    CopyMemory(relay, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), relay, sizeof(code));

    unsigned char patch[5];
    make_relative_jump(patch, site, relay);
    return write_code(site, patch, sizeof(patch));
}

static void initialize_online_field(void) {
    static BOOL initialized;
    if (local_build || initialized) return;
    initialized = TRUE;
    WCHAR config[MAX_PATH];
    if (!get_adjacent_path(L"reverie_coop.ini", config) ||
        !GetPrivateProfileIntW(L"online", L"enabled", 0, config)) {
        report_online_status(ONLINE_DISABLED);
        return;
    }
    DWORD actor = GetPrivateProfileIntW(L"online", L"local_actor", 0xffff, config);
    DWORD peer = GetPrivateProfileIntW(L"online", L"peer_actor", 0xffff, config);
    online_room_scope = GetPrivateProfileIntW(L"online", L"scene", 0, config);
    if (actor >= 0xffff || peer >= 0xffff || actor == peer || !online_room_scope) {
        report_online_status(ONLINE_CONFIG_INVALID);
        return;
    }
    online_local_actor = (WORD)actor;
    online_peer_actor = (WORD)peer;
    online_field_enabled = TRUE;
    DWORD role = GetPrivateProfileIntW(L"online", L"role", 0, config);
    online_host_actions = role == 1;
    online_guest_actions = role == 2;
    online_combat_input = GetPrivateProfileIntW(L"online", L"combat_input", 0, config) != 0;
    online_reliable_commands = online_combat_input && GetPrivateProfileIntW(L"online", L"reliable_commands", 0, config) != 0;
    if (online_host_actions) {
        restore_online_host_progress();
        if (!restore_online_encounter_sequence()) {
            WCHAR result_path[MAX_PATH];
            for (unsigned slot = 0; slot < ARRAYSIZE(online_result_names); ++slot) {
                if (get_adjacent_path(online_result_names[slot], result_path)) DeleteFileW(result_path);
            }
        }
        const DWORD third = GetPrivateProfileIntW(L"online", L"peer_actor_p3", 0xffff, config);
        const DWORD fourth = GetPrivateProfileIntW(L"online", L"peer_actor_p4", 0xffff, config);
        if (third < 0xffff && third != actor && third != peer) online_extra_actors[0] = (WORD)third;
        if (fourth < 0xffff && fourth != actor && fourth != peer && fourth != online_extra_actors[0])
            online_extra_actors[1] = (WORD)fourth;
    }
    report_online_status(ONLINE_WAITING_FIELD);
}

static void maybe_install_field_mode0_probe(const WCHAR *config_path) {
    static const unsigned char expected[5] = {0xe8, 0x31, 0x95, 0x00, 0x00};
    WCHAR status_path[MAX_PATH];
    unsigned char *module_base;
    unsigned char *call_site;
    unsigned char *relay = NULL;
    const WCHAR *result = L"call-site-mismatch";
    const WCHAR *cycle_result = L"disabled";
    const WCHAR *encounter_result = L"disabled";
    const WCHAR *attack_result = L"disabled";
    const WCHAR *interaction_result = L"disabled";
    BOOL ordered = !online_field_enabled && GetPrivateProfileIntW(L"field", L"ordered_coop", 0, config_path) == 1;

    if ((GetPrivateProfileIntW(L"field", L"probe_mode0", 0, config_path) == 0 &&
         !ordered && !online_field_enabled) ||
        InterlockedCompareExchange(&field_mode0_install_state, 1, 0) != 0) {
        return;
    }
    module_base = (unsigned char *)GetModuleHandleW(NULL);
    call_site = module_base + REVERIE_FIELD_UPDATE_MODE0_CALL_RVA;
    if (memcmp(call_site, expected, sizeof(expected)) == 0) {
        result = L"relay-allocation-failed";
        relay = allocate_near_main_module(0x1000);
        if (relay != NULL) {
            write_absolute_jump(relay, (uintptr_t)field_update_hook_mode0);
            FlushInstructionCache(GetCurrentProcess(), relay, 16);
            original_field_update_mode0 = (PlayerControllerUpdateFn)(
                module_base + REVERIE_FIELD_UPDATE_MODE0_RVA
            );
            result = patch_relative_call(call_site, relay)
                ? L"installed" : L"call-site-write-failed";
            if ((ordered || online_host_actions || online_guest_actions) && wcscmp(result, L"installed") == 0) {
                unsigned char *cycle_site = module_base + REVERIE_FIELD_CYCLE_LEADER_CALL_RVA;
                if (ordered) {
                    cycle_result = install_leader_cycle_gate(cycle_site, relay + 0x200)
                        ? L"installed" : L"install-failed";
                }
                if (GetPrivateProfileIntW(L"field", L"companion_attack", 1, config_path) == 1) {
                    companion_attack_effect_installed = install_companion_attack_effect(
                        module_base, relay + 0x100
                    );
                    attack_result = companion_attack_effect_installed ? L"installed" : L"install-failed";
                }
                if (GetPrivateProfileIntW(L"field", L"companion_interact", 0, config_path) == 1) {
                    interaction_result = install_companion_interactions(module_base, relay + 0x140)
                        ? L"installed" : L"install-failed";
                }
                if (online_host_actions || online_guest_actions ||
                    (ordered && GetPrivateProfileIntW(L"field", L"companion_encounters", 0, config_path) == 1)) {
                    encounter_result = install_companion_encounters(module_base, relay + 16)
                        ? L"installed" : L"install-failed";
                }
            }
        }
    }
    if (get_adjacent_path(L"reverie_coop_status.ini", status_path)) {
        if (InterlockedCompareExchange(&field_mode0_seen, 0, 0) == 0) {
            WritePrivateProfileStringW(
                L"field", L"mode0_invoked", L"0", status_path
            );
        }
        WritePrivateProfileStringW(
            L"field", L"mode0_probe", result, status_path
        );
        WritePrivateProfileStringW(L"field", L"leader_cycle_lock", cycle_result, status_path);
        WritePrivateProfileStringW(L"field", L"companion_encounter_hook", encounter_result, status_path);
        WritePrivateProfileStringW(L"field", L"companion_attack_hook", attack_result, status_path);
        WritePrivateProfileStringW(L"field", L"companion_interaction_hook", interaction_result, status_path);
    }
}

static void maybe_install_field_hooks(void) {
    static const unsigned char expected_a[5] = {0xe8, 0x67, 0x7e, 0x00, 0x00};
    static const unsigned char expected_b[5] = {0xe8, 0xc0, 0x66, 0x00, 0x00};
    unsigned char *module_base;
    unsigned char *call_a;
    unsigned char *call_b;
    unsigned char *relay;
    WCHAR config_path[MAX_PATH];

    if (!get_adjacent_path(L"reverie_coop.ini", config_path)) {
        return;
    }
    maybe_install_field_mode0_probe(config_path);
    if (GetPrivateProfileIntW(L"field", L"enabled", 0, config_path) == 0 ||
        InterlockedCompareExchange(&field_hook_install_state, 1, 0) != 0) {
        return;
    }
    module_base = (unsigned char *)GetModuleHandleW(NULL);
    call_a = module_base + REVERIE_FIELD_UPDATE_A_CALL_RVA;
    call_b = module_base + REVERIE_FIELD_UPDATE_B_CALL_RVA;
    if (memcmp(call_a, expected_a, sizeof(expected_a)) != 0 ||
        memcmp(call_b, expected_b, sizeof(expected_b)) != 0) {
        InterlockedExchange(&field_hook_install_state, -1);
        write_field_hook_status(FALSE, L"call-site-mismatch");
        return;
    }

    relay = allocate_near_main_module(0x1000);
    if (relay == NULL) {
        InterlockedExchange(&field_hook_install_state, -1);
        write_field_hook_status(FALSE, L"relay-allocation-failed");
        return;
    }
    write_absolute_jump(relay, (uintptr_t)field_update_hook_a);
    write_absolute_jump(relay + 16, (uintptr_t)field_update_hook_b);
    FlushInstructionCache(GetCurrentProcess(), relay, 32);
    original_field_update_a = (PlayerControllerUpdateFn)(
        module_base + REVERIE_FIELD_UPDATE_A_RVA
    );
    original_field_update_b = (PlayerControllerUpdateFn)(
        module_base + REVERIE_FIELD_UPDATE_B_RVA
    );
    if (!patch_relative_call(call_a, relay) ||
        !patch_relative_call(call_b, relay + 16)) {
        write_code(call_a, expected_a, sizeof(expected_a));
        write_code(call_b, expected_b, sizeof(expected_b));
        original_field_update_a = NULL;
        original_field_update_b = NULL;
        InterlockedExchange(&field_hook_install_state, -1);
        write_field_hook_status(FALSE, L"call-site-write-failed");
        return;
    }
    InterlockedExchange(&field_hook_install_state, 2);
    write_field_hook_status(TRUE, L"");
}

static void maintain_field_routing(void) {
    WCHAR config_path[MAX_PATH];
    unsigned char *field;
    BYTE mode = 0;
    BOOL enabled;
    if (!get_adjacent_path(L"reverie_coop.ini", config_path)) {
        return;
    }
    enabled = GetPrivateProfileIntW(
        L"field",
        L"enabled",
        0,
        config_path
    ) != 0;
    field = current_field_map();
    write_field_probe_diagnostic(field, config_path);
    if (InterlockedCompareExchange(&auto_field_was_active, 0, 0) == 0 ||
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) != 0) {
        return;
    }
    if (!enabled || field == NULL ||
        !read_process_memory(
            field + REVERIE_FIELD_MODE_OFFSET,
            &mode,
            sizeof(mode)
        ) || mode != 2) {
        stop_field_routing();
        write_field_diagnostic(FALSE, 0xffff, FALSE, -1);
    }
}

static DWORD read_active_battle_entries(const unsigned char *battle, const void *slots[4]) {
    DWORD count;
    void *entries;

    if (!battle || !read_process_memory(battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET,
                             &count, sizeof(count))) {
        return 0;
    }
    count &= 0x7fffffffu;
    if (count > 4) count = 4;
    if (count == 0 ||
        !read_pointer(battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &entries) ||
        entries == NULL ||
        !read_process_memory(entries, slots, count * sizeof(slots[0]))) {
        return 0;
    }
    return count;
}

static int active_battle_slot(const unsigned char *battle, const void *turn) {
    const void *slots[4];
    const DWORD count = read_active_battle_entries(battle, slots);
    for (DWORD slot = 0; slot < count; ++slot) {
        if (slots[slot] == turn) {
            return (int)slot;
        }
    }
    return -1;
}

static BOOL current_battle_attacker(WORD *character_id, int *battle_slot) {
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    unsigned char *field = current_field_map();
    void *battle, *battle_vtable, *manager, *manager_vtable, *turn, *actor;
    DWORD phase;

    /* FieldMap owns the live BattleProc. Other objects with the same vtable
       can remain allocated after a battle and retain their old turn. */
    if (!(field != NULL &&
        read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) && battle != NULL &&
        read_pointer(battle, &battle_vtable) && battle_vtable == base + REVERIE_BATTLE_PROC_VTABLE_RVA &&
        read_process_memory((unsigned char *)battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase)) &&
        phase != 0 &&
        read_pointer((unsigned char *)battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &manager) && manager != NULL &&
        read_pointer(manager, &manager_vtable) && manager_vtable == base + REVERIE_BATTLE_AT_MANAGER_VTABLE_RVA &&
        read_pointer((unsigned char *)manager + REVERIE_CURRENT_TURN_OFFSET, &turn) && turn != NULL &&
        read_pointer((unsigned char *)turn + REVERIE_CURRENT_ACTOR_OFFSET, &actor) && actor != NULL &&
        read_process_memory((unsigned char *)actor + REVERIE_CHARACTER_ID_OFFSET, character_id, sizeof(*character_id)) &&
        *character_id != 0xffff)) {
        return FALSE;
    }
    /* Swap exchanges the active and reserve entries in place. */
    *battle_slot = active_battle_slot(battle, turn);
    return TRUE;
}

static BOOL character_belongs_to_player2(
    const WCHAR *config_path,
    WORD character_id,
    int battle_slot
) {
    LocalSettings settings;
    const BOOL custom = configured_local_settings(&settings);
    if (custom || GetPrivateProfileIntW(L"battle", L"ordered_party", 1, config_path) != 0) {
        const UINT slots = custom ? settings.player2_slots : 10;
        if (battle_slot >= 0) return battle_slot < 4 && (slots & (1u << battle_slot)) != 0;
        WORD ids[4];
        const DWORD count = read_ordered_party(current_field_map(), ids);
        for (DWORD i = 0; i < count; ++i) {
            if (ids[i] == character_id) return (slots & (1u << i)) != 0;
        }
        /* If the roster is temporarily unavailable, leave input with P1. */
        return FALSE;
    }
    static const WCHAR *keys[] = {
        L"player2_character_id_1",
        L"player2_character_id_2",
        L"player2_character_id_3",
        L"player2_character_id_4"
    };
    size_t index;
    for (index = 0; index < sizeof(keys) / sizeof(keys[0]); ++index) {
        int configured = GetPrivateProfileIntW(
            L"battle",
            keys[index],
            0xffff,
            config_path
        );
        if (configured >= 0 && configured <= 0xffff &&
            (WORD)configured == character_id) {
            return TRUE;
        }
    }
    return FALSE;
}

enum {
    REVERIE_REACTION_ANIMATION_START_CALL_RVA = 0xfe184,
    REVERIE_REACTION_ANIMATION_START_RVA = 0x26c9b0,
    REVERIE_REACTION_ANIMATION_WAIT_RVA = 0xfdd6d,
    REVERIE_BATTLE_ANIMATION_BUSY_OFFSET = 0xd3c,
    REVERIE_BATTLE_ENTRY_ANIMATION_TASK_OFFSET = 0x4bc,
    REVERIE_BATTLE_DAMAGE_NUMBER_CALL_RVA = 0x115efb,
    REVERIE_BATTLE_REGULAR_DAMAGE_CALL_RVA = 0x119b16,
    REVERIE_BATTLE_EFFECT_DAMAGE_CALL_RVA = 0x11db69,
    REVERIE_BATTLE_SHOW_NUMBER_RVA = 0x19f140,
    REVERIE_BATTLE_SHOW_REGULAR_NUMBER_RVA = 0x1441a0,
    REVERIE_BATTLE_ACTION_SOURCE_OFFSET = 0xb8,
    REVERIE_BATTLE_HP_ADJUST_RVA = 0xefa20,
    REVERIE_BATTLE_HEAL_RVA = 0xef9d0,
    REVERIE_BATTLE_DAMAGE_RVA = 0xeeab0,
    REVERIE_BATTLE_EP_ADJUST_RVA = 0xefbb0,
    REVERIE_BATTLE_CP_ADJUST_RVA = 0xefc30,
    REVERIE_BATTLE_APPLY_STATUS_RVA = 0x122080,
    REVERIE_BATTLE_ENTRY_EP_OFFSET = 0x42c,
    REVERIE_BATTLE_ENTRY_CP_OFFSET = 0x430,
    REVERIE_BATTLE_FIRST_ART_KIND = 20,
    REVERIE_BATTLE_LAST_ART_KIND = 23,
    REVERIE_BATTLE_UNITE_KIND = 33,
    REACTION_DEFENSE_MASK = 0x10000,
    REACTION_DEFENSE_WINDOW_MS = 500
};

typedef void (*BattleAnimationStartFn)(void *, void *, float, BYTE);
typedef void (*BattleShowNumberFn)(void *, void *, DWORD, int, BYTE, BYTE);
typedef void (*BattleShowRegularNumberFn)(void *, void *, DWORD, int, BYTE);
typedef void (*BattleAdjustResourceFn)(void *, int);
typedef void (*BattleApplyStatusFn)(void *source, void *target, DWORD mask, int magnitude,
                                    DWORD turns, BYTE special, DWORD chance, BYTE forced);

typedef struct OnlinePartyMember {
    DWORD actor, hp, ep, cp;
} OnlinePartyMember;

typedef struct OnlinePartyResources {
    char magic[8];
    ULONGLONG time;
    DWORD scene, encounter, turn, count, enemy_count, revision;
    OnlinePartyMember members[20];
} OnlinePartyResources;

enum { ONLINE_PARTY_LIMIT = 4, ONLINE_ENEMY_LIMIT = 16 };
enum {
    REVERIE_BATTLE_LINKED_ENTRY = 0x200000,
    REVERIE_BATTLE_STATUS_TABLE_OFFSET = 0x4f0,
    REVERIE_STANDARD_STATUS_ROWS_OFFSET = 0x18c,
    REVERIE_STANDARD_STATUS_ROWS = 32,
    ONLINE_STAT_COUNT = 6,
    ONLINE_STAT_KNOWN = 1,
    ONLINE_STAT_TICKING = 2,
};
static const char online_resources_magic[8] = {'R','V','R','E','S','0','0','3'};
static const char online_bp_resources_magic[8] = {'R','V','R','E','S','0','0','4'};
enum { REVERIE_BATTLE_BP_OFFSET = 0x8260, REVERIE_READ_BP_RVA = 0x63caf0,
       REVERIE_SET_BP_RVA = 0x63c830 };
typedef BYTE (*OnlineReadBpFn)(void *);
typedef void (*OnlineSetBpFn)(void *, BYTE);

static BOOL online_bp_functions(const unsigned char *base) {
    static const BYTE getter[] = {0x80, 0x79, 0x01, 0x00, 0x74, 0x04, 0x0f, 0xb6, 0x01, 0xc3};
    static const BYTE setter[] = {0x4c, 0x8b, 0x0d, 0xa9, 0x07, 0x84, 0x00, 0x4c, 0x8b, 0xd1};
    return !memcmp(base + REVERIE_READ_BP_RVA, getter, sizeof(getter)) &&
        !memcmp(base + REVERIE_SET_BP_RVA, setter, sizeof(setter));
}

static BOOL online_bp_counter(const unsigned char *battle, void **counter) {
    void *manager;
    if (!read_pointer(battle + REVERIE_BATTLE_BP_OFFSET, &manager) || !manager) return FALSE;
    BYTE mode;
    *counter = (unsigned char *)manager + 0x330;
    return read_process_memory((unsigned char *)*counter + 1, &mode, sizeof(mode)) && mode <= 1;
}

static BOOL restore_online_bp(void *counter, BYTE expected, OnlineReadBpFn read_bp, OnlineSetBpFn set_bp) {
    if (read_bp(counter) != expected) set_bp(counter, expected);
    return read_bp(counter) == expected;
}
static const char online_stat_magic[8] = {'R','V','S','T','A','T','0','1'};
_Static_assert(sizeof(OnlinePartyResources) == 360, "Resource frame must match the room client");

typedef struct OnlineStatEffect {
    SHORT strength;
    BYTE turns, flags;
} OnlineStatEffect;

typedef struct OnlineBraveOrder {
    char magic[8];
    BYTE record[40];
    BYTE turns, cooldown, started_current, pending, reserved[4];
} OnlineBraveOrder;
static const char online_order_magic[8] = {'R','V','O','R','D','E','R','2'};

typedef struct OnlineBattlePosition {
    DWORD slot;
    float position[4], orientation[4];
} OnlineBattlePosition;

typedef struct OnlineBattlePositions {
    char magic[8];
    OnlineBattlePosition rows[ONLINE_PARTY_LIMIT + ONLINE_ENEMY_LIMIT];
} OnlineBattlePositions;
static const char online_positions_magic[8] = {'R','V','B','P','O','S','0','1'};

typedef struct OnlineAtStateRow {
    DWORD key, identity, flags;
    int delay, extra;
} OnlineAtStateRow;

typedef struct OnlineAtSnapshot {
    char magic[8];
    DWORD count, reserved;
    OnlineAtStateRow rows[64];
} OnlineAtSnapshot;
static const char online_at_state_magic[8] = {'R','V','A','T','F','U','L','L'};
_Static_assert(sizeof(OnlineAtStateRow) == 20 && sizeof(OnlineAtSnapshot) == 1296, "AT wire size mismatch");

typedef struct OnlineBattleSnapshot {
    OnlinePartyResources resources;
    char stat_magic[8];
    OnlineStatEffect stats[ONLINE_PARTY_LIMIT + ONLINE_ENEMY_LIMIT][ONLINE_STAT_COUNT];
    OnlineBraveOrder order;
    DWORD inventory_serial, inventory_reserved;
    char inventory_magic[8];
    WORD inventory[5000];
    OnlineBattlePositions positions;
    OnlineAtSnapshot at_queue;
} OnlineBattleSnapshot;

typedef struct ReverieStatusRow {
    DWORD mask, kind, turns, ticks, started;
    WORD chance;
    SHORT strength;
    BYTE permanent, suppressed, ticking, special;
} ReverieStatusRow;

typedef struct OnlineStatSlot {
    OnlineStatEffect effect;
    ReverieStatusRow *row;
} OnlineStatSlot;

_Static_assert(offsetof(OnlineBattleSnapshot, stat_magic) == 360 &&
               offsetof(OnlineBattleSnapshot, order) == 848 &&
               offsetof(OnlineBattleSnapshot, inventory_magic) == 912 &&
               offsetof(OnlineBattleSnapshot, positions) == 10920 &&
               offsetof(OnlineBattleSnapshot, at_queue) == 11648 &&
               sizeof(OnlineBattleSnapshot) == 12944, "Status extension must match the room client");

typedef struct OnlinePositionApply {
    void *models[ONLINE_PARTY_LIMIT + ONLINE_ENEMY_LIMIT];
    SetActorVectorFn position, orientation;
} OnlinePositionApply;

static BOOL valid_online_positions(const OnlineBattleSnapshot *snapshot) {
    const DWORD count = snapshot->resources.count + snapshot->resources.enemy_count;
    if (!snapshot->resources.count || snapshot->resources.count > ONLINE_PARTY_LIMIT ||
        snapshot->resources.enemy_count > ONLINE_ENEMY_LIMIT ||
        memcmp(snapshot->positions.magic, online_positions_magic, 8)) return FALSE;
    ULONGLONG used = 0;
    for (DWORD i = 0; i < ARRAYSIZE(snapshot->positions.rows); ++i) {
        const OnlineBattlePosition *row = &snapshot->positions.rows[i];
        if (i >= count) {
            const OnlineBattlePosition empty = {0};
            if (memcmp(row, &empty, sizeof(empty))) return FALSE;
            continue;
        }
        if (!row->slot || row->slot > 64 || (used & (1ull << (row->slot - 1)))) return FALSE;
        used |= 1ull << (row->slot - 1);
        for (unsigned j = 0; j < 4; ++j)
            if (!isfinite(row->position[j]) || fabsf(row->position[j]) > 10000 ||
                !isfinite(row->orientation[j]) || fabsf(row->orientation[j]) > 100) return FALSE;
    }
    return TRUE;
}

static BOOL capture_online_positions(OnlineBattleSnapshot *snapshot, const unsigned char *battle,
                                     const void *fighters[20]) {
    if (!snapshot->resources.count || snapshot->resources.count > ONLINE_PARTY_LIMIT ||
        snapshot->resources.enemy_count > ONLINE_ENEMY_LIMIT) return FALSE;
    DWORD count;
    void *entries;
    if (!read_process_memory(battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, sizeof(count)) ||
        !read_pointer(battle + REVERIE_BATTLE_ENTRIES_OFFSET, &entries) || !entries) return FALSE;
    count &= 0x7fffffff;
    if (!count || count > 64) return FALSE;
    ZeroMemory(&snapshot->positions, sizeof(snapshot->positions));
    CopyMemory(snapshot->positions.magic, online_positions_magic, 8);
    for (DWORD i = 0; i < snapshot->resources.count + snapshot->resources.enemy_count; ++i) {
        OnlineBattlePosition *row = &snapshot->positions.rows[i];
        void *model;
        if (!fighters[i] || online_battle_fighter(fighters[i]) != (WORD)snapshot->resources.members[i].actor ||
            !read_pointer((const unsigned char *)fighters[i] + REVERIE_CURRENT_ACTOR_OFFSET, &model) || !model ||
            !read_process_memory((unsigned char *)model + REVERIE_FIELD_ACTOR_POSITION_OFFSET, row->position, sizeof(row->position)) ||
            !read_process_memory((unsigned char *)model + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, row->orientation, sizeof(row->orientation))) return FALSE;
        for (DWORD j = 0; j < count; ++j) {
            void *entry;
            if (!read_pointer((unsigned char *)entries + j * sizeof(void *), &entry)) return FALSE;
            if (entry == fighters[i]) { if (row->slot) return FALSE; row->slot = j + 1; }
        }
    }
    return valid_online_positions(snapshot);
}

static BOOL online_position_functions(const unsigned char *base) {
    static const BYTE position[] = {0x0f,0x28,0x02,0x0f,0x11,0x81,0x80,0x03,0,0,0xc3};
    static const BYTE orientation[] = {0x0f,0x28,0x02,0x33,0xc0,0x0f,0x11,0x81,0x90,0x03,0,0};
    return !memcmp(base + REVERIE_FIELD_ACTOR_SET_POSITION_RVA, position, sizeof(position)) &&
        !memcmp(base + REVERIE_FIELD_ACTOR_SET_ORIENTATION_RVA, orientation, sizeof(orientation));
}

static BOOL prepare_online_positions(const OnlineBattleSnapshot *snapshot, const unsigned char *battle,
                                     const void *fighters[20], OnlinePositionApply *apply,
                                     SetActorVectorFn position, SetActorVectorFn orientation) {
    if (!position || !orientation || !valid_online_positions(snapshot)) return FALSE;
    DWORD count;
    void *entries;
    if (!read_process_memory(battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, 4) ||
        !read_pointer(battle + REVERIE_BATTLE_ENTRIES_OFFSET, &entries) || !entries) return FALSE;
    count &= 0x7fffffff;
    if (!count || count > 64) return FALSE;
    *apply = (OnlinePositionApply){.position = position, .orientation = orientation};
    for (DWORD i = 0; i < snapshot->resources.count + snapshot->resources.enemy_count; ++i) {
        const OnlineBattlePosition *row = &snapshot->positions.rows[i];
        void *entry, *vtable, *set_position, *set_orientation;
        DWORD side;
        float vector[4];
        if (row->slot > count || !read_pointer((unsigned char *)entries + (row->slot - 1) * sizeof(void *), &entry) ||
            entry != fighters[i] || !entry || online_battle_fighter(entry) != (WORD)snapshot->resources.members[i].actor ||
            !read_process_memory((unsigned char *)entry + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, 4) ||
            !!(side & 1) != !!(snapshot->resources.members[i].actor >> 16) ||
            !read_pointer((unsigned char *)entry + REVERIE_CURRENT_ACTOR_OFFSET, &apply->models[i]) || !apply->models[i] ||
            !read_pointer(apply->models[i], &vtable) || !vtable ||
            !read_pointer((unsigned char *)vtable + 0x10, &set_position) || set_position != (void *)position ||
            !read_pointer((unsigned char *)vtable + 0x18, &set_orientation) || set_orientation != (void *)orientation ||
            !read_process_memory((unsigned char *)apply->models[i] + REVERIE_FIELD_ACTOR_POSITION_OFFSET, vector, sizeof(vector)) ||
            !read_process_memory((unsigned char *)apply->models[i] + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, vector, sizeof(vector))) return FALSE;
    }
    return TRUE;
}

static BOOL restore_online_positions(const OnlineBattleSnapshot *snapshot, const OnlinePositionApply *apply) {
    if (!apply->position || !apply->orientation || !valid_online_positions(snapshot)) return FALSE;
    const DWORD count = snapshot->resources.count + snapshot->resources.enemy_count;
    for (DWORD i = 0; i < count; ++i) {
        const OnlineBattlePosition *row = &snapshot->positions.rows[i];
        _Alignas(16) float vector[4];
        if (!read_process_memory((unsigned char *)apply->models[i] + REVERIE_FIELD_ACTOR_POSITION_OFFSET, vector, sizeof(vector))) return FALSE;
        if (!online_move_points_match(vector, row->position)) {
            CopyMemory(vector, row->position, sizeof(vector)); apply->position(apply->models[i], vector);
        }
        if (!read_process_memory((unsigned char *)apply->models[i] + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, vector, sizeof(vector))) return FALSE;
        if (!online_move_points_match(vector, row->orientation)) {
            CopyMemory(vector, row->orientation, sizeof(vector)); apply->orientation(apply->models[i], vector);
        }
    }
    for (DWORD i = 0; i < count; ++i) {
        float position[4], orientation[4];
        if (!read_process_memory((unsigned char *)apply->models[i] + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position)) ||
            !read_process_memory((unsigned char *)apply->models[i] + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, orientation, sizeof(orientation)) ||
            !online_move_points_match(position, snapshot->positions.rows[i].position) ||
            !online_move_points_match(orientation, snapshot->positions.rows[i].orientation)) return FALSE;
    }
    return TRUE;
}

static const char online_inventory_magic[8] = {'R','V','I','N','V','0','0','1'};

static BOOL capture_online_inventory(const unsigned char *inventory, WORD quantities[5000]) {
    DWORD count;
    const unsigned char *entries;
    BYTE seen[5000] = {0};
    ZeroMemory(quantities, 5000 * sizeof(*quantities));
    if (!read_process_memory(inventory, &count, sizeof(count))) return FALSE;
    count &= 0x7fffffffu;
    if (count > 5000 || (count && (!read_pointer(inventory + 8, (void **)&entries) || !entries)))
        return FALSE;
    for (DWORD i = 0; i < count; ++i) {
        struct { WORD id, reserved; DWORD quantity; } entry;
        if (!read_process_memory(entries + i * 16, &entry, sizeof(entry)) ||
            entry.id >= 5000 || entry.quantity > 0xffff || seen[entry.id]) return FALSE;
        seen[entry.id] = 1;
        if (online_item_id_valid(entry.id)) quantities[entry.id] = (WORD)entry.quantity;
    }
    return TRUE;
}

static BOOL valid_online_inventory(const OnlineBattleSnapshot *snapshot) {
    if (memcmp(snapshot->inventory_magic, online_inventory_magic, 8)) return FALSE;
    for (unsigned id = 0; id < ARRAYSIZE(snapshot->inventory); ++id)
        if (!online_item_id_valid(id) && snapshot->inventory[id]) return FALSE;
    return TRUE;
}

static BOOL restore_online_inventory(void *inventory, const WORD desired[5000],
                                     ItemGrantFn grant, ItemRemoveFn remove) {
    WORD current[5000];
    if (!capture_online_inventory(inventory, current)) return FALSE;
    for (WORD id = 1; id < 5000; ++id) {
        if (online_item_id_valid(id) && current[id] != desired[id] &&
            !restore_online_item_count(inventory, id, desired[id], grant, remove)) return FALSE;
    }
    return capture_online_inventory(inventory, current) &&
        !memcmp(current, desired, sizeof(current));
}

static BOOL restore_online_item_baseline(OnlineItemStage *stage, void *battle_inventory, void *global_inventory,
                                         const OnlineBattleCommit *frame, ItemGrantFn grant, ItemRemoveFn remove) {
    if ((frame->ability_code & 0xffff) != (ONLINE_COMMAND_ABILITY | 2)) return TRUE;
    if (!battle_inventory || !global_inventory || !online_ability_commit(frame)) return FALSE;
    const WORD identifier = (WORD)((DWORD)frame->pose.position[3] >> 8);
    if (stage->id) {
        if (stage->reverting || stage->id != identifier || stage->inventory[0] != global_inventory ||
            stage->inventory[1] != battle_inventory || !online_command_ack_matches(&stage->key, frame) ||
            stage->staged[0] != frame->reserved) return FALSE;
        DWORD current;
        for (unsigned i = 0; i < 2; ++i) {
            if (!online_inventory_count(stage->inventory[i], identifier, &current)) return FALSE;
            if (current != frame->reserved) {
                undo_online_item_stage(stage, global_inventory, battle_inventory, grant, remove);
                return FALSE;
            }
        }
        return TRUE;
    }
    const BOOL ok = stage_online_item_pair(stage, global_inventory, battle_inventory, identifier,
                                           frame->reserved, grant, remove);
    if (stage->id) stage->key = (OnlineBattleAck){frame->scope, frame->pose.encounter, frame->pose.battle_turn};
    return ok;
}

static BOOL online_prepare_item_count(void *battle, const OnlineBattleCommit *frame) {
    if ((frame->ability_code & 0xffff) != (ONLINE_COMMAND_ABILITY | 2)) return TRUE;
    if (!online_ability_list_pending(battle) || frame->scope != online_room_scope) return FALSE;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    static const BYTE grant[] = {0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x6c,0x24,0x10};
    static const BYTE remove[] = {0x48,0x89,0x5c,0x24,0x08,0x48,0x89,0x74,0x24,0x10};
    if (memcmp(base + REVERIE_ITEM_GRANT_RVA, grant, sizeof(grant)) ||
        memcmp(base + REVERIE_ITEM_REMOVE_RVA, remove, sizeof(remove))) return FALSE;
    return restore_online_item_baseline(&online_item_stage, (unsigned char *)battle + 0x1b8, online_inventory(base), frame,
        (ItemGrantFn)(base + REVERIE_ITEM_GRANT_RVA), (ItemRemoveFn)(base + REVERIE_ITEM_REMOVE_RVA));
}

static BOOL apply_online_inventory_snapshot(const OnlineBattleSnapshot *snapshot,
                                            const unsigned char *battle, const unsigned char *base) {
    if (!snapshot->inventory_magic[0]) return snapshot->inventory_serial <= online_progress_reward_serial;
    if (!valid_online_inventory(snapshot) ||
        (online_item_stage.id && !cancel_online_item_stage((unsigned char *)battle))) return FALSE;
    static const BYTE grant[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10};
    static const BYTE remove[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10};
    if (memcmp(base + REVERIE_ITEM_GRANT_RVA, grant, sizeof(grant)) ||
        memcmp(base + REVERIE_ITEM_REMOVE_RVA, remove, sizeof(remove))) return FALSE;
    const BOOL applied = restore_online_inventory(online_inventory(base), snapshot->inventory,
               (ItemGrantFn)(base + REVERIE_ITEM_GRANT_RVA), (ItemRemoveFn)(base + REVERIE_ITEM_REMOVE_RVA)) &&
        restore_online_inventory((void *)(battle + 0x1b8), snapshot->inventory,
               (ItemGrantFn)(base + REVERIE_ITEM_GRANT_RVA), (ItemRemoveFn)(base + REVERIE_ITEM_REMOVE_RVA));
    if (applied) {
        if (online_inventory_snapshot_scope != online_room_scope)
            online_inventory_snapshot_serial = 0;
        online_inventory_snapshot_scope = online_room_scope;
        if (snapshot->inventory_serial > online_inventory_snapshot_serial)
            online_inventory_snapshot_serial = snapshot->inventory_serial;
    }
    return applied;
}

static BOOL valid_online_order(const OnlineBraveOrder *order) {
    if (!order->magic[0]) {
        const OnlineBraveOrder empty = {0};
        return !memcmp(order, &empty, sizeof(empty));
    }
    WORD id;
    CopyMemory(&id, order->record, sizeof(id));
    const BYTE empty[4] = {0};
    return !memcmp(order->magic, online_order_magic, sizeof(order->magic)) &&
        !memcmp(order->reserved, empty, sizeof(empty)) && order->started_current <= 1 &&
        order->pending <= 1 && (id != 0xffff || !order->turns);
}

static BOOL capture_online_order(const unsigned char *battle, OnlineBraveOrder *order) {
    unsigned char *manager;
    const void *owner;
    OnlineBraveOrder next = {0};
    DWORD started, tick;
    void *result_manager;
    if (!read_pointer(battle + 0x8268, (void **)&manager) || !manager ||
        !read_pointer(manager + 8, (void **)&owner) || owner != battle ||
        !read_process_memory(manager + 0x18, next.record, sizeof(next.record)) ||
        !read_process_memory(manager + 0x44, &next.turns, sizeof(next.turns)) ||
        !read_process_memory(manager + 0x46, &next.cooldown, sizeof(next.cooldown)) ||
        !read_process_memory(manager + 0x47, &next.pending, sizeof(next.pending)) ||
        !read_process_memory(manager + 0x40, &started, sizeof(started)) ||
        !read_pointer(battle + REVERIE_BATTLE_RESULT_MANAGER_OFFSET, &result_manager) || !result_manager ||
        !read_process_memory((unsigned char *)result_manager + 0x39c, &tick, sizeof(tick))) return FALSE;
    next.started_current = started == tick;
    CopyMemory(next.magic, online_order_magic, sizeof(next.magic));
    if (!valid_online_order(&next)) return FALSE;
    *order = next;
    return TRUE;
}

typedef void (*OnlineSetOrderFn)(void *, const void *);
typedef void (*OnlineOrderUiFn)(void *, DWORD);
typedef void (*OnlineClearOrderFn)(void *);

static BOOL restore_online_order(const unsigned char *battle, const OnlineBraveOrder *expected,
                                 OnlineSetOrderFn set_order, OnlineOrderUiFn refresh,
                                 OnlineClearOrderFn clear_order) {
    if (!expected->magic[0]) return valid_online_order(expected);
    if (!valid_online_order(expected)) return FALSE;
    OnlineBraveOrder current;
    unsigned char *manager;
    if (!capture_online_order(battle, &current) ||
        !read_pointer(battle + 0x8268, (void **)&manager)) return FALSE;
    if (!memcmp(&current, expected, sizeof(current))) return TRUE;
    WORD id, previous_id;
    CopyMemory(&id, expected->record, sizeof(id));
    CopyMemory(&previous_id, current.record, sizeof(previous_id));
    const BOOL replaced = memcmp(current.record, expected->record, sizeof(current.record)) != 0;
    DWORD tick = 0;
    void *result_manager;
    if (!read_pointer(battle + REVERIE_BATTLE_RESULT_MANAGER_OFFSET, &result_manager) || !result_manager ||
        !read_process_memory((unsigned char *)result_manager + 0x39c, &tick, sizeof(tick))) return FALSE;

    if (replaced) {
        if (id == 0xffff && previous_id != 0xffff) clear_order(manager);
        set_order(manager, expected->record);
    }
    /* Preserve equality with the local turn counter. Absolute counters can
       differ between clients after delayed entry or an order animation. */
    if (!expected->started_current) --tick;
    CopyMemory(manager + 0x40, &tick, sizeof(tick));
    CopyMemory(manager + 0x44, &expected->turns, sizeof(expected->turns));
    CopyMemory(manager + 0x46, &expected->cooldown, sizeof(expected->cooldown));
    CopyMemory(manager + 0x47, &expected->pending, sizeof(expected->pending));
    if (id != 0xffff) {
        /* Mode zero rebuilds the order panel without the animation-script
           start path that increments usage statistics. */
        refresh(manager, 0);
    }
    return capture_online_order(battle, &current) && !memcmp(&current, expected, sizeof(current));
}

static BOOL apply_online_order(const unsigned char *battle, const OnlineBraveOrder *expected,
                               const unsigned char *base) {
    if (!expected->magic[0]) return valid_online_order(expected);
    static const BYTE setter[] = {0x48, 0x83, 0xec, 0x38, 0x48, 0x85, 0xd2};
    static const BYTE refresh[] = {0x48, 0x8b, 0xc4, 0x53, 0x41, 0x56};
    static const BYTE clear[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x40};
    if (memcmp(base + 0xe16c0, setter, sizeof(setter)) ||
        memcmp(base + 0xe0ee0, refresh, sizeof(refresh)) ||
        memcmp(base + 0xe1290, clear, sizeof(clear))) return FALSE;
    OnlineBraveOrder current;
    unsigned char *manager;
    void *panel;
    WORD id;
    CopyMemory(&id, expected->record, sizeof(id));
    if (!capture_online_order(battle, &current)) return FALSE;
    if (!memcmp(&current, expected, sizeof(current))) return TRUE;
    if (id != 0xffff &&
        (!read_pointer(battle + 0x8268, (void **)&manager) ||
         !read_pointer(manager + 0x10, &panel) || !panel)) return FALSE;
    return restore_online_order(battle, expected, (OnlineSetOrderFn)(base + 0xe16c0),
                                (OnlineOrderUiFn)(base + 0xe0ee0),
                                (OnlineClearOrderFn)(base + 0xe1290));
}
_Static_assert(sizeof(ReverieStatusRow) == 0x1c && offsetof(ReverieStatusRow, strength) == 0x16 &&
               offsetof(ReverieStatusRow, ticking) == 0x1a, "Unexpected game status layout");

static DWORD online_stat_mask(unsigned index) {
    return 0x8000u << index;
}

static BOOL read_online_stat_slots(const void *battle, const void *fighter,
                                   OnlineStatSlot slots[ONLINE_STAT_COUNT], void **status_table) {
    const unsigned char *actor = fighter;
    void *owner, *table;
    ReverieStatusRow rows[REVERIE_STANDARD_STATUS_ROWS];
    if (!read_pointer(actor + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &owner) || owner != battle ||
        !read_pointer(actor + REVERIE_BATTLE_STATUS_TABLE_OFFSET, &table) || !table ||
        !read_process_memory((unsigned char *)table + REVERIE_STANDARD_STATUS_ROWS_OFFSET,
                             rows, sizeof(rows))) return FALSE;
    ReverieStatusRow *live = (void *)((unsigned char *)table + REVERIE_STANDARD_STATUS_ROWS_OFFSET);
    for (unsigned index = 0; index < ONLINE_STAT_COUNT; ++index) {
        const DWORD mask = online_stat_mask(index);
        slots[index] = (OnlineStatSlot){.effect.flags = ONLINE_STAT_KNOWN};
        for (unsigned i = 0; i < ARRAYSIZE(rows); ++i) {
            const ReverieStatusRow *row = &rows[i];
            if (!(row->mask & mask)) continue;
            if (slots[index].row || row->mask != mask || row->kind || row->permanent ||
                row->suppressed || row->special || row->ticking > 1 || !row->strength ||
                !row->turns || row->turns > 9) {
                slots[index] = (OnlineStatSlot){0};
                break;
            }
            slots[index] = (OnlineStatSlot){
                .effect = {row->strength, (BYTE)row->turns,
                           ONLINE_STAT_KNOWN | (row->ticking ? ONLINE_STAT_TICKING : 0)},
                .row = live + i
            };
        }
    }
    *status_table = table;
    return TRUE;
}

static void capture_online_stats(const void *battle, const void *fighter,
                                 OnlineStatEffect effects[ONLINE_STAT_COUNT]) {
    OnlineStatSlot slots[ONLINE_STAT_COUNT];
    void *table;
    if (!read_online_stat_slots(battle, fighter, slots, &table)) return;
    for (unsigned i = 0; i < ONLINE_STAT_COUNT; ++i) effects[i] = slots[i].effect;
}

typedef struct OnlineAtRecord {
    unsigned char *node;
    const void *fighter;
    int delay, extra;
    DWORD flags;
} OnlineAtRecord;

typedef struct OnlineAtQueue {
    unsigned char *manager;
    DWORD count;
    OnlineAtRecord records[64];
} OnlineAtQueue;

struct OnlineAtCandidates {
    DWORD count;
    unsigned char **nodes;
};
_Static_assert(offsetof(OnlineAtCandidates, nodes) == 8, "Unexpected game AT candidate layout");

static BOOL read_online_at_queue_state(const unsigned char *battle, OnlineAtQueue *out, BOOL allow_empty) {
    if (!battle) return FALSE;
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    void *manager, *vtable, *queue, *entries;
    DWORD count;
    if (!read_pointer(battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &manager) || !manager ||
        !read_pointer(manager, &vtable) || vtable != base + REVERIE_BATTLE_AT_MANAGER_VTABLE_RVA ||
        !read_pointer((unsigned char *)manager + 0x330, &queue) || !queue ||
        !read_process_memory((unsigned char *)queue + 0x330, &count, sizeof(count)) ||
        !read_pointer((unsigned char *)queue + 0x338, &entries)) return FALSE;
    count &= 0x7fffffffu;
    if ((!count && !allow_empty) || count > ARRAYSIZE(out->records) || (count && !entries)) return FALSE;
    out->manager = manager;
    out->count = 0;
    for (DWORD i = 0; i < count; ++i) {
        void *node, *fighter;
        DWORD flags;
        int delays[2];
        if (!read_pointer((unsigned char *)entries + i * sizeof(node), &node) || !node ||
            !read_process_memory((unsigned char *)node + 0x368, &flags, sizeof(flags))) return FALSE;
        if (!read_pointer((unsigned char *)node + 0x348, &fighter) || !fighter ||
            !read_process_memory((unsigned char *)node + 0x35c, delays, sizeof(delays))) return FALSE;
        out->records[out->count++] = (OnlineAtRecord){node, fighter, delays[0], delays[1], flags};
    }
    return allow_empty || out->count != 0;
}

static BOOL read_online_at_queue_all(const unsigned char *battle, OnlineAtQueue *out) {
    return read_online_at_queue_state(battle, out, FALSE);
}

static BOOL filter_online_at_queue(OnlineAtQueue *out) {
    DWORD count = 0;
    for (DWORD i = 0; i < out->count; ++i)
        if (!(out->records[i].flags & 1)) out->records[count++] = out->records[i];
    out->count = count;
    return count != 0;
}

static BOOL read_online_at_queue(const unsigned char *battle, OnlineAtQueue *out) {
    return read_online_at_queue_all(battle, out) && filter_online_at_queue(out);
}

typedef struct OnlineAtFactoryCache {
    /* encounter == 0 is provisional: only a complete live pair may bind it. */
    DWORD scope, scene, encounter, identity;
    void *battle, *container, *fighter;
    BYTE descriptors[2][3][24], present[2], roles;
    void *nodes[2], *pair_link;
    DWORD sequence[2];
    BOOL pair_captured;
} OnlineAtFactoryCache;
static OnlineAtFactoryCache online_at_factory_cache[64];

static BOOL remember_online_at_factory(void *container, const void *first, const void *second, const void *third,
                                       void *fighter, BYTE role, void *node) {
    const DWORD encounter = online_guest_actions ? online_guest_active_encounter : online_encounter_token;
    void *battle, *manager, *expected_container, *owner;
    BYTE side; DWORD flags;
    const WORD identifier = online_battle_fighter(fighter);
    if (!online_reliable_commands || (!online_host_actions && !online_guest_actions) || !coop_is_enabled() ||
        !online_room_scope || !online_scene || role > 1 || !container || !first || !fighter || !node ||
        identifier == 0xffff || !battle_target_side(fighter, &side) ||
        !read_pointer((unsigned char *)fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &battle) || !battle ||
        !read_pointer((unsigned char *)battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &manager) || !manager ||
        !read_pointer((unsigned char *)manager + 0x330, &expected_container) || expected_container != container ||
        !read_pointer((unsigned char *)node + 0x348, &owner) || owner != fighter ||
        !read_process_memory((unsigned char *)node + 0x368, &flags, 4) || (flags & 1) != role) return FALSE;
    BYTE copy[3][24] = {{0}}, present = 0;
    const void *sources[] = {first, second, third};
    for (unsigned i = 0; i < 3; ++i) if (sources[i]) {
        if (!read_process_memory(sources[i], copy[i], 24)) return FALSE;
        present |= (BYTE)(1u << i);
    }
    OnlineAtFactoryCache *slot = NULL;
    for (unsigned i = 0; i < ARRAYSIZE(online_at_factory_cache); ++i) {
        OnlineAtFactoryCache *candidate = &online_at_factory_cache[i];
        if (candidate->fighter == fighter) { slot = candidate; break; }
        if (!slot && (!candidate->roles || candidate->scope != online_room_scope || candidate->scene != online_scene ||
                     candidate->battle != battle || candidate->container != container ||
                     (candidate->encounter && candidate->encounter != encounter))) slot = candidate;
    }
    if (!slot) return FALSE;
    const DWORD identity = identifier | ((DWORD)(side & 1) << 16);
    /* The verified native registration calls role 0 then role 1. Start a fresh
       pair at role 0, even when the allocator reuses every address. If binding
       arrives between those calls, preserve role 0 as provisional until the
       complete pair is validated; never merge roles from an older registration. */
    if (!role || slot->scope != online_room_scope || slot->scene != online_scene ||
        (slot->encounter && slot->encounter != encounter) || slot->battle != battle ||
        slot->container != container || slot->fighter != fighter || slot->identity != identity)
        *slot = (OnlineAtFactoryCache){.scope = online_room_scope, .scene = online_scene, .encounter = encounter,
            .identity = identity, .battle = battle, .container = container, .fighter = fighter};
    CopyMemory(slot->descriptors[role], copy, sizeof(copy));
    slot->present[role] = present; slot->roles |= (BYTE)(1u << role);
    slot->nodes[role] = node; slot->pair_captured = FALSE;
    return TRUE;
}

static void *online_at_factory_hook(void *container, const void *first, const void *second, const void *third, void *fighter, BYTE role) {
    void *node = original_online_at_factory(container, first, second, third, fighter, role);
    remember_online_at_factory(container, first, second, third, fighter, role, node);
    return node;
}

/* Preserve a last verified complete pair. A later missing node does not make
   this historical capture current: recovery must revalidate all surviving objects. */
static void capture_online_at_pair_links(const void *battle, const OnlineAtQueue *queue) {
    const DWORD encounter = online_guest_actions ? online_guest_active_encounter : online_encounter_token;
    DWORD count, counter;
    void *links, *container;
    if (!online_reliable_commands || (!online_host_actions && !online_guest_actions) || !coop_is_enabled() ||
        !online_room_scope || !online_scene || !encounter || !queue->count || queue->count > 64 || !queue->manager ||
        !read_pointer(queue->manager + 0x330, &container) || !container ||
        !read_process_memory(queue->manager + 0x338, &count, 4) ||
        !read_pointer(queue->manager + 0x340, &links) || !links ||
        !read_process_memory(queue->manager + 0x378, &counter, 4)) return;
    count &= 0x7fffffff;
    if (!count || count > 64 || !counter || counter > INT_MAX) return;
    for (unsigned index = 0; index < ARRAYSIZE(online_at_factory_cache); ++index) {
        OnlineAtFactoryCache *entry = &online_at_factory_cache[index];
        if (entry->roles != 3 || entry->scope != online_room_scope || entry->scene != online_scene ||
            (entry->encounter && entry->encounter != encounter) || entry->battle != battle || entry->container != container ||
            !entry->nodes[0] || !entry->nodes[1] || entry->nodes[0] == entry->nodes[1]) continue;
        BYTE side;
        const WORD identifier = online_battle_fighter(entry->fighter);
        void *owner_battle;
        if (identifier == 0xffff || !battle_target_side(entry->fighter, &side) ||
            entry->identity != (identifier | ((DWORD)(side & 1) << 16)) ||
            !read_pointer((unsigned char *)entry->fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &owner_battle) ||
            owner_battle != battle) continue;
        DWORD seen[2] = {0};
        for (DWORD i = 0; i < queue->count; ++i) for (unsigned role = 0; role < 2; ++role)
            if (queue->records[i].node == entry->nodes[role] && queue->records[i].fighter == entry->fighter &&
                (queue->records[i].flags & 1) == role) ++seen[role];
        if (seen[0] != 1 || seen[1] != 1) continue;
        void *matched = NULL;
        BOOL invalid = FALSE;
        for (DWORD i = 0; i < count; ++i) {
            void *link, *owner;
            if (!read_pointer((unsigned char *)links + i * sizeof(void *), &link) || !link ||
                !read_pointer((unsigned char *)link + 0x28, &owner)) { invalid = TRUE; break; }
            if (owner == entry->fighter) {
                if (matched) { invalid = TRUE; break; }
                matched = link;
            }
        }
        void *nodes[2]; DWORD ids[2];
        if (invalid || !matched || !read_process_memory((unsigned char *)matched + 0x30, nodes, sizeof(nodes)) ||
            nodes[0] != entry->nodes[0] || nodes[1] != entry->nodes[1] ||
            !read_process_memory((unsigned char *)nodes[0] + 0x358, &ids[0], 4) ||
            !read_process_memory((unsigned char *)nodes[1] + 0x358, &ids[1], 4) ||
            ids[0] == ids[1] || ids[0] >= counter || ids[1] >= counter) continue;
        BOOL collision = FALSE;
        for (DWORD i = 0; i < queue->count; ++i) {
            DWORD id;
            if (queue->records[i].node == nodes[0] || queue->records[i].node == nodes[1]) continue;
            if (!read_process_memory(queue->records[i].node + 0x358, &id, 4) || id == ids[0] || id == ids[1]) { collision = TRUE; break; }
        }
        if (collision) continue;
        /* Encounter-less factory captures become authoritative only here,
           after both nodes, their live UI link and sequence IDs agree. */
        entry->encounter = encounter;
        entry->pair_link = matched; CopyMemory(entry->sequence, ids, sizeof(ids)); entry->pair_captured = TRUE;
    }
}

/* Opening exchange runs before the native update can consume an AT role.
   Preserve the completed full pair before filtering the legacy role-0 view. */
static BOOL read_online_opening_at_queue(const unsigned char *battle, OnlineAtQueue *queue) {
    if (!read_online_at_queue_all(battle, queue)) return FALSE;
    capture_online_at_pair_links(battle, queue);
    DWORD count = 0;
    for (DWORD i = 0; i < queue->count; ++i)
        if (!(queue->records[i].flags & 1)) queue->records[count++] = queue->records[i];
    queue->count = count;
    return count != 0;
}

static BOOL valid_online_at_snapshot(const OnlineAtSnapshot *snapshot) {
    if (memcmp(snapshot->magic, online_at_state_magic, 8) || !snapshot->count || snapshot->count > 64 || snapshot->reserved) return FALSE;
    for (DWORD i = 0; i < ARRAYSIZE(snapshot->rows); ++i) {
        const OnlineAtStateRow *row = &snapshot->rows[i];
        if (i >= snapshot->count) {
            const OnlineAtStateRow empty = {0};
            if (memcmp(row, &empty, sizeof(empty))) return FALSE;
            continue;
        }
        const DWORD actor_key = row->key & 0x1ffff;
        if (!actor_key || actor_key == 65536 || actor_key > 65600 ||
            row->key >> 17 != (row->flags & 1) || row->identity >> 16 > 1 ||
            (WORD)row->identity == 0xffff || !!(actor_key & 65536) != !!(row->identity >> 16) ||
            (!(actor_key & 65536) && actor_key != (DWORD)(WORD)row->identity + 1) ||
            row->delay > 999 || row->extra > 999) return FALSE;
        for (DWORD j = 0; j < i; ++j) if (snapshot->rows[j].key == row->key) return FALSE;
    }
    return TRUE;
}

static BOOL capture_online_at_snapshot_state(const void *battle, const OnlineAtQueue *queue,
                                             OnlineAtSnapshot *snapshot, BOOL allow_empty) {
    if ((!queue->count && !allow_empty) || queue->count > 64) return FALSE;
    capture_online_at_pair_links(battle, queue);
    *snapshot = (OnlineAtSnapshot){.count = queue->count};
    CopyMemory(snapshot->magic, online_at_state_magic, 8);
    for (DWORD i = 0; i < queue->count; ++i) {
        const OnlineAtRecord *node = &queue->records[i];
        const DWORD key = online_target_key(battle, node->fighter);
        const WORD identifier = online_battle_fighter(node->fighter);
        BYTE side;
        if (!key || identifier == 0xffff || !battle_target_side(node->fighter, &side)) return FALSE;
        snapshot->rows[i] = (OnlineAtStateRow){.key = key | ((node->flags & 1) << 17),
            .identity = identifier | ((DWORD)(side & 1) << 16), .flags = node->flags,
            .delay = node->delay, .extra = node->extra};
    }
    /* A local empty state is usable only for repair planning. The wire
       validator deliberately continues to reject empty host snapshots. */
    return (!queue->count && allow_empty) || valid_online_at_snapshot(snapshot);
}

static BOOL capture_online_at_snapshot(const void *battle, const OnlineAtQueue *queue, OnlineAtSnapshot *snapshot) {
    return capture_online_at_snapshot_state(battle, queue, snapshot, FALSE);
}

typedef struct OnlineAtApply {
    DWORD count;
    struct { unsigned char *node; const void *fighter; DWORD flags; int delay, extra; } rows[64];
} OnlineAtApply;

static BOOL prepare_online_at_snapshot(const void *battle, const OnlineAtSnapshot *desired,
                                      const OnlineAtQueue *current, OnlineAtApply *apply) {
    OnlineAtSnapshot local;
    if (!valid_online_at_snapshot(desired) || !capture_online_at_snapshot(battle, current, &local) ||
        local.count != desired->count) return FALSE;
    *apply = (OnlineAtApply){.count = desired->count};
    for (DWORD i = 0; i < desired->count; ++i) {
        const OnlineAtStateRow *host = &desired->rows[i];
        DWORD match = local.count;
        for (DWORD j = 0; j < local.count; ++j) if (local.rows[j].key == host->key) match = j;
        if (match == local.count || local.rows[match].identity != host->identity || local.rows[match].flags != host->flags ||
            ((host->flags & 2) && (local.rows[match].delay != host->delay || local.rows[match].extra != host->extra))) return FALSE;
        apply->rows[i].node = current->records[match].node;
        apply->rows[i].fighter = current->records[match].fighter;
        apply->rows[i].flags = host->flags;
        apply->rows[i].delay = host->delay; apply->rows[i].extra = host->extra;
    }
    return TRUE;
}

static BOOL restore_online_at_snapshot(const OnlineAtApply *apply) {
    if (!apply->count || apply->count > 64) return FALSE;
    for (DWORD i = 0; i < apply->count; ++i) {
        DWORD flags; void *fighter;
        int delays[2];
        if (!apply->rows[i].node ||
            !read_pointer(apply->rows[i].node + 0x348, &fighter) || fighter != apply->rows[i].fighter ||
            !read_process_memory(apply->rows[i].node + 0x368, &flags, 4) || flags != apply->rows[i].flags ||
            !read_process_memory(apply->rows[i].node + 0x35c, delays, sizeof(delays)) ||
            ((flags & 2) && (delays[0] != apply->rows[i].delay || delays[1] != apply->rows[i].extra))) return FALSE;
    }
    for (DWORD i = 0; i < apply->count; ++i) {
        const int delays[] = {apply->rows[i].delay, apply->rows[i].extra};
        if (!(apply->rows[i].flags & 2) && memcmp(apply->rows[i].node + 0x35c, delays, sizeof(delays)))
            CopyMemory(apply->rows[i].node + 0x35c, delays, sizeof(delays));
    }
    for (DWORD i = 0; i < apply->count; ++i) {
        const int desired[] = {apply->rows[i].delay, apply->rows[i].extra};
        int actual[2];
        if (!read_process_memory(apply->rows[i].node + 0x35c, actual, sizeof(actual)) || memcmp(actual, desired, sizeof(actual))) return FALSE;
    }
    return TRUE;
}

typedef struct OnlineAtRepairFault {
    const void *battle;
    DWORD scope, scene, encounter;
} OnlineAtRepairFault;
static OnlineAtRepairFault online_at_repair_fault;

/* A failed constructor/postcondition must not be retried as another allocation,
   or acknowledged merely because an incomplete node appeared in the vector. */
static BOOL online_at_repair_faulted(const void *battle) {
    if (online_at_repair_fault.battle == battle && online_at_repair_fault.scope == online_room_scope &&
        online_at_repair_fault.scene == online_scene &&
        online_at_repair_fault.encounter == online_guest_active_encounter) return TRUE;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    return FALSE;
}

typedef struct OnlineAtRepairPlan {
    OnlineAtFactoryCache *entry;
    DWORD counter, sequences[64];
    BYTE role;
    BOOL other_missing, ui_missing;
    AtUiLinks links;
} OnlineAtRepairPlan;

static BOOL prepare_online_missing_at(const void *battle, const OnlineAtSnapshot *desired,
                                     const OnlineAtQueue *current, DWORD original_count,
                                     DWORD missing_key, OnlineAtRepairPlan *plan) {
    OnlineAtSnapshot local;
    if (!online_reliable_commands || !coop_is_enabled() || !online_guest_actions || online_host_actions ||
        !online_room_scope || !online_scene || !online_guest_active_encounter || !original_online_at_factory ||
        online_at_repair_faulted(battle) || !valid_online_at_snapshot(desired) ||
        !capture_online_at_snapshot_state(battle, current, &local, TRUE) || desired->count <= local.count) return FALSE;
    const OnlineAtStateRow *missing = NULL;
    DWORD matched = 0;
    for (DWORD i = 0; i < desired->count; ++i) {
        const OnlineAtStateRow *wanted = &desired->rows[i];
        DWORD j;
        for (j = 0; j < local.count && local.rows[j].key != wanted->key; ++j) {}
        if (j == local.count) {
            if (wanted->key == missing_key) missing = wanted;
        } else {
            const OnlineAtStateRow *have = &local.rows[j];
            if (have->identity != wanted->identity || have->flags != wanted->flags ||
                ((have->flags & 2) && (have->delay != wanted->delay || have->extra != wanted->extra))) return FALSE;
            ++matched;
        }
    }
    if (!missing || matched != local.count || missing->flags > 1) return FALSE;
    const BYTE role = (BYTE)missing->flags;
    OnlineAtFactoryCache *entry = NULL;
    for (unsigned i = 0; i < ARRAYSIZE(online_at_factory_cache); ++i) {
        OnlineAtFactoryCache *candidate = &online_at_factory_cache[i];
        if (!candidate->pair_captured || candidate->roles != 3 || candidate->battle != battle ||
            candidate->scope != online_room_scope || candidate->scene != online_scene ||
            candidate->encounter != online_guest_active_encounter || candidate->identity != missing->identity ||
            !(candidate->present[role] & 1) ||
            (online_target_key(battle, candidate->fighter) | ((DWORD)role << 17)) != missing->key) continue;
        if (entry) return FALSE;
        entry = candidate;
    }
    if (!entry || !entry->nodes[0] || !entry->nodes[1] || !entry->pair_link) return FALSE;
    /* Revalidate the surviving role and every sequence ID without dereferencing
       the historical pointer of the absent (possibly destroyed) node. */
    BOOL survivor = FALSE;
    DWORD sequences[64];
    for (DWORD i = 0; i < current->count; ++i) {
        const OnlineAtRecord *node = &current->records[i];
        DWORD sequence;
        /* Only our verified appends may recycle addresses from this batch. */
        if ((i < original_count && node->node == entry->nodes[role]) ||
            !read_process_memory(node->node + 0x358, &sequence, 4) || sequence == entry->sequence[role]) return FALSE;
        sequences[i] = sequence;
        if (node->node == entry->nodes[role ^ 1] &&
            (i < original_count || (node->fighter == entry->fighter && (node->flags & 1) == (role ^ 1)))) {
            if (survivor || node->fighter != entry->fighter || (node->flags & 1) != (role ^ 1) ||
                sequence != entry->sequence[role ^ 1]) return FALSE;
            survivor = TRUE;
        } else if (sequence == entry->sequence[role ^ 1]) return FALSE;
    }
    BOOL other_missing = FALSE;
    if (!survivor) {
        /* Both roles may have disappeared while their previously validated UI
           pair still exists. Require the opposite ordinary role in the host
           snapshot too, and ensure it is actually absent from the live queue. */
        const DWORD other_key = missing->key ^ (1u << 17);
        for (DWORD i = 0; i < local.count; ++i) if (local.rows[i].key == other_key) return FALSE;
        for (DWORD i = 0; i < desired->count; ++i)
            if (desired->rows[i].key == other_key && desired->rows[i].identity == missing->identity &&
                desired->rows[i].flags == (DWORD)(role ^ 1)) other_missing = TRUE;
        if (!other_missing) return FALSE;
    }
    DWORD counter;
    AtUiLinks links;
    void *container, *owner, *nodes[2];
    if (!read_pointer(current->manager + 0x330, &container) || container != entry->container ||
        !at_ui_read_links(current->manager, read_process_memory, &links) ||
        !read_process_memory(current->manager + 0x378, &counter, 4) || !counter || counter > INT_MAX ||
        entry->sequence[0] >= counter || entry->sequence[1] >= counter ||
        entry->sequence[0] == entry->sequence[1]) return FALSE;
    for (DWORD i = 0; i < current->count; ++i) if (sequences[i] >= counter) return FALSE;
    unsigned seen = 0;
    for (DWORD i = 0; i < links.count; ++i) {
        void *link = links.links[i];
        if (!read_pointer((unsigned char *)link + 0x28, &owner)) return FALSE;
        if (owner == entry->fighter && (link != entry->pair_link || ++seen != 1)) return FALSE;
    }
    if (seen) {
        if (!read_process_memory((unsigned char *)entry->pair_link + 0x30, nodes, sizeof(nodes)) ||
            nodes[0] != entry->nodes[0] || nodes[1] != entry->nodes[1]) return FALSE;
    } else {
        /* No live UI pointer. Only a complete ordinary host pair can rebuild it. */
        BOOL paired = FALSE;
        for (DWORD i = 0; i < desired->count; ++i)
            if (desired->rows[i].key == (missing_key ^ (1u << 17)) &&
                desired->rows[i].identity == missing->identity && desired->rows[i].flags == (DWORD)(role ^ 1))
                paired = TRUE;
        if (!paired || online_guest_tick_battle != battle) return FALSE;
    }
    /* Validate live identity again: the cached fighter address can be reused. */
    BYTE side;
    if (online_battle_fighter(entry->fighter) != (WORD)entry->identity ||
        !battle_target_side(entry->fighter, &side) || (side & 1) != entry->identity >> 16 ||
        !read_pointer((unsigned char *)entry->fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &owner) || owner != battle) return FALSE;
    *plan = (OnlineAtRepairPlan){.entry = entry, .counter = counter, .role = role, .other_missing = other_missing,
                                 .ui_missing = !seen, .links = links};
    CopyMemory(plan->sequences, sequences, current->count * sizeof(*sequences));
    return TRUE;
}

/* Call only with a plan freshly revalidated against current. Each constructor
   is checked against the intermediate topology; READY still requires the
   complete host topology and all numeric values after the whole batch. */
static BOOL restore_online_missing_at(const void *battle, const OnlineAtSnapshot *desired,
                                     const OnlineAtQueue *current, const OnlineAtRepairPlan *plan) {
    OnlineAtFactoryCache *entry = plan->entry;
    const BYTE role = plan->role;
    const OnlineAtFactoryCache saved = *entry;
    void *owner, *nodes[2];
    online_at_repair_fault = (OnlineAtRepairFault){battle, online_room_scope, online_scene, online_guest_active_encounter};
    void *created = original_online_at_factory(saved.container, saved.descriptors[role][0],
        saved.present[role] & 2 ? saved.descriptors[role][1] : NULL,
        saved.present[role] & 4 ? saved.descriptors[role][2] : NULL, saved.fighter, role);
    OnlineAtQueue after;
    DWORD actual_counter;
    AtUiLinks live;
    if (!created || !read_online_at_queue_all(battle, &after) || after.manager != current->manager ||
        after.count != current->count + 1 || after.records[current->count].node != created ||
        after.records[current->count].fighter != saved.fighter || after.records[current->count].flags != role ||
        !read_pointer((unsigned char *)created + 0x308, &owner) || owner != saved.container ||
        !read_process_memory(current->manager + 0x378, &actual_counter, 4) || actual_counter != plan->counter ||
        !at_ui_read_links(current->manager, read_process_memory, &live) || live.count != plan->links.count ||
        memcmp(live.links, plan->links.links, live.count * sizeof(void *))) return FALSE;
    if (!plan->ui_missing && (!read_pointer((unsigned char *)saved.pair_link + 0x28, &owner) || owner != saved.fighter ||
        !read_process_memory((unsigned char *)saved.pair_link + 0x30, nodes, sizeof(nodes)) ||
        nodes[0] != saved.nodes[0] || nodes[1] != saved.nodes[1])) return FALSE;
    for (DWORD i = 0; i < current->count; ++i) {
        const OnlineAtRecord *before = &current->records[i], *now = &after.records[i];
        DWORD sequence;
        if (created == before->node || now->node != before->node || now->fighter != before->fighter ||
            now->flags != before->flags || now->delay != before->delay || now->extra != before->extra ||
            !read_process_memory(now->node + 0x358, &sequence, 4) || sequence != plan->sequences[i]) return FALSE;
    }
    /* Reuse the absent role's unused local ID; leave the survivor and counter
       intact. Factory-only replay would omit these two post-registration steps. */
    CopyMemory((unsigned char *)created + 0x358, &saved.sequence[role], 4);
    if (!plan->ui_missing) CopyMemory((unsigned char *)saved.pair_link + 0x30 + role * sizeof(void *), &created, sizeof(created));
    entry->nodes[role] = created; entry->pair_captured = FALSE;
    DWORD assigned;
    if (!read_process_memory((unsigned char *)created + 0x358, &assigned, 4) || assigned != saved.sequence[role]) return FALSE;
    if (!plan->ui_missing && (
        !read_process_memory((unsigned char *)saved.pair_link + 0x30, nodes, sizeof(nodes)) ||
        nodes[role] != created || nodes[role ^ 1] != saved.nodes[role ^ 1])) return FALSE;
    capture_online_at_pair_links(battle, &after);
    OnlineAtSnapshot intermediate = {0};
    CopyMemory(intermediate.magic, desired->magic, sizeof(intermediate.magic));
    const DWORD created_key = online_target_key(battle, saved.fighter) | ((DWORD)role << 17);
    for (DWORD i = 0; i < desired->count; ++i) {
        BOOL include = desired->rows[i].key == created_key;
        for (DWORD j = 0; !include && j < current->count; ++j)
            include = desired->rows[i].key == (online_target_key(battle, current->records[j].fighter) |
                                              ((current->records[j].flags & 1) << 17));
        if (include) intermediate.rows[intermediate.count++] = desired->rows[i];
    }
    OnlineAtApply apply;
    if (!prepare_online_at_snapshot(battle, &intermediate, &after, &apply) ||
        (!plan->other_missing && !plan->ui_missing && !entry->pair_captured)) return FALSE;
    /* A checked replacement of the first role preserves the verified pair's
       history while the second is absent. Its next plan must revalidate the
       new survivor and live link; completing the pair requires fresh capture. */
    if (plan->other_missing || plan->ui_missing) entry->pair_captured = TRUE;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    return TRUE;
}

/* During preflight the tail holds historical node addresses only for equality
   checks. Never read a sequence or invoke a constructor on those addresses. */
static BOOL sync_online_at_ui_pairs(const void *battle, const OnlineAtSnapshot *desired,
                                    const OnlineAtQueue *queue, DWORD live_count) {
    if (live_count > queue->count) return FALSE;
    if (!online_guest_actions || !online_reliable_commands) return TRUE;
    AtUiLinks links;
    if (!at_ui_read_links(queue->manager, read_process_memory, &links)) return FALSE;
    OnlineAtFactoryCache *missing[32];
    DWORD missing_count = 0;
    for (DWORD i = 0; i < desired->count; ++i) {
        const OnlineAtStateRow *row = &desired->rows[i];
        if (row->flags) continue;
        BOOL paired = FALSE;
        for (DWORD j = 0; j < desired->count; ++j)
            if (desired->rows[j].key == (row->key ^ (1u << 17)) && desired->rows[j].flags == 1 &&
                desired->rows[j].identity == row->identity) paired = TRUE;
        if (!paired) continue;
        void *nodes[2] = {0}; const void *fighter = NULL;
        for (DWORD j = 0; j < queue->count; ++j) {
            const OnlineAtRecord *node = &queue->records[j];
            if (node->flags > 1 || online_target_key(battle, node->fighter) != row->key) continue;
            if (nodes[node->flags] || (fighter && fighter != node->fighter)) return FALSE;
            nodes[node->flags] = node->node; fighter = node->fighter;
        }
        if (!nodes[0] || !nodes[1] || !fighter) return FALSE;
        unsigned seen = 0;
        for (DWORD j = 0; j < links.count; ++j) {
            void *owner, *actual[2];
            if (!read_pointer((unsigned char *)links.links[j] + 0x28, &owner)) return FALSE;
            if (owner != fighter) continue;
            if (++seen != 1 || !read_process_memory((unsigned char *)links.links[j] + 0x30, actual, sizeof(actual)) ||
                actual[0] != nodes[0] || actual[1] != nodes[1]) return FALSE;
        }
        if (seen) continue;
        OnlineAtFactoryCache *entry = NULL;
        for (unsigned j = 0; j < ARRAYSIZE(online_at_factory_cache); ++j) {
            OnlineAtFactoryCache *candidate = &online_at_factory_cache[j];
            if (candidate->fighter != fighter || candidate->battle != battle || candidate->roles != 3 ||
                !candidate->pair_captured || candidate->scope != online_room_scope || candidate->scene != online_scene ||
                candidate->encounter != online_guest_active_encounter || candidate->identity != row->identity ||
                candidate->nodes[0] != nodes[0] || candidate->nodes[1] != nodes[1]) continue;
            if (entry) return FALSE;
            entry = candidate;
        }
        if (!entry || missing_count == ARRAYSIZE(missing)) return FALSE;
        missing[missing_count++] = entry;
    }
    if (!missing_count) return TRUE;
    AtUiAssets assets;
    if (online_host_actions || !coop_is_enabled() || !online_room_scope || !online_scene ||
        !online_guest_active_encounter || online_guest_tick_battle != battle || links.count + missing_count > 64 ||
        !online_at_ui_api.allocate || !online_at_ui_api.construct || !online_at_ui_api.append || !online_at_ui_api.destroy ||
        !at_ui_read_assets(&online_at_ui_api, battle, read_process_memory, &assets)) return FALSE;
    DWORD sequences[64], counter;
    if (!read_process_memory(queue->manager + 0x378, &counter, 4) || !counter || counter > INT_MAX) return FALSE;
    for (DWORD i = 0; i < live_count; ++i) {
        if (!read_process_memory(queue->records[i].node + 0x358, &sequences[i], 4) || sequences[i] >= counter) return FALSE;
        for (DWORD j = 0; j < i; ++j) if (sequences[j] == sequences[i]) return FALSE;
        for (DWORD j = 0; j < missing_count; ++j) for (unsigned role = 0; role < 2; ++role)
            if (queue->records[i].node == missing[j]->nodes[role] && sequences[i] != missing[j]->sequence[role]) return FALSE;
    }
    if (live_count < queue->count) return TRUE;
    for (DWORD i = 0; i < missing_count; ++i) {
        OnlineAtFactoryCache *entry = missing[i];
        online_at_repair_fault = (OnlineAtRepairFault){battle, online_room_scope, online_scene, online_guest_active_encounter};
        void *created;
        const AtUiResult result = at_ui_create_link(&online_at_ui_api, (void *)battle, queue->manager, entry->fighter,
            entry->nodes[0], entry->nodes[1], &links, read_process_memory, &created);
        if (result == AT_UI_NOT_READY) { online_at_repair_fault = (OnlineAtRepairFault){0}; return FALSE; }
        if (result != AT_UI_CREATED) return FALSE;
        OnlineAtQueue after; DWORD actual_counter;
        if (!read_online_at_queue_all(battle, &after) || after.manager != queue->manager || after.count != queue->count ||
            !read_process_memory(queue->manager + 0x378, &actual_counter, 4) || actual_counter != counter) return FALSE;
        for (DWORD j = 0; j < queue->count; ++j) {
            const OnlineAtRecord *before = &queue->records[j], *now = &after.records[j];
            DWORD sequence;
            if (before->node != now->node || before->fighter != now->fighter || before->flags != now->flags ||
                before->delay != now->delay || before->extra != now->extra ||
                !read_process_memory(now->node + 0x358, &sequence, 4) || sequence != sequences[j]) return FALSE;
        }
        entry->pair_link = created; entry->pair_captured = FALSE;
        capture_online_at_pair_links(battle, &after);
        if (!entry->pair_captured || !at_ui_read_links(queue->manager, read_process_memory, &links)) return FALSE;
    }
    online_at_repair_fault = (OnlineAtRepairFault){0};
    return TRUE;
}

static BOOL apply_online_full_at(const void *battle, const OnlineAtSnapshot *desired) {
    if (!desired->magic[0]) return !online_reliable_commands;
    OnlineAtQueue current;
    OnlineAtApply apply;
    if (online_at_repair_faulted(battle) || !read_online_at_queue_state(battle, &current, TRUE)) return FALSE;
    if (!prepare_online_at_snapshot(battle, desired, &current, &apply)) {
        OnlineAtSnapshot local;
        if (!valid_online_at_snapshot(desired) || !capture_online_at_snapshot_state(battle, &current, &local, TRUE) ||
            desired->count <= local.count) return FALSE;
        DWORD keys[64], sequences[64], count = 0;
        for (DWORD i = 0; i < desired->count; ++i) {
            DWORD j;
            for (j = 0; j < local.count && local.rows[j].key != desired->rows[i].key; ++j) {}
            if (j == local.count) keys[count++] = desired->rows[i].key;
        }
        if (count != desired->count - local.count) return FALSE;
        const DWORD original_count = current.count;
        OnlineAtQueue projected = current;
        /* Preflight every gap before the first allocation, including conflicts
           between historical missing IDs which are absent from the live queue. */
        for (DWORD i = 0; i < count; ++i) {
            OnlineAtRepairPlan plan;
            if (!prepare_online_missing_at(battle, desired, &current, original_count, keys[i], &plan)) return FALSE;
            projected.records[projected.count++] = (OnlineAtRecord){
                .node = plan.entry->nodes[plan.role], .fighter = plan.entry->fighter, .flags = plan.role};
            sequences[i] = plan.entry->sequence[plan.role];
            for (DWORD j = 0; j < i; ++j) if (sequences[j] == sequences[i]) return FALSE;
        }
        if (!sync_online_at_ui_pairs(battle, desired, &projected, current.count)) return FALSE;
        for (DWORD i = 0; i < count; ++i) {
            OnlineAtRepairPlan plan;
            if (!read_online_at_queue_state(battle, &current, TRUE) || current.count != original_count + i ||
                !prepare_online_missing_at(battle, desired, &current, original_count, keys[i], &plan) ||
                !restore_online_missing_at(battle, desired, &current, &plan)) return FALSE;
        }
        if (!read_online_at_queue_all(battle, &current) ||
            !prepare_online_at_snapshot(battle, desired, &current, &apply)) return FALSE;
    }
    return sync_online_at_ui_pairs(battle, desired, &current, current.count) && restore_online_at_snapshot(&apply);
}

static const OnlineAtRecord *find_online_regular_at(const OnlineAtQueue *queue, const void *fighter) {
    const OnlineAtRecord *found = NULL;
    for (DWORD i = 0; i < queue->count; ++i) {
        const OnlineAtRecord *row = &queue->records[i];
        if (row->fighter != fighter) continue;
        if (found || row->flags) return NULL;
        found = row;
    }
    return found;
}

static void pack_online_turn_timing(OnlinePartyMember *member, const OnlineAtRecord *timing) {
    if (!member->hp || !timing || timing->delay < 0 || timing->delay > 999 ||
        timing->extra < -1 || timing->extra > 999) return;
    member->ep |= (DWORD)(timing->delay + 1) << 16;
    member->cp |= (DWORD)(timing->extra + 1) << 16;
}

static BOOL valid_online_turn_timing(const OnlinePartyMember *member) {
    const DWORD delay = member->ep >> 16;
    const DWORD extra = member->cp >> 16;
    return delay <= 1000 && extra <= 1000 && (delay ? member->hp != 0 : !extra);
}

static BOOL online_hp_transition_supported(DWORD current_hp, const OnlinePartyMember *host) {
    return current_hp || !host->hp || (host->ep >> 16) != 0;
}

static BOOL match_online_opening_queue(const OnlinePartyResources *guest,
                                       const OnlinePartyResources *host, DWORD *sources) {
    if (!guest->count || guest->count > ARRAYSIZE(guest->members) ||
        guest->count != host->count) return FALSE;
    for (DWORD i = 0; i < guest->count; ++i) {
        DWORD match = guest->count;
        for (DWORD j = 0; j < host->count; ++j) {
            if ((WORD)host->members[j].actor != (WORD)guest->members[i].actor) continue;
            if (match != guest->count) return FALSE;
            match = j;
        }
        if (match == guest->count || host->members[match].actor != guest->members[i].actor ||
            host->members[match].cp != guest->members[i].cp ||
            host->members[match].hp > 1000 || host->members[match].ep > 1000) return FALSE;
        sources[i] = match;
    }
    return TRUE;
}

static int online_opening_selected_index(const OnlinePartyResources *host, const DWORD *sources,
                                         DWORD phase, DWORD subphase, DWORD command_state) {
    if (!host->turn || phase != REVERIE_BATTLE_ACTIVE_PHASE || subphase || command_state != (DWORD)-1)
        return -1;
    for (DWORD i = 0; i < host->count; ++i) {
        const OnlinePartyMember *entry = &host->members[sources[i]];
        if (entry->actor + 1 == host->turn && entry->hp == 1) return (int)i;
    }
    return -1;
}

static void publish_online_opening_queue(const unsigned char *battle, DWORD encounter, BOOL guest, BOOL early) {
    static DWORD host_encounter, host_selected, observed_guest_encounter;
    static BOOL host_snapshot_early;
    static const char magic[8] = {'R','V','A','T','0','0','0','2'};
    OnlineAtQueue queue;
    void *current_turn;
    unsigned char *nodes[ARRAYSIZE(((OnlinePartyResources *)0)->members)];
    void *fighters[ARRAYSIZE(((OnlinePartyResources *)0)->members)];
    if (encounter == online_opening_closed_encounter || (guest && encounter == online_opening_applied_encounter) ||
        !read_online_opening_at_queue(battle, &queue) ||
        !read_pointer(queue.manager + REVERIE_CURRENT_TURN_OFFSET, &current_turn)) return;
    const WORD selected = online_battle_fighter(current_turn);
    if (current_turn && selected == 0xffff) return;
    OnlinePartyResources frame = {
        .time = online_time(), .scene = online_scene, .encounter = encounter,
        .turn = current_turn ? (DWORD)selected + 1 : 0
    };
    if ((!guest && host_encounter == encounter && host_selected == frame.turn &&
         host_snapshot_early == early) || (early && !current_turn)) return;
    BOOL selected_delay_ready = FALSE;
    CopyMemory(frame.magic, magic, sizeof(magic));
    for (DWORD i = 0; i < queue.count; ++i) {
        const OnlineAtRecord *row = &queue.records[i];
        if (row->delay < -1 || row->delay > 999 || row->extra < -1 || row->extra > 999 ||
            frame.count == ARRAYSIZE(frame.members)) return;
        const WORD fighter = online_battle_fighter(row->fighter);
        if (fighter == 0xffff) return;
        if (row->fighter == current_turn && row->delay == 0) selected_delay_ready = TRUE;
        DWORD ordinal = 0;
        for (DWORD j = 0; j < frame.count; ++j)
            if ((WORD)frame.members[j].actor == fighter) ++ordinal;
        nodes[frame.count] = row->node;
        fighters[frame.count] = (void *)row->fighter;
        frame.members[frame.count++] = (OnlinePartyMember){
            .actor = fighter | (ordinal << 16), .hp = (DWORD)(row->delay + 1),
            .ep = (DWORD)(row->extra + 1), .cp = row->flags
        };
    }
    const WCHAR *name = guest ? L"reverie_online_opening_guest.bin" : L"reverie_online_opening_out.bin";
    const WCHAR *temporary = guest ? L"reverie_online_opening_guest.tmp" : L"reverie_online_opening_out.tmp";
    if (!frame.count || (early && !selected_delay_ready)) return;
    if (!guest) {
        if (write_online_frame(name, temporary, &frame, sizeof(frame))) {
            host_encounter = encounter;
            host_selected = frame.turn;
            host_snapshot_early = early;
        }
        return;
    }

    if (observed_guest_encounter != encounter &&
        write_online_frame(name, temporary, &frame, sizeof(frame)))
        observed_guest_encounter = encounter;

    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(L"reverie_online_opening_in.bin", path)) return;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    OnlinePartyResources host;
    DWORD bytes_read;
    const BOOL read_ok = ReadFile(file, &host, sizeof(host), &bytes_read, NULL) &&
        bytes_read == sizeof(host) && GetFileSize(file, NULL) == sizeof(host);
    CloseHandle(file);
    if (!read_ok || memcmp(host.magic, magic, sizeof(magic)) ||
        host.scene != frame.scene || host.encounter != encounter || host.turn > 0xffff ||
        host.enemy_count || host.revision || host.count != frame.count ||
        !host.time || host.time > frame.time || frame.time - host.time > 50000000ull) return;

    DWORD sources[ARRAYSIZE(frame.members)];
    if (!match_online_opening_queue(&frame, &host, sources)) return;
    void *host_fighter = NULL;
    if (host.turn != frame.turn) {
        DWORD phase, subphase, command_state;
        if (!frame.turn || !host.turn ||
            !read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase)) ||
            !read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET + sizeof(phase),
                                 &subphase, sizeof(subphase)) ||
            !read_process_memory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET,
                                 &command_state, sizeof(command_state))) return;
        const int index = online_opening_selected_index(&host, sources, phase, subphase, command_state);
        if (index < 0) return;
        host_fighter = fighters[index];
    }
    /* The native selector sorts the queue using these delays. Keep node identity
       and all eligibility flags owned by the engine. */
    for (DWORD i = 0; i < frame.count; ++i) {
        const OnlinePartyMember *entry = &host.members[sources[i]];
        const int delays[] = {(int)entry->hp - 1, (int)entry->ep - 1};
        CopyMemory(nodes[i] + 0x35c, delays, sizeof(delays));
    }
    /* Phase 2 starts by reading this entry before it builds the command menu. */
    if (host_fighter)
        CopyMemory(queue.manager + REVERIE_CURRENT_TURN_OFFSET, &host_fighter, sizeof(host_fighter));
    online_opening_applied_encounter = encounter;
}

static BOOL read_online_party_member(const void *entry, OnlinePartyMember *member,
                                     DWORD *max_hp, WORD *max_ep) {
    DWORD hp[2];
    WORD ep[2], cp;
    DWORD side;
    const unsigned char *actor = entry;
    const WORD id = online_battle_fighter(actor);
    if (id == 0xffff ||
        !read_process_memory(actor + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, sizeof(side)) ||
        (side & (1 | REVERIE_BATTLE_LINKED_ENTRY)) ||
        !read_process_memory(actor + REVERIE_BATTLE_ENTRY_HP_OFFSET, hp, sizeof(hp)) ||
        !read_process_memory(actor + REVERIE_BATTLE_ENTRY_EP_OFFSET, ep, sizeof(ep)) ||
        !read_process_memory(actor + REVERIE_BATTLE_ENTRY_CP_OFFSET, &cp, sizeof(cp)) ||
        !hp[1] || hp[1] > MAXLONG || hp[0] > hp[1] || ep[0] > ep[1] || cp > 200) return FALSE;
    *member = (OnlinePartyMember){.actor = id, .hp = hp[0], .ep = ep[0], .cp = cp};
    *max_hp = hp[1];
    *max_ep = ep[1];
    return TRUE;
}

static BOOL read_online_enemy_entries(const unsigned char *battle, const void *enemy[ONLINE_ENEMY_LIMIT],
                                      DWORD *enemy_count) {
    DWORD count;
    const void *entries, *actors[64];
    if (!read_process_memory(battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, sizeof(count)) ||
        !read_pointer(battle + REVERIE_BATTLE_ENTRIES_OFFSET, (void **)&entries) || !entries) return FALSE;
    count &= 0x7fffffffu;
    if (!count || count > ARRAYSIZE(actors) ||
        !read_process_memory(entries, actors, count * sizeof(*actors))) return FALSE;
    DWORD enemies = 0;
    for (DWORD i = 0; i < count; ++i) {
        DWORD side;
        if (!actors[i] ||
            !read_process_memory((const unsigned char *)actors[i] + REVERIE_BATTLE_ENTRY_SIDE_OFFSET,
                                 &side, sizeof(side))) return FALSE;
        if (!(side & 1) || (side & REVERIE_BATTLE_LINKED_ENTRY)) continue;
        if (enemies == ONLINE_ENEMY_LIMIT) return FALSE;
        for (DWORD j = 0; j < enemies; ++j)
            if (actors[i] == enemy[j]) return FALSE;
        enemy[enemies++] = actors[i];
    }
    *enemy_count = enemies;
    return TRUE;
}

static BOOL read_online_enemy_member(const unsigned char *battle, const void *entry,
                                     OnlinePartyMember *member, DWORD *max_hp) {
    const unsigned char *actor = entry;
    const void *owner;
    DWORD hp[2];
    const WORD id = online_battle_fighter(actor);
    if (id == 0xffff || !read_pointer(actor + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, (void **)&owner) ||
        owner != battle || !read_process_memory(actor + REVERIE_BATTLE_ENTRY_HP_OFFSET, hp, sizeof(hp)) ||
        !hp[1] || hp[1] > MAXLONG || hp[0] > hp[1]) return FALSE;
    *member = (OnlinePartyMember){.actor = 65536u + id, .hp = hp[0]};
    *max_hp = hp[1];
    return TRUE;
}

static void publish_online_resources(const OnlinePose *pose, const unsigned char *battle) {
    BYTE input_flags;
    if (!battle || !read_process_memory(battle + REVERIE_BATTLE_INPUT_FLAGS_OFFSET,
                                       &input_flags, sizeof(input_flags)) || (input_flags & 0x80))
        return;
    const void *slots[4], *fighters[20] = {0};
    OnlineBattleSnapshot snapshot = {0};
    snapshot.inventory_serial = online_battle_inventory_serial;
    if (!capture_online_inventory(battle + 0x1b8, snapshot.inventory)) return;
    CopyMemory(snapshot.inventory_magic, online_inventory_magic, 8);
    OnlinePartyResources *frame = &snapshot.resources;
    frame->time = pose->time;
    frame->scene = pose->scene;
    frame->encounter = pose->encounter;
    frame->turn = pose->battle_turn;
    frame->revision = online_pad_revision(pose);
    frame->count = read_active_battle_entries(battle, slots);
    if (!frame->count) return;
    CopyMemory(frame->magic, online_resources_magic, sizeof(frame->magic));
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    void *bp_counter;
    if (online_bp_functions(base) && online_bp_counter(battle, &bp_counter)) {
        const BYTE bp = ((OnlineReadBpFn)(base + REVERIE_READ_BP_RVA))(bp_counter);
        frame->revision |= ((DWORD)bp + 1) << 16;
        CopyMemory(frame->magic, online_bp_resources_magic, sizeof(frame->magic));
    }
    CopyMemory(snapshot.stat_magic, online_stat_magic, sizeof(snapshot.stat_magic));
    capture_online_order(battle, &snapshot.order);
    OnlineAtQueue queue;
    const BOOL queue_available = read_online_at_queue(battle, &queue);
    for (DWORD i = 0; i < frame->count; ++i) {
        DWORD max_hp;
        WORD max_ep;
        if (!read_online_party_member(slots[i], &frame->members[i], &max_hp, &max_ep)) return;
        for (DWORD j = 0; j < i; ++j)
            if (frame->members[j].actor == frame->members[i].actor) return;
        if (queue_available)
            pack_online_turn_timing(&frame->members[i], find_online_regular_at(&queue, slots[i]));
        if (frame->members[i].hp) capture_online_stats(battle, slots[i], snapshot.stats[i]);
        fighters[i] = slots[i];
    }
    const void *enemies[ONLINE_ENEMY_LIMIT];
    if (!read_online_enemy_entries(battle, enemies, &frame->enemy_count)) return;
    for (DWORD i = 0; i < frame->enemy_count; ++i) {
        DWORD max_hp;
        const DWORD row = frame->count + i;
        if (!read_online_enemy_member(battle, enemies[i], &frame->members[row], &max_hp)) return;
        if (queue_available)
            pack_online_turn_timing(&frame->members[row], find_online_regular_at(&queue, enemies[i]));
        if (frame->members[row].hp) capture_online_stats(battle, enemies[i], snapshot.stats[row]);
        fighters[row] = enemies[i];
    }
    if (!capture_online_positions(&snapshot, battle, fighters)) return;
    OnlineAtQueue all;
    if (!read_online_at_queue_all(battle, &all) || !capture_online_at_snapshot(battle, &all, &snapshot.at_queue)) {
        ZeroMemory(&snapshot.at_queue, sizeof(snapshot.at_queue));
        if (online_reliable_commands) return;
    }
    write_online_frame(L"reverie_online_resources_out.bin", L"reverie_online_resources_out.tmp",
                       &snapshot, sizeof(snapshot));
}

static BOOL online_party_resource_deltas(const OnlinePartyResources *frame, const OnlinePartyMember current[4],
                                         const DWORD max_hp[4], const WORD max_ep[4],
                                         WORD fighter, int deltas[4][3], DWORD guest_slots[4]) {
    if (!frame->count || frame->count > ONLINE_PARTY_LIMIT) return FALSE;
    DWORD matched = 0;
    for (DWORD i = 0; i < frame->count; ++i) {
        const OnlinePartyMember *remote = &frame->members[i];
        DWORD slot = frame->count;
        for (DWORD j = 0; j < frame->count; ++j) {
            if (current[j].actor != remote->actor) continue;
            if (slot != frame->count) return FALSE;
            slot = j;
        }
        if (slot == frame->count || (matched & (1u << slot)) ||
            remote->hp > max_hp[slot] || (WORD)remote->ep > max_ep[slot] ||
            (WORD)remote->cp > 200 || !online_hp_transition_supported(current[slot].hp, remote) ||
            !valid_online_turn_timing(remote) ||
            (remote->actor == fighter && !remote->hp)) return FALSE;
        matched |= 1u << slot;
        guest_slots[i] = slot;
        deltas[i][0] = (int)current[slot].hp - (int)remote->hp;
        deltas[i][1] = (int)current[slot].ep - (WORD)remote->ep;
        deltas[i][2] = (int)current[slot].cp - (WORD)remote->cp;
    }
    return TRUE;
}

static BOOL online_enemy_hp_delta(const OnlinePartyMember *remote, const OnlinePartyMember *current,
                                 DWORD max_hp, int *delta) {
    if (remote->actor < 65536 || remote->actor >= 131071 || remote->actor != current->actor ||
        (WORD)remote->ep || (WORD)remote->cp || remote->hp > max_hp || !valid_online_turn_timing(remote) ||
        !online_hp_transition_supported(current->hp, remote)) return FALSE;
    *delta = (int)current->hp - (int)remote->hp;
    return TRUE;
}

static BOOL prepare_online_enemy_resources(const OnlinePartyResources *frame, const unsigned char *battle,
                                           const void *enemies[ONLINE_ENEMY_LIMIT],
                                           int deltas[ONLINE_ENEMY_LIMIT]) {
    DWORD local_enemy_count;
    if (frame->enemy_count > ONLINE_ENEMY_LIMIT ||
        !read_online_enemy_entries(battle, enemies, &local_enemy_count) ||
        local_enemy_count != frame->enemy_count) return FALSE;
    for (DWORD i = 0; i < frame->enemy_count; ++i) {
        OnlinePartyMember current;
        DWORD max_hp;
        if (!read_online_enemy_member(battle, enemies[i], &current, &max_hp) ||
            !online_enemy_hp_delta(&frame->members[frame->count + i], &current, max_hp, &deltas[i])) return FALSE;
    }
    return TRUE;
}

static void apply_online_hp_delta(void *actor, DWORD target_hp, int delta,
                                 BattleAdjustResourceFn adjust, BattleAdjustResourceFn damage,
                                 BattleAdjustResourceFn heal) {
    if (delta < 0) heal(actor, -delta);
    else if (delta > 0) (target_hp ? adjust : damage)(actor, delta);
}

static BOOL apply_online_turn_queue(const OnlinePartyResources *frame, const void *fighters[],
                                    const unsigned char *battle) {
    OnlineAtQueue queue;
    BOOL inspected = FALSE;
    const DWORD count = frame->count + frame->enemy_count;
    const OnlineAtRecord *targets[ARRAYSIZE(frame->members)] = {0};
    for (DWORD i = 0; i < count; ++i) {
        if (!(frame->members[i].ep >> 16)) continue;
        if (!inspected) {
            if (!read_online_at_queue(battle, &queue)) return FALSE;
            inspected = TRUE;
        }
        targets[i] = find_online_regular_at(&queue, fighters[i]);
        if (!targets[i]) return FALSE;
    }
    for (DWORD i = 0; i < count; ++i) {
        const OnlineAtRecord *target = targets[i];
        if (!target) continue;
        const int delays[] = {(int)(frame->members[i].ep >> 16) - 1, (int)(frame->members[i].cp >> 16) - 1};
        if (target->delay != delays[0] || target->extra != delays[1])
            CopyMemory(target->node + 0x35c, delays, sizeof(delays));
    }
    return TRUE;
}

enum {
    REVERIE_KO_STATUS_MASK = 0x80000000u,
    REVERIE_REMOVE_BATTLE_STATUS_RVA = 0x123990,
    REVERIE_INSTALL_BATTLE_STATUS_RVA = 0x10f080,
    REVERIE_READ_BATTLE_STATUS_RVA = 0x113210,
    REVERIE_RESET_BATTLE_MOTION_RVA = 0x0f16e0,
    REVERIE_ASSIGN_AT_DELAY_RVA = 0x0dc740,
    REVERIE_CHECK_BATTLE_KO_RVA = 0x0e6f70
};
typedef DWORD (*OnlineRemoveStatusFn)(void *, void *, DWORD, BYTE, BYTE);
typedef void (*OnlineInstallStatusFn)(void *, void *, DWORD, int, DWORD, BYTE, BYTE);
typedef DWORD (*OnlineReadStatusFn)(void *, BYTE);
typedef void (*OnlineBattleMotionFn)(void *);
typedef void (*OnlineAssignAtFn)(void *, void *, int, BYTE, BYTE);
typedef BYTE (*OnlineCheckKoFn)(void *, BYTE);

typedef struct OnlineRevival {
    void *manager;
    OnlineRemoveStatusFn remove_status;
    OnlineReadStatusFn read_status;
    OnlineBattleMotionFn reset_motion;
    OnlineAssignAtFn assign_delay;
    OnlineCheckKoFn is_knocked_out;
} OnlineRevival;

static const BYTE remove_online_status_entry[] = {
    0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10
};

static BOOL prepare_online_revivals(OnlineRevival *revival, const unsigned char *base,
                                    const unsigned char *battle, const OnlinePartyResources *frame,
                                    const void *fighters[], const BOOL needed[]) {
    OnlineAtQueue queue;
    void *active;
    const DWORD count = frame->count + frame->enemy_count;
    DWORD first = 0;
    while (first < count && !needed[first]) ++first;
    if (first == count) return TRUE;

    static const BYTE read_entry[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10};
    static const BYTE reset_entry[] = {0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x0f, 0xb6, 0x91};
    static const BYTE delay_entry[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x18};
    static const BYTE ko_entry[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20};
    if (memcmp(base + REVERIE_REMOVE_BATTLE_STATUS_RVA, remove_online_status_entry,
               sizeof(remove_online_status_entry)) ||
        memcmp(base + REVERIE_READ_BATTLE_STATUS_RVA, read_entry, sizeof(read_entry)) ||
        memcmp(base + REVERIE_RESET_BATTLE_MOTION_RVA, reset_entry, sizeof(reset_entry)) ||
        memcmp(base + REVERIE_ASSIGN_AT_DELAY_RVA, delay_entry, sizeof(delay_entry)) ||
        memcmp(base + REVERIE_CHECK_BATTLE_KO_RVA, ko_entry, sizeof(ko_entry)) ||
        !read_online_at_queue(battle, &queue) ||
        !read_pointer(queue.manager + REVERIE_CURRENT_TURN_OFFSET, &active)) return FALSE;

    for (DWORD i = first; i < count; ++i) {
        if (!needed[i]) continue;
        const unsigned char *fighter = fighters[i];
        DWORD side;
        BYTE ko_check_disabled;
        void *owner, *statuses;
        if (fighter == active || !(frame->members[i].ep >> 16) ||
            !find_online_regular_at(&queue, fighter) ||
            !read_pointer(fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &owner) || owner != battle ||
            !read_pointer(fighter + REVERIE_BATTLE_STATUS_TABLE_OFFSET, &statuses) || !statuses ||
            !read_process_memory(fighter + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, sizeof(side)) ||
            (side & (0x40 | REVERIE_BATTLE_LINKED_ENTRY)) ||
            !read_process_memory(fighter + 0x1eec, &ko_check_disabled, sizeof(ko_check_disabled)) ||
            ko_check_disabled) return FALSE;
    }
    *revival = (OnlineRevival){
        queue.manager,
        (OnlineRemoveStatusFn)(base + REVERIE_REMOVE_BATTLE_STATUS_RVA),
        (OnlineReadStatusFn)(base + REVERIE_READ_BATTLE_STATUS_RVA),
        (OnlineBattleMotionFn)(base + REVERIE_RESET_BATTLE_MOTION_RVA),
        (OnlineAssignAtFn)(base + REVERIE_ASSIGN_AT_DELAY_RVA),
        (OnlineCheckKoFn)(base + REVERIE_CHECK_BATTLE_KO_RVA)
    };
    return TRUE;
}

static BOOL apply_online_revival(const OnlineRevival *revival, void *fighter,
                                 const OnlinePartyMember *host, BattleAdjustResourceFn heal) {
    void *statuses;
    if (!read_pointer((unsigned char *)fighter + REVERIE_BATTLE_STATUS_TABLE_OFFSET, &statuses) || !statuses)
        return FALSE;
    revival->remove_status(NULL, fighter, REVERIE_KO_STATUS_MASK, 0, 0);
    if (revival->read_status(statuses, 0) & REVERIE_KO_STATUS_MASK) return FALSE;
    revival->reset_motion(fighter);
    revival->assign_delay(revival->manager, fighter, -1, 1, 0);
    revival->assign_delay(revival->manager, fighter, (int)(host->ep >> 16) - 1, 0, 0);
    heal(fighter, (int)host->hp);
    return !revival->is_knocked_out(fighter, 0);
}

static BOOL online_resources_match_turn(const OnlinePartyResources *frame,
                                        const OnlinePose *pose, ULONGLONG now) {
    const BOOL bp_frame = !memcmp(frame->magic, online_bp_resources_magic, sizeof(frame->magic));
    const DWORD bp_code = frame->revision >> 16;
    return (bp_frame ? bp_code >= 1 && bp_code <= 256 :
            !memcmp(frame->magic, online_resources_magic, sizeof(frame->magic)) && !bp_code) &&
        frame->scene == pose->scene && frame->encounter == pose->encounter &&
        frame->turn == pose->battle_turn && (WORD)frame->revision == online_pad_revision(pose) && frame->time &&
        frame->time <= now && now - frame->time <= 5000000;
}

static BOOL valid_online_stat_snapshot(const OnlineBattleSnapshot *snapshot) {
    if (memcmp(snapshot->stat_magic, online_stat_magic, sizeof(snapshot->stat_magic)) != 0 ||
        !snapshot->resources.count || snapshot->resources.count > ONLINE_PARTY_LIMIT ||
        snapshot->resources.enemy_count > ONLINE_ENEMY_LIMIT) return FALSE;
    const DWORD count = snapshot->resources.count + snapshot->resources.enemy_count;
    for (DWORD row = 0; row < ARRAYSIZE(snapshot->stats); ++row) {
        for (unsigned index = 0; index < ONLINE_STAT_COUNT; ++index) {
            const OnlineStatEffect *effect = &snapshot->stats[row][index];
            if (row >= count || !snapshot->resources.members[row].hp || !effect->flags) {
                if (effect->flags || effect->strength || effect->turns) return FALSE;
            } else if (effect->flags != ONLINE_STAT_KNOWN &&
                       effect->flags != (ONLINE_STAT_KNOWN | ONLINE_STAT_TICKING)) {
                return FALSE;
            } else if (effect->strength) {
                if (!effect->turns || effect->turns > 9) return FALSE;
            } else if (effect->turns || effect->flags != ONLINE_STAT_KNOWN) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOL restore_online_stats(const void *battle, void *fighter,
                                 const OnlineStatEffect desired[ONLINE_STAT_COUNT],
                                 OnlineRemoveStatusFn remove, OnlineInstallStatusFn install) {
    OnlineStatSlot slots[ONLINE_STAT_COUNT];
    void *table;
    if (!read_online_stat_slots(battle, fighter, slots, &table)) return FALSE;
    /* A known host effect cannot be acknowledged over an unsupported local
       record. Validate every measured stat before applying any changes. */
    for (unsigned index = 0; index < ONLINE_STAT_COUNT; ++index)
        if ((desired[index].flags & ONLINE_STAT_KNOWN) &&
            !(slots[index].effect.flags & ONLINE_STAT_KNOWN)) return FALSE;
    for (unsigned index = 0; index < ONLINE_STAT_COUNT; ++index) {
        const OnlineStatEffect *target = &desired[index];
        OnlineStatSlot *slot = &slots[index];
        if (!(target->flags & ONLINE_STAT_KNOWN)) continue;
        if (target->strength != slot->effect.strength) {
            const DWORD mask = online_stat_mask(index);
            if (slot->row) remove(NULL, fighter, mask, 0, 0);
            if (!read_online_stat_slots(battle, fighter, slots, &table) ||
                slot->effect.flags != ONLINE_STAT_KNOWN || slot->row) return FALSE;
            if (!target->strength) continue;
            install(table, fighter, mask, target->strength, target->turns, 0, 0);
            if (!read_online_stat_slots(battle, fighter, slots, &table) ||
                !slot->row || slot->effect.strength != target->strength) return FALSE;
        }
        if (slot->row && (target->turns != slot->effect.turns || target->flags != slot->effect.flags)) {
            slot->row->turns = target->turns;
            slot->row->ticking = (target->flags & ONLINE_STAT_TICKING) != 0;
        }
    }
    if (!read_online_stat_slots(battle, fighter, slots, &table)) return FALSE;
    for (unsigned index = 0; index < ONLINE_STAT_COUNT; ++index) {
        const OnlineStatEffect *target = &desired[index];
        const OnlineStatEffect *actual = &slots[index].effect;
        if ((target->flags & ONLINE_STAT_KNOWN) &&
            (target->strength != actual->strength || target->turns != actual->turns ||
             target->flags != actual->flags)) return FALSE;
    }
    return TRUE;
}

static BOOL apply_online_stats(const OnlineBattleSnapshot *snapshot, const void *battle,
                               const void *fighters[], const unsigned char *base) {
    if (!snapshot->stat_magic[0]) return TRUE;
    static const BYTE install_entry[] = {0x48, 0x89, 0x4c, 0x24, 0x08, 0x55, 0x56, 0x57, 0x41, 0x54};
    if (memcmp(base + REVERIE_REMOVE_BATTLE_STATUS_RVA, remove_online_status_entry,
               sizeof(remove_online_status_entry)) ||
        memcmp(base + REVERIE_INSTALL_BATTLE_STATUS_RVA, install_entry, sizeof(install_entry))) return FALSE;
    const OnlineRemoveStatusFn remove = (OnlineRemoveStatusFn)(base + REVERIE_REMOVE_BATTLE_STATUS_RVA);
    const OnlineInstallStatusFn install = (OnlineInstallStatusFn)(base + REVERIE_INSTALL_BATTLE_STATUS_RVA);
    const DWORD count = snapshot->resources.count + snapshot->resources.enemy_count;
    /* Reject unsupported records across the entire snapshot before changing
       the first fighter. A later actor's permanent effect must not leave the
       earlier actors partially synchronized while this frame is retried. */
    for (DWORD i = 0; i < count; ++i) {
        BOOL measured = FALSE;
        for (unsigned stat = 0; stat < ONLINE_STAT_COUNT; ++stat)
            measured |= (snapshot->stats[i][stat].flags & ONLINE_STAT_KNOWN) != 0;
        if (!measured) continue;
        OnlineStatSlot slots[ONLINE_STAT_COUNT];
        void *table;
        if (!read_online_stat_slots(battle, fighters[i], slots, &table)) return FALSE;
        for (unsigned stat = 0; stat < ONLINE_STAT_COUNT; ++stat)
            if ((snapshot->stats[i][stat].flags & ONLINE_STAT_KNOWN) &&
                !(slots[stat].effect.flags & ONLINE_STAT_KNOWN)) return FALSE;
    }
    for (DWORD i = 0; i < count; ++i) {
        BOOL measured = FALSE;
        for (unsigned stat = 0; stat < ONLINE_STAT_COUNT; ++stat)
            measured |= (snapshot->stats[i][stat].flags & ONLINE_STAT_KNOWN) != 0;
        if (measured && !restore_online_stats(battle, (void *)fighters[i], snapshot->stats[i], remove, install))
            return FALSE;
    }
    return TRUE;
}

static BOOL read_online_turn_resources(const OnlinePose *pose, OnlineBattleSnapshot *snapshot) {
    WCHAR path[MAX_PATH];
    if (!get_adjacent_path(L"reverie_online_resources_in.bin", path)) return FALSE;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return FALSE;
    DWORD read;
    ZeroMemory(snapshot, sizeof(*snapshot));
    const BOOL ok = ReadFile(file, snapshot, sizeof(*snapshot), &read, NULL) &&
        (read == sizeof(snapshot->resources) || read == offsetof(OnlineBattleSnapshot, order) ||
         read == offsetof(OnlineBattleSnapshot, inventory_serial) ||
         read == offsetof(OnlineBattleSnapshot, inventory_magic) ||
         read == offsetof(OnlineBattleSnapshot, positions) ||
         read == offsetof(OnlineBattleSnapshot, at_queue) || read == sizeof(*snapshot)) &&
        GetFileSize(file, NULL) == read;
    CloseHandle(file);
    if (!ok || !online_resources_match_turn(&snapshot->resources, pose, online_time())) return FALSE;
    if (read != sizeof(snapshot->resources))
        return valid_online_stat_snapshot(snapshot) && valid_online_order(&snapshot->order) &&
            !snapshot->inventory_reserved &&
            (read < offsetof(OnlineBattleSnapshot, positions) || valid_online_inventory(snapshot)) &&
            (read < offsetof(OnlineBattleSnapshot, at_queue) || valid_online_positions(snapshot)) &&
            (read != sizeof(*snapshot) || valid_online_at_snapshot(&snapshot->at_queue));
    snapshot->stat_magic[0] = 0;
    return TRUE;
}

static BOOL prepare_online_party_resources(const OnlinePartyResources *frame,
                                           const unsigned char *battle, WORD fighter,
                                           const void *slots[4], OnlinePartyMember current[4],
                                           int deltas[4][3], DWORD guest_slots[4]) {
    if (!frame->count || read_active_battle_entries(battle, slots) != frame->count) return FALSE;
    DWORD max_hp[4];
    WORD max_ep[4];
    for (DWORD i = 0; i < frame->count; ++i)
        if (!read_online_party_member(slots[i], &current[i], &max_hp[i], &max_ep[i])) return FALSE;
    return online_party_resource_deltas(frame, current, max_hp, max_ep, fighter, deltas, guest_slots);
}

static BOOL prefer_online_tied_turn(OnlineAtCandidates *candidates, const OnlineAtQueue *queue,
                                   const OnlinePartyResources *host, const void *fighters[4],
                                   WORD fighter) {
    const DWORD count = candidates->count & 0x7fffffffu;
    unsigned char *nodes[ARRAYSIZE(queue->records)];
    if (count < 2 || count > ARRAYSIZE(nodes) || !candidates->nodes ||
        !read_process_memory(candidates->nodes, nodes, count * sizeof(*nodes))) return FALSE;

    const OnlineAtRecord *party[ONLINE_PARTY_LIMIT] = {0};
    DWORD wanted = host->count;
    for (DWORD i = 0; i < host->count; ++i) {
        if (!host->members[i].hp) continue;
        const OnlineAtRecord *entry = find_online_regular_at(queue, fighters[i]);
        if (!entry || entry->delay < 0 || entry->delay > 999 || entry->extra != -1) continue;
        party[i] = entry;
        if (host->members[i].actor == fighter && (host->members[i].ep >> 16) == 1 &&
            (host->members[i].cp >> 16) == 0) wanted = i;
    }
    if (wanted == host->count) return FALSE;
    const OnlineAtRecord *preferred = party[wanted];
    if (nodes[0] == preferred->node) return FALSE;
    for (DWORD index = 0; index < count; ++index) {
        if (nodes[index] == preferred->node) {
            /* The game uses the first base delay to advance AT and effects.
               Only move past tied ordinary allies and leave those delays intact. */
            CopyMemory(candidates->nodes + 1, nodes, index * sizeof(*nodes));
            candidates->nodes[0] = preferred->node;
            return TRUE;
        }
        BOOL tied_ally = FALSE;
        for (DWORD i = 0; i < host->count; ++i) {
            if (party[i] && party[i]->node == nodes[index] && party[i]->delay == preferred->delay) {
                tied_ally = TRUE;
                break;
            }
        }
        if (!tied_ally) return FALSE;
    }
    return FALSE;
}

/* The host has already advanced time to the chosen actor. A real tie must
   therefore have the same guest delay and zero remaining host delay on
   every crossed row. Preserve all other candidates in native order. */
static BOOL prefer_online_full_tie(OnlineAtCandidates *candidates, const OnlineAtQueue *queue,
                                   const OnlineBattleSnapshot *snapshot, const unsigned char *battle,
                                   const void *party[4], WORD fighter) {
    const OnlinePartyResources *host = &snapshot->resources;
    const DWORD count = candidates->count & 0x7fffffffu;
    unsigned char *nodes[64];
    if (count < 2 || count > ARRAYSIZE(nodes) || !candidates->nodes ||
        !host->count || host->count > ONLINE_PARTY_LIMIT || host->enemy_count > ONLINE_ENEMY_LIMIT ||
        !valid_online_positions(snapshot) || !valid_online_at_snapshot(&snapshot->at_queue) ||
        !read_process_memory(candidates->nodes, nodes, count * sizeof(*nodes))) return FALSE;
    for (DWORD i = 0; i < count; ++i) {
        if (!nodes[i]) return FALSE;
        for (DWORD j = 0; j < i; ++j) if (nodes[i] == nodes[j]) return FALSE;
    }
    const void *enemies[ONLINE_ENEMY_LIMIT];
    int deltas[ONLINE_ENEMY_LIMIT];
    if (!prepare_online_enemy_resources(host, battle, enemies, deltas)) return FALSE;
    int delay = -1;
    for (DWORD index = 0; index < count; ++index) {
        const OnlineAtRecord *entry = NULL;
        for (DWORD j = 0; j < queue->count; ++j) {
            if (queue->records[j].node != nodes[index]) continue;
            if (entry) return FALSE;
            entry = &queue->records[j];
        }
        if (!entry || entry->flags || entry->extra != -1 || entry->delay < 0 || entry->delay > 999 ||
            (index && entry->delay != delay) || find_online_regular_at(queue, entry->fighter) != entry) return FALSE;
        delay = entry->delay;
        DWORD row = 0;
        for (; row < host->count + host->enemy_count; ++row)
            if ((row < host->count ? party[row] : enemies[row - host->count]) == entry->fighter) break;
        if (row == host->count + host->enemy_count) return FALSE;
        const OnlinePartyMember *member = &host->members[row];
        const DWORD key = online_target_key(battle, entry->fighter);
        const DWORD expected = row < host->count ? member->actor + 1 : 65536u + snapshot->positions.rows[row].slot;
        DWORD hp;
        if (!key || key != expected || !member->hp || (member->ep >> 16) != 1 || (member->cp >> 16) ||
            !read_process_memory((const unsigned char *)entry->fighter + REVERIE_BATTLE_ENTRY_HP_OFFSET, &hp, 4) ||
            !hp) return FALSE;
        const OnlineAtStateRow *at = NULL;
        for (DWORD j = 0; j < snapshot->at_queue.count; ++j)
            if (snapshot->at_queue.rows[j].key == key) at = &snapshot->at_queue.rows[j];
        if (!at || at->identity != member->actor || at->flags || at->delay || at->extra != -1) return FALSE;
        if (row < host->count && member->actor == fighter) {
            if (!index) return FALSE;
            CopyMemory(candidates->nodes + 1, nodes, index * sizeof(*nodes));
            candidates->nodes[0] = nodes[index];
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL online_opening_selection_allowed(const OnlinePose *pose) {
    return online_guest_actions && !online_host_actions && online_reliable_commands &&
        online_room_scope && coop_is_enabled() && pose->scene == online_scene &&
        online_opening_closed_encounter != guest_turn.encounter &&
        online_guest_completed_encounter != guest_turn.encounter &&
        online_guest_expects_opening_turn(&guest_turn, pose);
}

/* Caller has matched the paused host's next-turn snapshot. A failed native
   candidate pass over a genuinely empty vector can be retried after recovery;
   an ordinary no-eligible-candidate result over a nonempty vector is untouched. */
static BYTE retry_online_empty_at_candidates(const unsigned char *battle, void *manager,
                                            OnlineAtCandidates *candidates, BYTE sort,
                                            const OnlineAtSnapshot *desired, BYTE result) {
    OnlineAtQueue queue;
    if (result || !sort || !online_reliable_commands ||
        !read_online_at_queue_state(battle, &queue, TRUE) || queue.manager != manager || queue.count ||
        !apply_online_full_at(battle, desired)) return result;
    return original_online_at_candidates(manager, candidates, sort);
}

/* Full wire/frame validation is performed by read_online_turn_resources before
   this entry. Binding comes from the current native battle tick, not the pose. */
static BYTE retry_online_opening_at_candidates(const unsigned char *battle, void *manager,
                                              OnlineAtCandidates *candidates, BYTE sort,
                                              const OnlinePose *pose, const OnlineAtSnapshot *desired, BYTE result) {
    DWORD phase[2];
    OnlineAtQueue queue;
    if (result || !sort || !online_guest_actions || online_host_actions || !online_reliable_commands ||
        !online_room_scope || !coop_is_enabled() || battle != online_guest_tick_battle || guest_turn.battle != battle ||
        guest_turn.scope != online_room_scope || guest_turn.encounter != online_guest_active_encounter ||
        pose->scene != online_scene || online_opening_closed_encounter == guest_turn.encounter ||
        online_guest_completed_encounter == guest_turn.encounter || !online_guest_expects_opening_turn(&guest_turn, pose) ||
        !read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET, phase, sizeof(phase)) ||
        phase[0] != REVERIE_BATTLE_ACTIVE_PHASE || phase[1] != REVERIE_BATTLE_SELECT_TURN_SUBPHASE ||
        !read_online_at_queue_state(battle, &queue, TRUE) || queue.manager != manager || queue.count) return result;
    guest_turn.opening_turn = pose->battle_turn;
    return retry_online_empty_at_candidates(battle, manager, candidates, sort, desired, result);
}

static BYTE select_online_at_candidates(const unsigned char *battle, void *manager, OnlineAtCandidates *candidates,
                                       BYTE sort, BYTE result, const OnlinePose *pose,
                                       const OnlineBattleSnapshot *snapshot) {
    const BOOL next = online_guest_expects_next_turn(&guest_turn, pose);
    if (!next && !online_opening_selection_allowed(pose)) return result;
    result = next ? retry_online_empty_at_candidates(battle, manager, candidates, sort, &snapshot->at_queue, result) :
        retry_online_opening_at_candidates(battle, manager, candidates, sort, pose, &snapshot->at_queue, result);
    if (!result || (candidates->count & 0x7fffffffu) < 2) return result;
    const OnlinePartyResources *host = &snapshot->resources;
    OnlineAtQueue queue;
    if (!read_online_at_queue(battle, &queue) || queue.manager != manager) return result;

    const WORD fighter = (WORD)pose->battle_fighter;
    const void *slots[4], *fighters[4];
    OnlinePartyMember current[4];
    int deltas[4][3];
    DWORD guest_slots[4];
    if (!prepare_online_party_resources(host, battle, fighter, slots, current, deltas, guest_slots))
        return result;
    for (DWORD i = 0; i < host->count; ++i) fighters[i] = slots[guest_slots[i]];
    const BOOL changed = online_reliable_commands ?
        prefer_online_full_tie(candidates, &queue, snapshot, battle, fighters, fighter) :
        prefer_online_tied_turn(candidates, &queue, host, fighters, fighter);
    if (changed) {
        if (!next) guest_turn.opening_turn = pose->battle_turn;
        guest_turn.preferred_turn = pose->battle_turn;
    }
    return result;
}

/* A native selection already advances status timers. Wait before the tick,
   never by replaying the selector or sleeping inside the render thread. */
typedef struct OnlineAtWait {
    const void *battle;
    DWORD scope, scene, encounter, previous;
    ULONGLONG started;
    BOOL released;
    ULONGLONG choice_seen;
} OnlineAtWait;

typedef struct OnlineAtFrame {
    OnlinePose pose;
    OnlineBattleSnapshot snapshot;
    const void *battle;
    DWORD scope, thread;
    BOOL ready;
} OnlineAtFrame;

static OnlineAtWait online_at_wait;
static OnlineAtFrame online_at_frame;

/* Only ordinary, living enemies at the very front of AT may be reordered.
   Capture the exact set before the tick and require it again in the selector. */
typedef struct OnlineEnemyFront {
    const void *battle, *manager;
    const void *nodes[64], *preferred;
    DWORD keys[64], fighters[64], count, thread, scope, scene, encounter;
} OnlineEnemyFront;
static OnlineEnemyFront online_enemy_front;

static BOOL online_at_needs_frame(const unsigned char *battle, OnlineEnemyFront *front) {
    OnlineAtQueue queue;
    if (!read_online_at_queue_state(battle, &queue, TRUE)) return FALSE;
    if (!queue.count) return TRUE;
    if (!filter_online_at_queue(&queue)) return FALSE;
    int first = INT_MAX;
    for (DWORD i = 0; i < queue.count; ++i)
        if (queue.records[i].delay < first)
            first = queue.records[i].delay;
    if (first < 0 || first > 999) return FALSE;
    DWORD tied = 0;
    BOOL player = FALSE, eligible = front && online_random_hooks_installed && online_random_tick_battle == battle;
    for (DWORD i = 0; i < queue.count; ++i) {
        const OnlineAtRecord *row = &queue.records[i];
        if (row->delay != first) continue;
        BYTE side;
        DWORD hp;
        if (row->flags || row->extra != -1 || !battle_target_side(row->fighter, &side) ||
            !read_process_memory((const unsigned char *)row->fighter + REVERIE_BATTLE_ENTRY_HP_OFFSET, &hp, 4) ||
            !hp) {
            eligible = FALSE;
            continue;
        }
        ++tied;
        if (!(side & 1)) player = TRUE;
        if (!eligible || player) continue;
        const DWORD key = online_target_key(battle, row->fighter);
        const WORD fighter = online_battle_fighter(row->fighter);
        DWORD full_side;
        if (!read_process_memory((const unsigned char *)row->fighter + REVERIE_BATTLE_ENTRY_SIDE_OFFSET,
                                 &full_side, sizeof(full_side)) || (full_side & REVERIE_BATTLE_LINKED_ENTRY) ||
            key <= 65536 || key > 65600 || fighter == 0xffff || front->count >= ARRAYSIZE(front->nodes) ||
            find_online_regular_at(&queue, row->fighter) != row) {
            eligible = FALSE;
            continue;
        }
        const DWORD n = front->count++;
        front->keys[n] = key;
        front->fighters[n] = fighter;
        front->nodes[n] = row->node;
    }
    if (front) {
        if (!eligible || player) front->count = 0;
        front->battle = battle;
        front->manager = queue.manager;
        front->scope = online_room_scope;
        front->scene = online_scene;
        front->encounter = online_guest_active_encounter;
        front->thread = GetCurrentThreadId();
    }
    return tied >= 2 && player;
}

static BOOL match_online_enemy_front(OnlineEnemyFront *front, const OnlineAiFrame *frame,
                                     OnlineAtWait *wait, ULONGLONG now) {
    const DWORD anchor = online_guest_accepted_turn.scope == front->scope &&
        online_guest_accepted_turn.encounter == front->encounter ? online_guest_accepted_turn.turn : 0;
    OnlineEnemyRolls rolls;
    AcquireSRWLockShared(&online_random_lock);
    rolls = online_enemy_rolls;
    ReleaseSRWLockShared(&online_random_lock);
    const BOOL same = rolls.battle == front->battle && rolls.manager == front->manager &&
        rolls.scope == front->scope && rolls.scene == front->scene &&
        rolls.encounter == front->encounter && rolls.anchor == anchor;
    for (DWORD i = 0; i < frame->count; ++i) {
        const OnlineAiRow *r = &frame->rows[i];
        if (r->anchor != anchor || r->call != 1) continue;
        for (DWORD j = 0; j < front->count; ++j) {
            if (r->key != front->keys[j] || r->fighter != front->fighters[j]) continue;
            const DWORD done = same ? rolls.ordinals[r->key - 65537] : 0;
            if (done == MAXDWORD || r->ordinal != done + 1) continue;
            /* A poll can fall between host skill selection and target selection.
               Allow one more LAN update without extending the 120 ms tick budget. */
            if (!wait->choice_seen) wait->choice_seen = now;
            BOOL have_target = FALSE;
            for (DWORD k = 0; k < frame->count; ++k) {
                const OnlineAiRow *candidate = frame->rows + k;
                if ((candidate->phase >> 24) == 1 && candidate->anchor == anchor &&
                    candidate->key == r->key && candidate->fighter == r->fighter &&
                    candidate->ordinal == r->ordinal) have_target = TRUE;
            }
            if (!have_target && now - wait->choice_seen < 35 && now - wait->started < 120) return FALSE;
            front->preferred = front->nodes[j];
            return TRUE;
        }
    }
    return FALSE;
}

static void prefer_online_enemy_front(const OnlineEnemyFront *front, OnlineAtCandidates *candidates) {
    const DWORD count = candidates->count & 0x7fffffffu;
    unsigned char *nodes[64];
    if (count < 2 || count != front->count || count > ARRAYSIZE(nodes) || !candidates->nodes ||
        !read_process_memory(candidates->nodes, nodes, count * sizeof(*nodes))) return;
    DWORD desired = 0;
    for (DWORD i = 0; i < count; ++i) {
        for (DWORD j = 0; j < i; ++j) if (nodes[i] == nodes[j]) return;
        DWORD n = 0;
        while (n < count && front->nodes[n] != nodes[i]) ++n;
        if (n == count) return;
        void *actor;
        DWORD flags;
        if (!read_process_memory(nodes[i] + 0x368, &flags, 4) || flags ||
            !read_pointer(nodes[i] + 0x348, &actor) || !actor ||
            online_target_key(front->battle, actor) != front->keys[n] ||
            online_battle_fighter(actor) != front->fighters[n]) return;
        if (nodes[i] == front->preferred) desired = i;
    }
    if (!desired) return;
    CopyMemory(candidates->nodes + 1, nodes, desired * sizeof(*nodes));
    candidates->nodes[0] = nodes[desired];
}

typedef BOOL (*AtPoseReader)(OnlinePose *);
typedef BOOL (*AtResourceReader)(const OnlinePose *, OnlineBattleSnapshot *);

static BOOL defer_online_at_tick(unsigned char *battle, ULONGLONG now,
                                 AtPoseReader pose_reader, AtResourceReader resource_reader) {
    OnlineAtWait *wait = &online_at_wait;
    online_enemy_front = (OnlineEnemyFront){0};
    DWORD phase[2];
    online_at_frame.ready = FALSE;
    const DWORD previous = guest_turn.armed_turn > guest_turn.retired_turn ?
        guest_turn.armed_turn : guest_turn.retired_turn;
    if (!online_reliable_commands || !original_online_at_candidates || !online_guest_actions || online_host_actions ||
        !online_room_scope || !online_scene || !guest_turn.encounter || !coop_is_enabled() ||
        battle != online_guest_tick_battle || battle != guest_turn.battle || guest_turn.scope != online_room_scope ||
        guest_turn.encounter != online_guest_active_encounter || online_guest_completed_encounter == guest_turn.encounter ||
        online_guest_result_battle == battle || online_guest_escape_battle == battle ||
        (!previous && (guest_turn.actor || guest_turn.preferred_turn || online_opening_closed_encounter == guest_turn.encounter)) ||
        (previous && guest_turn.preferred_turn > previous) ||
        !read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET, phase, sizeof(phase)) ||
        phase[0] != REVERIE_BATTLE_ACTIVE_PHASE || phase[1] != REVERIE_BATTLE_SELECT_TURN_SUBPHASE) {
        *wait = (OnlineAtWait){0};
        return FALSE;
    }
    if (wait->battle != battle || wait->scope != online_room_scope || wait->scene != online_scene ||
        wait->encounter != guest_turn.encounter || wait->previous != previous)
        *wait = (OnlineAtWait){battle, online_room_scope, online_scene, guest_turn.encounter, previous, now, FALSE, 0};
    if (wait->released) return FALSE;
    wait->released = TRUE;
    const BOOL expired = now - wait->started >= 120;
    if (!online_at_needs_frame(battle, &online_enemy_front)) {
        if (!online_enemy_front.count) return FALSE;
        OnlineAiFrame ai;
        if (read_online_ai(&ai, online_room_scope, online_scene, guest_turn.encounter) &&
            match_online_enemy_front(&online_enemy_front, &ai, wait, now)) return FALSE;
        if (expired) return FALSE;
        wait->released = FALSE;
        return TRUE;
    }
    if (expired) return FALSE;
    OnlinePose pose;
    if (pose_reader(&pose)) {
        if (pose.scene != online_scene || pose.encounter != guest_turn.encounter ||
            !(pose.battle_flags & ONLINE_BATTLE) || (pose.battle_flags & ONLINE_TIMEOUT)) return FALSE;
        if (online_guest_expects_next_turn(&guest_turn, &pose) || online_opening_selection_allowed(&pose)) {
            if (resource_reader(&pose, &online_at_frame.snapshot) &&
                valid_online_at_snapshot(&online_at_frame.snapshot.at_queue)) {
                online_at_frame.pose = pose;
                online_at_frame.battle = battle;
                online_at_frame.scope = online_room_scope;
                online_at_frame.thread = GetCurrentThreadId();
                online_at_frame.ready = TRUE;
                return FALSE;
            }
        } else if (pose.battle_turn > previous) return FALSE;
    }
    wait->released = FALSE;
    return TRUE;
}

static DWORD run_online_guest_tick(unsigned char *battle, float delta_seconds) {
    if (defer_online_at_tick(battle, GetTickCount64(), read_online_pose, read_online_turn_resources)) return 1;
    const DWORD result = original_online_battle_tick(battle, delta_seconds);
    online_at_frame.ready = FALSE;
    online_enemy_front.preferred = NULL;
    return result;
}

static BYTE adjust_online_guest_candidates(void *manager, OnlineAtCandidates *candidates, BYTE sort, BYTE result) {
    const unsigned char *battle = online_guest_tick_battle;
    if (!sort || !battle || guest_turn.battle != battle || guest_turn.scope != online_room_scope ||
        guest_turn.encounter != online_guest_active_encounter) return result;
    DWORD phase[2];
    if (!read_process_memory(battle + REVERIE_BATTLE_PHASE_OFFSET, phase, sizeof(phase)) ||
        phase[0] != REVERIE_BATTLE_ACTIVE_PHASE ||
        phase[1] != REVERIE_BATTLE_SELECT_TURN_SUBPHASE) return result;
    if (result && online_enemy_front.preferred && online_enemy_front.manager == manager &&
        online_enemy_front.battle == battle && online_enemy_front.scope == online_room_scope &&
        online_enemy_front.scene == online_scene && online_enemy_front.encounter == guest_turn.encounter &&
        online_enemy_front.thread == GetCurrentThreadId()) {
        prefer_online_enemy_front(&online_enemy_front, candidates);
        online_enemy_front.preferred = NULL;
        return result;
    }
    if (online_at_frame.ready && online_at_frame.battle == battle && online_at_frame.scope == online_room_scope &&
        online_at_frame.thread == GetCurrentThreadId() && online_at_frame.pose.scene == online_scene &&
        online_at_frame.pose.encounter == guest_turn.encounter) {
        online_at_frame.ready = FALSE;
        return select_online_at_candidates(battle, manager, candidates, sort, result,
                                           &online_at_frame.pose, &online_at_frame.snapshot);
    }
    OnlinePose pose;
    OnlineBattleSnapshot snapshot;
    if (!read_online_pose(&pose)) return result;
    const BOOL next = online_guest_expects_next_turn(&guest_turn, &pose);
    if ((!next && (!online_opening_selection_allowed(&pose) ||
                   (result && (candidates->count & 0x7fffffffu) < 2))) ||
        !read_online_turn_resources(&pose, &snapshot)) return result;
    return select_online_at_candidates(battle, manager, candidates, sort, result, &pose, &snapshot);
}

static BOOL online_enemy_roll_matches(const OnlineEnemyRolls *rolls, const void *action,
                                      const void *owner, const void *target) {
    void *manager, *active, *current, *parent;
    DWORD side;
    const unsigned char *battle = rolls->battle;
    return battle && rolls->key &&
        read_pointer(battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &manager) && manager == rolls->manager &&
        read_pointer((unsigned char *)manager + REVERIE_CURRENT_TURN_OFFSET, &active) && active == owner &&
        read_pointer((const unsigned char *)owner + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &current) && current == action &&
        read_pointer((const unsigned char *)owner + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &parent) && parent == battle &&
        read_pointer((const unsigned char *)target + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &parent) && parent == battle &&
        read_process_memory((const unsigned char *)owner + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, 4) &&
        (side & (1 | REVERIE_BATTLE_LINKED_ENTRY)) == 1 && online_target_key(battle, owner) == rolls->key;
}

static void bind_online_enemy_selection(const unsigned char *battle, void *manager,
                                        const OnlineAtCandidates *candidates) {
    const DWORD encounter = online_host_actions ? online_encounter_token : online_guest_active_encounter;
    void *actual;
    if (!battle || !online_random_hooks_installed || !online_reliable_commands || !coop_is_enabled() ||
        !online_room_scope || !online_scene || !encounter || online_guest_actions == online_host_actions ||
        !read_pointer(battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &actual) || actual != manager || !manager) return;
    DWORD anchor = 0;
    if (online_host_actions) {
        if (online_pending_command.scope == online_room_scope && online_pending_command.pose.encounter == encounter)
            anchor = online_pending_command.pose.battle_turn;
    } else if (online_guest_accepted_turn.scope == online_room_scope && online_guest_accepted_turn.encounter == encounter) {
        anchor = online_guest_accepted_turn.turn;
    }
    const DWORD count = candidates->count & 0x7fffffffu;
    unsigned char *node = NULL, *actor = NULL;
    DWORD flags, side, key = 0;
    WORD fighter = 0xffff;
    void *parent;
    if (count && count <= 64 && candidates->nodes &&
        read_pointer(candidates->nodes, (void **)&node) && node &&
        read_process_memory(node + 0x368, &flags, 4) && !flags &&
        read_pointer(node + 0x348, (void **)&actor) && actor &&
        read_pointer(actor + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &parent) && parent == battle &&
        read_process_memory(actor + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, 4) &&
        (side & (1 | REVERIE_BATTLE_LINKED_ENTRY)) == 1) {
        fighter = online_battle_fighter(actor);
        key = online_target_key(battle, actor);
    }
    AcquireSRWLockExclusive(&online_random_lock);
    OnlineEnemyRolls *rolls = &online_enemy_rolls;
    if (rolls->battle != battle || rolls->manager != manager || rolls->scope != online_room_scope ||
        rolls->scene != online_scene || rolls->encounter != encounter || rolls->anchor != anchor) {
        ZeroMemory(rolls->ordinals, sizeof(rolls->ordinals));
        rolls->battle = battle; rolls->manager = manager; rolls->scope = online_room_scope;
        rolls->scene = online_scene; rolls->encounter = encounter; rolls->anchor = anchor;
    }
    rolls->active.actor = NULL;
    rolls->key = 0;
    if (fighter != 0xffff && key > 65536 && key <= 65600 && rolls->ordinals[key - 65537] != MAXDWORD) {
        const DWORD ordinal = ++rolls->ordinals[key - 65537];
        DWORD seed = battle_random_mix(online_room_scope ^ 0x454e4d59u);
        seed = battle_random_mix(seed ^ online_scene);
        seed = battle_random_mix(seed ^ encounter);
        seed = battle_random_mix(seed ^ anchor);
        seed = battle_random_mix(seed ^ key);
        seed = battle_random_mix(seed ^ fighter);
        ZeroMemory(rolls->calls, sizeof(rolls->calls));
        rolls->key = key;
        rolls->active = (OnlineRandomTurn){.battle = battle, .actor = actor, .scope = online_room_scope,
            .scene = online_scene, .encounter = encounter, .turn = ordinal, .fighter = fighter,
            .seed = battle_random_mix(seed ^ ordinal)};
    }
    ReleaseSRWLockExclusive(&online_random_lock);
}

static BYTE online_at_candidates_hook(void *manager, OnlineAtCandidates *candidates, BYTE sort) {
    BYTE result = original_online_at_candidates(manager, candidates, sort);
    if (online_guest_tick_battle) result = adjust_online_guest_candidates(manager, candidates, sort, result);
    /* 0xde22a takes the first candidate AFTER guest tie correction. */
    if (result && sort && online_random_tick_battle)
        bind_online_enemy_selection(online_random_tick_battle, manager, candidates);
    return result;
}

static BOOL online_resources_allow_turn(const OnlinePose *pose, const unsigned char *battle) {
    OnlineBattleSnapshot snapshot;
    if (!read_online_turn_resources(pose, &snapshot)) return FALSE;
    if (online_reliable_commands && (!valid_online_positions(&snapshot) || !valid_online_at_snapshot(&snapshot.at_queue))) return FALSE;
    if (!snapshot.inventory_magic[0] && snapshot.inventory_serial > online_progress_reward_serial) return FALSE;
    const OnlinePartyResources frame = snapshot.resources;

    const void *slots[4];
    OnlinePartyMember current[4];
    int deltas[4][3];
    DWORD guest_slots[4];
    if (!prepare_online_party_resources(&frame, battle, (WORD)pose->battle_fighter,
                                        slots, current, deltas, guest_slots))
        return FALSE;
    const void *enemies[ONLINE_ENEMY_LIMIT];
    int enemy_deltas[ONLINE_ENEMY_LIMIT];
    if (!prepare_online_enemy_resources(&frame, battle, enemies, enemy_deltas)) return FALSE;

    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    static const unsigned char hp_entry[] = {0x40, 0x55, 0x56, 0x41, 0x56, 0x48, 0x8b, 0xec};
    static const unsigned char gauge_entry[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20};
    static const unsigned char ep_access[] = {0x0f, 0xb7, 0x83, 0x2c, 0x04, 0x00, 0x00};
    static const unsigned char damage_entry[] = {0x85, 0xd2, 0x0f, 0x88, 0xad, 0x00, 0x00, 0x00};
    static const unsigned char heal_entry[] = {0x85, 0xd2, 0x78, 0x4b, 0x53, 0x48, 0x83, 0xec, 0x20};
    if (memcmp(base + REVERIE_BATTLE_HP_ADJUST_RVA, hp_entry, sizeof(hp_entry)) != 0 ||
        memcmp(base + REVERIE_BATTLE_CP_ADJUST_RVA, gauge_entry, sizeof(gauge_entry)) != 0 ||
        memcmp(base + REVERIE_BATTLE_EP_ADJUST_RVA, gauge_entry, sizeof(gauge_entry)) != 0 ||
        memcmp(base + REVERIE_BATTLE_EP_ADJUST_RVA + 0x44, ep_access, sizeof(ep_access)) != 0 ||
        memcmp(base + REVERIE_BATTLE_DAMAGE_RVA, damage_entry, sizeof(damage_entry)) != 0 ||
        memcmp(base + REVERIE_BATTLE_HEAL_RVA, heal_entry, sizeof(heal_entry)) != 0) return FALSE;
    const BattleAdjustResourceFn adjust[] = {
        (BattleAdjustResourceFn)(base + REVERIE_BATTLE_HP_ADJUST_RVA),
        (BattleAdjustResourceFn)(base + REVERIE_BATTLE_EP_ADJUST_RVA),
        (BattleAdjustResourceFn)(base + REVERIE_BATTLE_CP_ADJUST_RVA)
    };
    const BattleAdjustResourceFn damage = (BattleAdjustResourceFn)(base + REVERIE_BATTLE_DAMAGE_RVA);
    const BattleAdjustResourceFn heal = (BattleAdjustResourceFn)(base + REVERIE_BATTLE_HEAL_RVA);
    const void *fighters[ARRAYSIZE(frame.members)] = {0};
    BOOL reviving[ARRAYSIZE(frame.members)] = {0};
    for (DWORD i = 0; i < frame.count; ++i) {
        fighters[i] = slots[guest_slots[i]];
        reviving[i] = !current[guest_slots[i]].hp && frame.members[i].hp != 0;
    }
    for (DWORD i = 0; i < frame.enemy_count; ++i) {
        const DWORD row = frame.count + i;
        fighters[row] = enemies[i];
        reviving[row] = frame.members[row].hp && (int)frame.members[row].hp == -enemy_deltas[i];
    }
    OnlinePositionApply position_apply = {0};
    const BOOL has_positions = snapshot.positions.magic[0] != 0;
    if (has_positions && (!online_position_functions(base) || !prepare_online_positions(&snapshot, battle, fighters, &position_apply,
            (SetActorVectorFn)(base + REVERIE_FIELD_ACTOR_SET_POSITION_RVA),
            (SetActorVectorFn)(base + REVERIE_FIELD_ACTOR_SET_ORIENTATION_RVA)))) return FALSE;
    OnlineRevival revival = {0};
    if (!prepare_online_revivals(&revival, base, battle, &frame, fighters, reviving)) return FALSE;

    for (DWORD i = 0; i < frame.count; ++i) {
        void *member = (void *)fighters[i];
        if (reviving[i]) {
            if (!apply_online_revival(&revival, member, &frame.members[i], heal)) return FALSE;
            OnlinePartyMember applied;
            DWORD limit_hp;
            WORD limit_ep;
            if (!read_online_party_member(member, &applied, &limit_hp, &limit_ep)) return FALSE;
            deltas[i][1] = (int)applied.ep - (WORD)frame.members[i].ep;
            deltas[i][2] = (int)applied.cp - (WORD)frame.members[i].cp;
        }
        for (unsigned resource = 1; resource < ARRAYSIZE(adjust); ++resource)
            if (deltas[i][resource]) adjust[resource](member, deltas[i][resource]);
        if (!reviving[i])
            apply_online_hp_delta(member, frame.members[i].hp, deltas[i][0], adjust[0], damage, heal);
    }
    for (DWORD i = 0; i < frame.enemy_count; ++i) {
        const DWORD row = frame.count + i;
        void *member = (void *)fighters[row];
        if (reviving[row]) {
            if (!apply_online_revival(&revival, member, &frame.members[row], heal)) return FALSE;
        } else {
            apply_online_hp_delta(member, frame.members[row].hp, enemy_deltas[i], adjust[0], damage, heal);
        }
    }
    /* Native setters may clamp or redirect changes. Check what the engine
       retained before acknowledging this turn. A retry computes fresh deltas. */
    for (DWORD i = 0; i < frame.count; ++i) {
        OnlinePartyMember applied;
        DWORD limit_hp;
        WORD limit_ep;
        if (!read_online_party_member(fighters[i], &applied, &limit_hp, &limit_ep) ||
            applied.actor != frame.members[i].actor || applied.hp != frame.members[i].hp ||
            applied.ep != (WORD)frame.members[i].ep || applied.cp != (WORD)frame.members[i].cp) return FALSE;
    }
    for (DWORD i = 0; i < frame.enemy_count; ++i) {
        OnlinePartyMember applied;
        DWORD limit_hp;
        const OnlinePartyMember *expected = &frame.members[frame.count + i];
        if (!read_online_enemy_member(battle, enemies[i], &applied, &limit_hp) ||
            applied.actor != expected->actor || applied.hp != expected->hp) return FALSE;
    }
    if (frame.revision >> 16) {
        void *counter;
        if (!online_bp_functions(base) || !online_bp_counter(battle, &counter) ||
            !restore_online_bp(counter, (BYTE)((frame.revision >> 16) - 1),
                               (OnlineReadBpFn)(base + REVERIE_READ_BP_RVA),
                               (OnlineSetBpFn)(base + REVERIE_SET_BP_RVA))) return FALSE;
    }
    if (!apply_online_inventory_snapshot(&snapshot, battle, base) ||
        !apply_online_order(battle, &snapshot.order, base) ||
        !apply_online_stats(&snapshot, battle, fighters, base) ||
        (!snapshot.at_queue.magic[0] && !apply_online_turn_queue(&frame, fighters, battle)) ||
        (has_positions && !restore_online_positions(&snapshot, &position_apply)) ||
        !apply_online_full_at(battle, &snapshot.at_queue)) return FALSE;
    online_applied_resources = (OnlineAppliedResources){
        battle, frame.scene, frame.encounter, frame.turn, (WORD)frame.revision
    };
    return TRUE;
}

typedef struct BattleReaction {
    unsigned char *attacker, *battle, *supporter;
    void *model;
    ULONGLONG pressed_at, impact_at, flash_until;
    DWORD controller, row, party_size;
    unsigned button, cp, hp, ep_cost;
    BOOL saw_active, animation_ended, defense_enabled, defense_checked, defense_applied;
    BOOL button_down, accepted, reward_pending;
} BattleReaction;

static BattleReaction battle_reaction;
static const unsigned char *reaction_rotation_battle;
static unsigned reaction_next_row[4];
static unsigned reaction_next_player[4];
static WCHAR reaction_status_path[MAX_PATH];
static BattleAnimationStartFn original_battle_animation_start;
static BattleShowNumberFn original_battle_show_number;
static BattleShowRegularNumberFn original_battle_show_regular_number;
static BOOL reaction_damage_hook_installed;
static BattleAdjustResourceFn battle_adjust_cp, battle_adjust_hp, battle_adjust_ep;
static BattleAdjustResourceFn original_enemy_damage;
typedef void (*NativeCounterFn)(void *, void *, WORD, DWORD, BYTE);
static NativeCounterFn start_native_counter;

typedef struct ParryCounter {
    unsigned char *actor, *enemy, *battle;
    const void *action;
    ULONGLONG expires;
    unsigned damage;
    int displayed_damage;
    BOOL queued, applied;
} ParryCounter;
static ParryCounter parry_counter;

enum { PARRY_WINDOW_MS = 500 };
typedef struct BattleParry {
    unsigned char *enemy, *battle, *defender;
    const void *action;
    const void *protected_target;
    int protected_damage;
    unsigned counter_percent;
    ULONGLONG pressed_at, protected_at, next_cue;
    ULONGLONG animation_started_at, expected_impact_at;
    DWORD timing_key;
    DWORD port;
    unsigned row, party_size;
    BOOL held, saw_animation_task, saw_impact, cue_ready;
    BOOL cinematic;
} BattleParry;
static BattleParry battle_parry;
static BOOL parry_installed;
static BOOL reaction_offensive_kind(BYTE kind);
static BOOL reaction_healthy_ally(const unsigned char *entry);
static BOOL reaction_animation_active(const unsigned char *model);

static BOOL parry_press_in_window(ULONGLONG press, ULONGLONG hit) {
    return press && press < hit && hit - press <= PARRY_WINDOW_MS;
}

typedef struct ParryTiming {
    DWORD key, delay;
    BYTE kind;
} ParryTiming;
static ParryTiming parry_timings[64];
static unsigned next_parry_timing;

static DWORD parry_attack_timing_key(const unsigned char *enemy, const unsigned char *action) {
    const WORD fighter = online_battle_fighter(enemy);
    WORD move;
    if (fighter == 0xffff || !read_process_memory(action + 8, &move, sizeof(move))) return 0;
    return ((DWORD)fighter << 16) | move;
}

static DWORD parry_impact_delay(DWORD key, BYTE kind) {
    if (!key) return 0;
    for (unsigned i = 0; i < ARRAYSIZE(parry_timings); ++i)
        if (parry_timings[i].key == key && parry_timings[i].kind == kind) return parry_timings[i].delay;
    return 0;
}

static void remember_parry_impact(DWORD key, BYTE kind, ULONGLONG elapsed) {
    if (!key || !elapsed || elapsed > 12000) return;
    for (unsigned i = 0; i < ARRAYSIZE(parry_timings); ++i) {
        if (parry_timings[i].key == key && parry_timings[i].kind == kind) {
            parry_timings[i].delay = (DWORD)elapsed;
            return;
        }
    }
    parry_timings[next_parry_timing] = (ParryTiming){key, (DWORD)elapsed, kind};
    next_parry_timing = (next_parry_timing + 1) % ARRAYSIZE(parry_timings);
}

static BOOL parry_cue_can_light(const BattleParry *parry, ULONGLONG now) {
    return !parry->saw_impact && parry_press_in_window(now, parry->expected_impact_at);
}

static unsigned parry_counter_damage(unsigned incoming, unsigned percent, DWORD enemy_hp) {
    if (enemy_hp <= 1) return 0;
    const ULONGLONG counter = ((ULONGLONG)incoming * percent + 99) / 100;
    const unsigned limit = enemy_hp > MAXLONG ? MAXLONG : enemy_hp - 1;
    return counter < limit ? (unsigned)counter : limit;
}

static unsigned char *parry_attack_target(const unsigned char *battle, const unsigned char *action) {
    unsigned char *target;
    if (read_pointer(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, (void **)&target) &&
        reaction_healthy_ally(target) && active_battle_slot(battle, target) >= 0)
        return target;

    BattleTargetList targets;
    if (!read_process_memory(action + REVERIE_BATTLE_ACTION_TARGETS_OFFSET, &targets, sizeof(targets)))
        return NULL;
    const DWORD count = targets.count & 0x7fffffffu;
    if (!targets.entries || !count || count > 64) return NULL;
    for (DWORD i = 0; i < count; ++i) {
        if (read_pointer((const unsigned char *)targets.entries + i * sizeof(void *), (void **)&target) &&
            reaction_healthy_ally(target) && active_battle_slot(battle, target) >= 0)
            return target;
    }
    return NULL;
}

static BOOL locate_parry_hud_row(BattleParry *parry) {
    void *entries;
    DWORD count;
    if (!read_pointer(parry->battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &entries) || !entries ||
        !read_process_memory(parry->battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &count, sizeof(count))) return FALSE;
    count &= 0x7fffffff;
    BOOL found = FALSE;
    for (DWORD slot = 0; slot < count && slot < 4; ++slot) {
        void *entry;
        BYTE side;
        if (!read_pointer((unsigned char *)entries + slot * sizeof(void *), &entry) ||
            !battle_target_side(entry, &side) || (side & 1)) continue;
        if (entry == parry->defender) {
            parry->row = parry->party_size;
            found = TRUE;
        }
        ++parry->party_size;
    }
    return found;
}

static BOOL parry_counter_in_current_battle(const ParryCounter *counter) {
    unsigned char *field = current_field_map();
    void *battle;
    DWORD phase;
    return field && read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) && battle == counter->battle &&
        read_process_memory(counter->battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase)) && phase;
}

static unsigned apply_parry_counter_hp(const ParryCounter *counter, BOOL native) {
    void *enemy_battle;
    BYTE side;
    DWORD hp;
    if (!battle_target_side(counter->enemy, &side) || !(side & 1) ||
        !read_pointer(counter->enemy + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &enemy_battle) ||
        enemy_battle != counter->battle ||
        !read_process_memory(counter->enemy + REVERIE_BATTLE_ENTRY_HP_OFFSET, &hp, sizeof(hp)) || hp <= 1)
        return 0;
    const unsigned damage = counter->damage < hp ? counter->damage : hp - 1;
    if (native) original_enemy_damage(counter->enemy, (int)damage);
    else battle_adjust_hp(counter->enemy, (int)damage);
    if (!native) original_battle_show_regular_number(counter->battle, counter->enemy, 1, (int)damage, 0);
    return damage;
}

static void update_parry_counter(void) {
    ParryCounter *counter = &parry_counter;
    if (!counter->actor) return;
    if (!coop_is_enabled() || !parry_counter_in_current_battle(counter)) {
        *counter = (ParryCounter){0};
        return;
    }
    if (InterlockedCompareExchange(&local_menu_open, 0, 0) || !foreground_game_thread()) return;
    if (GetTickCount64() >= counter->expires) {
        if (!counter->queued) apply_parry_counter_hp(counter, FALSE);
        *counter = (ParryCounter){0};
        return;
    }
    if (counter->queued) return;
    /* Start on the first input update after the hit, outside the damage callback. */
    void *actor_model, *actor_work, *enemy_work, *action;
    DWORD focus_priority;
    WORD weapon;
    if (!reaction_healthy_ally(counter->actor) || active_battle_slot(counter->battle, counter->actor) < 0 ||
        !read_pointer(counter->actor + REVERIE_CURRENT_ACTOR_OFFSET, &actor_model) || !actor_model ||
        reaction_animation_active(actor_model) ||
        !read_pointer(counter->actor + 0x4f8, &actor_work) || !actor_work ||
        !read_pointer(counter->enemy + 0x4f8, &enemy_work) || !enemy_work ||
        !read_pointer(counter->actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) || !action ||
        !read_process_memory((unsigned char *)actor_model + 0x9e0, &weapon, sizeof(weapon)) ||
        !read_process_memory(counter->battle + 0x8120, &focus_priority, sizeof(focus_priority)) ||
        focus_priority > 1) return;

    DWORD hp;
    if (!read_process_memory(counter->enemy + REVERIE_BATTLE_ENTRY_HP_OFFSET, &hp, sizeof(hp)) || hp <= 1) {
        *counter = (ParryCounter){0};
        return;
    }

    /* Mirror the engine's standard counter action and camera focus. */
    const WORD move = weapon == 7 ? 9 : weapon == 15 ? 10 : 2;
    counter->action = action;
    counter->queued = TRUE;
    counter->expires = GetTickCount64() + 3000;
    start_native_counter(counter->actor, counter->enemy, move, 3, 0x46);
    if (!read_process_memory(counter->battle + 0x8120, &focus_priority, sizeof(focus_priority)) ||
        focus_priority > 1) return;
    const struct { DWORD priority, index; void *actor; } focus = {1, 0, counter->actor};
    const float focus_delay = 0.045f;
    CopyMemory(counter->battle + 0x8120, &focus, sizeof(focus));
    CopyMemory(counter->battle + 0x8148, &focus_delay, sizeof(focus_delay));
}

static void poll_battle_parry(void) {
    BattleParry *parry = &battle_parry;
    if (!parry->enemy) return;
    unsigned char *field = current_field_map();
    void *battle, *action;
    DWORD phase, task;
    if (!coop_is_enabled() || !field || !foreground_game_thread() ||
        InterlockedCompareExchange(&local_menu_open, 0, 0) ||
        !read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) || battle != parry->battle ||
        !read_process_memory(parry->battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase)) || !phase ||
        !read_pointer(parry->enemy + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) || action != parry->action ||
        !read_process_memory(parry->enemy + REVERIE_BATTLE_ENTRY_ANIMATION_TASK_OFFSET, &task, sizeof(task)) ||
        (parry->saw_animation_task && task != 1)) {
        battle_reaction_hud_hide_cue();
        *parry = (BattleParry){0};
        return;
    }
    if (task == 1) parry->saw_animation_task = TRUE;
    if (parry->protected_target) return;
    XINPUT_STATE pad;
    if (get_physical_state(parry->port, &pad, NULL) != ERROR_SUCCESS || !reaction_healthy_ally(parry->defender)) {
        parry->pressed_at = 0;
        parry->held = TRUE;
        battle_reaction_hud_hide_cue();
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (consume_press((pad.gamepad.buttons & pad_button_masks[PAD_B]) != 0, &parry->held))
        parry->pressed_at = now;
    const BOOL ready = parry_cue_can_light(parry, now);
    if (ready != parry->cue_ready || now >= parry->next_cue) {
        parry->cue_ready = ready;
        battle_reaction_hud_draw(parry->row, parry->party_size, BATTLE_REACTION_CUE,
                                 ready ? parry->expected_impact_at : 0, PAD_B);
        parry->next_cue = now + 80;
    }
}

static void begin_battle_parry(unsigned char *enemy) {
    BattleParry *parry = &battle_parry;
    if (parry->defender && !parry->protected_target) battle_reaction_hud_hide_cue();
    *parry = (BattleParry){0};
    BYTE side;
    if (!parry_installed || !coop_is_enabled() || !foreground_game_thread() ||
        InterlockedCompareExchange(&local_menu_open, 0, 0) ||
        !battle_target_side(enemy, &side) || !(side & 1)) return;
    unsigned char *battle;
    const void *action;
    BYTE kind;
    WCHAR config[MAX_PATH];
    if (!read_pointer(enemy + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, (void **)&battle) || !battle ||
        !read_pointer(enemy + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, (void **)&action) || !action ||
        !read_process_memory((const unsigned char *)action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, sizeof(kind)) ||
        !reaction_offensive_kind(kind) ||
        !get_adjacent_path(L"reverie_coop.ini", config)) return;
    LocalSettings settings;
    if (!configured_local_settings(&settings)) {
        settings = (LocalSettings){
            .player1 = GetPrivateProfileIntW(L"battle", L"player1_controller", 0, config),
            .player2 = GetPrivateProfileIntW(L"battle", L"player2_controller", 1, config),
            .parry_counter_percent = PARRY_DEFAULT_COUNTER_PERCENT
        };
    }
    const BOOL enabled = settings.parry_mode ? settings.parry_mode == 2 :
        GetPrivateProfileIntW(L"battle", L"team_parry", 0, config) != 0;
    if (!enabled || settings.player1 >= 4 || settings.player2 >= 4 || settings.player1 == settings.player2) {
        *parry = (BattleParry){0};
        return;
    }
    parry->counter_percent = settings.parry_counter_percent;
    parry->cinematic = start_native_counter &&
        GetPrivateProfileIntW(L"battle", L"team_parry_cinematic", 1, config) != 0;
    parry->battle = battle;
    parry->defender = parry_attack_target(battle, action);
    if (!parry->defender) return;
    const int slot = active_battle_slot(battle, parry->defender);
    if (slot < 0 || !locate_parry_hud_row(parry)) return;
    const unsigned assigned = (settings.owners >> (2 * slot)) & 3;
    const unsigned owner = assigned ? assigned :
        (character_belongs_to_player2(config, online_battle_fighter(parry->defender), slot) != FALSE);
    const DWORD ports[] = {settings.player1, settings.player2,
        settings.pad3 ? settings.pad3 - 1 : MAXDWORD, settings.pad4 ? settings.pad4 - 1 : MAXDWORD};
    parry->port = ports[owner];
    XINPUT_STATE pad;
    if (parry->port >= 4 || get_physical_state(parry->port, &pad, NULL) != ERROR_SUCCESS) return;
    parry->enemy = enemy;
    parry->action = action;
    parry->held = (pad.gamepad.buttons & pad_button_masks[PAD_B]) != 0;
    parry->animation_started_at = GetTickCount64();
    parry->timing_key = parry_attack_timing_key(enemy, action);
    const DWORD delay = parry_impact_delay(parry->timing_key, kind);
    if (delay) parry->expected_impact_at = parry->animation_started_at + delay;
    poll_battle_parry();
}

static BOOL parry_project_ally(const unsigned char *ally, float ndc[2]) {
    const unsigned char *field = current_field_map();
    void *model;
    float aim[3], eye[3], position[3], fov, aspect;
    if (!field || !read_pointer(ally + REVERIE_CURRENT_ACTOR_OFFSET, &model) || !model ||
        !read_process_memory((unsigned char *)model + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, sizeof(position)) ||
        !read_process_memory(field + 0xa00, aim, sizeof(aim)) ||
        !read_process_memory(field + 0xa10, eye, sizeof(eye)) ||
        !read_process_memory(field + 0xa48, &fov, sizeof(fov)) ||
        !read_process_memory(field + 0x140, &aspect, sizeof(aspect)) ||
        !(fov > 0.1f && fov < 2.5f && aspect > 0.5f && aspect < 4.0f)) return FALSE;
    const float x = aim[0] - eye[0], y = aim[1] - eye[1], z = aim[2] - eye[2];
    const float horizontal = hypotf(x, z), distance = hypotf(horizontal, y);
    if (!(horizontal > 0.01f && distance < 1000.0f)) return FALSE;
    const float dx = position[0] - eye[0], dy = position[1] + 1.7f - eye[1], dz = position[2] - eye[2];
    const float depth = (dx * x + dy * y + dz * z) / distance;
    if (!(depth > 0.1f && depth < 1000.0f)) return FALSE;
    const float scale = 1.0f / (depth * tanf(fov * 0.5f));
    ndc[0] = (dz * x - dx * z) * scale / (horizontal * aspect);
    ndc[1] = (dy * horizontal - (dx * x + dz * z) * y / horizontal) * scale / distance;
    return fabsf(ndc[0]) <= 1.0f && fabsf(ndc[1]) <= 1.0f;
}

static void battle_parry_damage(void *target, int damage, const unsigned char *action) {
    BattleParry *parry = &battle_parry;
    ParryCounter *counter = &parry_counter;
    void *source, *target_battle;
    BYTE side;
    if (counter->queued && counter->action == action && target == counter->enemy && damage > 0 &&
        parry_counter_in_current_battle(counter) &&
        read_pointer(action + REVERIE_BATTLE_ACTION_SOURCE_OFFSET, &source) && source == counter->actor) {
        counter->displayed_damage = 0;
        if (!counter->applied) {
            counter->applied = TRUE;
            counter->displayed_damage = (int)apply_parry_counter_hp(counter, TRUE);
        }
        return;
    }
    if (!parry->enemy || parry->protected_target || target != parry->defender ||
        damage <= 0 || action != parry->action ||
        !read_pointer(action + REVERIE_BATTLE_ACTION_SOURCE_OFFSET, &source) || source != parry->enemy ||
        !battle_target_side(target, &side) || (side & 1) ||
        !read_pointer((unsigned char *)target + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &target_battle) ||
        target_battle != parry->battle) {
        original_enemy_damage(target, damage);
        return;
    }

    const ULONGLONG now = GetTickCount64();
    if (!parry->saw_impact) {
        BYTE kind;
        if (read_process_memory(action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, sizeof(kind)))
            remember_parry_impact(parry->timing_key, kind, now - parry->animation_started_at);
        parry->saw_impact = TRUE;
    }
    const BOOL timed = parry_press_in_window(parry->pressed_at, now);
    parry->pressed_at = 0;
    if (!timed || !reaction_healthy_ally(parry->defender) || !coop_is_enabled() || !foreground_game_thread() ||
        InterlockedCompareExchange(&local_menu_open, 0, 0)) {
        original_enemy_damage(target, damage);
        return;
    }

    parry->protected_target = target;
    parry->protected_damage = damage;
    parry->protected_at = now;
    DWORD hp = 0;
    const unsigned amount = read_process_memory(parry->enemy + REVERIE_BATTLE_ENTRY_HP_OFFSET, &hp, sizeof(hp))
        ? parry_counter_damage((unsigned)damage, parry->counter_percent, hp) : 0;
    if (amount) {
        ParryCounter strike = {.enemy = parry->enemy, .battle = parry->battle, .damage = amount};
        if (parry->cinematic && !counter->actor) strike.actor = parry->defender;
        if (strike.actor) {
            strike.expires = now + 850;
            *counter = strike;
        } else {
            apply_parry_counter_hp(&strike, FALSE);
        }
    }
    battle_reaction_hud_draw(parry->row, parry->party_size, BATTLE_REACTION_PARRY_FLASH,
                             now + BATTLE_REACTION_PARRY_FLASH_MS, PAD_B);
    float ndc[2];
    battle_parry_hud(parry_project_ally(parry->defender, ndc) ? ndc : NULL, parry->row, parry->party_size);
}

static int visible_parry_damage(const void *target, DWORD kind, int amount, const void *action) {
    const ParryCounter *counter = &parry_counter;
    if (counter->queued && counter->applied && counter->enemy == target && counter->action == action &&
        (kind == 1 || kind == 2)) return counter->displayed_damage;
    BattleParry *parry = &battle_parry;
    if (parry->protected_target == target && parry->protected_at && (kind == 1 || kind == 2) &&
        parry->protected_damage == amount && parry->action == action &&
        GetTickCount64() - parry->protected_at < 75) {
        parry->protected_at = 0;
        return 0;
    }
    return amount;
}
static BattleApplyStatusFn battle_apply_status;

static void write_reaction_status(const BattleReaction *reaction, const WCHAR *key) {
    if (!reaction_status_path[0]) return;
    WCHAR state[48];
    wsprintfW(state, L"pad=%u row=%u party=%u", reaction->controller + 1, reaction->row + 1, reaction->party_size);
    WritePrivateProfileStringW(L"battle", key, state, reaction_status_path);
}

static unsigned reaction_ep_amount(unsigned max_ep, unsigned percent) {
    return (max_ep * percent + 99) / 100;
}

static BOOL pay_reaction_ep(const BattleReaction *reaction) {
    if (!reaction->ep_cost || reaction->accepted) return TRUE;
    WORD ep[2];
    if (!battle_adjust_ep || !reaction_healthy_ally(reaction->supporter) ||
        !read_process_memory(reaction->supporter + REVERIE_BATTLE_ENTRY_EP_OFFSET, ep, sizeof(ep)) ||
        !ep[1]) return FALSE;
    const unsigned cost = reaction_ep_amount(ep[1], reaction->ep_cost);
    if (ep[0] < cost) return FALSE;
    battle_adjust_ep(reaction->supporter, (int)cost);
    return TRUE;
}

static BOOL reaction_press(BattleReaction *reaction, BOOL down, ULONGLONG now) {
    if (!consume_press(down, &reaction->button_down) || !pay_reaction_ep(reaction)) return FALSE;
    reaction->pressed_at = now;
    return TRUE;
}

static BOOL reaction_impact_window(const BattleReaction *reaction, ULONGLONG now) {
    return reaction->defense_enabled && !reaction->defense_checked && reaction->impact_at &&
        now >= reaction->impact_at && now - reaction->impact_at <= REACTION_DEFENSE_WINDOW_MS;
}

static BOOL reaction_defense_timed(const BattleReaction *reaction) {
    const ULONGLONG hit = reaction->impact_at, press = reaction->pressed_at;
    return hit && press && (press >= hit ? press - hit : hit - press) <= REACTION_DEFENSE_WINDOW_MS;
}

static BOOL reaction_animation_active(const unsigned char *model) {
    void *controller;
    DWORD busy;
    return model && read_pointer(model + REVERIE_FIELD_ACTOR_ANIMATION_CONTROLLER_OFFSET, &controller) &&
        controller && read_process_memory(model + REVERIE_BATTLE_ANIMATION_BUSY_OFFSET, &busy, sizeof(busy)) && busy;
}

static BOOL reaction_healthy_ally(const unsigned char *entry) {
    DWORD side, hp;
    return entry && read_process_memory(entry + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, sizeof(side)) &&
        !(side & 0x200001) && read_process_memory(entry + REVERIE_BATTLE_ENTRY_HP_OFFSET, &hp, sizeof(hp)) && hp;
}

static BOOL reaction_offensive_kind(BYTE kind) {
    return kind == REVERIE_BATTLE_BASIC_ATTACK || kind == REVERIE_BATTLE_ITEM ||
        (kind >= REVERIE_BATTLE_FIRST_ART_KIND && kind <= REVERIE_BATTLE_LAST_ART_KIND) || kind == REVERIE_BATTLE_CRAFT ||
        kind == REVERIE_BATTLE_S_CRAFT_KIND || kind == REVERIE_BATTLE_UNITE_KIND;
}

static BOOL reaction_has_enemy_target(const unsigned char *action, BYTE kind) {
    DWORD flags;
    if (!reaction_offensive_kind(kind) ||
        !read_process_memory(action + REVERIE_BATTLE_ACTION_FLAGS_OFFSET, &flags, sizeof(flags)) ||
        !(flags & REVERIE_BATTLE_TARGET_ENEMY)) return FALSE;

    void *target;
    BYTE side;
    if (read_pointer(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &target) &&
        battle_target_side(target, &side)) {
        if (side & 1) return TRUE;
        if (kind == REVERIE_BATTLE_BASIC_ATTACK) return FALSE;
    }

    BattleTargetList targets;
    void *entries[64];
    if (!read_process_memory(action + REVERIE_BATTLE_ACTION_TARGETS_OFFSET, &targets, sizeof(targets))) return FALSE;
    const DWORD count = targets.count & 0x7fffffffu;
    if (!count || count > ARRAYSIZE(entries) || !targets.entries ||
        !read_process_memory(targets.entries, entries, count * sizeof(*entries))) return FALSE;

    for (DWORD i = 0; i < count; ++i) {
        if (battle_target_side(entries[i], &side) && (side & 1)) return TRUE;
    }
    return FALSE;
}

static BOOL reaction_can_gain_cp(const unsigned char *attacker) {
    WORD cp[2];
    return read_process_memory(attacker + REVERIE_BATTLE_ENTRY_CP_OFFSET, cp, sizeof(cp)) &&
        cp[1] && cp[0] < cp[1];
}

static DWORD reaction_hp_bonus(DWORD current_hp, DWORD max_hp, unsigned percent) {
    if (!current_hp || current_hp >= max_hp) return 0;
    const DWORD bonus = (DWORD)((ULONGLONG)max_hp * percent / 100);
    const DWORD missing = max_hp - current_hp;
    return bonus < missing ? bonus : missing;
}

static void grant_reaction_heal(unsigned char *attacker, unsigned percent) {
    DWORD hp[2];
    if (!percent || !battle_adjust_hp ||
        !read_process_memory(attacker + REVERIE_BATTLE_ENTRY_HP_OFFSET, hp, sizeof(hp))) return;
    const DWORD amount = reaction_hp_bonus(hp[0], hp[1], percent);
    if (amount) battle_adjust_hp(attacker, -(int)(amount > MAXLONG ? MAXLONG : amount));
}

static BOOL reaction_roll_defense(UINT chance) {
    if (chance == 0) return FALSE;
    if (chance == 100) return TRUE;
    DWORD roll;
    const DWORD upper_bound = MAXDWORD - MAXDWORD % 100;
    do {
        if (BCryptGenRandom(NULL, (PUCHAR)&roll, sizeof(roll), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return FALSE;
    } while (roll >= upper_bound);
    return roll % 100 < chance;
}

static LocalSettings reaction_settings(void) {
    LocalSettings settings = {
        .defense_chance = REACTION_DEFENSE_DEFAULT_CHANCE, .defense_turns = REACTION_DEFENSE_DEFAULT_TURNS,
        .reaction_cp = REACTION_DEFAULT_CP, .reaction_hp = REACTION_DEFAULT_HP,
        .reaction_ep_cost = REACTION_DEFAULT_EP_COST,
        .reaction_buffs = REACTION_BUFF_DEF, .reaction_strength = REACTION_DEFAULT_STRENGTH
    };
    configured_local_settings(&settings);
    return settings;
}

static BOOL grant_reaction_buffs(unsigned char *attacker) {
    const LocalSettings settings = reaction_settings();
    if (!battle_apply_status || !settings.reaction_buffs || !settings.reaction_strength ||
        !reaction_roll_defense(settings.defense_chance)) return FALSE;
    static const DWORD status_masks[] = {0x8000, REACTION_DEFENSE_MASK, 0x20000, 0x40000};
    for (unsigned i = 0; i < ARRAYSIZE(status_masks); ++i) {
        if (settings.reaction_buffs & (1u << i))
            battle_apply_status(attacker, attacker, status_masks[i], settings.reaction_strength,
                                settings.defense_turns, 0, 100, 0);
    }
    return TRUE;
}

static void record_reaction_damage(void *target, DWORD kind, int amount, const unsigned char *action) {
    BattleReaction *reaction = &battle_reaction;
    if (!reaction->attacker || !reaction->defense_enabled || reaction->impact_at || kind != 1 || amount <= 0) return;
    void *source;
    BYTE side;
    if (action && read_pointer(action + REVERIE_BATTLE_ACTION_SOURCE_OFFSET, &source) &&
        source == reaction->attacker && battle_target_side(target, &side) && (side & 1)) {
        reaction->impact_at = GetTickCount64();
        if (!reaction_defense_timed(reaction)) {
            battle_reaction_hud_draw(reaction->row, reaction->party_size, BATTLE_REACTION_CUE,
                                     reaction->impact_at + REACTION_DEFENSE_WINDOW_MS, reaction->button);
        }
        write_reaction_status(reaction, L"reaction_last_impact");
    }
}

static void battle_reaction_show_damage(void *manager, void *target, DWORD kind, int amount,
                                       BYTE first_flag, BYTE second_flag, const unsigned char *action) {
    const int displayed = visible_parry_damage(target, kind, amount, action);
    if (amount <= 0 || displayed != 0)
        original_battle_show_number(manager, target, kind, displayed, first_flag, second_flag);
    record_reaction_damage(target, kind, amount, action);
}

static void battle_reaction_show_regular_damage(void *battle, void *target, DWORD kind, int amount,
                                               BYTE flag, BYTE unused, const unsigned char *action) {
    (void)unused;
    const int displayed = visible_parry_damage(target, kind, amount, action);
    if (amount <= 0 || displayed != 0)
        original_battle_show_regular_number(battle, target, kind, displayed, flag);
    record_reaction_damage(target, kind, amount, action);
}

static BOOL select_battle_reaction(const WCHAR *config, unsigned char *battle,
                                  unsigned char *attacker, BattleReaction *reaction) {
    void *entries;
    DWORD count;
    unsigned char *members[4];
    if (!read_process_memory(battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &count, sizeof(count)) ||
        !read_pointer(battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &entries) || !entries) return FALSE;
    count &= 0x7fffffffu;
    if (count > ARRAYSIZE(members)) count = ARRAYSIZE(members);
    if (!count || !read_process_memory(entries, members, count * sizeof(members[0]))) return FALSE;

    unsigned row = 0, attacker_row = 0;
    int attacker_slot = -1;
    unsigned char *row_members[4] = {0};
    unsigned eligible_rows[4] = {0};
    LocalSettings assignments;
    const BOOL custom = configured_local_settings(&assignments);
    for (DWORD slot = 0; slot < count; ++slot) {
        unsigned char *member = members[slot];
        BYTE side;
        if (!battle_target_side(member, &side) || (side & 1)) continue;
        row_members[row] = member;
        if (member == attacker) {
            attacker_slot = (int)slot;
            attacker_row = row;
        } else if (reaction_healthy_ally(member)) {
            const BOOL player2 = character_belongs_to_player2(config, online_battle_fighter(member), (int)slot);
            const UINT owner = custom && slot < 4 ? (assignments.owners >> (2 * slot)) & 3 : 0;
            eligible_rows[owner ? owner : (unsigned)(player2 != FALSE)] |= 1u << row;
        }
        ++row;
    }
    if (attacker_slot < 0) return FALSE;
    const BOOL attacker_is_player2 = character_belongs_to_player2(config, online_battle_fighter(attacker), attacker_slot);
    const UINT assigned = custom && attacker_slot < 4 ? (assignments.owners >> (2 * attacker_slot)) & 3 : 0;
    const unsigned attacking_player = assigned ? assigned : (unsigned)(attacker_is_player2 != FALSE);
    unsigned supporting_player = attacking_player ? 0 : 1;

    LocalSettings settings;
    if (!configured_local_settings(&settings)) {
        settings.player1 = GetPrivateProfileIntW(L"battle", L"player1_controller", 0, config);
        settings.player2 = GetPrivateProfileIntW(L"battle", L"player2_controller", 1, config);
    }
    if (settings.player1 >= 4 || settings.player2 >= 4 || settings.player1 == settings.player2) return FALSE;
    const DWORD ports[] = {settings.player1, settings.player2,
        custom && assignments.pad3 ? assignments.pad3 - 1 : MAXDWORD,
        custom && assignments.pad4 ? assignments.pad4 - 1 : MAXDWORD};
    reaction->party_size = row;

    if (reaction_rotation_battle != battle) {
        reaction_rotation_battle = battle;
        ZeroMemory(reaction_next_row, sizeof(reaction_next_row));
        ZeroMemory(reaction_next_player, sizeof(reaction_next_player));
    }
    if (custom && (assignments.pad3 || assignments.pad4)) {
        for (unsigned offset = 0; offset < 4; ++offset) {
            const unsigned candidate = (reaction_next_player[attacking_player] + offset) % 4;
            if (candidate == attacking_player || !eligible_rows[candidate]) continue;
            const PadLayout layout = pad_layout_for_port(ports[candidate]);
            if (ports[candidate] >= 4 || pad_source(&layout, PAD_REACTION, PAD_B) == PAD_DISABLED) continue;
            supporting_player = candidate;
            reaction_next_player[attacking_player] = (candidate + 1) % 4;
            break;
        }
    }
    reaction->controller = ports[supporting_player];
    /* A player can still react when all living party members belong to the attacker. */
    reaction->row = attacker_row;
    for (unsigned offset = 0; offset < row; ++offset) {
        const unsigned candidate = (reaction_next_row[supporting_player] + offset) % row;
        if (eligible_rows[supporting_player] & (1u << candidate)) {
            reaction->row = candidate;
            reaction_next_row[supporting_player] = (candidate + 1) % row;
            break;
        }
    }
    reaction->supporter = row_members[reaction->row];
    return TRUE;
}

static void begin_battle_reaction(unsigned char *attacker, void *model) {
    if (!coop_is_enabled() || InterlockedCompareExchange(&local_menu_open, 0, 0) ||
        !foreground_game_thread()) return;
    unsigned char *battle, *action;
    BYTE kind;
    if (!reaction_healthy_ally(attacker) ||
        !read_pointer(attacker + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, (void **)&battle) || !battle ||
        !read_pointer(attacker + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, (void **)&action) || !action ||
        !read_process_memory(action + REVERIE_BATTLE_ACTION_KIND_OFFSET, &kind, sizeof(kind)) ||
        !reaction_has_enemy_target(action, kind)) return;
    WCHAR config[MAX_PATH], test_path[MAX_PATH];
    BattleReaction reaction = {.attacker = attacker, .model = model, .battle = battle};
    if (!get_adjacent_path(L"reverie_coop.ini", config) ||
        !GetPrivateProfileIntW(L"battle", L"reaction_support", 1, config) ||
        !select_battle_reaction(config, battle, attacker, &reaction)) return;

    const PadLayout layout = pad_layout_for_port(reaction.controller);
    reaction.button = pad_source(&layout, PAD_REACTION, PAD_B);
    if (reaction.button == PAD_DISABLED) return;
    XINPUT_STATE pad;
    if (get_physical_state(reaction.controller, &pad, get_test_input_path(test_path) ? test_path : NULL) != ERROR_SUCCESS) return;
    reaction.button_down = pad_value(&pad.gamepad, reaction.button) >= 30;
    const LocalSettings settings = reaction_settings();
    reaction.cp = settings.reaction_cp;
    reaction.hp = settings.reaction_hp;
    reaction.ep_cost = settings.reaction_ep_cost;
    reaction.defense_enabled = reaction_damage_hook_installed && battle_apply_status &&
        settings.defense_chance && settings.reaction_buffs && settings.reaction_strength;
    if (!reaction.cp && !reaction.hp && !reaction.defense_enabled) return;
    if (battle_reaction.attacker) battle_reaction_hud_hide_cue();
    battle_reaction = reaction;
    write_reaction_status(&reaction, L"reaction_last_prompt");
}

static void battle_reaction_animation_start(void *model, unsigned char *attacker, float blend, BYTE flags) {
    if (battle_reaction.attacker && !battle_reaction.animation_ended) {
        battle_reaction = (BattleReaction){0};
        battle_reaction_hud_hide_cue();
    }
    /* The stock call passes a null second argument at this particular site. */
    begin_battle_parry(attacker);
    if (parry_counter.queued && parry_counter.actor == attacker && blend > 0.045f) {
        void *action;
        if (read_pointer(attacker + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action) &&
            action == parry_counter.action) blend = 0.045f;
    }
    original_battle_animation_start(model, NULL, blend, flags);
    begin_battle_reaction(attacker, model);
}

static void finish_battle_reaction(BattleReaction *reaction) {
    *reaction = (BattleReaction){0};
    battle_reaction_hud_hide_cue();
}

static void update_battle_reaction(BattleReaction *reaction, BOOL active, ULONGLONG now) {
    unsigned char *attacker = reaction->attacker;
    if (!coop_is_enabled() || !foreground_game_thread() || InterlockedCompareExchange(&local_menu_open, 0, 0) ||
        !reaction_healthy_ally(attacker)) {
        finish_battle_reaction(reaction);
        battle_reaction_hud_hide();
        return;
    }
    if (reaction->reward_pending && reaction_can_gain_cp(attacker)) {
        battle_adjust_cp(attacker, -(int)reaction->cp);
        reaction->reward_pending = FALSE;
    }
    const BOOL impact_open = reaction_impact_window(reaction, now);
    if (!active && !impact_open && reaction->flash_until <= now) {
        finish_battle_reaction(reaction);
        return;
    }
    const BOOL waiting_for_impact = active && reaction->defense_enabled && !reaction->impact_at;
    if ((active && !reaction->accepted) || impact_open || waiting_for_impact) {
        WCHAR test[MAX_PATH];
        XINPUT_STATE pad;
        if (get_physical_state(reaction->controller, &pad, get_test_input_path(test) ? test : NULL) != ERROR_SUCCESS) {
            finish_battle_reaction(reaction);
            return;
        }
        const BOOL pre_hit_qualified = impact_open && reaction_defense_timed(reaction);
        const BOOL pressed = reaction_press(reaction, pad_value(&pad.gamepad, reaction->button) >= 30, now);
        if (pressed && !reaction->accepted) {
            reaction->accepted = TRUE;
            grant_reaction_heal(attacker, reaction->hp);
            if (reaction->cp) {
                if (reaction_can_gain_cp(attacker)) battle_adjust_cp(attacker, -(int)reaction->cp);
                else reaction->reward_pending = TRUE;
            }
            reaction->flash_until = now + BATTLE_REACTION_FLASH_MS;
            write_reaction_status(reaction, L"reaction_last_success");
        }
        if (impact_open && (pre_hit_qualified || (pressed && reaction_defense_timed(reaction)))) {
            reaction->defense_checked = TRUE;
            reaction->defense_applied = grant_reaction_buffs(attacker);
            reaction->flash_until = now + BATTLE_REACTION_FLASH_MS;
            write_reaction_status(reaction, L"reaction_last_defense_attempt");
        }
    }
    const BOOL highlight = reaction_impact_window(reaction, now);
    if (reaction->flash_until > now) {
        const BattleReactionVisual visual = reaction->defense_applied
            ? BATTLE_REACTION_DEFENSE_FLASH : BATTLE_REACTION_FLASH;
        battle_reaction_hud_draw(reaction->row, reaction->party_size, visual, reaction->flash_until, reaction->button);
    } else if ((active && !reaction->accepted) || waiting_for_impact || highlight) {
        battle_reaction_hud_draw(reaction->row, reaction->party_size, BATTLE_REACTION_CUE,
                                 highlight ? reaction->impact_at + REACTION_DEFENSE_WINDOW_MS : 0, reaction->button);
    } else {
        battle_reaction_hud_hide();
    }
}

static void maintain_battle_reaction(void) {
    BattleReaction *reaction = &battle_reaction;
    if (!reaction->attacker || !reaction->saw_active) return;
    unsigned char *field = current_field_map();
    void *battle;
    DWORD phase;
    if (!field || !read_pointer(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle) ||
        battle != reaction->battle || !read_process_memory(reaction->battle + REVERIE_BATTLE_PHASE_OFFSET,
                                                           &phase, sizeof(phase)) || !phase) {
        finish_battle_reaction(reaction);
        battle_reaction_hud_hide();
        return;
    }
    if (reaction->animation_ended) {
        update_battle_reaction(reaction, FALSE, GetTickCount64());
        return;
    }
    DWORD task;
    void *model;
    if (!read_process_memory(reaction->attacker + REVERIE_BATTLE_ENTRY_ANIMATION_TASK_OFFSET, &task, sizeof(task)) ||
        task != 1 ||
        !read_pointer(reaction->attacker + REVERIE_CURRENT_ACTOR_OFFSET, &model) || model != reaction->model) {
        finish_battle_reaction(reaction);
    } else if (!reaction_animation_active(model) && !reaction_impact_window(reaction, GetTickCount64())) {
        battle_reaction_hud_hide_cue();
    }
}

static void battle_reaction_animation_tick(unsigned char *attacker) {
    if (battle_parry.enemy == attacker) poll_battle_parry();
    BattleReaction *reaction = &battle_reaction;
    if (reaction->attacker != attacker) return;

    const BOOL active = reaction_animation_active(reaction->model);
    reaction->saw_active |= active;
    reaction->animation_ended = !active;
    update_battle_reaction(reaction, active, GetTickCount64());
}

static BOOL install_reaction_damage_call(unsigned char *call, const unsigned char expected[5],
                                         unsigned char *relay, uintptr_t callback, BOOL source_in_r13) {
    if (memcmp(call, expected, 5) != 0) return FALSE;
    /* Keep the original stack arguments and add the action as the seventh argument. */
    unsigned char code[] = {
        0x48, 0x83, 0xec, 0x38,                 /* sub rsp, 56 */
        0x48, 0x8b, 0x44, 0x24, 0x60,           /* copy native fifth argument */
        0x48, 0x89, 0x44, 0x24, 0x20,
        0x48, 0x8b, 0x44, 0x24, 0x68,           /* copy native sixth argument */
        0x48, 0x89, 0x44, 0x24, 0x28,
        0x4c, 0x89, 0x74, 0x24, 0x30,           /* seventh argument = r14 or r13 */
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0,    /* mov rax, callback */
        0xff, 0xd0,
        0x48, 0x83, 0xc4, 0x38,
        0xc3
    };
    if (source_in_r13) code[26] = 0x6c;
    CopyMemory(code + 31, &callback, sizeof(callback));
    CopyMemory(relay, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), relay, sizeof(code));
    return patch_relative_call(call, relay);
}

static BOOL install_parry_damage_calls(unsigned char *base, unsigned char *relay) {
    enum { COUNTER_RVA = 0xeacb0 };
    static const DWORD sites[] = {0x115e15, 0x119a58, 0x119c71};
    for (unsigned i = 0; i < ARRAYSIZE(sites); ++i) {
        const int32_t expected = REVERIE_BATTLE_DAMAGE_RVA - (int32_t)sites[i] - 5;
        if (base[sites[i]] != 0xe8 || memcmp(base + sites[i] + 1, &expected, sizeof(expected)) != 0)
            return FALSE;
    }
    original_enemy_damage = (BattleAdjustResourceFn)(base + REVERIE_BATTLE_DAMAGE_RVA);
    /* The verified sites retain the current action in R14. RCX and EDX carry the target and amount. */
    static const unsigned char action_arg[] = {0x4d, 0x89, 0xf0}; /* mov r8, r14 */
    CopyMemory(relay, action_arg, sizeof(action_arg));
    write_absolute_jump(relay + sizeof(action_arg), (uintptr_t)battle_parry_damage);
    FlushInstructionCache(GetCurrentProcess(), relay, sizeof(action_arg) + 12);
    unsigned patched = 0;
    for (; patched < ARRAYSIZE(sites); ++patched) {
        if (!patch_relative_call(base + sites[patched], relay)) break;
    }
    if (patched == ARRAYSIZE(sites)) {
        static const unsigned char counter_entry[] = {
            0x40, 0x53, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x83, 0xec, 0x20
        };
        static const unsigned char stock_counter_call[] = {0xe8, 0x22, 0xb5, 0x01, 0x00};
        if (memcmp(base + COUNTER_RVA, counter_entry, sizeof(counter_entry)) == 0 &&
            memcmp(base + 0xcf789, stock_counter_call, sizeof(stock_counter_call)) == 0)
            start_native_counter = (NativeCounterFn)(base + COUNTER_RVA);
        return TRUE;
    }
    while (patched) patch_relative_call(base + sites[--patched], base + REVERIE_BATTLE_DAMAGE_RVA);
    return FALSE;
}

static void maybe_install_battle_reaction(void) {
    static BOOL attempted;
    static const unsigned char start_expected[] = {0xe8, 0x27, 0xe8, 0x16, 0x00};
    static const unsigned char wait_expected[] = {
        0x48, 0x8b, 0x46, 0x18, 0x48, 0x83, 0xb8, 0xb8, 0x0c, 0x00, 0x00, 0x00
    };
    static const unsigned char hp_expected[] = {0x40, 0x55, 0x56, 0x41, 0x56, 0x48, 0x8b, 0xec};
    static const unsigned char cp_expected[] = {0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83, 0xec, 0x20};
    static const unsigned char damage_expected[] = {0xe8, 0x40, 0x92, 0x08, 0x00};
    static const unsigned char regular_damage_expected[] = {0xe8, 0x85, 0xa6, 0x02, 0x00};
    static const unsigned char effect_damage_expected[] = {0xe8, 0x32, 0x66, 0x02, 0x00};
    static const unsigned char alternate_number_expected[] = {0xe8, 0x03, 0xa5, 0x02, 0x00};
    static const unsigned char status_expected[] = {
        0x45, 0x85, 0xc0, 0x0f, 0x84, 0x63, 0x0e, 0x00, 0x00, 0x44, 0x89, 0x4c, 0x24, 0x20
    };
    if (!local_build || attempted) return;
    attempted = TRUE;
    unsigned char *base = (unsigned char *)GetModuleHandleW(NULL);
    unsigned char *start = base + REVERIE_REACTION_ANIMATION_START_CALL_RVA;
    unsigned char *wait = base + REVERIE_REACTION_ANIMATION_WAIT_RVA;
    unsigned char *adjust_cp = base + REVERIE_BATTLE_CP_ADJUST_RVA;
    unsigned char *adjust_hp = base + REVERIE_BATTLE_HP_ADJUST_RVA;
    if (memcmp(start, start_expected, sizeof(start_expected)) != 0 ||
        memcmp(wait, wait_expected, sizeof(wait_expected)) != 0 ||
        memcmp(adjust_cp, cp_expected, sizeof(cp_expected)) != 0 ||
        memcmp(adjust_hp, hp_expected, sizeof(hp_expected)) != 0) return;
    unsigned char *relay = allocate_near_main_module(0x1000);
    if (!relay) return;
    original_battle_animation_start = (BattleAnimationStartFn)(base + REVERIE_REACTION_ANIMATION_START_RVA);
    battle_adjust_cp = (BattleAdjustResourceFn)adjust_cp;
    battle_adjust_hp = (BattleAdjustResourceFn)adjust_hp;
    unsigned char *adjust_ep = base + REVERIE_BATTLE_EP_ADJUST_RVA;
    static const unsigned char ep_access[] = {0x0f, 0xb7, 0x83, 0x2c, 0x04, 0x00, 0x00};
    if (memcmp(adjust_ep, cp_expected, sizeof(cp_expected)) == 0 &&
        memcmp(adjust_ep + 0x44, ep_access, sizeof(ep_access)) == 0)
        battle_adjust_ep = (BattleAdjustResourceFn)adjust_ep;
    unsigned char *apply_status = base + REVERIE_BATTLE_APPLY_STATUS_RVA;
    if (memcmp(apply_status, status_expected, sizeof(status_expected)) == 0) {
        battle_apply_status = (BattleApplyStatusFn)apply_status;
    }

    /* Start call: replace the known null argument with the current BattleCharWork (RSI). */
    static const unsigned char start_args[] = {0x48, 0x89, 0xf2};
    CopyMemory(relay, start_args, sizeof(start_args));
    write_absolute_jump(relay + sizeof(start_args), (uintptr_t)battle_reaction_animation_start);

    /* Wait call: the stock task visits here while the animation is active.
       Re-run its overwritten model load and comparison before returning. */
    unsigned char wait_code[] = {
        0x48, 0x83, 0xec, 0x28,                 /* shadow space and alignment */
        0x48, 0x89, 0xf1,                       /* mov rcx, rsi */
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0,  /* mov rax, callback */
        0xff, 0xd0,                             /* call rax */
        0x48, 0x83, 0xc4, 0x28,
        0x48, 0x8b, 0x46, 0x18,
        0x48, 0x83, 0xb8, 0xb8, 0x0c, 0x00, 0x00, 0x00,
        0xc3
    };
    const uintptr_t callback = (uintptr_t)battle_reaction_animation_tick;
    CopyMemory(wait_code + 9, &callback, sizeof(callback));
    unsigned char *wait_relay = relay + 32;
    CopyMemory(wait_relay, wait_code, sizeof(wait_code));
    FlushInstructionCache(GetCurrentProcess(), relay, 32 + sizeof(wait_code));

    unsigned char patch[sizeof(wait_expected)];
    FillMemory(patch, sizeof(patch), 0x90);
    const int64_t relative = (int64_t)(uintptr_t)wait_relay - (int64_t)(uintptr_t)(wait + 5);
    const int32_t displacement = (int32_t)relative;
    patch[0] = 0xe8;
    CopyMemory(patch + 1, &displacement, sizeof(displacement));
    BOOL installed = relative == displacement && write_code(wait, patch, sizeof(patch));
    if (installed && !patch_relative_call(start, relay)) {
        write_code(wait, wait_expected, sizeof(wait_expected));
        installed = FALSE;
    }
    if (installed) {
        original_battle_show_number = (BattleShowNumberFn)(base + REVERIE_BATTLE_SHOW_NUMBER_RVA);
        original_battle_show_regular_number = (BattleShowRegularNumberFn)(base + REVERIE_BATTLE_SHOW_REGULAR_NUMBER_RVA);
        reaction_damage_hook_installed = install_reaction_damage_call(base + REVERIE_BATTLE_DAMAGE_NUMBER_CALL_RVA,
            damage_expected, relay + 96, (uintptr_t)battle_reaction_show_damage, FALSE);
        reaction_damage_hook_installed |= install_reaction_damage_call(base + REVERIE_BATTLE_REGULAR_DAMAGE_CALL_RVA,
            regular_damage_expected, relay + 160, (uintptr_t)battle_reaction_show_regular_damage, FALSE);
        reaction_damage_hook_installed |= install_reaction_damage_call(base + REVERIE_BATTLE_EFFECT_DAMAGE_CALL_RVA,
            effect_damage_expected, relay + 224, (uintptr_t)battle_reaction_show_regular_damage, TRUE);
        parry_installed = install_parry_damage_calls(base, relay + 288);
        if (parry_installed)
            install_reaction_damage_call(base + 0x119c98, alternate_number_expected, relay + 320,
                                         (uintptr_t)battle_reaction_show_regular_damage, FALSE);
    } else {
        /* Any wait hook left after an unsuccessful rollback still references this relay. */
        if (memcmp(wait, wait_expected, sizeof(wait_expected)) == 0) VirtualFree(relay, 0, MEM_RELEASE);
    }
    WCHAR config[MAX_PATH];
    if (get_adjacent_path(L"reverie_coop.ini", config) &&
        GetPrivateProfileIntW(L"battle", L"diagnostics", 0, config) &&
        get_adjacent_path(L"reverie_coop_status.ini", reaction_status_path)) {
        WritePrivateProfileStringW(L"battle", L"reaction_support", installed ? L"animation-installed" : L"unavailable", reaction_status_path);
        WritePrivateProfileStringW(L"battle", L"reaction_impact", reaction_damage_hook_installed ? L"damage-number-installed" : L"unavailable", reaction_status_path);
        WritePrivateProfileStringW(L"battle", L"team_parry", parry_installed ? L"installed" : L"unavailable", reaction_status_path);
    }
}

static void write_battle_diagnostic(
    BOOL active,
    WORD character_id,
    int battle_slot,
    int selected_controller,
    int owner_player
) {
    WCHAR status_path[MAX_PATH];
    WCHAR value[32];
    LONG diagnostic_state = active
        ? (LONG)(0x10000000u |
            ((DWORD)(battle_slot + 1) << 24) |
            ((DWORD)(owner_player & 0x0f) << 20) |
            ((DWORD)(selected_controller & 0x0f) << 16) |
            character_id)
        : 0;
    if (InterlockedExchange(
            &last_diagnostic_state,
            diagnostic_state
        ) == diagnostic_state ||
        !get_adjacent_path(L"reverie_coop_status.ini", status_path)) {
        return;
    }
    WritePrivateProfileStringW(
        L"battle",
        L"active",
        active ? L"1" : L"0",
        status_path
    );
    wsprintfW(value, L"%ld", active ? (LONG)character_id : -1);
    WritePrivateProfileStringW(L"battle", L"current_attacker_id", value, status_path);
    wsprintfW(value, L"%d", active && battle_slot >= 0 ? battle_slot + 1 : -1);
    WritePrivateProfileStringW(L"battle", L"active_party_slot", value, status_path);
    wsprintfW(value, L"%d", active ? selected_controller : -1);
    WritePrivateProfileStringW(L"battle", L"selected_controller", value, status_path);
    wsprintfW(value, L"%d", active ? owner_player : 0);
    WritePrivateProfileStringW(L"battle", L"owner_player", value, status_path);
    WritePrivateProfileStringW(
        L"battle",
        L"exclusive_enabled",
        active ? L"1" : L"0",
        status_path
    );
}

static void update_auto_battle_routing(DWORD logical_user_index) {
    WCHAR config_path[MAX_PATH];
    WORD character_id;
    int battle_slot;
    int player1_controller;
    int player2_controller;
    int selected_controller;
    BOOL active;

    if (logical_user_index != 0 || !is_supported_runtime()) {
        return;
    }
    if (!get_adjacent_path(L"reverie_coop.ini", config_path)) {
        if (InterlockedExchange(&auto_battle_was_active, 0) != 0) {
            InterlockedExchange(&exclusive_enabled, 0);
        }
        return;
    }

    active = !online_field_enabled && coop_is_enabled() && GetPrivateProfileIntW(L"battle", L"enabled", 0, config_path) != 0 &&
        current_battle_attacker(&character_id, &battle_slot);
    if (!active) {
        if (InterlockedExchange(&auto_battle_was_active, 0) != 0) {
            InterlockedExchange(&exclusive_enabled, 0);
        }
        if (GetPrivateProfileIntW(L"battle", L"diagnostics", 0, config_path) != 0) {
            write_battle_diagnostic(FALSE, 0xffff, -1, -1, 0);
        }
        return;
    }

    player1_controller = GetPrivateProfileIntW(
        L"battle",
        L"player1_controller",
        0,
        config_path
    );
    player2_controller = GetPrivateProfileIntW(
        L"battle",
        L"player2_controller",
        1,
        config_path
    );
    LocalSettings local;
    if (configured_local_settings(&local)) {
        player1_controller = local.player1;
        player2_controller = local.player2;
    }
    if (player1_controller < 0 || player1_controller >= 4 ||
        player2_controller < 0 || player2_controller >= 4 ||
        player1_controller == player2_controller) {
        InterlockedExchange(&exclusive_enabled, 0);
        InterlockedExchange(&auto_battle_was_active, 0);
        if (GetPrivateProfileIntW(L"battle", L"diagnostics", 0, config_path) != 0) {
            write_battle_diagnostic(FALSE, 0xffff, -1, -1, 0);
        }
        return;
    }

    unsigned owner = character_belongs_to_player2(config_path, character_id, battle_slot) ? 2 : 1;
    LocalSettings assignments;
    if (battle_slot >= 0 && battle_slot < 4 && configured_local_settings(&assignments)) {
        UINT assigned = (assignments.owners >> (2 * battle_slot)) & 3;
        if (assigned) owner = assigned + 1;
    }
    selected_controller = owner == 4 ? (int)assignments.pad4 - 1 :
                          owner == 3 ? (int)assignments.pad3 - 1 :
                          owner == 2 ? player2_controller : player1_controller;
    InterlockedExchange(&physical_controller, selected_controller);
    InterlockedExchange(&exclusive_enabled, 1);
    InterlockedExchange(&auto_battle_was_active, 1);
    if (GetPrivateProfileIntW(L"battle", L"diagnostics", 0, config_path) != 0) {
        write_battle_diagnostic(
            TRUE,
            character_id,
            battle_slot,
            selected_controller,
            owner
        );
    }
}

static DWORD apply_test_input(
    const WCHAR *path,
    const WCHAR *section,
    XINPUT_STATE *state,
    DWORD backend_result,
    BOOL replace
) {
    DWORD buttons;
    int left_trigger;
    int right_trigger;
    int thumb_lx;
    int thumb_ly;
    int thumb_rx;
    int thumb_ry;

    if (state == NULL ||
        GetPrivateProfileIntW(section, L"enabled", 0, path) == 0) {
        return backend_result;
    }

    if (replace || backend_result != ERROR_SUCCESS) {
        ZeroMemory(state, sizeof(*state));
    }
    buttons = (DWORD)GetPrivateProfileIntW(section, L"buttons", 0, path);
    left_trigger = GetPrivateProfileIntW(section, L"left_trigger", 0, path);
    right_trigger = GetPrivateProfileIntW(section, L"right_trigger", 0, path);
    thumb_lx = GetPrivateProfileIntW(section, L"thumb_lx", 0, path);
    thumb_ly = GetPrivateProfileIntW(section, L"thumb_ly", 0, path);
    thumb_rx = GetPrivateProfileIntW(section, L"thumb_rx", 0, path);
    thumb_ry = GetPrivateProfileIntW(section, L"thumb_ry", 0, path);

    state->packet_number += 1;
    state->gamepad.buttons |= (WORD)(buttons & 0xffffu);
    state->gamepad.left_trigger = (BYTE)(left_trigger & 0xff);
    state->gamepad.right_trigger = (BYTE)(right_trigger & 0xff);
    state->gamepad.thumb_lx = (SHORT)thumb_lx;
    state->gamepad.thumb_ly = (SHORT)thumb_ly;
    state->gamepad.thumb_rx = (SHORT)thumb_rx;
    state->gamepad.thumb_ry = (SHORT)thumb_ry;
    return ERROR_SUCCESS;
}

static BOOL CALLBACK initialize_backend(
    PINIT_ONCE init_once,
    PVOID parameter,
    PVOID *context
) {
    WCHAR path[MAX_PATH];
    static const WCHAR suffix[] = L"\\XINPUT9_1_0.dll";
    UINT length;
    HMODULE module;
    XInputGetStateFn get_state;
    XInputSetStateFn set_state;

    (void)init_once;
    (void)parameter;
    (void)context;

    length = GetSystemDirectoryW(path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return TRUE;
    }
    if ((size_t)length + (sizeof(suffix) / sizeof(suffix[0])) > MAX_PATH) {
        return TRUE;
    }

    lstrcatW(path, suffix);
    module = LoadLibraryW(path);
    if (module == NULL) {
        return TRUE;
    }

    get_state = (XInputGetStateFn)(uintptr_t)GetProcAddress(module, "XInputGetState");
    set_state = (XInputSetStateFn)(uintptr_t)GetProcAddress(module, "XInputSetState");
    if (get_state == NULL || set_state == NULL) {
        FreeLibrary(module);
        return TRUE;
    }

    backend_get_state = get_state;
    backend_set_state = set_state;
    backend_module = module;
    return TRUE;
}

static BOOL ensure_backend(void) {
    InitOnceExecuteOnce(&backend_once, initialize_backend, NULL, NULL);
    return backend_module != NULL &&
        backend_get_state != NULL &&
        backend_set_state != NULL;
}

static DWORD get_physical_state(
    DWORD physical_index,
    XINPUT_STATE *state,
    const WCHAR *test_path
) {
    static const WCHAR *const sections[] = {
        L"xinput.physical0", L"xinput.physical1",
        L"xinput.physical2", L"xinput.physical3"
    };
    DWORD result = ERROR_DEVICE_NOT_CONNECTED;
    if (ensure_backend()) {
        result = backend_get_state(physical_index, state);
    } else if (state != NULL) {
        ZeroMemory(state, sizeof(*state));
    }
    if (test_path != NULL && physical_index < ARRAYSIZE(sections)) {
        result = apply_test_input(
            test_path, sections[physical_index], state, result, TRUE
        );
    }
    return result;
}

static DWORD selected_physical_controller(void) {
    return (DWORD)InterlockedCompareExchange(&physical_controller, 0, 0);
}

static BOOL is_exclusive(void) {
    return InterlockedCompareExchange(&exclusive_enabled, 0, 0) != 0;
}

typedef struct RumbleRoute {
    DWORD physical;
    BOOL active;
} RumbleRoute;

static RumbleRoute rumble_routes[4];
static SRWLOCK rumble_lock = SRWLOCK_INIT;

static DWORD mapped_controller(DWORD logical) {
    if (is_exclusive()) return logical == 0 ? selected_physical_controller() : MAXDWORD;
    const DWORD physical = local_pad_index(logical);
    LocalSettings settings;
    if (logical >= 2 && logical < 4 && coop_is_enabled() &&
        configured_local_settings(&settings) &&
        (physical + 1 == settings.pad3 || physical + 1 == settings.pad4)) {
        return MAXDWORD;
    }
    return physical;
}

static void stop_routed_rumble(RumbleRoute *route, XInputSetStateFn send) {
    if (!route->active) return;
    XINPUT_VIBRATION stopped = {0};
    send(route->physical, &stopped);
    route->active = FALSE;
}

static DWORD send_routed_rumble(RumbleRoute *route, DWORD physical, XINPUT_VIBRATION *vibration,
                                XInputSetStateFn send) {
    if (physical >= 4 || (route->active && route->physical != physical)) {
        const BOOL stopping_old = route->active && !vibration->left_motor_speed && !vibration->right_motor_speed;
        stop_routed_rumble(route, send);
        if (physical >= 4) return ERROR_DEVICE_NOT_CONNECTED;
        if (stopping_old) return ERROR_SUCCESS;
    }
    const DWORD result = send(physical, vibration);
    if (result == ERROR_SUCCESS) {
        route->physical = physical;
        route->active = vibration->left_motor_speed || vibration->right_motor_speed;
    }
    return result;
}

static void refresh_rumble_routes(BOOL foreground) {
    AcquireSRWLockExclusive(&rumble_lock);
    if (backend_set_state) {
        for (DWORD i = 0; i < ARRAYSIZE(rumble_routes); ++i) {
            RumbleRoute *route = &rumble_routes[i];
            if (route->active && (!foreground || route->physical != mapped_controller(i))) {
                stop_routed_rumble(route, backend_set_state);
            }
        }
    }
    ReleaseSRWLockExclusive(&rumble_lock);
}

static void poll_input_hud(void) {
    static BOOL visible, f5_down;
    static ULONGLONG last_draw;
    const BOOL foreground = foreground_game_thread() != 0;
    const BOOL toggled = consume_press((GetAsyncKeyState(VK_F5) & 0x8000) != 0, &f5_down);
    if (toggled && foreground) {
        visible = !visible;
        last_draw = 0;
        if (!visible) input_hud_hide();
    }
    if (!visible || !foreground) return;

    const ULONGLONG now = GetTickCount64();
    if (now - last_draw < 33) return;
    last_draw = now;
    WCHAR path[MAX_PATH], labels[4][160];
    const WCHAR *test = get_test_input_path(path) ? path : NULL;
    const WCHAR *rows[4];
    static const struct { WORD mask; const WCHAR *name; } buttons[] = {
        {0x1000, L"A"}, {0x2000, L"B"}, {0x4000, L"X"}, {0x8000, L"Y"},
        {0x0100, L"LB"}, {0x0200, L"RB"}, {0x0040, L"L3"}, {0x0080, L"R3"},
        {0x0001, L"↑"}, {0x0002, L"↓"}, {0x0004, L"←"}, {0x0008, L"→"},
        {0x0010, L"Start"}, {0x0020, L"Back"}, {0x0400, L"Guide"}
    };
    for (DWORD i = 0; i < 4; ++i) {
        XINPUT_STATE state = {0};
        rows[i] = labels[i];
        if (get_physical_state(i, &state, test) != ERROR_SUCCESS) {
            wsprintfW(labels[i], L"Геймпад %lu   ·   не подключён", (unsigned long)(i + 1));
            continue;
        }
        const XINPUT_GAMEPAD *pad = &state.gamepad;
        WCHAR pressed[64] = L"";
        for (unsigned j = 0; j < ARRAYSIZE(buttons); ++j) {
            if (pad->buttons & buttons[j].mask) {
                if (*pressed) lstrcatW(pressed, L" ");
                lstrcatW(pressed, buttons[j].name);
            }
        }
        wsprintfW(labels[i], L"%lu   LS %d / %d   RS %d / %d   LT %u  RT %u\n     Кнопки: %s",
                  (unsigned long)(i + 1), pad->thumb_lx, pad->thumb_ly, pad->thumb_rx, pad->thumb_ry,
                  (unsigned)pad->left_trigger, (unsigned)pad->right_trigger, *pressed ? pressed : L"—");
    }
    input_hud_draw(rows);
}

__declspec(dllexport) DWORD WINAPI XInputGetState(
    DWORD user_index,
    XINPUT_STATE *state
) {
    DWORD logical_user_index = user_index;
    DWORD result;
    WCHAR path[MAX_PATH];
    const WCHAR *test_path;

    const BOOL game_update = logical_user_index == 0 && is_supported_runtime();
    if (game_update) {
        initialize_online_field();
        poll_coop_settings();
        if (online_host_actions && online_map && online_encounter_token && coop_is_enabled()) {
            unsigned char *field = current_field_map();
            if (field == online_map && read_online_scene(field) == online_scene) publish_online_encounter();
        }
        maybe_install_field_hooks();
        maybe_install_field_proximity();
        maybe_install_online_field_hit();
        maybe_install_online_story_marker();
        maybe_install_online_battle_outcome();
        maybe_install_online_battle_random();
        maybe_install_companion_run_guard();
        maybe_install_field_scene_trace();
        maybe_install_companion_minimap_rotation();
        maybe_install_friendly_fire();
        maybe_install_online_target_picker();
        maybe_install_hud_compositor();
        poll_input_hud();
        maybe_install_battle_turn_timer();
        maybe_install_battle_reaction();
        maintain_battle_reaction();
        if (local_build) {
            poll_battle_parry();
            update_parry_counter();
        }
        maintain_field_routing();
    }
    update_auto_battle_routing(logical_user_index);
    if (online_combat_input && coop_is_enabled()) {
        XINPUT_STATE routed;
        if (copy_routed_online_pad(&routed)) {
            if (state) *state = logical_user_index == 0 ? routed : (XINPUT_STATE){0};
            return logical_user_index == 0 ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED;
        }
    }
    if (game_update && local_build) refresh_rumble_routes(foreground_game_thread() != 0);

    if (coop_is_enabled() && user_index == 1 &&
        InterlockedCompareExchange(&auto_battle_was_active, 0, 0) == 0 &&
        InterlockedCompareExchange(&field_move_active, 0, 0) != 0 &&
        GetTickCount() - (DWORD)InterlockedCompareExchange(&field_move_tick, 0, 0) < 150) {
        if (state != NULL) {
            ZeroMemory(state, sizeof(*state));
        }
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    user_index = mapped_controller(user_index);
    if (user_index == MAXDWORD) {
        if (state != NULL) ZeroMemory(state, sizeof(*state));
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    test_path = get_test_input_path(path) ? path : NULL;
    result = get_physical_state(user_index, state, test_path);
    if (test_path != NULL && logical_user_index == 0) {
        result = apply_test_input(test_path, L"xinput", state, result, FALSE);
    }
    if (local_build && result == ERROR_SUCCESS && state) {
        const PadLayout layout = pad_layout_for_port(user_index);
        pad_remap_game(&layout, &state->gamepad);
    }
    return result;
}

__declspec(dllexport) DWORD WINAPI XInputSetState(
    DWORD user_index,
    XINPUT_VIBRATION *vibration
) {
    if (!ensure_backend()) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }

    const DWORD physical = mapped_controller(user_index);
    if (user_index >= ARRAYSIZE(rumble_routes) || !vibration) return ERROR_INVALID_PARAMETER;
    if (!local_build) {
        return physical < 4 ? backend_set_state(physical, vibration) : ERROR_DEVICE_NOT_CONNECTED;
    }
    AcquireSRWLockExclusive(&rumble_lock);
    if (is_supported_runtime() && !foreground_game_thread()) {
        stop_routed_rumble(&rumble_routes[user_index], backend_set_state);
        ReleaseSRWLockExclusive(&rumble_lock);
        return ERROR_SUCCESS;
    }
    const DWORD result = send_routed_rumble(&rumble_routes[user_index], physical, vibration, backend_set_state);
    ReleaseSRWLockExclusive(&rumble_lock);
    return result;
}

__declspec(dllexport) DWORD WINAPI CoopXInputGetPhysicalState(
    DWORD physical_index,
    XINPUT_STATE *state
) {
    WCHAR path[MAX_PATH];
    if (physical_index >= 4) {
        if (state != NULL) {
            ZeroMemory(state, sizeof(*state));
        }
        return ERROR_INVALID_PARAMETER;
    }
    return get_physical_state(
        physical_index, state, get_test_input_path(path) ? path : NULL
    );
}

__declspec(dllexport) DWORD WINAPI CoopXInputSetPhysicalVibration(
    DWORD physical_index,
    XINPUT_VIBRATION *vibration
) {
    if (physical_index >= 4) {
        return ERROR_INVALID_PARAMETER;
    }
    if (!ensure_backend()) {
        return ERROR_DEVICE_NOT_CONNECTED;
    }
    return backend_set_state(physical_index, vibration);
}

__declspec(dllexport) DWORD WINAPI CoopXInputSetExclusiveController(
    DWORD physical_index
) {
    if (physical_index >= 4) {
        return ERROR_INVALID_PARAMETER;
    }

    InterlockedExchange(&physical_controller, (LONG)physical_index);
    InterlockedExchange(&exclusive_enabled, 1);
    return ERROR_SUCCESS;
}

__declspec(dllexport) DWORD WINAPI CoopXInputDisableExclusive(void) {
    InterlockedExchange(&exclusive_enabled, 0);
    return ERROR_SUCCESS;
}

__declspec(dllexport) DWORD WINAPI CoopXInputGetRoutingState(
    COOP_XINPUT_ROUTING_STATE *state
) {
    if (state == NULL) {
        return ERROR_INVALID_PARAMETER;
    }

    state->structure_version = 1;
    state->exclusive_enabled = is_exclusive() ? 1u : 0u;
    state->physical_controller = selected_physical_controller();
    return ERROR_SUCCESS;
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        self_module = instance;
        DisableThreadLibraryCalls(instance);
    }
    return TRUE;
}
