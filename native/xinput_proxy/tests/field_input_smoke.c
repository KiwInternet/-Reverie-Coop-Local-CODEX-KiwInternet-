#include <assert.h>
#include <stdio.h>
#include "../proxy.c"

static DWORD last_rumble_pad;
static unsigned move_commit_calls;
static BOOL test_mark_command = TRUE;
static void test_move_commit(void *queue) {
    assert(queue);
    ++move_commit_calls;
    if (test_mark_command) ((BYTE *)queue)[0x84] = 1;
}
static WORD looked_up_attack;
static void *test_attack_lookup(void *queue, WORD identifier) {
    looked_up_attack = identifier;
    return queue;
}
static void *test_attack_record(void *action) { return action; }
static DWORD test_native_random_counter, test_random_values[8], test_random_count;
static DWORD next_test_random(void) {
    DWORD value = battle_random_read(&test_native_random_counter);
    battle_random_write(&test_native_random_counter, value + 1);
    return battle_random_mix(value);
}
static BYTE test_native_hit_roll(void *action, void *source, void *target) {
    assert(action && source && target && test_random_count < ARRAYSIZE(test_random_values));
    test_random_values[test_random_count++] = next_test_random();
    return 0x5a;
}
static void test_native_damage_roll(void *action, void *target, BYTE option, float force, float rate,
                                    BYTE applying, BYTE extra) {
    assert((option == 0 || option == 100) && force == 0.0f && rate == 1.0f && applying == 1 && extra == 0);
    test_random_values[test_random_count++] = next_test_random();
    void *owner;
    assert(read_pointer((unsigned char *)action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &owner));
    online_hit_roll_hook(action, owner, target);
    test_random_values[test_random_count++] = next_test_random();
}

static void test_online_random_streams(void *battle, void *actor, void *action, void *target, const OnlinePose *pose) {
    assert(battle_random_initialize());
    online_random_hooks_installed = TRUE;
    original_online_hit_roll = test_native_hit_roll;
    original_online_damage_roll = test_native_damage_roll;
    bind_online_random_turn(battle, actor, pose, TRUE);
    test_native_random_counter = 111;
    test_random_count = 0;
    assert(online_hit_roll_hook(action, actor, target) == 0x5a);
    assert(online_hit_roll_hook(action, actor, target) == 0x5a);
    assert(test_random_values[0] == test_random_values[1] && test_native_random_counter == 111);
    test_random_count = 0;
    online_damage_roll_hook(action, target, 100, 0.0f, 1.0f, 1, 0);
    DWORD host[3]; CopyMemory(host, test_random_values, sizeof(host));
    assert(test_random_count == 3 && test_native_random_counter == 111);
    test_random_count = 0;
    online_damage_roll_hook(action, target, 100, 0.0f, 1.0f, 1, 0);
    assert(test_random_values[0] != host[0]);
    /* A guest, or a re-bound accepted action, starts from the same semantic hit.
       Camera/world random calls have moved its native global counter elsewhere. */
    bind_online_random_turn(battle, actor, pose, TRUE);
    test_native_random_counter = 9999;
    test_random_count = 0;
    online_damage_roll_hook(action, target, 0, 0.0f, 1.0f, 1, 0);
    test_random_count = 0;
    online_damage_roll_hook(action, target, 100, 0.0f, 1.0f, 1, 0);
    assert(!memcmp(host, test_random_values, sizeof(host)) && test_native_random_counter == 9999);
    /* A second process has different object addresses, but the same battle roster. */
    unsigned char guest_battle[0x8200], guest_actor[0x500], guest_action[0xe0], guest_queue[0x90], guest_target[0x500];
    CopyMemory(guest_battle, battle, sizeof(guest_battle));
    CopyMemory(guest_actor, actor, sizeof(guest_actor));
    CopyMemory(guest_action, action, sizeof(guest_action));
    CopyMemory(guest_target, target, sizeof(guest_target));
    void *queue, *entries, *guest_entries[64]; DWORD count;
    assert(read_pointer((unsigned char *)actor + 0x4f8, &queue));
    CopyMemory(guest_queue, queue, sizeof(guest_queue));
    assert(read_pointer((unsigned char *)battle + REVERIE_BATTLE_ENTRIES_OFFSET, &entries));
    CopyMemory(&count, (unsigned char *)battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, sizeof(count));
    count &= 0x7fffffffu;
    assert(count <= ARRAYSIZE(guest_entries));
    CopyMemory(guest_entries, entries, count * sizeof(*guest_entries));
    for (DWORD i = 0; i < count; ++i) {
        if (guest_entries[i] == actor) guest_entries[i] = guest_actor;
        if (guest_entries[i] == target) guest_entries[i] = guest_target;
    }
    void *p = guest_entries; CopyMemory(guest_battle + REVERIE_BATTLE_ENTRIES_OFFSET, &p, sizeof(p));
    p = guest_actor; CopyMemory(guest_action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &p, sizeof(p));
    p = guest_action; CopyMemory(guest_actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &p, sizeof(p));
    p = guest_queue; CopyMemory(guest_actor + 0x4f8, &p, sizeof(p));
    online_host_actions = FALSE; online_guest_actions = TRUE;
    bind_online_random_turn(guest_battle, guest_actor, pose, TRUE);
    test_random_count = 0;
    online_damage_roll_hook(guest_action, guest_target, 100, 0.0f, 1.0f, 1, 0);
    assert(!memcmp(host, test_random_values, sizeof(host)) && test_native_random_counter == 9999);
    online_host_actions = TRUE; online_guest_actions = FALSE;
    /* Nested hit/cache scopes restore the outer counter; the second damage draw
       cannot depend on how much RNG the nested critical/hit builder consumed. */
    assert(host[0] != host[2]);
    OnlinePose next = *pose; ++next.battle_turn;
    bind_online_random_turn(battle, actor, &next, TRUE);
    test_random_count = 0;
    online_damage_roll_hook(action, target, 100, 0.0f, 1.0f, 1, 0);
    assert(test_random_values[0] != host[0]);
    void *character;
    assert(read_pointer((unsigned char *)actor + REVERIE_CURRENT_ACTOR_OFFSET, &character));
    WORD changed_fighter = (WORD)(pose->battle_fighter + 1);
    CopyMemory((unsigned char *)character + REVERIE_CHARACTER_ID_OFFSET, &changed_fighter, sizeof(changed_fighter));
    DWORD seed;
    assert(!online_random_seed(action, actor, target, 1, NULL, &seed, NULL));
    next.battle_fighter = changed_fighter;
    bind_online_random_turn(battle, actor, &next, TRUE);
    assert(online_random_seed(action, actor, target, 1, NULL, &seed, NULL));
    const WORD original_fighter = (WORD)pose->battle_fighter;
    CopyMemory((unsigned char *)character + REVERIE_CHARACTER_ID_OFFSET, &original_fighter, sizeof(original_fighter));
    /* A full registry from a previous room must not prevent a new room binding. */
    for (unsigned i = 0; i < ARRAYSIZE(online_random_turns); ++i) {
        online_random_turns[i] = online_random_turns[0];
        online_random_turns[i].actor = (const void *)(uintptr_t)(i + 1);
        online_random_turns[i].scope = online_room_scope + 1;
    }
    bind_online_random_turn(battle, actor, pose, TRUE);
    assert(online_random_seed(action, actor, target, 1, NULL, &seed, NULL));
    online_random_hooks_installed = FALSE;
    test_random_count = 0;
    online_damage_roll_hook(action, target, 100, 0.0f, 1.0f, 1, 0);
    assert(test_native_random_counter == 10002);
    original_online_hit_roll = NULL; original_online_damage_roll = NULL;
    ZeroMemory(online_random_turns, sizeof(online_random_turns));
}
static BYTE test_move_proposal(void *cursor, void *actor, float *point, float delta);
static void *ground_test_action;
static BOOL ground_test_clamped;
static BYTE test_ground_cursor(void *battle, float delta) {
    void *cursor;
    float point[4];
    assert(read_pointer((unsigned char *)battle + 0x58, &cursor));
    CopyMemory(point, (unsigned char *)ground_test_action + 0xd0, sizeof(point));
    const BYTE result = online_move_point_hook(cursor, (void *)guest_turn.actor, point, delta);
    if (ground_test_clamped) point[0] = 9;
    CopyMemory((unsigned char *)ground_test_action + 0xd0, point, sizeof(point));
    return result;
}

static void test_committed_basic_attack(void) {
    unsigned char battle[0x8200] = {0}, work[0x500] = {0}, target_a[0x500] = {0}, target_b[0x500] = {0};
    unsigned char character[0xa00] = {0}, enemy_character[0xa00] = {0}, action[0x140] = {0}, queue[0x90] = {0};
    void *p = character;
    CopyMemory(work + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
    p = enemy_character;
    CopyMemory(target_a + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
    CopyMemory(target_b + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
    const WORD fighter = 61, monster = 200, variant = 15000;
    CopyMemory(character + REVERIE_CHARACTER_ID_OFFSET, &fighter, sizeof(fighter));
    CopyMemory(enemy_character + REVERIE_CHARACTER_ID_OFFSET, &monster, sizeof(monster));
    target_a[REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = target_b[REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = 1;
    void *roster[] = {work, target_a, target_b};
    void *victims[] = {target_b, target_a};
    const DWORD victim_count = 1;
    CopyMemory(action + 0x108, &victim_count, 4);
    p = victims; CopyMemory(action + 0x110, &p, sizeof(p));
    const DWORD count = ARRAYSIZE(roster), state = 23;
    p = roster;
    CopyMemory(battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, sizeof(count));
    CopyMemory(battle + REVERIE_BATTLE_ENTRIES_OFFSET, &p, sizeof(p));
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state));
    p = queue; CopyMemory(work + 0x4f8, &p, sizeof(p));
    p = (void *)&variant; CopyMemory(queue + 0x58, &p, sizeof(p));
    p = action; CopyMemory(work + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &p, sizeof(p));
    p = work; CopyMemory(action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &p, sizeof(p));
    p = target_b; CopyMemory(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &p, sizeof(p));
    action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = REVERIE_BATTLE_BASIC_ATTACK;
    online_guest_actions = online_combat_input = online_reliable_commands = TRUE;
    online_room_scope = 99; online_scene = 27; online_local_actor = 32; online_peer_actor = 29;
    online_guest_active_encounter = online_encounter_token = 0x107d1;
    online_clock_turn = 14;
    online_target_picker = (OnlineTargetPicker){.battle = battle, .owner = work, .action = action,
        .count = 2, .kind = 1, .entries = {target_a, target_b}, .keys = {65538, 65539}};
    assert(online_target_key(battle, target_a) == 65538 && online_target_key(battle, target_b) == 65539);
    OnlinePose craft = {.time = online_time()};
    encode_online_pad(&craft, &(XINPUT_GAMEPAD){0}, 23, 34);
    set_online_pad_revision(&craft, 2);
    encode_online_target(&craft, 65539, 30);
    CopyMemory(craft.magic, online_ability_pad_magic, 8);
    craft.position[3] = (float)((20000u << 8) | 30);
    action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = online_target_picker.kind = 30;
    assert(valid_online_pose(&craft) && online_target_action_kind(&craft) == 30);
    assert(!apply_online_picker_target(&craft, battle, work, 23));
    const WORD craft_id = 20000;
    p = (void *)&craft_id; CopyMemory(queue + 0x58, &p, sizeof(p));
    const DWORD cursor = 1;
    CopyMemory(battle + REVERIE_BATTLE_PICKER_CURSOR_OFFSET, &cursor, sizeof(cursor));
    assert(apply_online_picker_target(&craft, battle, work, 23));
    action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = online_target_picker.kind = 1;
    p = (void *)&variant; CopyMemory(queue + 0x58, &p, sizeof(p));
    guest_turn = (GuestTurn){.battle = battle, .actor = work, .encounter = 0x107d1, .armed_turn = 14, .scope = online_room_scope};
    for (DWORD preparation = 20; preparation <= 22; preparation += 2) {
        track_online_guest_turn(&guest_turn, battle, work, 0x107d1, preparation);
        assert(guest_turn.armed_turn == 14 && !guest_turn.retired_turn);
    }
    online_applied_resources = (OnlineAppliedResources){battle, 27, 0x107d1, 14, 2};
    OnlineBattleCommit commit = {.scope = 99, .ability_code = (201u << 16) | ONLINE_COMMAND_BASIC_ATTACK | variant,
        .pose = {.scene = 27, .actor = 29, .peer = 32, .encounter = 0x107d1,
        .battle_flags = ONLINE_BATTLE | ONLINE_CLOCK, .battle_turn = 14, .battle_fighter = 61, .time = online_time()}};
    encode_online_pad(&commit.pose, &(XINPUT_GAMEPAD){.buttons = 0x1000}, 23, 34);
    set_online_pad_revision(&commit.pose, 2);
    encode_online_target(&commit.pose, 65539, REVERIE_BATTLE_BASIC_ATTACK);
    assert(online_basic_attack_commit(&commit));
    WCHAR path[MAX_PATH];
    assert(get_adjacent_path(online_command_ack_names[0], path)); DeleteFileW(path);
    assert(write_online_frame(L"reverie_online_command_in.bin", L"reverie_online_command_in.tmp", &commit, sizeof(commit)));
    OnlinePose pose;
    assert(select_online_command(&pose, battle, work) && !pose.attack && !pose.interact && !pose.recall);
    assert(online_force_attack_entry(battle, 2, (uintptr_t)GetModuleHandleW(NULL) + 0x150de0));
    assert(!online_force_attack_entry(battle, 2, (uintptr_t)GetModuleHandleW(NULL) + 0x150f52));
    original_online_attack_lookup = test_attack_lookup;
    assert(online_attack_lookup_hook(queue, 0) == queue && looked_up_attack == variant);
    assert(online_guest_attack_matches(battle) && battle_command_with_timeout(battle, 2, 1, 1));
    p = target_a; CopyMemory(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &p, sizeof(p));
    assert(!online_guest_attack_matches(battle) && !battle_command_with_timeout(battle, 2, 1, 1));
    p = target_b; CopyMemory(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &p, sizeof(p));
    online_guest_command.ability_code ^= 1u << 16;
    assert(!online_guest_attack_matches(battle));
    online_guest_command = commit;
    online_guest_tick_battle = battle;
    original_online_command_commit = test_move_commit;
    test_mark_command = FALSE;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    OnlineBattleAck ack;
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    assert(select_online_command(&pose, battle, work));
    test_mark_command = TRUE;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &commit));
    assert(!select_online_command(&pose, battle, work));
    online_guest_actions = FALSE; online_host_actions = TRUE;
    timed_battle = battle; timed_actor = work; online_command_hooks_installed = TRUE;
    online_host_menu.revision = 2;
    online_last_command_pose = commit.pose;
    for (DWORD preparation = 20; preparation <= 22; preparation += 2) {
        CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &preparation, sizeof(preparation));
        assert(!battle_turn_timed_out(battle, work));
        assert(timed_battle == battle && timed_actor == work && online_clock_turn == 14);
    }
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state));
    original_online_attack_record = test_attack_record;
    begin_online_command_dispatch(battle, work);
    assert(online_attack_record_hook(action) == action);
    assert(online_host_attack_candidate.ability_code == commit.ability_code);
    queue[0x84] = 0;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(online_pending_command.ability_code == commit.ability_code &&
           decode_online_target(&online_pending_command.pose) == 65539);
    test_online_random_streams(battle, work, action, target_b, &commit.pose);
    DeleteFileW(path);
    /* A full-WORD targeted ability must survive acceptance and choose a semantic
       descriptor row even when the visible UI rows have a different order. */
    OnlineBattleCommit ability = {.scope = 99, .ability_code = (201u << 16) | ONLINE_COMMAND_ABILITY | 5,
        .pose = commit.pose, .targets = 4};
    ability.pose.time = online_time(); ability.pose.battle_turn = 15;
    CopyMemory(ability.pose.magic, online_ability_pad_magic, 8);
    set_online_pad_revision(&ability.pose, 3);
    CopyMemory(ability.pose.magic, online_ability_pad_magic, 8);
    ability.pose.position[3] = (float)((20000u << 8) | 21);
    assert(online_ability_commit(&ability) && !online_basic_attack_commit(&ability));
    online_clock_turn = guest_turn.armed_turn = 15;
    online_host_menu.revision = 3;
    online_applied_resources = (OnlineAppliedResources){battle, 27, 0x107d1, 15, 3};
    online_target_picker.kind = action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = 21;
    p = (void *)&craft_id; CopyMemory(queue + 0x58, &p, sizeof(p));
    DWORD source = 5; CopyMemory(battle + 0x81e8, &source, sizeof(source));
    online_last_command_pose = ability.pose;
    assert(capture_online_host_attack(&online_host_attack_candidate));
    assert(online_host_attack_candidate.ability_code == ability.ability_code);
    begin_online_command_dispatch(battle, work);
    assert(!online_host_attack_candidate.scope);
    original_online_attack_record = test_attack_record;
    online_attack_record_hook(action);
    assert(online_host_attack_candidate.ability_code == ability.ability_code);
    const DWORD wrong_source = 4;
    CopyMemory(battle + 0x81e8, &wrong_source, 4);
    online_attack_record_hook(action);
    assert(!online_host_attack_candidate.scope); /* Failed capture cannot leave a partial/stale packet. */
    const DWORD previous_pending_turn = online_pending_command.pose.battle_turn;
    queue[0x84] = 0;
    online_command_commit_hook(queue);
    assert(online_pending_command.pose.battle_turn == previous_pending_turn);
    CopyMemory(battle + 0x81e8, &source, 4);
    queue[0x84] = 0;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(online_pending_command.ability_code == ability.ability_code &&
           online_pending_command.pose.position[3] == ability.pose.position[3]);
    online_host_actions = FALSE; online_guest_actions = TRUE;
    assert(write_online_frame(L"reverie_online_command_in.bin", L"reverie_online_command_in.tmp", &ability, sizeof(ability)));
    assert(select_online_command(&pose, battle, work));
    assert(online_guest_ability_matches(battle) && battle_command_with_timeout(battle, 2, 1, 1));
    p = (void *)&variant; CopyMemory(queue + 0x58, &p, sizeof(p));
    assert(!online_guest_ability_matches(battle) && !battle_command_with_timeout(battle, 2, 1, 1));
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    p = (void *)&craft_id; CopyMemory(queue + 0x58, &p, sizeof(p));
    DWORD main = REVERIE_BATTLE_MAIN_MENU;
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &main, sizeof(main));
    assert(stage_online_committed_ability(battle, work, main));
    CopyMemory(&main, battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, sizeof(main));
    assert(main == 5);
    unsigned char descriptor[16] = {0}, records[32] = {0}, menu[0x268] = {0}, rows[0x70] = {0};
    DWORD list_count = 2;
    WORD visible_count = 2, other_id = 21000;
    CopyMemory(records + 2, &other_id, 2); CopyMemory(records + 18, &craft_id, 2);
    CopyMemory(descriptor, &list_count, 4); p = records; CopyMemory(descriptor + 8, &p, sizeof(p));
    CopyMemory(menu + 0x1c0, &visible_count, 2); p = rows; CopyMemory(menu + 0x258, &p, sizeof(p));
    uintptr_t row_index = 1; CopyMemory(rows + 8, &row_index, sizeof(row_index));
    assert(online_ability_row(menu, descriptor, craft_id) == 1);
    assert(!online_ability_list_pending(NULL));
    ++guest_turn.armed_turn;
    assert(!online_ability_list_pending(battle) && !online_guest_ability_matches(battle));
    --guest_turn.armed_turn;
    ++online_room_scope;
    assert(!online_ability_list_pending(battle) && !online_guest_ability_matches(battle));
    --online_room_scope;
    online_ability_list.battle = battle; online_ability_list.descriptor = descriptor;
    online_ability_list.category = 5;
    assert(battle_list_with_timeout(menu, battle) == 0 && online_ability_metadata_hook(menu) == 1);
    DWORD disabled = 3; CopyMemory(rows + 0x18, &disabled, 4);
    assert(battle_list_with_timeout(menu, battle) == -1 && online_ability_list.row == -1);
    disabled = 0; CopyMemory(rows + 0x18, &disabled, 4);
    CopyMemory(rows + 0x38 + 8, &row_index, sizeof(row_index));
    assert(online_ability_row(menu, descriptor, craft_id) == -1); /* ambiguous */
    row_index = 0; CopyMemory(rows + 0x38 + 8, &row_index, sizeof(row_index));
    online_ability_list.category = 1;
    assert(battle_list_with_timeout(menu, battle) == -1);
    online_ability_list.battle = online_ability_list.descriptor = NULL;
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state));
    /* A stale native ready=1 is not a new acceptance. */
    test_mark_command = TRUE;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    queue[0x84] = 0;
    test_mark_command = FALSE;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    test_mark_command = TRUE;
    begin_online_command_dispatch(battle, work);
    assert(capture_online_guest_acceptance(action));
    begin_online_command_dispatch(battle, work); /* Same actor/turn, later dispatch: stale acceptance is invalid. */
    online_command_commit_hook(queue);
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    queue[0x84] = 0;
    begin_online_command_dispatch(battle, work);
    assert(capture_online_guest_acceptance(action));
    online_guest_command.pose.position[3] += 256;
    assert(!online_guest_acceptance_matches(battle, work, queue));
    online_command_commit_hook(queue);
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    online_guest_command = ability;
    queue[0x84] = 0;
    begin_online_command_dispatch(battle, work);
    original_online_attack_record = test_attack_record;
    assert(online_attack_record_hook(action) == action && online_guest_acceptance.valid);
    assert(!online_guest_acceptance_matches(battle, work, action)); /* different queue */
    ++online_room_scope; assert(!online_guest_acceptance_matches(battle, work, queue)); --online_room_scope;
    ++online_guest_active_encounter; assert(!online_guest_acceptance_matches(battle, work, queue)); --online_guest_active_encounter;
    ++online_guest_acceptance.thread;
    assert(!online_guest_acceptance_matches(battle, work, queue));
    --online_guest_acceptance.thread;
    const WORD preparation_id = 1;
    p = (void *)&preparation_id; CopyMemory(queue + 0x58, &p, sizeof(p));
    action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = 1;
    const DWORD empty_targets = 0;
    CopyMemory(action + 0x108, &empty_targets, 4);
    p = NULL; CopyMemory(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &p, sizeof(p));
    assert(!online_guest_ability_matches(battle)); /* Stock has replaced the accepted Art by preparation. */
    online_command_commit_hook(queue);
    assert(read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &ability));
    assert(!online_guest_acceptance.valid);
    DeleteFileW(path); queue[0x84] = 0;
    online_command_commit_hook(queue); /* A consumed acceptance cannot ACK twice. */
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    p = (void *)&craft_id; CopyMemory(queue + 0x58, &p, sizeof(p));
    action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = online_target_picker.kind = 30;
    CopyMemory(action + 0x108, &victim_count, 4);
    p = target_b; CopyMemory(action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &p, sizeof(p));
    DeleteFileW(path);
    OnlineBattleCommit ground = {.scope = 99, .ability_code = ONLINE_COMMAND_ABILITY | 5,
        .pose = ability.pose, .point = {120.5f,0,-250.25f,1}, .targets = 6, .target_mode = 256 | 14};
    ground.pose.time = online_time(); ground.pose.battle_turn = 16;
    CopyMemory(ground.pose.magic, online_ground_pad_magic, 8);
    encode_online_target(&ground.pose, 0, 30);
    ground.pose.position[3] = (float)((20000u << 8) | 30);
    assert(online_ability_commit(&ground) && online_command_geometry_valid(&ground));
    action[0x90] = 14;
    DWORD target_count = 2; CopyMemory(action + 0x108, &target_count, 4);
    CopyMemory(action + 0xd0, ground.point, sizeof(ground.point));
    online_clock_turn = guest_turn.armed_turn = 16;
    online_applied_resources.turn = 16;
    online_host_actions = TRUE; online_guest_actions = FALSE;
    online_last_command_pose = ground.pose;
    assert(capture_online_host_attack(&online_host_attack_candidate));
    assert(online_host_attack_candidate.targets == 6 && online_host_attack_candidate.target_mode == 270 &&
           online_move_points_match(online_host_attack_candidate.point, ground.point));
    OnlineBattleCommit check = {0};
    victims[1] = target_b;
    assert(!read_online_target_geometry(battle, work, &check)); /* duplicate victim */
    victims[1] = target_a;
    online_host_actions = FALSE; online_guest_actions = TRUE;
    assert(write_online_frame(L"reverie_online_command_in.bin", L"reverie_online_command_in.tmp", &ground, sizeof(ground)));
    assert(select_online_command(&pose, battle, work));
    assert(online_guest_ability_matches(battle));
    online_guest_command.targets = 4;
    assert(!online_guest_ability_matches(battle) && !battle_command_with_timeout(battle, 2, 1, 1));
    online_guest_command = ground;
    p = action; CopyMemory(battle + 0x58, &p, sizeof(p));
    original_online_move_point = test_move_proposal;
    original_online_ground_cursor = test_ground_cursor;
    ground_test_action = action; ground_test_clamped = FALSE;
    float before[4] = {0,0,0,1}; CopyMemory(action + 0xd0, before, sizeof(before));
    assert(online_ground_cursor_hook(battle, 0.016f));
    assert(read_online_move_point(work, before) && online_move_points_match(before, ground.point));
    assert(online_guest_ability_matches(battle));
    ground_test_clamped = TRUE;
    online_ground_cursor_hook(battle, 0.016f);
    assert(!online_guest_ability_matches(battle) && !battle_command_with_timeout(battle, 2, 1, 1));
    queue[0x84] = 0;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(!read_online_record(online_command_ack_names[0], &ack, sizeof(ack)));
    ground_test_clamped = FALSE;
    ++guest_turn.armed_turn;
    assert(!online_ground_cursor_hook(battle, 0.016f)); /* no command in this turn: freeze the proposal */
    --guest_turn.armed_turn;
    online_ground_cursor_hook(battle, 0.016f);
    assert(online_guest_ability_matches(battle));
    queue[0x84] = 0;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_command_commit_hook(queue);
    assert(read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &ground));
    DeleteFileW(path);
    struct { WORD id, reserved; DWORD quantity; ULONGLONG extra; } item_entry = {.id = 25, .quantity = 1};
    struct { DWORD count, reserved; void *entries; } inventory = {.count = 1, .entries = &item_entry};
    CopyMemory(battle + 0x1b8, &inventory, sizeof(inventory));
    OnlineBattleCommit item = {.scope = 99, .ability_code = (201u << 16) | ONLINE_COMMAND_ABILITY | 2,
        .pose = ability.pose, .targets = 4, .reserved = 1};
    item.pose.time = online_time(); item.pose.battle_turn = 17;
    item.pose.position[3] = (float)((25u << 8) | 128);
    action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = online_target_picker.kind = 128;
    action[0x90] = 0;
    WORD item_id = 25; CopyMemory(action + 8, &item_id, 2);
    target_count = 1; CopyMemory(action + 0x108, &target_count, 4);
    online_clock_turn = guest_turn.armed_turn = online_applied_resources.turn = 17;
    source = 9; CopyMemory(battle + 0x81e8, &source, 4);
    online_host_actions = TRUE; online_guest_actions = FALSE;
    online_last_command_pose = item.pose;
    assert(capture_online_host_attack(&online_host_attack_candidate));
    assert(online_host_attack_candidate.reserved == 1 && online_host_attack_candidate.ability_code == item.ability_code);
    online_host_actions = FALSE; online_guest_actions = TRUE;
    assert(write_online_frame(L"reverie_online_command_in.bin", L"reverie_online_command_in.tmp", &item, sizeof(item)));
    assert(select_online_command(&pose, battle, work));
    assert(online_guest_ability_matches(battle));
    item_entry.quantity = 0;
    assert(!online_guest_ability_matches(battle) && !battle_command_with_timeout(battle, 2, 1, 1));
    item_entry.quantity = 1;
    item_id = 26; CopyMemory(action + 8, &item_id, 2);
    assert(!online_guest_ability_matches(battle));
    item_id = 25; CopyMemory(action + 8, &item_id, 2);
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &(DWORD){2}, 4);
    assert(stage_online_committed_ability(battle, work, 2));
    DWORD item_menu; CopyMemory(&item_menu, battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, 4);
    assert(item_menu == 9);
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, 4);
    queue[0x84] = 0;
    begin_online_command_dispatch(battle, work);
    if (online_host_actions) {
        original_online_attack_record = test_attack_record;
        online_attack_record_hook(action);
    } else capture_online_guest_acceptance(action);
    online_item_stage = (OnlineItemStage){.id = 25, .key = {item.scope, item.pose.encounter, item.pose.battle_turn}};
    online_command_commit_hook(queue);
    assert(!online_item_stage.id);
    assert(item_entry.quantity == 1); /* ACK is acceptance; the stock executor consumes later. */
    assert(read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &item));
    /* The game has marked the last item. A broken ACK path must not
       re-enter preparation, even before the next socket exchange. */
    assert(DeleteFileW(path));
    item_entry.quantity = 0;
    assert(!select_online_command(&pose, battle, work));
    assert(!online_guest_command_battle && !item_entry.quantity);
    assert(online_guest_already_accepted(&online_guest_accepted_turn, &commit));
    OnlineBattleCommit different = item;
    ++different.pose.battle_turn;
    assert(!online_guest_already_accepted(&online_guest_accepted_turn, &different));
    different = item; ++different.pose.encounter;
    assert(!online_guest_already_accepted(&online_guest_accepted_turn, &different));
    different = item; ++different.scope;
    assert(!online_guest_already_accepted(&online_guest_accepted_turn, &different));
    HANDLE locked = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(locked != INVALID_HANDLE_VALUE);
    const ULONGLONG retry = online_guest_ack_check_at;
    maintain_online_guest_ack(retry);
    assert(online_guest_ack_check_at == retry + 16);
    assert(!select_online_command(&pose, battle, work));
    CloseHandle(locked);
    maintain_online_guest_ack(retry + 16);
    assert(read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &item));
    assert(!item_entry.quantity && !select_online_command(&pose, battle, work));
    online_guest_accepted_turn = (OnlineBattleAck){0};
    online_guest_ack_check_at = 0;
    original_online_move_point = NULL; original_online_ground_cursor = NULL; ground_test_action = NULL;
    ZeroMemory(&online_move_context, sizeof(online_move_context));
    DeleteFileW(path);
    assert(get_adjacent_path(L"reverie_online_command_in.bin", path)); DeleteFileW(path);
    online_host_actions = online_combat_input = online_reliable_commands = online_command_hooks_installed = FALSE;
    online_guest_active_encounter = online_encounter_token = online_room_scope = online_scene = 0;
    timed_battle = timed_actor = NULL; online_guest_tick_battle = online_guest_command_battle = NULL;
    online_target_picker = (OnlineTargetPicker){0}; guest_turn = (GuestTurn){0};
    online_applied_resources = (OnlineAppliedResources){0}; online_last_command_pose = (OnlinePose){0};
    online_host_menu = (OnlineCommandMenu){0};
    original_online_attack_record = NULL; original_online_attack_lookup = NULL; original_online_command_commit = NULL;
}
static void test_committed_move_replay(void) {
    unsigned char battle[0x8200] = {0}, work[0x500] = {0}, character[0xa00] = {0}, queue[0x90] = {0};
    void *character_pointer = character;
    void *queue_pointer = queue;
    CopyMemory(work + 0x4f8, &queue_pointer, sizeof(queue_pointer));
    const WORD fighter = 61;
    const DWORD menu = 21;
    CopyMemory(work + REVERIE_CURRENT_ACTOR_OFFSET, &character_pointer, sizeof(character_pointer));
    CopyMemory(character + REVERIE_CHARACTER_ID_OFFSET, &fighter, sizeof(fighter));
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &menu, sizeof(menu));
    online_guest_actions = online_combat_input = online_reliable_commands = TRUE;
    online_room_scope = 99;
    online_scene = 27;
    online_local_actor = 32;
    online_peer_actor = 29;
    online_guest_active_encounter = 0x107d1;
    guest_turn = (GuestTurn){.battle = battle, .actor = work, .encounter = 0x107d1, .armed_turn = 13, .scope = online_room_scope};
    online_applied_resources = (OnlineAppliedResources){battle, 27, 0x107d1, 13, 1};
    OnlineBattleCommit commit = {.scope = 99, .pose = {.scene = 27, .actor = 29, .peer = 32,
        .encounter = 0x107d1, .battle_flags = ONLINE_BATTLE | ONLINE_CLOCK,
        .battle_turn = 13, .battle_fighter = 61, .time = online_time()}};
    encode_online_pad(&commit.pose, &(XINPUT_GAMEPAD){0}, 21, 34);
    set_online_pad_revision(&commit.pose, 1);
    CopyMemory(commit.pose.magic, online_move_pad_magic, 8);
    commit.pose.orientation[0] = 120.5f;
    commit.pose.orientation[2] = -250.25f;
    commit.pose.position[3] = 1;
    WCHAR path[MAX_PATH];
    assert(get_adjacent_path(online_command_ack_names[0], path));
    DeleteFileW(path);
    assert(write_online_frame(L"reverie_online_command_in.bin", L"reverie_online_command_in.tmp", &commit, sizeof(commit)));
    OnlinePose pose;
    assert(select_online_command(&pose, battle, work));
    DWORD state = REVERIE_BATTLE_MAIN_MENU;
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state));
    battle[REVERIE_BATTLE_INPUT_FLAGS_OFFSET] = 0x80;
    assert(!stage_online_committed_move(battle, work));
    battle[REVERIE_BATTLE_INPUT_FLAGS_OFFSET] = 0;
    assert(stage_online_committed_move(battle, work));
    CopyMemory(&state, battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, sizeof(state));
    assert(state == 20);
    route_online_pad(NULL);
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &menu, sizeof(menu));
    online_move_waiting_battle = battle;
    assert(!battle_command_with_timeout(battle, 2, 1, 1));
    online_move_waiting_battle = NULL;
    assert(battle_command_with_timeout(battle, 2, 1, 1));
    original_online_command_commit = test_move_commit;
    online_guest_tick_battle = battle;
    move_commit_calls = 0;
    online_command_commit_hook(queue);
    assert(move_commit_calls == 1);
    OnlineBattleAck ack;
    assert(read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &commit));
    assert(!select_online_command(&pose, battle, work));
    assert(DeleteFileW(path));
    assert(!select_online_command(&pose, battle, work) && move_commit_calls == 1);
    maintain_online_guest_ack(online_guest_ack_check_at);
    assert(read_online_record(online_command_ack_names[0], &ack, sizeof(ack)) && online_command_ack_matches(&ack, &commit));
    online_pending_command = commit;
    online_encounter_token = commit.pose.encounter;
    online_command_pending_slots = 1;
    assert(online_commands_acknowledged());
    assert(!online_command_pending_slots);
    DeleteFileW(path);
    online_guest_actions = FALSE;
    online_host_actions = TRUE;
    online_command_pending_slots = 1;
    online_battle_readiness = (OnlineBattleReadiness){.participants = 1, .deadline = GetTickCount64() + 4000};
    const DWORD main_menu = REVERIE_BATTLE_MAIN_MENU;
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &main_menu, sizeof(main_menu));
    assert(battle_turn_timed_out(battle, work) == 2);
    assert(turn_input_locked_at && online_command_pending_slots);
    timed_battle = timed_actor = NULL;
    turn_input_locked_at = 0;
    online_battle_readiness = (OnlineBattleReadiness){0};
    online_command_pending_slots = 0;
    online_host_actions = FALSE;
    assert(get_adjacent_path(L"reverie_online_command_in.bin", path));
    DeleteFileW(path);
    online_guest_actions = online_combat_input = online_reliable_commands = FALSE;
    online_guest_command_battle = NULL;
    online_guest_active_encounter = online_room_scope = online_scene = online_encounter_token = 0;
    guest_turn = (GuestTurn){0};
    online_applied_resources = (OnlineAppliedResources){0};
    original_online_command_commit = NULL;
    online_guest_tick_battle = NULL;
}
static BYTE test_move_proposal(void *cursor, void *actor, float *point, float delta) {
    (void)cursor; (void)actor; (void)delta;
    point[0] += 10.0f;
    return TRUE;
}
static void test_move_synchronization(void) {
    unsigned char actor[0x500] = {0}, action[0xe0] = {0};
    void *action_pointer = action, *owner = actor;
    CopyMemory(actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &action_pointer, sizeof(action_pointer));
    CopyMemory(action + 0xb8, &owner, sizeof(owner));
    const float destination[4] = {120.5f, -250.25f, 998.0f, 1.0f};
    CopyMemory(action + 0xd0, destination, sizeof(destination));
    OnlinePose pose = {.time = online_time()};
    encode_online_pad(&pose, &(XINPUT_GAMEPAD){0}, 21, 34);
    set_online_pad_revision(&pose, 2);
    publish_online_move_point(&pose, actor, 21);
    assert(online_move_pose(&pose) && online_pad_revision(&pose) == 2 && !decode_online_target(&pose));
    assert(valid_online_pose(&pose) && pose.orientation[1] == destination[1]);
    float point[4] = {0};
    assert(read_online_move_point(actor, point) && online_move_points_match(point, destination));
    owner = NULL;
    CopyMemory(action + 0xb8, &owner, sizeof(owner));
    assert(!read_online_move_point(actor, point));
    original_online_move_point = test_move_proposal;
    online_move_context.cursor = action;
    online_move_context.actor = actor;
    online_move_context.active = online_move_context.valid = TRUE;
    CopyMemory(online_move_context.point, destination, sizeof(destination));
    ZeroMemory(point, sizeof(point));
    assert(online_move_point_hook(action, actor, point, 0.016f));
    assert(online_move_points_match(point, destination));
    assert(!online_move_point_hook(action, actor, point, 0.016f));
    assert(online_move_points_match(point, destination));
    online_move_context.valid = FALSE;
    assert(!online_move_point_hook(action, actor, point, 0.016f));
    assert(online_move_points_match(point, destination));
    online_move_context.active = FALSE;
    assert(online_move_point_hook(action, actor, point, 0.016f));
    assert(point[0] == destination[0] + 10);
    original_online_move_point = NULL;
    ZeroMemory(&online_move_context, sizeof(online_move_context));
    unsigned char battle[0x8200] = {0};
    const DWORD menu = 21;
    CopyMemory(battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &menu, sizeof(menu));
    const BOOL was_guest = online_guest_actions, was_combat = online_combat_input;
    const DWORD was_encounter = online_guest_active_encounter;
    online_guest_actions = online_combat_input = TRUE;
    online_guest_active_encounter = 0x107d1;
    online_move_waiting_battle = battle;
    assert(!battle_command_with_timeout(battle, 2, 1, 1));
    online_move_waiting_battle = NULL;
    online_guest_actions = was_guest;
    online_combat_input = was_combat;
    online_guest_active_encounter = was_encounter;
}
typedef struct TestInventoryEntry { WORD id, reserved; DWORD quantity; ULONGLONG extra; } TestInventoryEntry;
typedef struct TestInventory { DWORD count, reserved; TestInventoryEntry *entries; } TestInventory;
static unsigned inventory_writes;
static void *blocked_grant_inventory;
static DWORD test_grant_item(void *owner, WORD id, DWORD amount, void *inventory,
                             BYTE preview, BYTE notify, BYTE option) {
    TestInventory *items = inventory;
    assert(!owner && !preview && !notify && !option && items->entries[0].id == id);
    ++inventory_writes;
    if (inventory == blocked_grant_inventory) return 0;
    items->entries[0].quantity += amount;
    if (items->entries[0].quantity > 9) items->entries[0].quantity = 9;
    return amount;
}
static void test_remove_item(void *owner, WORD id, DWORD amount, void *inventory, BYTE cleanup) {
    TestInventory *items = inventory;
    assert(!owner && cleanup && items->entries[0].id == id && items->entries[0].quantity >= amount);
    ++inventory_writes;
    items->entries[0].quantity -= amount;
}
static void *factory_test_node, *factory_test_container, *factory_test_fighter;
static const void *factory_test_descriptors[3];
static BYTE factory_test_role;
static unsigned factory_test_calls;
static void *test_at_factory(void *container, const void *first, const void *second, const void *third, void *fighter, BYTE role) {
    assert(container == factory_test_container && fighter == factory_test_fighter && role == factory_test_role);
    assert(first == factory_test_descriptors[0] && second == factory_test_descriptors[1] && third == factory_test_descriptors[2]);
    ++factory_test_calls;
    return factory_test_node;
}
static void test_at_factory_capture(void) {
    unsigned char battle[0x8200] = {0}, manager[0x400] = {0}, fighter[0x500] = {0}, model[0xa00] = {0}, node[0x370] = {0};
    BYTE descriptors[3][24] = {{1},{2},{3}}, container[1];
    void *p = battle; CopyMemory(fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &p, sizeof(p));
    p = model; CopyMemory(fighter + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
    const WORD id = 61; CopyMemory(model + REVERIE_CHARACTER_ID_OFFSET, &id, 2);
    p = manager; CopyMemory(battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &p, sizeof(p));
    p = container; CopyMemory(manager + 0x330, &p, sizeof(p));
    p = fighter; CopyMemory(node + 0x348, &p, sizeof(p));
    online_reliable_commands = online_guest_actions = TRUE; online_host_actions = FALSE;
    online_room_scope = 99; online_scene = 27; online_guest_active_encounter = 0x107d1;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
    factory_test_node = node; factory_test_container = container; factory_test_fighter = fighter;
    factory_test_descriptors[0] = descriptors[0]; factory_test_descriptors[1] = NULL; factory_test_descriptors[2] = descriptors[2];
    factory_test_role = 0; factory_test_calls = 0; original_online_at_factory = test_at_factory;
    assert(online_at_factory_hook(container, descriptors[0], NULL, descriptors[2], fighter, 0) == node);
    assert(factory_test_calls == 1 && online_at_factory_cache[0].roles == 1 && online_at_factory_cache[0].present[0] == 5);
    descriptors[0][0] = 9;
    assert(online_at_factory_cache[0].descriptors[0][0][0] == 1); /* owned copy */
    const DWORD role = 1; CopyMemory(node + 0x368, &role, 4);
    assert(remember_online_at_factory(container, descriptors[0], descriptors[1], descriptors[2], fighter, 1, node));
    assert(online_at_factory_cache[0].roles == 3 && online_at_factory_cache[0].present[1] == 7);
    assert(!remember_online_at_factory(container, descriptors[0], NULL, NULL, fighter, 0, node)); /* wrong native role */
    ++online_room_scope;
    assert(remember_online_at_factory(container, descriptors[0], NULL, NULL, fighter, 1, node));
    assert(online_at_factory_cache[0].scope == 100 && online_at_factory_cache[0].roles == 2);
    online_guest_active_encounter = 0;
    assert(remember_online_at_factory(container, descriptors[0], NULL, NULL, fighter, 1, node));
    assert(!online_at_factory_cache[0].encounter && !online_at_factory_cache[0].pair_captured);
    factory_test_role = 255;
    assert(online_at_factory_hook(container, descriptors[0], NULL, descriptors[2], fighter, 255) == node && factory_test_calls == 2);
    /* Registration finishes outside the factory: capture only a complete,
       uniquely linked pair after its sequence IDs have been assigned. */
    unsigned char second_node[0x370] = {0}, pair[0x40] = {0}, other_node[0x370] = {0};
    void *links[] = {pair, pair};
    p = fighter; CopyMemory(second_node + 0x348, &p, sizeof(p));
    CopyMemory(pair + 0x28, &p, sizeof(p));
    p = node; CopyMemory(pair + 0x30, &p, sizeof(p));
    p = second_node; CopyMemory(pair + 0x38, &p, sizeof(p));
    p = links; CopyMemory(manager + 0x340, &p, sizeof(p));
    DWORD value = 1; CopyMemory(manager + 0x338, &value, 4);
    CopyMemory(second_node + 0x368, &value, 4);
    value = 0; CopyMemory(node + 0x368, &value, 4);
    value = 5; CopyMemory(node + 0x358, &value, 4);
    value = 6; CopyMemory(second_node + 0x358, &value, 4);
    value = 7; CopyMemory(manager + 0x378, &value, 4);
    online_guest_active_encounter = 0x107d1;
    assert(remember_online_at_factory(container, descriptors[0], NULL, NULL, fighter, 0, node));
    assert(remember_online_at_factory(container, descriptors[0], NULL, NULL, fighter, 1, second_node));
    OnlineAtQueue full = {.manager = manager, .count = 2,
        .records = {{.node = node, .fighter = fighter, .flags = 0},
                    {.node = second_node, .fighter = fighter, .flags = 1}}};
    OnlineAtFactoryCache *entry = &online_at_factory_cache[0];
    capture_online_at_pair_links(battle, &full);
    assert(entry->pair_captured && entry->pair_link == pair && entry->sequence[0] == 5 && entry->sequence[1] == 6);
    /* A later disappearance preserves history, without certifying a repair. */
    full.count = 1; capture_online_at_pair_links(battle, &full);
    assert(entry->pair_captured && entry->nodes[1] == second_node && entry->sequence[1] == 6);
    full.count = 2;
    assert(remember_online_at_factory(container, descriptors[0], NULL, NULL, fighter, 1, second_node));
    assert(!entry->pair_captured); /* a new registration invalidates finalization */
    const DWORD invalid_ids[] = {0xffffffffu, 5, 7};
    for (unsigned i = 0; i < ARRAYSIZE(invalid_ids); ++i) {
        CopyMemory(second_node + 0x358, &invalid_ids[i], 4);
        capture_online_at_pair_links(battle, &full);
        assert(!entry->pair_captured);
    }
    value = 6; CopyMemory(second_node + 0x358, &value, 4);
    p = node; CopyMemory(pair + 0x38, &p, sizeof(p));
    capture_online_at_pair_links(battle, &full); assert(!entry->pair_captured);
    p = second_node; CopyMemory(pair + 0x38, &p, sizeof(p));
    value = 2; CopyMemory(manager + 0x338, &value, 4);
    capture_online_at_pair_links(battle, &full); assert(!entry->pair_captured); /* duplicate owner */
    value = 1; CopyMemory(manager + 0x338, &value, 4);
    full.records[2] = (OnlineAtRecord){.node = other_node}; full.count = 3;
    value = 5; CopyMemory(other_node + 0x358, &value, 4);
    capture_online_at_pair_links(battle, &full); assert(!entry->pair_captured); /* ID collision */
    full.count = 2;
    ++online_room_scope;
    capture_online_at_pair_links(battle, &full); assert(!entry->pair_captured);
    --online_room_scope;
    full.count = 65;
    capture_online_at_pair_links(battle, &full); assert(!entry->pair_captured);
    full.count = 2;
    WORD changed_id = 62; CopyMemory(model + REVERIE_CHARACTER_ID_OFFSET, &changed_id, 2);
    capture_online_at_pair_links(battle, &full); assert(!entry->pair_captured); /* reused fighter address */
    CopyMemory(model + REVERIE_CHARACTER_ID_OFFSET, &id, 2);
    ++online_guest_active_encounter;
    capture_online_at_pair_links(battle, &full); assert(!entry->pair_captured);
    --online_guest_active_encounter;
    capture_online_at_pair_links(battle, &full); assert(entry->pair_captured);
    original_online_at_factory = NULL;
    online_reliable_commands = online_guest_actions = FALSE; online_room_scope = online_scene = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

typedef struct AtRepairFixture {
    unsigned char battle[0x8200], manager[0x400], container[0x400];
    unsigned char fighter[0x500], model[0xa00], nodes[3][0x370], pair[0x40];
    BYTE descriptors[2][3][24];
    void *links[2], *entries[64];
    OnlineAtSnapshot desired;
    unsigned role, calls, failure;
} AtRepairFixture;
static AtRepairFixture *at_repair_fixture;

static void *test_repair_at_factory(void *container, const void *first, const void *second, const void *third,
                                    void *fighter, BYTE role) {
    AtRepairFixture *f = at_repair_fixture;
    assert(container == f->container && fighter == f->fighter && role == f->role);
    assert(first && !memcmp(first, f->descriptors[role][0], 24));
    assert(second && !memcmp(second, f->descriptors[role][1], 24));
    assert(!third);
    ++f->calls;
    if (f->failure == 1) return NULL;
    void *p = fighter; CopyMemory(f->nodes[2] + 0x348, &p, sizeof(p));
    p = container; CopyMemory(f->nodes[2] + 0x308, &p, sizeof(p));
    DWORD flags = f->failure == 2 ? 2 : role; CopyMemory(f->nodes[2] + 0x368, &flags, 4);
    f->entries[1] = f->nodes[2];
    DWORD count = f->failure == 3 ? 1 : 2; CopyMemory(f->container + 0x330, &count, 4);
    if (f->failure == 4) { DWORD sequence = 4; CopyMemory(f->nodes[role ^ 1] + 0x358, &sequence, 4); }
    return f->nodes[2];
}

static void setup_at_repair_capture(AtRepairFixture *f, unsigned role, unsigned early_binding) {
    ZeroMemory(f, sizeof(*f)); f->role = role;
    at_repair_fixture = f;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = TRUE; online_host_actions = FALSE;
    online_room_scope = 781; online_scene = 29;
    online_guest_active_encounter = early_binding ? 0 : 0x13457;
    original_online_at_factory = test_repair_at_factory;
    void *p = f->manager; CopyMemory(f->battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &p, sizeof(p));
    p = (unsigned char *)GetModuleHandleW(NULL) + REVERIE_BATTLE_AT_MANAGER_VTABLE_RVA;
    CopyMemory(f->manager, &p, sizeof(p));
    p = f->container; CopyMemory(f->manager + 0x330, &p, sizeof(p));
    p = f->entries; CopyMemory(f->container + 0x338, &p, sizeof(p));
    p = f->links; CopyMemory(f->manager + 0x340, &p, sizeof(p));
    DWORD count = 1; CopyMemory(f->manager + 0x338, &count, 4);
    count = 7; CopyMemory(f->manager + 0x378, &count, 4);
    p = f->battle; CopyMemory(f->fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &p, sizeof(p));
    p = f->model; CopyMemory(f->fighter + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
    WORD id = 61; CopyMemory(f->model + REVERIE_CHARACTER_ID_OFFSET, &id, 2);
    p = f->fighter; CopyMemory(f->pair + 0x28, &p, sizeof(p));
    f->links[0] = f->pair;
    for (unsigned r = 0; r < 2; ++r) {
        p = f->fighter; CopyMemory(f->nodes[r] + 0x348, &p, sizeof(p));
        p = f->nodes[r]; CopyMemory(f->pair + 0x30 + r * sizeof(void *), &p, sizeof(p));
        const DWORD sequence = 5 + r; CopyMemory(f->nodes[r] + 0x358, &sequence, 4);
        CopyMemory(f->nodes[r] + 0x368, &r, 4);
        const int times[] = {99, -1}; CopyMemory(f->nodes[r] + 0x35c, times, sizeof(times));
        f->entries[r] = f->nodes[r];
        f->descriptors[r][0][0] = (BYTE)(10 + r); f->descriptors[r][1][0] = (BYTE)(20 + r);
        assert(remember_online_at_factory(f->container, f->descriptors[r][0], f->descriptors[r][1], NULL,
                                          f->fighter, (BYTE)r, f->nodes[r]));
        if (!r && early_binding == 2) online_guest_active_encounter = 0x13457;
    }
    count = 2; CopyMemory(f->container + 0x330, &count, 4);
    OnlineAtQueue queue;
    if (early_binding) {
        assert(!online_at_factory_cache[0].encounter && online_at_factory_cache[0].roles == 3);
        assert(!online_at_factory_cache[0].pair_captured);
        assert(read_online_at_queue_all(f->battle, &queue));
        if (early_binding == 1) {
            capture_online_at_pair_links(f->battle, &queue);
            assert(!online_at_factory_cache[0].encounter && !online_at_factory_cache[0].pair_captured);
        }
        /* A wrong context or unfinished sequence must not promote a pending pair. */
        online_guest_active_encounter = 0x13457;
        ++online_scene; capture_online_at_pair_links(f->battle, &queue); --online_scene;
        assert(!online_at_factory_cache[0].encounter);
        DWORD unassigned = 0xffffffffu; CopyMemory(f->nodes[1] + 0x358, &unassigned, 4);
        capture_online_at_pair_links(f->battle, &queue);
        assert(!online_at_factory_cache[0].encounter);
        unassigned = 6; CopyMemory(f->nodes[1] + 0x358, &unassigned, 4);
    }
    assert(read_online_at_queue_all(f->battle, &queue) && capture_online_at_snapshot(f->battle, &queue, &f->desired));
    assert(online_at_factory_cache[0].pair_captured && online_at_factory_cache[0].encounter == 0x13457);
    f->desired.rows[0].delay = 30; f->desired.rows[1].delay = 10;
    /* Simulate disappearance without reading the historical role again. */
    f->entries[0] = f->nodes[role ^ 1]; f->entries[1] = NULL;
    count = 1; CopyMemory(f->container + 0x330, &count, 4);
    ZeroMemory(f->nodes[role], sizeof(f->nodes[role]));
}

static void setup_at_repair(AtRepairFixture *f, unsigned role) {
    setup_at_repair_capture(f, role, 0);
}

static void test_pending_at_cache_lifetime(void) {
    AtRepairFixture f;
    setup_at_repair_capture(&f, 1, 1);
    online_guest_active_encounter = 0;
    assert(remember_online_at_factory(f.container, f.descriptors[0][0], f.descriptors[0][1], NULL,
                                      f.fighter, 0, f.nodes[0]));
    OnlineAtFactoryCache *pending = &online_at_factory_cache[0];
    assert(pending->roles == 1 && !pending->encounter && !pending->nodes[1] && !pending->pair_captured);
    unsigned char other_fighter[0x500] = {0}, other_model[0xa00] = {0}, other_node[0x370] = {0};
    void *p = f.battle; CopyMemory(other_fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &p, sizeof(p));
    p = other_model; CopyMemory(other_fighter + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
    WORD id = 62; CopyMemory(other_model + REVERIE_CHARACTER_ID_OFFSET, &id, 2);
    p = other_fighter; CopyMemory(other_node + 0x348, &p, sizeof(p));
    online_guest_active_encounter = 0x13457;
    assert(remember_online_at_factory(f.container, f.descriptors[0][0], NULL, NULL, other_fighter, 0, other_node));
    assert(pending->fighter == f.fighter && pending->roles == 1 && !pending->encounter);
    assert(online_at_factory_cache[1].fighter == other_fighter); /* never evict a pending peer */
    p = f.fighter; CopyMemory(f.nodes[1] + 0x348, &p, sizeof(p));
    DWORD value = 1; CopyMemory(f.nodes[1] + 0x368, &value, 4);
    value = 6; CopyMemory(f.nodes[1] + 0x358, &value, 4);
    assert(remember_online_at_factory(f.container, f.descriptors[1][0], f.descriptors[1][1], NULL,
                                      f.fighter, 1, f.nodes[1]));
    assert(pending->roles == 3 && !pending->encounter); /* binding between native calls */
    f.entries[0] = f.nodes[0]; f.entries[1] = f.nodes[1];
    value = 2; CopyMemory(f.container + 0x330, &value, 4);
    OnlineAtQueue queue;
    assert(read_online_at_queue_all(f.battle, &queue));
    capture_online_at_pair_links(f.battle, &queue);
    assert(pending->pair_captured && pending->encounter == 0x13457);
    assert(remember_online_at_factory(f.container, f.descriptors[0][0], NULL, NULL, f.fighter, 0, f.nodes[0]));
    assert(pending->roles == 1 && !pending->nodes[1] && !pending->pair_captured); /* fresh registration at same addresses */
    const DWORD old_host_token = online_encounter_token;
    online_guest_actions = FALSE; online_host_actions = TRUE; online_encounter_token = 0;
    assert(remember_online_at_factory(f.container, f.descriptors[0][0], NULL, NULL, f.fighter, 0, f.nodes[0]));
    assert(remember_online_at_factory(f.container, f.descriptors[1][0], NULL, NULL, f.fighter, 1, f.nodes[1]));
    assert(!pending->encounter && !pending->pair_captured);
    online_encounter_token = 0x25678;
    capture_online_at_pair_links(f.battle, &queue);
    assert(pending->encounter == online_encounter_token && pending->pair_captured);
    online_encounter_token = old_host_token;
    original_online_at_factory = NULL;
    online_reliable_commands = online_guest_actions = online_host_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

static void test_missing_at_repair(void) {
    AtRepairFixture f;
    for (unsigned binding = 1; binding <= 2; ++binding) for (unsigned role = 0; role < 2; ++role) {
        setup_at_repair_capture(&f, role, binding);
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 1);
    }
    for (unsigned role = 0; role < 2; ++role) {
        setup_at_repair(&f, role);
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 1);
        void *node;
        assert(read_pointer(f.pair + 0x30 + role * sizeof(void *), &node) && node == f.nodes[2]);
        DWORD sequence, counter;
        assert(read_process_memory(f.nodes[2] + 0x358, &sequence, 4) && sequence == 5 + role);
        assert(read_process_memory(f.manager + 0x378, &counter, 4) && counter == 7);
        int delay;
        assert(read_process_memory(f.nodes[role ^ 1] + 0x35c, &delay, 4) && delay == (role ? 30 : 10));
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 1); /* retry is idempotent */
    }
    for (unsigned invalid = 0; invalid < 10; ++invalid) {
        setup_at_repair(&f, 1);
        DWORD value;
        switch (invalid) {
        case 0: ++online_room_scope; break;
        case 1: f.desired.rows[1].flags = 3; break; /* special/locked role */
        case 2: value = 6; CopyMemory(f.nodes[0] + 0x358, &value, 4); break; /* missing ID reused */
        case 3: f.links[1] = f.pair; value = 2; CopyMemory(f.manager + 0x338, &value, 4); break;
        case 4: { void *p = NULL; CopyMemory(f.pair + 0x38, &p, sizeof(p)); break; }
        case 5: online_at_factory_cache[0].pair_captured = FALSE; break;
        case 6: { WORD id = 62; CopyMemory(f.model + REVERIE_CHARACTER_ID_OFFSET, &id, 2); break; }
        case 7: online_host_actions = TRUE; break;
        case 8: online_reliable_commands = FALSE; break;
        case 9: online_at_factory_cache[0].present[1] = 0; break;
        }
        assert(!apply_online_full_at(f.battle, &f.desired) && !f.calls);
    }
    for (unsigned failure = 1; failure <= 4; ++failure) {
        setup_at_repair(&f, 1); f.failure = failure;
        assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 1);
        assert(online_at_repair_faulted(f.battle));
        assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 1); /* never allocate twice */
        ++online_guest_active_encounter;
        assert(!online_at_repair_faulted(f.battle));
    }
    original_online_at_factory = NULL;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

typedef struct MultiAtMember {
    unsigned char fighter[0x500], model[0xa00], nodes[4][0x370], pair[0x40];
    BYTE descriptors[2][24];
    DWORD role, missing_mask;
} MultiAtMember;
typedef struct MultiAtFixture {
    unsigned char battle[0x8200], manager[0x400], container[0x400];
    MultiAtMember members[32];
    void *links[32], *entries[64], *roster[32];
    OnlineAtSnapshot desired;
    DWORD count, calls, fail_call;
    BOOL recycle;
} MultiAtFixture;
static MultiAtFixture *multi_at_fixture;

static void *test_multi_at_factory(void *container, const void *first, const void *second, const void *third,
                                  void *fighter, BYTE role) {
    MultiAtFixture *f = multi_at_fixture;
    DWORD index = 0;
    while (index < f->count && fighter != f->members[index].fighter) ++index;
    assert(index < f->count && container == f->container && !second && !third);
    MultiAtMember *m = &f->members[index];
    assert(role < 2 && (m->missing_mask & (1u << role)) && first && !memcmp(first, m->descriptors[role], 24));
    ++f->calls;
    if (f->calls == f->fail_call) return NULL;
    unsigned char *created = f->recycle ? m->nodes[role ^ 1] : m->nodes[2 + role];
    void *p = fighter; CopyMemory(created + 0x348, &p, sizeof(p));
    p = container; CopyMemory(created + 0x308, &p, sizeof(p));
    DWORD value = role; CopyMemory(created + 0x368, &value, 4);
    CopyMemory(&value, f->container + 0x330, 4);
    p = f->entries; CopyMemory(f->container + 0x338, &p, sizeof(p)); /* model allocation of an empty vector */
    assert(value < 64); f->entries[value++] = created;
    CopyMemory(f->container + 0x330, &value, 4);
    return created;
}

static void setup_multi_at_state(MultiAtFixture *f, DWORD count, BOOL keep_full) {
    ZeroMemory(f, sizeof(*f)); f->count = count; multi_at_fixture = f;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = TRUE; online_host_actions = FALSE;
    online_room_scope = 791; online_scene = 29; online_guest_active_encounter = 0;
    original_online_at_factory = test_multi_at_factory;
    void *p = f->manager; CopyMemory(f->battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &p, sizeof(p));
    p = (unsigned char *)GetModuleHandleW(NULL) + REVERIE_BATTLE_AT_MANAGER_VTABLE_RVA;
    CopyMemory(f->manager, &p, sizeof(p));
    p = f->container; CopyMemory(f->manager + 0x330, &p, sizeof(p));
    p = f->entries; CopyMemory(f->container + 0x338, &p, sizeof(p));
    p = f->links; CopyMemory(f->manager + 0x340, &p, sizeof(p));
    CopyMemory(f->manager + 0x338, &count, 4);
    p = f->roster; CopyMemory(f->battle + REVERIE_BATTLE_ENTRIES_OFFSET, &p, sizeof(p));
    CopyMemory(f->battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, 4);
    DWORD value = 2 * count; CopyMemory(f->manager + 0x378, &value, 4);
    CopyMemory(f->container + 0x330, &value, 4);
    for (DWORD i = 0; i < count; ++i) {
        MultiAtMember *m = &f->members[i]; m->role = i & 1; m->missing_mask = 1u << m->role;
        f->roster[i] = m->fighter; f->links[i] = m->pair;
        p = f->battle; CopyMemory(m->fighter + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &p, sizeof(p));
        p = m->model; CopyMemory(m->fighter + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
        const WORD id = i & 1 ? 200 : (WORD)(61 + i); /* identical enemies still have distinct roster keys */
        CopyMemory(m->model + REVERIE_CHARACTER_ID_OFFSET, &id, 2);
        value = i & 1; CopyMemory(m->fighter + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &value, 4);
        p = m->fighter; CopyMemory(m->pair + 0x28, &p, sizeof(p));
        for (DWORD role = 0; role < 2; ++role) {
            p = m->fighter; CopyMemory(m->nodes[role] + 0x348, &p, sizeof(p));
            p = m->nodes[role]; CopyMemory(m->pair + 0x30 + role * sizeof(void *), &p, sizeof(p));
            value = 2 * i + role; CopyMemory(m->nodes[role] + 0x358, &value, 4);
            CopyMemory(m->nodes[role] + 0x368, &role, 4);
            const int times[] = {99, -1}; CopyMemory(m->nodes[role] + 0x35c, times, sizeof(times));
            f->entries[2 * i + role] = m->nodes[role];
            m->descriptors[role][0] = (BYTE)(30 + 2 * i + role);
            assert(remember_online_at_factory(f->container, m->descriptors[role], NULL, NULL, m->fighter,
                                              (BYTE)role, m->nodes[role]));
        }
    }
    online_guest_active_encounter = 0x34567;
    OnlineAtQueue queue;
    assert(read_online_at_queue_all(f->battle, &queue) && capture_online_at_snapshot(f->battle, &queue, &f->desired));
    for (DWORD i = 0; i < count; ++i) {
        MultiAtMember *m = &f->members[i];
        assert(online_at_factory_cache[i].pair_captured);
        f->desired.rows[2 * i].delay = (int)(10 + 2 * i);
        f->desired.rows[2 * i + 1].delay = (int)(11 + 2 * i);
        if (!keep_full) {
            f->entries[i] = m->nodes[m->role ^ 1];
            ZeroMemory(m->nodes[m->role], sizeof(m->nodes[m->role]));
        }
    }
    const DWORD remaining = keep_full ? 2 * count : count;
    CopyMemory(f->container + 0x330, &remaining, 4);
}

static void setup_multi_at(MultiAtFixture *f, DWORD count) {
    setup_multi_at_state(f, count, FALSE);
}

static void test_multiple_missing_at(void) {
    MultiAtFixture f;
    const DWORD sizes[] = {4, 32};
    for (unsigned test = 0; test < ARRAYSIZE(sizes); ++test) {
        setup_multi_at(&f, sizes[test]);
        /* Host snapshot order need not match the local vector or creation order. */
        for (DWORD i = 0; i < f.desired.count / 2; ++i) {
            OnlineAtStateRow swap = f.desired.rows[i];
            f.desired.rows[i] = f.desired.rows[f.desired.count - 1 - i];
            f.desired.rows[f.desired.count - 1 - i] = swap;
        }
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == f.count);
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == f.count);
        for (DWORD i = 0; i < f.count; ++i) {
            MultiAtMember *m = &f.members[i];
            void *node; DWORD sequence;
            assert(read_pointer(m->pair + 0x30 + m->role * sizeof(void *), &node) && node == m->nodes[2 + m->role]);
            assert(read_process_memory(m->nodes[2 + m->role] + 0x358, &sequence, 4) && sequence == 2 * i + m->role);
        }
    }
    for (unsigned invalid = 0; invalid < 3; ++invalid) {
        setup_multi_at(&f, 4);
        if (invalid == 0) f.desired.rows[7].flags = 3;
        if (invalid == 1) online_at_factory_cache[3].sequence[1] = online_at_factory_cache[0].sequence[0];
        if (invalid == 2) f.links[3] = NULL;
        assert(!apply_online_full_at(f.battle, &f.desired) && !f.calls); /* preflight the last gap too */
    }
    setup_multi_at(&f, 4); f.fail_call = 2;
    assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 2);
    assert(online_at_repair_faulted(f.battle));
    assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 2);
    original_online_at_factory = NULL;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

static void test_both_missing_at_roles(void) {
    MultiAtFixture f;
    for (unsigned reverse = 0; reverse < 2; ++reverse) {
        setup_multi_at(&f, 4);
        /* Remove the final fighter's survivor too, keeping its verified UI pair. */
        f.members[3].missing_mask = 3;
        ZeroMemory(f.members[3].nodes[f.members[3].role ^ 1], sizeof(f.members[3].nodes[0]));
        DWORD count = 3; CopyMemory(f.container + 0x330, &count, 4);
        if (reverse) for (DWORD i = 0; i < f.desired.count / 2; ++i) {
            OnlineAtStateRow swap = f.desired.rows[i];
            f.desired.rows[i] = f.desired.rows[f.desired.count - 1 - i];
            f.desired.rows[f.desired.count - 1 - i] = swap;
        }
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 5);
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 5);
        for (unsigned role = 0; role < 2; ++role) {
            void *node; DWORD sequence;
            assert(read_pointer(f.members[3].pair + 0x30 + role * sizeof(void *), &node) && node == f.members[3].nodes[2 + role]);
            assert(read_process_memory((unsigned char *)node + 0x358, &sequence, 4) && sequence == 6 + role);
        }
        assert(online_at_factory_cache[3].pair_captured);
    }
    /* Largest supported nonempty-vector repair: 63 missing rows of 64. */
    setup_multi_at(&f, 32);
    for (DWORD i = 1; i < f.count; ++i) {
        f.members[i].missing_mask = 3;
        ZeroMemory(f.members[i].nodes[f.members[i].role ^ 1], sizeof(f.members[i].nodes[0]));
    }
    DWORD count = 1; CopyMemory(f.container + 0x330, &count, 4);
    assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 63);
    assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 63);
    setup_multi_at(&f, 4);
    f.members[3].missing_mask = 3;
    count = 3; CopyMemory(f.container + 0x330, &count, 4);
    f.fail_call = 5; /* second role of a fully missing pair */
    assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 5);
    assert(online_at_repair_faulted(f.battle));
    assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 5);
    original_online_at_factory = NULL;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

static void empty_multi_at(MultiAtFixture *f, BOOL null_storage) {
    for (DWORD i = 0; i < f->count; ++i) {
        f->members[i].missing_mask = 3;
        ZeroMemory(f->members[i].nodes[0], 2 * sizeof(f->members[i].nodes[0]));
    }
    DWORD count = 0; CopyMemory(f->container + 0x330, &count, 4);
    if (null_storage) { void *p = NULL; CopyMemory(f->container + 0x338, &p, sizeof(p)); }
}

static void test_empty_at_repair(void) {
    MultiAtFixture f;
    const DWORD sizes[] = {1, 32};
    for (unsigned size = 0; size < ARRAYSIZE(sizes); ++size) for (unsigned null_storage = 0; null_storage < 2; ++null_storage) {
        setup_multi_at(&f, sizes[size]); empty_multi_at(&f, null_storage);
        OnlineAtQueue queue;
        OnlineAtSnapshot local;
        assert(!read_online_at_queue_all(f.battle, &queue)); /* legacy callers still require a nonempty queue */
        assert(read_online_at_queue_state(f.battle, &queue, TRUE) && !queue.count && queue.manager == f.manager);
        assert(!capture_online_at_snapshot(f.battle, &queue, &local));
        assert(capture_online_at_snapshot_state(f.battle, &queue, &local, TRUE) && !local.count);
        assert(!valid_online_at_snapshot(&local)); /* empty host snapshots remain invalid on the wire */
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 2 * f.count);
        assert(apply_online_full_at(f.battle, &f.desired) && f.calls == 2 * f.count);
        assert(read_online_at_queue_all(f.battle, &queue) && queue.count == 2 * f.count);
        for (DWORD i = 0; i < f.count; ++i) assert(online_at_factory_cache[i].pair_captured);
    }
    for (unsigned invalid = 0; invalid < 5; ++invalid) {
        setup_multi_at(&f, 4); empty_multi_at(&f, TRUE);
        void *p = NULL; DWORD count;
        switch (invalid) {
        case 0: CopyMemory(f.manager, &p, sizeof(p)); break;
        case 1: CopyMemory(f.manager + 0x330, &p, sizeof(p)); break;
        case 2: count = 1; CopyMemory(f.container + 0x330, &count, 4); break; /* nonempty count with NULL storage */
        case 3: f.links[3] = NULL; break;
        case 4: online_at_factory_cache[3].pair_captured = FALSE; break;
        }
        assert(!apply_online_full_at(f.battle, &f.desired) && !f.calls);
    }
    setup_multi_at(&f, 4); empty_multi_at(&f, TRUE); f.fail_call = 1;
    assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 1);
    assert(!apply_online_full_at(f.battle, &f.desired) && f.calls == 1);
    original_online_at_factory = NULL;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

static unsigned empty_at_candidate_calls;
static BYTE test_empty_at_candidates(void *manager, OnlineAtCandidates *candidates, BYTE sort) {
    MultiAtFixture *f = multi_at_fixture;
    assert(manager == f->manager && sort);
    OnlineAtQueue queue;
    assert(read_online_at_queue_all(f->battle, &queue) && queue.count == f->desired.count);
    ++empty_at_candidate_calls;
    candidates->count = queue.count; candidates->nodes = (unsigned char **)f->entries;
    return 0x7d; /* preserve the native BYTE return */
}

static void test_empty_at_candidate_retry(void) {
    MultiAtFixture f;
    setup_multi_at(&f, 4); empty_multi_at(&f, TRUE);
    original_online_at_candidates = test_empty_at_candidates; empty_at_candidate_calls = 0;
    OnlineAtCandidates candidates = {0};
    assert(retry_online_empty_at_candidates(f.battle, f.manager, &candidates, 1, &f.desired, 0) == 0x7d);
    assert(f.calls == 8 && empty_at_candidate_calls == 1 && candidates.count == 8);
    assert(!retry_online_empty_at_candidates(f.battle, f.manager, &candidates, 1, &f.desired, 0));
    assert(f.calls == 8 && empty_at_candidate_calls == 1); /* nonempty no-eligible result is not replayed */
    setup_multi_at(&f, 4); empty_multi_at(&f, TRUE);
    assert(retry_online_empty_at_candidates(f.battle, f.manager, &candidates, 1, &f.desired, 0x7d) == 0x7d);
    assert(!retry_online_empty_at_candidates(f.battle, f.manager, &candidates, 0, &f.desired, 0));
    assert(!f.calls && empty_at_candidate_calls == 1);
    void *other = f.container;
    assert(!retry_online_empty_at_candidates(f.battle, other, &candidates, 1, &f.desired, 0) && !f.calls);
    f.fail_call = 1;
    assert(!retry_online_empty_at_candidates(f.battle, f.manager, &candidates, 1, &f.desired, 0));
    assert(f.calls == 1 && empty_at_candidate_calls == 1);
    assert(!retry_online_empty_at_candidates(f.battle, f.manager, &candidates, 1, &f.desired, 0));
    assert(f.calls == 1 && empty_at_candidate_calls == 1);
    original_online_at_factory = NULL; original_online_at_candidates = NULL;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

static OnlinePose setup_opening_at_candidate(MultiAtFixture *f) {
    setup_multi_at_state(f, 4, TRUE);
    /* Recreate the state after provisional factory capture but before any
       full-pair snapshot: opening exchange must supply the missing evidence. */
    for (DWORD i = 0; i < f->count; ++i) {
        OnlineAtFactoryCache *entry = &online_at_factory_cache[i];
        entry->encounter = 0; entry->pair_link = NULL; entry->pair_captured = FALSE;
        ZeroMemory(entry->sequence, sizeof(entry->sequence));
    }
    OnlineAtQueue opening;
    assert(read_online_opening_at_queue(f->battle, &opening) && opening.count == f->count);
    for (DWORD i = 0; i < f->count; ++i) {
        assert(!(opening.records[i].flags & 1));
        assert(online_at_factory_cache[i].pair_captured && online_at_factory_cache[i].encounter == online_guest_active_encounter);
    }
    empty_multi_at(f, TRUE);
    guest_turn = (GuestTurn){0};
    bind_online_guest_turn_context(f->battle, online_guest_active_encounter);
    online_guest_tick_battle = f->battle;
    online_opening_closed_encounter = online_guest_completed_encounter = 0;
    original_online_at_candidates = test_empty_at_candidates; empty_at_candidate_calls = 0;
    const DWORD phase[] = {REVERIE_BATTLE_ACTIVE_PHASE, REVERIE_BATTLE_SELECT_TURN_SUBPHASE};
    CopyMemory(f->battle + REVERIE_BATTLE_PHASE_OFFSET, phase, sizeof(phase));
    OnlinePose pose = {.scene = online_scene, .encounter = online_guest_active_encounter, .battle_turn = 42,
        .battle_flags = ONLINE_BATTLE | ONLINE_CLOCK | ONLINE_PAUSED};
    CopyMemory(pose.magic, online_pad_magic, sizeof(pose.magic));
    pose.orientation[3] = (float)REVERIE_BATTLE_MAIN_MENU;
    return pose;
}

static OnlinePose at_test_pose;
static OnlineBattleSnapshot at_test_snapshot;
static unsigned at_test_stage;
static BOOL read_at_test_pose(OnlinePose *out) {
    *out = at_test_pose;
    return at_test_stage > 0;
}
static BOOL read_at_test_snapshot(const OnlinePose *pose, OnlineBattleSnapshot *out) {
    assert(pose->battle_turn == 42);
    *out = at_test_snapshot;
    return at_test_stage > 1;
}
static BYTE keep_at_test_candidates(void *manager, OnlineAtCandidates *candidates, BYTE sort) {
    assert(manager == multi_at_fixture->manager && candidates->nodes && sort == 1);
    return 0x7d;
}
static DWORD test_decision_rolls[2];
static WORD test_algo_lookup(void *queue) {
    assert(queue);
    test_decision_rolls[0] = next_test_random();
    test_decision_rolls[1] = next_test_random();
    return (WORD)(0x8000u | (test_decision_rolls[0] & 0x7fffu));
}

static DWORD test_target_rolls[2];
static BYTE test_enemy_targets(void *queue, void *actor, void *descriptor, BYTE mode, BYTE check, BYTE extra) {
    assert(queue && actor && descriptor && mode == 0 && check == 1 && !extra);
    test_target_rolls[0] = next_test_random();
    test_target_rolls[1] = next_test_random();
    return 0xab;
}

static void test_enemy_rolls(void) {
    static MultiAtFixture f[4];
    DWORD expected[4][3] = {0}, decisions[4][2] = {0}, seed;
    DWORD target_draws[4][2] = {0};
    original_enemy_targets = test_enemy_targets;
    original_online_algo = test_algo_lookup;
    const OnlineBattleCommit saved_pending = online_pending_command;
    const OnlineBattleAck saved_ack = online_guest_accepted_turn;
    const unsigned char *saved_guest = online_guest_tick_battle;
    const DWORD saved_token = online_encounter_token;
    assert(battle_random_initialize());
    original_online_at_candidates = keep_at_test_candidates;
    online_random_hooks_installed = TRUE;
    original_online_hit_roll = test_native_hit_roll;
    original_online_damage_roll = test_native_damage_roll;
    for (unsigned peer = 0; peer < 4; ++peer) {
        MultiAtFixture *m = &f[peer];
        setup_multi_at_state(m, 4, TRUE);
        online_host_actions = !peer; online_guest_actions = !!peer;
        online_guest_tick_battle = NULL;
        online_random_tick_battle = m->battle;
        online_encounter_token = online_guest_active_encounter;
        online_pending_command = (OnlineBattleCommit){.scope = online_room_scope,
            .pose = {.encounter = online_encounter_token, .battle_turn = peer ? 77 : 42}};
        online_guest_accepted_turn = (OnlineBattleAck){online_room_scope, online_encounter_token, peer ? 42 : 88};
        test_native_random_counter = 100 + peer;
        unsigned char action[0xe0] = {0}, queue[0x90] = {0};
        WORD ability = 15000;
        void *ptr = &ability;
        CopyMemory(queue + 0x58, &ptr, sizeof(ptr));
        action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = 1;
        for (unsigned pass = 0; pass < 4; ++pass) {
            unsigned index = pass == 1 ? 3 : 1;
            unsigned char *actor = m->members[index].fighter, *target = m->members[0].fighter;
            if (pass == 3) {
                if (peer) ++online_guest_accepted_turn.turn;
                else ++online_pending_command.pose.battle_turn;
            }
            ptr = actor; CopyMemory(action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &ptr, sizeof(ptr));
            CopyMemory(queue + 0x50, &ptr, sizeof(ptr));
            ptr = action; CopyMemory(actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &ptr, sizeof(ptr));
            ptr = queue; CopyMemory(actor + 0x4f8, &ptr, sizeof(ptr));
            unsigned char *node = m->members[index].nodes[0];
            OnlineAtCandidates candidates = {1, &node};
            assert(online_at_candidates_hook(m->manager, &candidates, 1) == 0x7d);
            assert(online_enemy_rolls.active.turn == (pass == 2 ? 2 : 1));
            ptr = target; CopyMemory(m->manager + REVERIE_CURRENT_TURN_OFFSET, &ptr, sizeof(ptr));
            assert(!online_random_seed(action, actor, target, 1, NULL, &seed, NULL));
            const DWORD native = test_native_random_counter;
            online_algo_hook(queue);
            assert(test_native_random_counter == native + 2); /* not this enemy's turn */
            test_native_random_counter = native;
            ptr = actor; CopyMemory(m->manager + REVERIE_CURRENT_TURN_OFFSET, &ptr, sizeof(ptr));
            assert(online_enemy_targets_hook(queue, actor, &ability, 0, 1, 0) == 0xab);
            if (!peer) CopyMemory(target_draws[pass], test_target_rolls, sizeof(test_target_rolls));
            assert(!memcmp(target_draws[pass], test_target_rolls, sizeof(test_target_rolls)));
            const WORD selected = online_algo_hook(queue);
            assert(test_target_rolls[0] != test_decision_rolls[0]);
            assert(online_enemy_targets_hook(queue, actor, &ability, 0, 1, 0) == 0xab);
            assert(!memcmp(target_draws[pass], test_target_rolls, sizeof(test_target_rolls)));
            assert(selected == (WORD)(0x8000u | (test_decision_rolls[0] & 0x7fffu)));
            if (!peer) CopyMemory(decisions[pass], test_decision_rolls, sizeof(test_decision_rolls));
            assert(!memcmp(decisions[pass], test_decision_rolls, sizeof(test_decision_rolls)));
            for (unsigned j = 0; j < pass; ++j) assert(decisions[j][0] != decisions[pass][0]);
            BattleRandomScope outer = {0};
            assert(battle_random_enter(&outer, 411));
            assert(online_algo_hook(queue) == selected && outer.counter == 411);
            battle_random_leave(&outer);
            assert(!memcmp(decisions[pass], test_decision_rolls, sizeof(test_decision_rolls)));
            assert(test_native_random_counter == native);
            assert(online_random_seed(action, actor, target, 1, NULL, &seed, NULL));
            assert(!online_random_seed(action, target, target, 1, NULL, &seed, NULL));
            assert(!online_random_seed(action, actor, f[(peer + 1) % 4].members[0].fighter, 1, NULL, &seed, NULL));
            if (peer) {
                test_random_count = 0;
                online_damage_roll_hook(action, target, 0, 0, 1, 1, 0);
            }
            test_random_count = 0;
            online_damage_roll_hook(action, target, 100, 0, 1, 1, 0);
            assert(test_random_count == 3 && test_native_random_counter == 100 + peer);
            if (!peer) CopyMemory(expected[pass], test_random_values, sizeof(expected[pass]));
            assert(!memcmp(expected[pass], test_random_values, sizeof(expected[pass])));
            for (unsigned earlier = 0; earlier < pass; ++earlier) assert(expected[pass][0] != expected[earlier][0]);
            online_damage_roll_hook(action, target, 100, 0, 1, 1, 0);
            assert(test_random_values[0] != test_random_values[3] && test_random_values[1] == test_random_values[4]);
            node = m->members[index].nodes[1]; /* deferred role cannot inherit the last roll */
            assert(online_at_candidates_hook(m->manager, &candidates, 1) == 0x7d);
            assert(!online_random_seed(action, actor, target, 1, NULL, &seed, NULL));
        }
    }
    original_enemy_targets = NULL;
    original_online_algo = NULL;
    online_pending_command = saved_pending; online_guest_accepted_turn = saved_ack;
    online_guest_tick_battle = saved_guest; online_random_tick_battle = NULL;
    online_encounter_token = saved_token;
    original_online_at_candidates = NULL; original_online_at_factory = NULL;
    original_online_hit_roll = NULL; original_online_damage_roll = NULL;
    online_random_hooks_installed = online_host_actions = online_guest_actions = online_reliable_commands = FALSE;
    online_guest_active_encounter = online_room_scope = online_scene = 0;
    ZeroMemory(&online_enemy_rolls, sizeof(online_enemy_rolls));
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
}

static void test_delayed_at_frame(MultiAtFixture *f, OnlinePose pose, const OnlineBattleSnapshot *snapshot,
                                  OnlineAtCandidates *candidates) {
    const GuestTurn saved_turn = guest_turn;
    const DWORD phase[] = {REVERIE_BATTLE_ACTIVE_PHASE, REVERIE_BATTLE_SELECT_TURN_SUBPHASE};
    CopyMemory(f->battle + REVERIE_BATTLE_PHASE_OFFSET, phase, sizeof(phase));
    online_at_wait = (OnlineAtWait){0};
    at_test_snapshot = *snapshot;
    at_test_pose = pose;
    at_test_stage = 0;
    original_online_at_candidates = keep_at_test_candidates;
    assert(defer_online_at_tick(f->battle, 500, read_at_test_pose, read_at_test_snapshot));
    at_test_stage = 1;
    assert(defer_online_at_tick(f->battle, 535, read_at_test_pose, read_at_test_snapshot));
    assert(!online_at_frame.ready && !guest_turn.preferred_turn);
    at_test_stage = 2;
    assert(!defer_online_at_tick(f->battle, 570, read_at_test_pose, read_at_test_snapshot));
    assert(online_at_frame.ready);
    unsigned char *saved[4];
    CopyMemory(saved, candidates->nodes, sizeof(saved));
    assert(online_at_candidates_hook(f->manager, candidates, 1) == 0x7d);
    assert(!online_at_frame.ready && guest_turn.preferred_turn == 42 && candidates->nodes[0] == saved[3]);
    CopyMemory(candidates->nodes, saved, sizeof(saved));
    guest_turn = saved_turn;
    at_test_stage = 0;
    assert(!defer_online_at_tick(f->battle, 580, read_at_test_pose, read_at_test_snapshot));
    guest_turn.retired_turn = 41;
    assert(defer_online_at_tick(f->battle, 600, read_at_test_pose, read_at_test_snapshot));
    assert(defer_online_at_tick(f->battle, 719, read_at_test_pose, read_at_test_snapshot));
    assert(!defer_online_at_tick(f->battle, 720, read_at_test_pose, read_at_test_snapshot));
    assert(!defer_online_at_tick(f->battle, 721, read_at_test_pose, read_at_test_snapshot));
    assert(!online_at_frame.ready);
    guest_turn = saved_turn;
    const DWORD smaller = 10, original = 99;
    CopyMemory(f->members[1].nodes[0] + 0x35c, &smaller, 4);
    assert(!online_at_needs_frame(f->battle, NULL));
    CopyMemory(f->members[3].nodes[0] + 0x35c, &smaller, 4);
    assert(!online_at_needs_frame(f->battle, NULL)); /* enemy-only tie */
    CopyMemory(f->members[1].nodes[0] + 0x35c, &original, 4);
    CopyMemory(f->members[3].nodes[0] + 0x35c, &original, 4);
    assert(online_at_needs_frame(f->battle, NULL));
    at_test_stage = 2;
    ++at_test_pose.encounter;
    assert(!defer_online_at_tick(f->battle, 750, read_at_test_pose, read_at_test_snapshot));
    assert(!online_at_frame.ready);
    online_at_wait = (OnlineAtWait){0};
    original_online_at_candidates = test_empty_at_candidates;
}

static void test_full_at_ties(MultiAtFixture *f) {
    for (unsigned test = 0; test < 16; ++test) {
        OnlinePose pose = setup_opening_at_candidate(f);
        setup_multi_at_state(f, 4, TRUE);
        pose.battle_fighter = 63;
        OnlineBattleSnapshot snapshot = {0};
        snapshot.at_queue = f->desired;
        snapshot.resources.count = snapshot.resources.enemy_count = 2;
        CopyMemory(snapshot.positions.magic, online_positions_magic, 8);
        const DWORD order[] = {0, 2, 1, 3}, hp[] = {50, 100};
        for (DWORD i = 0; i < 4; ++i) {
            DWORD j = order[i];
            CopyMemory(f->members[j].fighter + REVERIE_BATTLE_ENTRY_HP_OFFSET, hp, sizeof(hp));
            snapshot.resources.members[i] = (OnlinePartyMember){
                .actor = snapshot.at_queue.rows[2*j].identity, .hp = 50, .ep = 1u << 16};
            snapshot.positions.rows[i].slot = j + 1;
            snapshot.at_queue.rows[2*j].delay = 0;
        }
        void *active[] = {f->roster[2], f->roster[0]};
        void *ptr = active;
        CopyMemory(f->battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &snapshot.resources.count, 4);
        CopyMemory(f->battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &ptr, sizeof(ptr));
        unsigned char *nodes[] = {f->entries[2], f->entries[0], f->entries[6], f->entries[4]};
        OnlineAtCandidates candidates = {0x80000004u, nodes};
        if (!test) test_delayed_at_frame(f, pose, &snapshot, &candidates);
        DWORD different = 98;
        switch (test) {
        case 0: break; /* nonempty opening, both identical enemies precede the host actor */
        case 1: guest_turn.armed_turn = pose.battle_turn - 1; break;
        case 2: ++snapshot.at_queue.rows[6].delay; break;
        case 3: ++snapshot.at_queue.rows[6].identity; break;
        case 4: snapshot.at_queue.rows[6].flags = 2; break;
        case 5: snapshot.at_queue.rows[6].extra = 0; break;
        case 6: nodes[1] = nodes[0]; break;
        case 7: CopyMemory((unsigned char *)f->entries[6] + 0x35c, &different, 4); break;
        case 8: snapshot.positions.rows[3].slot = 5; break;
        case 9: online_opening_closed_encounter = pose.encounter; break;
        case 10: online_guest_completed_encounter = pose.encounter; break;
        case 11: ++pose.scene; break;
        case 12: guest_turn.armed_turn = pose.battle_turn - 2; break;
        case 13: snapshot.resources.members[3].ep = 0; break;
        case 14: nodes[0] = f->entries[3]; break;
        case 15: ZeroMemory(f->members[3].fighter + REVERIE_BATTLE_ENTRY_HP_OFFSET, 4); break;
        }
        unsigned char *before[4];
        CopyMemory(before, nodes, sizeof(nodes));
        assert(select_online_at_candidates(f->battle, f->manager, &candidates, 1, 0x7d, &pose, &snapshot) == 0x7d);
        assert(!empty_at_candidate_calls && !f->calls && candidates.count == 0x80000004u);
        if (test < 2) {
            assert(nodes[0] == before[3] && !memcmp(nodes + 1, before, 3 * sizeof(void *)));
            assert(guest_turn.preferred_turn == pose.battle_turn && guest_turn.opening_turn == (test ? 0 : pose.battle_turn));
            CopyMemory(nodes, before, sizeof(nodes));
            assert(select_online_at_candidates(f->battle, f->manager, &candidates, 1, 0x7d, &pose, &snapshot) == 0x7d);
        } else assert(!guest_turn.preferred_turn);
        assert(!memcmp(nodes, before, sizeof(nodes)));
    }
}

static void test_opening_at_candidates(void) {
    MultiAtFixture f;
    const DWORD saved_closed = online_opening_closed_encounter, saved_completed = online_guest_completed_encounter;
    const GuestTurn saved_turn = guest_turn;
    const unsigned char *saved_tick_battle = online_guest_tick_battle;
    test_full_at_ties(&f);
    OnlinePose pose = setup_opening_at_candidate(&f);
    OnlineAtCandidates candidates = {0};
    assert(online_guest_expects_opening_turn(&guest_turn, &pose));
    assert(!online_guest_expects_next_turn(&guest_turn, &pose));
    assert(retry_online_opening_at_candidates(f.battle, f.manager, &candidates, 1, &pose, &f.desired, 0) == 0x7d);
    assert(f.calls == 8 && empty_at_candidate_calls == 1 && guest_turn.opening_turn == 42);
    assert(!guest_turn.actor && !guest_turn.armed_turn && !guest_turn.retired_turn); /* not an input/READY acknowledgement */
    bind_online_guest_turn_context(f.battle, online_guest_active_encounter);
    assert(guest_turn.opening_turn == 42); /* repeated ticks preserve the latch */
    ++pose.battle_turn;
    assert(!online_guest_expects_opening_turn(&guest_turn, &pose));
    --pose.battle_turn;
    assert(!retry_online_opening_at_candidates(f.battle, f.manager, &candidates, 1, &pose, &f.desired, 0));
    assert(f.calls == 8 && empty_at_candidate_calls == 1);
    track_online_guest_turn(&guest_turn, f.battle, f.members[0].fighter, pose.encounter, REVERIE_BATTLE_MAIN_MENU);
    assert(!online_guest_expects_opening_turn(&guest_turn, &pose));
    for (unsigned invalid = 0; invalid < 18; ++invalid) {
        pose = setup_opening_at_candidate(&f);
        BYTE sort = 1; DWORD value;
        switch (invalid) {
        case 0: online_guest_tick_battle = NULL; break;
        case 1: ++guest_turn.scope; break;
        case 2: ++online_guest_active_encounter; break;
        case 3: ++pose.encounter; break;
        case 4: ++pose.scene; break;
        case 5: online_opening_closed_encounter = pose.encounter; break;
        case 6: online_guest_completed_encounter = pose.encounter; break;
        case 7: guest_turn.actor = f.members[0].fighter; break;
        case 8: guest_turn.armed_turn = 1; break;
        case 9: guest_turn.retired_turn = 1; break;
        case 10: guest_turn.preferred_turn = pose.battle_turn; break;
        case 11: guest_turn.opening_turn = pose.battle_turn - 1; break;
        case 12: value = 0; CopyMemory(f.battle + REVERIE_BATTLE_PHASE_OFFSET + 4, &value, 4); break;
        case 13: pose.battle_flags &= ~ONLINE_PAUSED; break;
        case 14: pose.battle_turn = 0; break;
        case 15: pose.magic[0] = 0; break;
        case 16: pose.orientation[3] = 23; break;
        case 17: sort = 0; break;
        }
        assert(!retry_online_opening_at_candidates(f.battle, f.manager, &candidates, sort, &pose, &f.desired, 0));
        assert(!f.calls && !empty_at_candidate_calls);
    }
    pose = setup_opening_at_candidate(&f); f.fail_call = 1;
    assert(!retry_online_opening_at_candidates(f.battle, f.manager, &candidates, 1, &pose, &f.desired, 0));
    assert(guest_turn.opening_turn == pose.battle_turn && f.calls == 1 && !empty_at_candidate_calls);
    assert(!retry_online_opening_at_candidates(f.battle, f.manager, &candidates, 1, &pose, &f.desired, 0));
    assert(f.calls == 1 && !empty_at_candidate_calls);
    GuestTurn state = {.battle = f.battle, .actor = f.members[0].fighter, .encounter = pose.encounter,
        .scope = online_room_scope, .armed_turn = 42, .retired_turn = 41, .preferred_turn = 42, .opening_turn = 42};
    bind_online_guest_turn(&state, f.battle, pose.encounter, online_room_scope);
    assert(state.actor && state.armed_turn == 42 && state.retired_turn == 41 && state.opening_turn == 42);
    bind_online_guest_turn(&state, f.battle, pose.encounter, online_room_scope + 1);
    assert(!state.actor && !state.armed_turn && !state.retired_turn && !state.preferred_turn && !state.opening_turn);
    assert(state.scope == online_room_scope + 1 && state.battle == f.battle && state.encounter == pose.encounter);
    state.opening_turn = 42;
    bind_online_guest_turn(&state, f.battle, pose.encounter + 1, state.scope);
    assert(!state.opening_turn && state.encounter == pose.encounter + 1);
    state.opening_turn = 42;
    bind_online_guest_turn(&state, f.container, state.encounter, state.scope);
    assert(!state.opening_turn && state.battle == f.container);
    original_online_at_factory = NULL; original_online_at_candidates = NULL;
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = online_host_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
    online_opening_closed_encounter = saved_closed; online_guest_completed_encounter = saved_completed;
    guest_turn = saved_turn; online_guest_tick_battle = saved_tick_battle;
}

typedef struct AtUiFixture {
    MultiAtFixture at;
    unsigned char root[0x1db0], table[0x48], bank[0x3260], records[6][24], headers[4][8];
    void *root_pointer, *field, *storage[64], *owned[64];
    unsigned allocated, constructed, appended, destroyed, failure;
} AtUiFixture;
static AtUiFixture *at_ui_fixture;

static void *test_at_ui_allocate(size_t size) {
    AtUiFixture *f = at_ui_fixture;
    assert(size == 0x60 && f->allocated < 64);
    ++f->allocated;
    if (f->failure == 1) return NULL;
    void *raw = HeapAlloc(GetProcessHeap(), 0, size);
    assert(raw); f->owned[f->allocated - 1] = raw;
    return raw;
}
static void *test_at_ui_construct(void *object, void *fighter, void *role0, void *role1) {
    AtUiFixture *f = at_ui_fixture;
    ++f->constructed;
    assert(!((uintptr_t)object & 15));
    void *raw; CopyMemory(&raw, (unsigned char *)object - 8, sizeof(raw));
    assert(raw == f->owned[f->allocated - 1]);
    for (unsigned i = 0; i < 4; ++i) {
        void *child = f->headers[i]; CopyMemory((unsigned char *)object + 8 + i * 8, &child, sizeof(child));
    }
    CopyMemory((unsigned char *)object + 0x28, &fighter, sizeof(fighter));
    CopyMemory((unsigned char *)object + 0x30, &role0, sizeof(role0));
    CopyMemory((unsigned char *)object + 0x38, &role1, sizeof(role1));
    const float width = f->failure == 2 ? 31 : 30;
    CopyMemory((unsigned char *)object + 0x40, &width, 4);
    if (f->failure == 3) { void *p = NULL; CopyMemory((unsigned char *)object + 8, &p, sizeof(p)); }
    return f->failure == 8 ? NULL : object;
}
static DWORD test_at_ui_append(void *vector, const void *value) {
    AtUiFixture *f = at_ui_fixture;
    assert(vector == f->at.manager + 0x338);
    ++f->appended;
    if (f->failure == 4) return 13;
    AtUiLinks before;
    assert(at_ui_read_links(f->at.manager, read_process_memory, &before) && before.count < 64);
    if (f->failure == 5) return 0;
    CopyMemory(f->storage, before.links, before.count * sizeof(void *));
    CopyMemory(&f->storage[before.count], value, sizeof(void *));
    DWORD count = before.count + 1; CopyMemory(f->at.manager + 0x338, &count, 4);
    void *p = f->storage; CopyMemory(f->at.manager + 0x340, &p, sizeof(p));
    if (f->failure == 6) { count = 99; CopyMemory(f->at.manager + 0x378, &count, 4); }
    return 0;
}
static void test_at_ui_destroy(void **object) {
    AtUiFixture *f = at_ui_fixture;
    void *raw; CopyMemory(&raw, (unsigned char *)*object - 8, sizeof(raw));
    BOOL found = FALSE;
    for (unsigned i = 0; i < f->allocated; ++i) if (f->owned[i] == raw) {
        assert(HeapFree(GetProcessHeap(), 0, raw)); f->owned[i] = NULL; found = TRUE; break;
    }
    assert(found); ++f->destroyed; *object = NULL;
}
static void setup_at_ui(AtUiFixture *f, DWORD missing) {
    ZeroMemory(f, sizeof(*f)); at_ui_fixture = f;
    setup_multi_at_state(&f->at, 4, TRUE);
    DWORD count = 4 - missing;
    for (DWORD i = 0; i < count; ++i) f->at.links[i] = f->at.members[i + missing].pair;
    CopyMemory(f->at.manager + 0x338, &count, 4);
    void *p = count ? f->at.links : NULL; CopyMemory(f->at.manager + 0x340, &p, sizeof(p));
    f->field = VirtualAlloc(NULL, 0x6cb78, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(f->field); f->root_pointer = f->root;
    p = f->field; CopyMemory(f->root + 0x1da8, &p, sizeof(p));
    p = f->at.battle; CopyMemory((unsigned char *)f->field + 0x6cb70, &p, sizeof(p));
    p = f->table; CopyMemory(f->at.battle + 0x60, &p, sizeof(p));
    p = f->bank; CopyMemory(f->at.battle + 0x8150, &p, sizeof(p));
    p = f->records; CopyMemory(f->table + 0x40, &p, sizeof(p));
    count = 6; CopyMemory(f->table + 0x38, &count, 4);
    const WORD ids[] = {0x274f,0x2748,0x2749,0x2750,0x285b,0x2751};
    for (unsigned i = 0; i < 6; ++i) CopyMemory(f->records[i], &ids[i], 2);
    const SHORT left = 10, right = 40;
    CopyMemory(f->records[0] + 2, &left, 2); CopyMemory(f->records[0] + 6, &right, 2);
    for (WORD i = 0; i < 3; ++i) {
        CopyMemory(f->records[i + 1] + 0x16, &i, 2);
        p = f->headers[i]; CopyMemory(f->bank + 0x3240 + i * 8, &p, sizeof(p));
    }
    online_guest_tick_battle = f->at.battle;
    online_at_ui_api = (AtUiApi){.root_slot = &f->root_pointer, .allocate = test_at_ui_allocate,
        .construct = test_at_ui_construct, .append = test_at_ui_append, .destroy = test_at_ui_destroy};
}
static void cleanup_at_ui(AtUiFixture *f) {
    ZeroMemory(online_at_factory_cache, sizeof(online_at_factory_cache));
    for (unsigned i = 0; i < f->allocated; ++i) if (f->owned[i]) assert(HeapFree(GetProcessHeap(), 0, f->owned[i]));
    assert(VirtualFree(f->field, 0, MEM_RELEASE));
    online_at_ui_api = (AtUiApi){0};
}
static void test_at_ui_reconstruction(void) {
    AtUiFixture f;
    const unsigned char *saved_tick = online_guest_tick_battle;
    const AtUiApi saved_api = online_at_ui_api;
    /* Lose one role, both, or the whole queue. A removed UI address is
       deliberately unreadable, even while the surviving links remain valid. */
    for (DWORD lost = 1; lost <= 8; lost *= 2) {
        const DWORD gaps = lost == 8 ? 4 : 1;
        setup_at_ui(&f, gaps);
        for (DWORD i = 0; i < gaps; ++i) online_at_factory_cache[i].pair_link = (void *)(uintptr_t)1;
        DWORD remaining = 8 - lost;
        for (DWORD i = 0; i < lost; ++i) f.at.members[i / 2].missing_mask |= 1u << (i % 2);
        MoveMemory(f.at.entries, f.at.entries + lost, remaining * sizeof(void *));
        CopyMemory(f.at.container + 0x330, &remaining, 4);
        if (!remaining) empty_multi_at(&f.at, TRUE);
        assert(apply_online_full_at(f.at.battle, &f.at.desired));
        assert(apply_online_full_at(f.at.battle, &f.at.desired));
        assert(f.at.calls == lost && f.allocated == gaps && f.appended == gaps);
        for (DWORD i = 0; i < 4; ++i) {
            OnlineAtFactoryCache *entry = &online_at_factory_cache[i];
            assert(entry->pair_captured && entry->pair_link != (void *)(uintptr_t)1);
            for (DWORD r = 0; r < 2; ++r)
                assert(entry->nodes[r] == f.at.members[i].nodes[r + (2*i+r < lost ? 2 : 0)]);
        }
        cleanup_at_ui(&f);
    }
    setup_at_ui(&f, 4);
    empty_multi_at(&f.at, TRUE);
    f.at.recycle = TRUE; /* allocator returns the opposite role's old address */
    assert(apply_online_full_at(f.at.battle, &f.at.desired));
    assert(apply_online_full_at(f.at.battle, &f.at.desired));
    assert(f.at.calls == 8 && f.appended == 4);
    for (DWORD i = 0; i < 4; ++i) for (DWORD r = 0; r < 2; ++r)
        assert(online_at_factory_cache[i].nodes[r] == f.at.members[i].nodes[r ^ 1]);
    cleanup_at_ui(&f);
    for (unsigned failure = 0; failure < 5; ++failure) {
        setup_at_ui(&f, 4);
        empty_multi_at(&f.at, TRUE);
        if (!failure) ZeroMemory(f.records[5], 2);
        if (failure == 1) online_at_factory_cache[3].pair_captured = FALSE;
        if (failure == 2) online_guest_tick_battle = NULL;
        if (failure == 3) f.at.fail_call = 5;
        if (failure == 4) f.failure = 5;
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            assert(!apply_online_full_at(f.at.battle, &f.at.desired));
            assert(f.at.calls == (failure < 3 ? 0u : failure == 3 ? 5u : 8u));
            assert(f.allocated == (failure == 4));
            assert(!!online_at_repair_faulted(f.at.battle) == (failure >= 3));
        }
        cleanup_at_ui(&f);
    }
    for (unsigned missing = 1; missing <= 4; missing += 3) {
        setup_at_ui(&f, missing);
        AtUiAssets assets;
        assert(at_ui_read_assets(&online_at_ui_api, f.at.battle, read_process_memory, &assets) && assets.width == 30);
        assert(apply_online_full_at(f.at.battle, &f.at.desired));
        assert(f.allocated == missing && f.constructed == missing && f.appended == missing && !f.destroyed);
        assert(apply_online_full_at(f.at.battle, &f.at.desired) && f.allocated == missing);
        for (DWORD i = 0; i < 4; ++i) assert(online_at_factory_cache[i].pair_captured);
        cleanup_at_ui(&f);
    }
    for (unsigned invalid = 0; invalid < 10; ++invalid) {
        setup_at_ui(&f, 4);
        void *p = NULL; DWORD count;
        switch (invalid) {
        case 0: CopyMemory((unsigned char *)f.field + 0x6cb70, &p, sizeof(p)); break;
        case 1: CopyMemory(f.at.battle + 0x8150, &p, sizeof(p)); break;
        case 2: f.records[5][0] = 0; break; /* missing final record before first allocation */
        case 3: CopyMemory(f.records[5], f.records[1], 2); break; /* duplicate ID */
        case 4: CopyMemory(f.bank + 0x3240, &p, sizeof(p)); break;
        case 5: online_at_factory_cache[3].pair_captured = FALSE; break;
        case 6: online_guest_tick_battle = NULL; break;
        case 7: count = 1; CopyMemory(f.at.manager + 0x338, &count, 4); break; /* NULL vector, nonzero count */
        case 8: count = 0; CopyMemory(f.at.members[3].nodes[0] + 0x358, &count, 4); break; /* duplicate sequence */
        case 9: count = 0; CopyMemory(f.at.manager + 0x378, &count, 4); break;
        }
        assert(!apply_online_full_at(f.at.battle, &f.at.desired) && !f.allocated && !f.constructed && !f.appended);
        assert(!online_at_repair_faulted(f.at.battle)); /* preconditions can become ready later */
        cleanup_at_ui(&f);
    }
    const unsigned failures[] = {1,2,3,4,5,6,8};
    for (unsigned i = 0; i < ARRAYSIZE(failures); ++i) {
        setup_at_ui(&f, 1); f.failure = failures[i];
        assert(!apply_online_full_at(f.at.battle, &f.at.desired) && f.allocated == 1);
        assert(online_at_repair_faulted(f.at.battle));
        assert(!apply_online_full_at(f.at.battle, &f.at.desired) && f.allocated == 1);
        if (f.failure == 4) assert(f.destroyed == 1 && !f.owned[0]);
        cleanup_at_ui(&f);
    }
    online_at_repair_fault = (OnlineAtRepairFault){0};
    online_reliable_commands = online_guest_actions = online_host_actions = FALSE;
    online_room_scope = online_scene = online_guest_active_encounter = 0;
    online_at_ui_api = saved_api; online_guest_tick_battle = saved_tick;
    original_online_at_factory = NULL;
}

static void test_full_at_restore(void) {
    unsigned char battle[0x8200] = {0}, manager[0x400] = {0}, queue[0x400] = {0};
    unsigned char fighters[2][0x500] = {{0}}, models[2][0xa00] = {{0}}, nodes[3][0x370] = {{0}};
    void *roster[] = {fighters[0], fighters[1]}, *node_pointers[] = {nodes[0], nodes[1], nodes[2]};
    void *p = manager; CopyMemory(battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &p, sizeof(p));
    p = (unsigned char *)GetModuleHandleW(NULL) + REVERIE_BATTLE_AT_MANAGER_VTABLE_RVA; CopyMemory(manager, &p, sizeof(p));
    p = queue; CopyMemory(manager + 0x330, &p, sizeof(p));
    DWORD count = 3; CopyMemory(queue + 0x330, &count, 4);
    p = node_pointers; CopyMemory(queue + 0x338, &p, sizeof(p));
    count = 2; CopyMemory(battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, 4);
    p = roster; CopyMemory(battle + REVERIE_BATTLE_ENTRIES_OFFSET, &p, sizeof(p));
    for (unsigned i = 0; i < 2; ++i) {
        p = models[i]; CopyMemory(fighters[i] + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
        const WORD id = i ? 200 : 61; CopyMemory(models[i] + REVERIE_CHARACTER_ID_OFFSET, &id, 2);
        const DWORD side = i; CopyMemory(fighters[i] + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, 4);
    }
    for (unsigned i = 0; i < 3; ++i) {
        p = fighters[i == 2 ? 1 : 0]; CopyMemory(nodes[i] + 0x348, &p, sizeof(p));
        const DWORD flags = i; CopyMemory(nodes[i] + 0x368, &flags, 4);
        const int delays[] = {i == 2 ? 100 : 99, -1}; CopyMemory(nodes[i] + 0x35c, delays, sizeof(delays));
    }
    const BOOL was_reliable = online_reliable_commands; online_reliable_commands = TRUE;
    OnlineAtQueue full, regular;
    assert(read_online_at_queue_all(battle, &full) && full.count == 3);
    assert(read_online_at_queue(battle, &regular) && regular.count == 2);
    OnlineAtSnapshot host;
    assert(capture_online_at_snapshot(battle, &full, &host));
    assert(host.rows[0].key == 62 && host.rows[1].key == (62 | (1u << 17)) && host.rows[2].key == 65538);
    host.rows[0].delay = 30; host.rows[0].extra = 2; host.rows[1].delay = 10;
    OnlineAtRecord swap = full.records[0]; full.records[0] = full.records[1]; full.records[1] = swap;
    OnlineAtApply apply;
    assert(prepare_online_at_snapshot(battle, &host, &full, &apply));
    unsigned char locked[0x370]; CopyMemory(locked, nodes[2], sizeof(locked));
    assert(restore_online_at_snapshot(&apply));
    assert(!memcmp(locked, nodes[2], sizeof(locked)));
    assert(read_online_at_queue_all(battle, &full));
    assert(full.records[0].delay == 30 && full.records[0].extra == 2 && full.records[1].delay == 10);
    assert(full.records[0].flags == 0 && full.records[1].flags == 1 && full.records[2].flags == 2);
    assert(prepare_online_at_snapshot(battle, &host, &full, &apply) && restore_online_at_snapshot(&apply));
    host.rows[2].delay = 101;
    assert(!prepare_online_at_snapshot(battle, &host, &full, &apply));
    host.rows[2].delay = 100;
    host.rows[0].flags = 4;
    assert(!prepare_online_at_snapshot(battle, &host, &full, &apply));
    host.rows[0].flags = 0;
    ++host.rows[2].identity; assert(!prepare_online_at_snapshot(battle, &host, &full, &apply)); --host.rows[2].identity;
    --full.count; assert(!prepare_online_at_snapshot(battle, &host, &full, &apply)); ++full.count;
    assert(prepare_online_at_snapshot(battle, &host, &full, &apply));
    DWORD changed_flags = 4; CopyMemory(nodes[0] + 0x368, &changed_flags, 4);
    assert(!restore_online_at_snapshot(&apply));
    changed_flags = 0; CopyMemory(nodes[0] + 0x368, &changed_flags, 4);
    host.rows[1].delay = INT_MIN;
    assert(valid_online_at_snapshot(&host) && prepare_online_at_snapshot(battle, &host, &full, &apply) &&
           restore_online_at_snapshot(&apply));
    host.rows[1] = host.rows[0]; assert(!valid_online_at_snapshot(&host));
    online_reliable_commands = was_reliable;
}

static unsigned position_writes, facing_writes;
static BOOL position_clamped;
static void test_set_battle_position(void *model, const float *vector) {
    assert(!((uintptr_t)vector & 15));
    ++position_writes;
    CopyMemory((unsigned char *)model + REVERIE_FIELD_ACTOR_POSITION_OFFSET, vector, 16);
    if (position_clamped) ((float *)((unsigned char *)model + REVERIE_FIELD_ACTOR_POSITION_OFFSET))[0] = 999;
}
static void test_set_battle_orientation(void *model, const float *vector) {
    assert(!((uintptr_t)vector & 15));
    ++facing_writes;
    CopyMemory((unsigned char *)model + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, vector, 16);
}
static void test_battle_positions_restore(void) {
    unsigned char battle[0x8200] = {0}, entries[3][0x500] = {{0}}, models[3][0xa00] = {{0}};
    void *roster[] = {entries[0], entries[1], entries[2]};
    const void *fighters[20] = {entries[0], entries[1], entries[2]};
    uintptr_t methods[4] = {0,0,(uintptr_t)test_set_battle_position,(uintptr_t)test_set_battle_orientation};
    void *p = roster; DWORD count = 3;
    CopyMemory(battle + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &count, 4);
    CopyMemory(battle + REVERIE_BATTLE_ENTRIES_OFFSET, &p, sizeof(p));
    OnlineBattleSnapshot frame = {.resources = {.count = 1, .enemy_count = 2,
        .members = {{.actor = 61},{.actor = 65536 + 200},{.actor = 65536 + 200}}}};
    for (unsigned i = 0; i < 3; ++i) {
        p = models[i]; CopyMemory(entries[i] + REVERIE_CURRENT_ACTOR_OFFSET, &p, sizeof(p));
        p = methods; CopyMemory(models[i], &p, sizeof(p));
        const WORD identifier = i ? 200 : 61;
        CopyMemory(models[i] + REVERIE_CHARACTER_ID_OFFSET, &identifier, 2);
        DWORD side = i ? 1 : 0; CopyMemory(entries[i] + REVERIE_BATTLE_ENTRY_SIDE_OFFSET, &side, 4);
        const float position[4] = {10.0f + i, 20, -40, 1}, orientation[4] = {0,1,0,0};
        CopyMemory(models[i] + REVERIE_FIELD_ACTOR_POSITION_OFFSET, position, 16);
        CopyMemory(models[i] + REVERIE_FIELD_ACTOR_ORIENTATION_OFFSET, orientation, 16);
    }
    assert(capture_online_positions(&frame, battle, fighters) && valid_online_positions(&frame));
    assert(frame.positions.rows[2].slot == 3 && frame.positions.rows[2].position[0] == 12);
    OnlinePositionApply apply;
    position_writes = facing_writes = 0;
    assert(prepare_online_positions(&frame, battle, fighters, &apply, test_set_battle_position, test_set_battle_orientation));
    assert(restore_online_positions(&frame, &apply) && !position_writes && !facing_writes);
    frame.positions.rows[1].slot = 3; frame.positions.rows[2].slot = 2;
    assert(!prepare_online_positions(&frame, battle, fighters, &apply, test_set_battle_position, test_set_battle_orientation));
    assert(!position_writes && !facing_writes); /* same model IDs still cannot exchange roster slots */
    frame.positions.rows[1].slot = 2; frame.positions.rows[2].slot = 3;
    for (unsigned i = 0; i < 3; ++i) ZeroMemory(models[i] + REVERIE_FIELD_ACTOR_POSITION_OFFSET, 32);
    methods[2] = 0;
    assert(!prepare_online_positions(&frame, battle, fighters, &apply, test_set_battle_position, test_set_battle_orientation));
    methods[2] = (uintptr_t)test_set_battle_position;
    assert(prepare_online_positions(&frame, battle, fighters, &apply, test_set_battle_position, test_set_battle_orientation));
    assert(restore_online_positions(&frame, &apply) && position_writes == 3 && facing_writes == 3);
    assert(restore_online_positions(&frame, &apply) && position_writes == 3 && facing_writes == 3);
    frame.positions.rows[0].position[0] = 30; position_clamped = TRUE;
    assert(!restore_online_positions(&frame, &apply));
    position_clamped = FALSE; assert(restore_online_positions(&frame, &apply));
    frame.positions.rows[2].slot = 2; assert(!valid_online_positions(&frame));
    frame.positions.rows[2].slot = 3;
    frame.positions.rows[3].position[0] = 1; assert(!valid_online_positions(&frame));
}

static void test_inventory_restore(void) {
    TestInventoryEntry entry = {.id = 25, .quantity = 5};
    TestInventory inventory = {.count = 1, .entries = &entry};
    inventory_writes = 0;
    assert(restore_online_item_count(&inventory, 25, 2, test_grant_item, test_remove_item));
    assert(entry.quantity == 2 && inventory_writes == 1);
    assert(restore_online_item_count(&inventory, 25, 2, test_grant_item, test_remove_item));
    assert(inventory_writes == 1);
    assert(restore_online_item_count(&inventory, 25, 0, test_grant_item, test_remove_item));
    assert(!entry.quantity);
    assert(restore_online_item_count(&inventory, 25, 8, test_grant_item, test_remove_item));
    assert(!restore_online_item_count(&inventory, 25, 10, test_grant_item, test_remove_item));
    WORD desired[5000] = {0};
    desired[25] = 3;
    assert(restore_online_inventory(&inventory, desired, test_grant_item, test_remove_item));
    const unsigned before_repeat = inventory_writes;
    assert(restore_online_inventory(&inventory, desired, test_grant_item, test_remove_item));
    assert(inventory_writes == before_repeat);
    desired[25] = 0;
    assert(restore_online_inventory(&inventory, desired, test_grant_item, test_remove_item));
    assert(!entry.quantity);
    OnlineBattleSnapshot complete = {0};
    CopyMemory(complete.inventory_magic, online_inventory_magic, 8);
    assert(valid_online_inventory(&complete));
    complete.inventory[0x136] = 1;
    assert(!valid_online_inventory(&complete));
    assert(online_story_event_valid(1, ONLINE_ITEM_FLAG | 25));
    TestInventoryEntry global_entry = {.id = 25, .quantity = 0};
    TestInventory global_inventory = {.count = 1, .entries = &global_entry};
    entry.quantity = 0; /* The host's post-use quantity arrived before replaying its accepted command. */
    OnlineItemStage stage = {0};
    OnlineBattleCommit item = {.scope = 99, .ability_code = (201u << 16) | ONLINE_COMMAND_ABILITY | 2,
        .targets = 4, .reserved = 1};
    encode_online_pad(&item.pose, &(XINPUT_GAMEPAD){0}, 23, 34);
    set_online_pad_revision(&item.pose, 2);
    CopyMemory(item.pose.magic, online_ability_pad_magic, 8);
    encode_online_target(&item.pose, 65539, 128);
    item.pose.position[3] = (float)((25u << 8) | 128);
    assert(restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(entry.quantity == 1 && global_entry.quantity == 1);
    const unsigned baseline_writes = inventory_writes;
    assert(restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(inventory_writes == baseline_writes);
    assert(!undo_online_item_stage(&stage, &global_inventory, &global_inventory, test_grant_item, test_remove_item));
    assert(inventory_writes == baseline_writes);
    assert(undo_online_item_stage(&stage, &global_inventory, &inventory, test_grant_item, test_remove_item));
    assert(!entry.quantity && !global_entry.quantity && !stage.id);
    assert(restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    global_entry.quantity = 5; /* a newer update wins over cancellation */
    assert(!restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(global_entry.quantity == 5 && !entry.quantity && !stage.id);
    global_entry.quantity = 0;
    assert(restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    stage = (OnlineItemStage){0}; /* stock acceptance */
    test_remove_item(NULL, 25, 1, &inventory, 1);
    assert(entry.quantity == 0); /* One native consumption, not an extra decrement from the journal. */
    desired[25] = 0;
    assert(restore_online_inventory(&global_inventory, desired, test_grant_item, test_remove_item));
    assert(restore_online_inventory(&inventory, desired, test_grant_item, test_remove_item));
    assert(entry.quantity == 0 && global_entry.quantity == 0);
    item.reserved = 10;
    assert(!restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(!entry.quantity && !global_entry.quantity && !stage.id);
    global_entry.quantity = 10; /* first count correct, second grant clamps */
    assert(!restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(!entry.quantity && global_entry.quantity == 10 && !stage.id);
    item.reserved = 1;
    inventory.count = 5001;
    const unsigned before_invalid = inventory_writes;
    assert(!restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(inventory_writes == before_invalid && !stage.id);
    inventory.count = 1;
    global_entry.quantity = 0;
    blocked_grant_inventory = &inventory;
    const unsigned before_failure = inventory_writes;
    assert(!restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(!entry.quantity && !global_entry.quantity && !stage.id);
    assert(inventory_writes == before_failure + 3); /* grant global, fail battle, undo global */
    blocked_grant_inventory = NULL;
    global_entry.quantity = 3;
    assert(restore_online_item_baseline(&stage, &inventory, &global_inventory, &item, test_grant_item, test_remove_item));
    assert(entry.quantity == 1 && global_entry.quantity == 1);
    inventory.count = 5001;
    assert(!undo_online_item_stage(&stage, &global_inventory, &inventory, test_grant_item, test_remove_item));
    assert(stage.reverting && global_entry.quantity == 3);
    inventory.count = 1;
    assert(undo_online_item_stage(&stage, &global_inventory, &inventory, test_grant_item, test_remove_item));
    assert(!stage.id && !entry.quantity && global_entry.quantity == 3);
}
static WORD last_rumble_left;
static unsigned rumble_writes;

static DWORD WINAPI inspect_rumble(DWORD physical, XINPUT_VIBRATION *vibration) {
    last_rumble_pad = physical;
    last_rumble_left = vibration->left_motor_speed;
    ++rumble_writes;
    return ERROR_SUCCESS;
}

static int heal_adjustment;
static unsigned ep_payments;
static void inspect_ep(void *entry, int amount) {
    WORD current;
    unsigned char *ep = (unsigned char *)entry + REVERIE_BATTLE_ENTRY_EP_OFFSET;
    CopyMemory(&current, ep, sizeof(current));
    assert(amount > 0 && current >= amount);
    current -= (WORD)amount;
    CopyMemory(ep, &current, sizeof(current));
    ++ep_payments;
}

static void inspect_heal(void *entry, int amount) {
    assert(entry != NULL);
    heal_adjustment = amount;
}

static unsigned revival_step;
static BOOL revival_clear_succeeds;
static DWORD revival_status;

static DWORD test_remove_stat(void *context, void *target, DWORD mask, BYTE table, BYTE forced) {
    assert(!context && !table && !forced);
    void *statuses;
    assert(read_pointer((unsigned char *)target + REVERIE_BATTLE_STATUS_TABLE_OFFSET, &statuses));
    ReverieStatusRow *rows = (void *)((unsigned char *)statuses + REVERIE_STANDARD_STATUS_ROWS_OFFSET);
    for (unsigned i = 0; i < REVERIE_STANDARD_STATUS_ROWS; ++i) {
        if (rows[i].mask == mask) {
            rows[i] = (ReverieStatusRow){0};
            return mask;
        }
    }
    assert(FALSE);
    return 0;
}

static void test_install_stat(void *statuses, void *target, DWORD mask, int strength,
                              DWORD turns, BYTE secondary, BYTE special) {
    assert(target && !secondary && !special);
    ReverieStatusRow *rows = (void *)((unsigned char *)statuses + REVERIE_STANDARD_STATUS_ROWS_OFFSET);
    for (unsigned i = 0; i < REVERIE_STANDARD_STATUS_ROWS; ++i) {
        if (!rows[i].mask) {
            rows[i] = (ReverieStatusRow){.mask = mask, .strength = (SHORT)strength, .turns = turns};
            return;
        }
    }
    assert(FALSE);
}

static unsigned order_installs, order_refreshes, order_clears;
static void test_set_order(void *manager, const void *record) {
    ++order_installs;
    CopyMemory((unsigned char *)manager + 0x18, record, 40);
}
static void test_refresh_order(void *manager, DWORD mode) {
    assert(manager && !mode);
    ++order_refreshes;
}
static void test_clear_order(void *manager) {
    assert(manager);
    ++order_clears;
}

static void test_online_stats(void) {
    static unsigned char order_battle[0x8270];
    unsigned char order_manager[0x48] = {0};
    void *order_ptr = order_manager, *order_owner = order_battle;
    CopyMemory(order_battle + 0x8268, &order_ptr, sizeof(order_ptr));
    CopyMemory(order_manager + 8, &order_owner, sizeof(order_owner));
    order_manager[0x18] = 42;
    order_manager[0x44] = 4;
    order_manager[0x46] = 1;
    unsigned char result_manager[0x3a0] = {0};
    void *result_ptr = result_manager;
    const DWORD order_tick = 55;
    CopyMemory(result_manager + 0x39c, &order_tick, sizeof(order_tick));
    CopyMemory(order_battle + REVERIE_BATTLE_RESULT_MANAGER_OFFSET, &result_ptr, sizeof(result_ptr));
    OnlineBraveOrder order = {0};
    assert(capture_online_order(order_battle, &order));
    assert(order.record[0] == 42 && order.turns == 4 && order.cooldown == 1);
    order_installs = order_refreshes = order_clears = 0;
    assert(restore_online_order(order_battle, &order, test_set_order, test_refresh_order, test_clear_order));
    assert(!order_installs && !order_refreshes);
    order.turns = 2;
    order.cooldown = 0;
    assert(restore_online_order(order_battle, &order, test_set_order, test_refresh_order, test_clear_order));
    assert(order_manager[0x44] == 2 && !order_manager[0x46] && !order_installs);
    order.record[0] = 43;
    order.started_current = 1;
    order.pending = 1;
    assert(restore_online_order(order_battle, &order, test_set_order, test_refresh_order, test_clear_order));
    assert(order_installs == 1 && order_refreshes == 2 && !order_clears);
    assert(order_manager[0x40] == 55);
    assert(order_manager[0x47] == 1);
    order.started_current = 0;
    order.pending = 0;
    assert(restore_online_order(order_battle, &order, test_set_order, test_refresh_order, test_clear_order));
    assert(order_manager[0x40] == 54 && !order_manager[0x47]);
    assert(order_installs == 1 && order_refreshes == 3);
    order.record[0] = order.record[1] = 255;
    assert(!valid_online_order(&order));
    order.turns = 0;
    assert(valid_online_order(&order));
    assert(restore_online_order(order_battle, &order, test_set_order, test_refresh_order, test_clear_order));
    assert(order_clears == 1 && order_installs == 2 && order_refreshes == 3);
    order.reserved[2] = 1;
    assert(!valid_online_order(&order));
    unsigned char battle;
    unsigned char target[REVERIE_BATTLE_STATUS_TABLE_OFFSET + sizeof(void *)] = {0};
    union {
        ReverieStatusRow align;
        unsigned char bytes[REVERIE_STANDARD_STATUS_ROWS_OFFSET +
                            REVERIE_STANDARD_STATUS_ROWS * sizeof(ReverieStatusRow)];
    } table = {0};
    void *owner = &battle, *statuses = table.bytes;
    ReverieStatusRow *rows = (void *)(table.bytes + REVERIE_STANDARD_STATUS_ROWS_OFFSET);
    CopyMemory(target + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &owner, sizeof(owner));
    CopyMemory(target + REVERIE_BATTLE_STATUS_TABLE_OFFSET, &statuses, sizeof(statuses));
    rows[0] = (ReverieStatusRow){.mask = 0x8000, .strength = -20, .turns = 5, .ticking = 1};
    rows[1] = (ReverieStatusRow){.mask = 0x10000, .strength = 25, .turns = 3, .ticking = 1};
    rows[2] = (ReverieStatusRow){.mask = 0x20000, .strength = 20, .turns = 3, .permanent = 1};
    rows[3] = (ReverieStatusRow){.mask = 0x40000, .strength = 10, .turns = 4, .ticking = 1};
    OnlineBattleSnapshot snapshot = {.resources.count = 1, .resources.members[0].hp = 500};
    CopyMemory(snapshot.stat_magic, online_stat_magic, sizeof(snapshot.stat_magic));
    capture_online_stats(&battle, target, snapshot.stats[0]);
    assert(snapshot.stats[0][0].strength == -20 && snapshot.stats[0][0].flags == 3);
    assert(snapshot.stats[0][2].flags == 0 && snapshot.stats[0][4].flags == 1);
    snapshot.stats[0][0] = (OnlineStatEffect){.flags = ONLINE_STAT_KNOWN};
    snapshot.stats[0][1].turns = 2;
    snapshot.stats[0][3].strength = -30;
    snapshot.stats[0][4] = (OnlineStatEffect){15, 6, 3};
    assert(valid_online_stat_snapshot(&snapshot));
    rows[1].permanent = 1;
    assert(!restore_online_stats(&battle, target, snapshot.stats[0], test_remove_stat, test_install_stat));
    assert(rows[0].strength == -20 && rows[0].turns == 5);
    rows[1].permanent = 0;
    rows[4] = rows[1];
    assert(!restore_online_stats(&battle, target, snapshot.stats[0], test_remove_stat, test_install_stat));
    assert(rows[0].strength == -20);
    rows[4] = (ReverieStatusRow){0};
    assert(restore_online_stats(&battle, target, snapshot.stats[0], test_remove_stat, test_install_stat));
    OnlineStatEffect applied[ONLINE_STAT_COUNT] = {0};
    capture_online_stats(&battle, target, applied);
    assert(memcmp(applied, snapshot.stats[0], sizeof(applied)) == 0);
    assert(rows[2].permanent == 1 && rows[2].strength == 20);
    snapshot.resources.members[0].hp = 0;
    assert(!valid_online_stat_snapshot(&snapshot));
}

static unsigned test_bp_writes;
static BYTE test_read_bp(void *counter) { return *(BYTE *)counter; }
static void test_set_bp(void *counter, BYTE value) {
    ++test_bp_writes;
    *(BYTE *)counter = value > 7 ? 7 : value;
}

static void test_online_bp(void) {
    BYTE bp = 1;
    test_bp_writes = 0;
    assert(restore_online_bp(&bp, 5, test_read_bp, test_set_bp));
    assert(bp == 5 && test_bp_writes == 1);
    assert(restore_online_bp(&bp, 5, test_read_bp, test_set_bp));
    assert(test_bp_writes == 1);
    assert(restore_online_bp(&bp, 0, test_read_bp, test_set_bp));
    assert(!restore_online_bp(&bp, 8, test_read_bp, test_set_bp));
    OnlinePartyResources frame = {.scene = 27, .encounter = 100, .turn = 2,
                                  .time = 100, .revision = 6u << 16};
    OnlinePose pose = {.scene = 27, .encounter = 100, .battle_turn = 2};
    CopyMemory(frame.magic, online_bp_resources_magic, sizeof(frame.magic));
    assert(online_resources_match_turn(&frame, &pose, 101));
    frame.revision = 0;
    assert(!online_resources_match_turn(&frame, &pose, 101));
    frame.revision = 257u << 16;
    assert(!online_resources_match_turn(&frame, &pose, 101));
}

static DWORD inspect_revival_remove(void *context, void *target, DWORD mask, BYTE table, BYTE forced) {
    assert(!context && target && mask == REVERIE_KO_STATUS_MASK && !table && !forced);
    assert(revival_step++ == 0);
    if (revival_clear_succeeds) revival_status = 0;
    return mask;
}

static DWORD inspect_revival_status(void *table, BYTE secondary) {
    assert(table == &revival_status && !secondary && revival_step++ == 1);
    return revival_status;
}

static void inspect_revival_motion(void *target) {
    assert(target && revival_step++ == 2);
}

static void inspect_revival_delay(void *manager, void *target, int delay, BYTE secondary, BYTE refresh) {
    assert(manager == &revival_step && target && !refresh);
    const unsigned step = revival_step++;
    assert((step == 3 && secondary == 1 && delay == -1) ||
           (step == 4 && !secondary && delay == 40));
}

static void inspect_revival_heal(void *target, int amount) {
    assert(revival_step++ == 5 && amount == 250);
    inspect_heal(target, amount);
}

static BYTE inspect_revival_knockout(void *target, BYTE secondary) {
    assert(target && !secondary && revival_step++ == 6);
    return revival_status != 0;
}

static unsigned defense_applications;
static DWORD applied_buff_masks;
static unsigned displayed_numbers;
static void inspect_show_number(void *manager, void *target, DWORD kind, int amount, BYTE first, BYTE second) {
    assert(manager && target && kind == 1 && amount == 50 && first == 12 && second == 34);
    ++displayed_numbers;
}

static void inspect_defense(void *source, void *target, DWORD mask, int magnitude,
                            DWORD turns, BYTE special, DWORD chance, BYTE forced) {
    assert(source && source == target && magnitude == 25 && turns == 7);
    assert(!special && chance == 100 && !forced);
    ++defense_applications;
    applied_buff_masks |= mask;
}

/* Optional end-to-end reader. The Python LAN test copies only this test
   executable to each temporary guest directory. No game files are needed. */
static void *wire_candidates[4], *wire_selected, *wire_hits[4];
static DWORD wire_count = 2;
static BOOL wire_group;
static BYTE wire_action[0x130];
static uintptr_t wire_setup(void *action, void *descriptor, BYTE reset) {
    assert(action == wire_action && descriptor && reset);
    return 0x1234;
}
static BYTE wire_targets(void *queue, void *actor, void *descriptor, BYTE mode, BYTE check, BYTE extra) {
    assert(queue && actor && !mode && check && !extra);
    void *nodes[] = {wire_candidates[0], wire_candidates[1]};
    BattleTargetList list = {2, nodes};
    assert(online_ai_setup_hook(wire_action, descriptor, 1, &list) == 0x1234);
    assert(nodes[0] != nodes[1]);
    wire_selected = nodes[0];
    if (((BYTE *)descriptor)[0x88] == 1) {
        void *model;
        assert(read_pointer((BYTE *)wire_selected + REVERIE_CURRENT_ACTOR_OFFSET, &model));
        CopyMemory(wire_action + 0xd0, (BYTE *)model + REVERIE_FIELD_ACTOR_POSITION_OFFSET, 16);
        wire_selected = NULL;
    }
    wire_hits[0] = wire_group ? wire_candidates[0] : wire_selected;
    wire_hits[1] = wire_group ? wire_candidates[1] : NULL;
    list.count = wire_group ? wire_count : 1;
    if (wire_group) CopyMemory(wire_hits, wire_candidates, wire_count * sizeof(void *));
    list.entries = wire_hits;
    CopyMemory(wire_action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &actor, sizeof(actor));
    CopyMemory(wire_action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &wire_selected, sizeof(wire_selected));
    CopyMemory(wire_action + REVERIE_BATTLE_ACTION_TARGETS_OFFSET, &list, sizeof(list));
    return 1;
}

static WORD wire_algo(void *queue) {
    assert(queue);
    return 15000;
}

static int wire_damage_amount, wire_damage_expected, wire_hp_calls;
static int (*wire_apply_damage)(void *, int, void *);

static void wire_hp(void *target, int amount) {
    ++wire_hp_calls;
    assert(amount == wire_damage_expected);
    DWORD hp;
    CopyMemory(&hp, (BYTE *)target + 0x424, 4);
    hp = hp > (DWORD)amount ? hp - (DWORD)amount : 0;
    CopyMemory((BYTE *)target + 0x424, &hp, 4);
}

static void wire_damage(void *action, void *target, BYTE option, float force, float rate,
                        BYTE applying, BYTE extra) {
    assert(option == 100 && !force && rate == 1 && applying && !extra);
    assert(wire_apply_damage(target, wire_damage_amount, action) == wire_damage_expected);
}

static void test_wire_damage(BOOL host) {
    static MultiAtFixture f;
    setup_multi_at_state(&f, 4, TRUE);
    assert(battle_random_initialize());
    online_random_hooks_installed = TRUE;
    online_host_actions = host;
    online_guest_actions = !host;
    online_room_scope = 99;
    online_encounter_token = online_guest_active_encounter;
    original_regular_hp = wire_hp;
    original_online_damage_roll = wire_damage;
    /* Recreate the verified caller's R14 action and R12D amount. Return
       the amount used by the damage-number continuation after the relay. */
    BYTE *code = VirtualAlloc(NULL, 128, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    assert(code);
    const BYTE caller[] = {
        0x41,0x54, 0x41,0x56, 0x48,0x83,0xec,0x28, 0x4d,0x89,0xc6, 0x41,0x89,0xd4,
        0xe8,45,0,0,0, 0x44,0x89,0xe0, 0x48,0x83,0xc4,0x28, 0x41,0x5e, 0x41,0x5c, 0xc3};
    CopyMemory(code, caller, sizeof(caller));
    write_online_hp_relay(code + 64);
    DWORD old;
    assert(VirtualProtect(code, 128, PAGE_EXECUTE_READ, &old));
    FlushInstructionCache(GetCurrentProcess(), code, 128);
    wire_apply_damage = (int (*)(void *, int, void *))code;
    BYTE action[0x130] = {0}, queue[0x90] = {0};
    WORD ability = 15000;
    void *ptr = &ability;
    CopyMemory(queue + 0x58, &ptr, sizeof(ptr));
    action[REVERIE_BATTLE_ACTION_KIND_OFFSET] = 1;
    OnlinePose pose = {.battle_fighter = 61, .scene = 29, .battle_turn = 42, .encounter = online_encounter_token};
    for (unsigned enemy = 0; enemy < 2; ++enemy) {
        BYTE *actor = f.roster[enemy], *victim = f.roster[1 - enemy];
        ptr = actor;
        CopyMemory(action + REVERIE_BATTLE_ACTION_OWNER_OFFSET, &ptr, sizeof(ptr));
        CopyMemory(f.manager + REVERIE_CURRENT_TURN_OFFSET, &ptr, sizeof(ptr));
        ptr = action;
        CopyMemory(actor + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &ptr, sizeof(ptr));
        ptr = queue;
        CopyMemory(actor + 0x4f8, &ptr, sizeof(ptr));
        if (enemy) {
            ZeroMemory(&online_enemy_rolls, sizeof(online_enemy_rolls));
            online_pending_command = (OnlineBattleCommit){.scope = 99, .pose = pose};
            online_guest_accepted_turn = (OnlineBattleAck){99, pose.encounter, 42};
            BYTE *node = f.members[1].nodes[0];
            OnlineAtCandidates turn = {1, &node};
            bind_online_enemy_selection(f.battle, f.manager, &turn);
        } else bind_online_random_turn(f.battle, actor, &pose, TRUE);
        DWORD hp[] = {100,100};
        CopyMemory(victim + 0x424, hp, sizeof(hp));
        for (int hit = 0; hit < 4; ++hit) {
            if (hit == 2 && !host) {
                ++hp[0];
                CopyMemory(victim + 0x424, hp, 4);
            }
            wire_damage_amount = host ? 11 + hit : 3;
            wire_damage_expected = host || hit < 2 ? 11 + hit : 3;
            online_damage_roll_hook(action, victim, 100, 0, 1, 1, 0);
            hp[0] -= wire_damage_expected;
            assert(!memcmp(victim + 0x424, hp, sizeof(hp)));
            assert(!online_damage_context);
        }
    }
    assert(wire_hp_calls == 8);
    assert(VirtualFree(code, 0, MEM_RELEASE));
    puts("Damage wire passed");
}

static void test_received_at_files(WORD local) {
    MultiAtFixture f;
    setup_opening_at_candidate(&f);
    setup_multi_at_state(&f, 4, TRUE);
    online_peer_actor = 29;
    online_local_actor = local;
    const DWORD phase[] = {REVERIE_BATTLE_ACTIVE_PHASE, REVERIE_BATTLE_SELECT_TURN_SUBPHASE};
    CopyMemory(f.battle + REVERIE_BATTLE_PHASE_OFFSET, phase, sizeof(phase));
    const DWORD hp[] = {50, 100}, count = 2;
    for (unsigned i = 0; i < 4; ++i)
        CopyMemory(f.members[i].fighter + REVERIE_BATTLE_ENTRY_HP_OFFSET, hp, sizeof(hp));
    void *active[] = {f.roster[2], f.roster[0]};
    void *ptr = active;
    CopyMemory(f.battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &count, 4);
    CopyMemory(f.battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &ptr, sizeof(ptr));
    unsigned char *nodes[] = {f.entries[2], f.entries[0], f.entries[6], f.entries[4]};
    OnlineAtCandidates candidates = {4, nodes};
    original_online_at_candidates = keep_at_test_candidates;
    assert(!defer_online_at_tick(f.battle, 100, read_online_pose, read_online_turn_resources));
    assert(online_at_frame.ready && online_at_frame.pose.battle_turn == 42);
    assert(online_at_candidates_hook(f.manager, &candidates, 1) == 0x7d);
    assert(!online_at_frame.ready && guest_turn.preferred_turn == 42 && nodes[0] == f.entries[4]);
    assert(nodes[1] == f.entries[2] && nodes[2] == f.entries[0] && nodes[3] == f.entries[6]);
    assert(battle_random_initialize());
    original_online_algo = wire_algo;
    online_room_scope = 99;
    online_random_hooks_installed = TRUE;
    online_random_tick_battle = f.battle;
    guest_turn = (GuestTurn){.battle = f.battle, .scope = 99, .encounter = online_guest_active_encounter,
                             .retired_turn = 42};
    online_guest_accepted_turn = (OnlineBattleAck){99, online_guest_active_encounter, 42};
    const DWORD fast = 10;
    CopyMemory(f.members[1].nodes[0] + 0x35c, &fast, 4);
    CopyMemory(f.members[3].nodes[0] + 0x35c, &fast, 4);
    assert(defer_online_at_tick(f.battle, 200, read_online_pose, read_online_turn_resources));
    assert(online_enemy_front.count == 2 && !online_enemy_front.preferred);
    assert(write_online_frame(L"ai_ready.bin", L"ai_ready.tmp", &fast, sizeof(fast)));
    ULONGLONG deadline = GetTickCount64() + 2500;
    while (!online_at_wait.choice_seen) {
        assert(defer_online_at_tick(f.battle, 230, read_online_pose, read_online_turn_resources));
        assert(GetTickCount64() < deadline);
        Sleep(5);
    }
    assert(defer_online_at_tick(f.battle, 264, read_online_pose, read_online_turn_resources));
    const OnlineAtWait held = online_at_wait;
    assert(!defer_online_at_tick(f.battle, 265, read_online_pose, read_online_turn_resources));
    assert(online_enemy_front.preferred == f.entries[2]);
    online_at_wait = held;
    assert(write_online_frame(L"skill_ready.bin", L"skill_ready.tmp", &fast, sizeof(fast)));
    while (defer_online_at_tick(f.battle, 264, read_online_pose, read_online_turn_resources)) {
        assert(GetTickCount64() < deadline);
        Sleep(5);
    }
    assert(online_enemy_front.preferred == f.entries[2]);
    unsigned char *wrong[] = {f.entries[6], f.entries[0]};
    OnlineAtCandidates invalid = {2, wrong};
    prefer_online_enemy_front(&online_enemy_front, &invalid);
    assert(wrong[0] == f.entries[6]);
    unsigned char *enemy_nodes[] = {f.entries[6], f.entries[2]};
    OnlineAtCandidates enemies = {2, enemy_nodes};
    assert(online_at_candidates_hook(f.manager, &enemies, 1) == 0x7d);
    assert(enemy_nodes[0] == f.entries[2] && enemy_nodes[1] == f.entries[6]);
    assert(!online_enemy_front.preferred);
    online_at_wait = (OnlineAtWait){0};
    assert(defer_online_at_tick(f.battle, 300, read_online_pose, read_online_turn_resources));
    assert(defer_online_at_tick(f.battle, 419, read_online_pose, read_online_turn_resources));
    assert(!defer_online_at_tick(f.battle, 420, read_online_pose, read_online_turn_resources));
    assert(!defer_online_at_tick(f.battle, 421, read_online_pose, read_online_turn_resources));
    online_guest_tick_battle = NULL;
    BYTE queue[0x90] = {0};
    WORD ids[] = {15000, 15001};
    void *table[] = {ids, ids + 1};
    ptr = table;
    CopyMemory(queue + 8, &count, 4);
    CopyMemory(queue + 0x10, &ptr, sizeof(ptr));
    BYTE skill[0x90] = {0};
    CopyMemory(skill, ids + 1, 2);
    skill[0x88] = 10;
    original_ai_setup = wire_setup;
    original_enemy_targets = wire_targets;
    wire_candidates[0] = f.roster[0];
    wire_candidates[1] = f.roster[2];
    const float centers[2][4] = {{1,2,3,1}, {5,6,7,1}};
    for (unsigned i = 0; i < 2; ++i)
        CopyMemory(f.members[2*i].model + REVERIE_FIELD_ACTOR_POSITION_OFFSET, centers[i], 16);
    for (unsigned i = 1; i <= 3; i += 2) {
        BYTE *node = f.members[i].nodes[0];
        OnlineAtCandidates turn = {1, &node};
        if (i != 1) bind_online_enemy_selection(f.battle, f.manager, &turn);
        ptr = f.members[i].fighter;
        CopyMemory(f.manager + REVERIE_CURRENT_TURN_OFFSET, &ptr, sizeof(ptr));
        CopyMemory(queue + 0x50, &ptr, sizeof(ptr));
        ptr = queue;
        CopyMemory(f.members[i].fighter + 0x4f8, &ptr, sizeof(ptr));
        ptr = wire_action;
        CopyMemory(f.members[i].fighter + REVERIE_BATTLE_ENTRY_ACTION_OFFSET, &ptr, sizeof(ptr));
        assert(online_algo_second_hook(queue) == 15000);
        assert(online_algo_hook(queue) == (i == 1 ? 15001 : 15000));
        assert(online_enemy_targets_hook(queue, f.roster[i], skill, 0, 1, 0));
        assert(wire_selected == (i == 1 ? f.roster[2] : f.roster[0]));
        assert(online_enemy_targets_hook(queue, f.roster[i], skill, 0, 1, 0));
        assert(wire_selected == f.roster[0] && !online_ai_target);
        wire_group = TRUE;
        skill[0x88] = 1;
        assert(online_enemy_targets_hook(queue, f.roster[i], skill, 0, 1, 0));
        assert(!wire_selected && !memcmp(wire_action + 0xd0, centers[i == 1], 16));
        assert(wire_hits[0] == f.roster[i == 1 ? 2 : 0] && wire_hits[1] == f.roster[i == 1 ? 0 : 2]);
        skill[0x88] = 10;
        assert(online_enemy_targets_hook(queue, f.roster[i], skill, 0, 1, 0));
        assert(wire_selected == f.roster[i == 1 ? 2 : 0]);
        assert(wire_hits[0] == wire_selected && wire_hits[0] != wire_hits[1]);
        if (i == 1) {
            MultiAtMember extra[2] = {0};
            for (unsigned j = 0; j < 2; ++j) {
                BYTE *entry = extra[j].fighter;
                wire_candidates[2 + j] = entry;
                ptr = f.battle;
                CopyMemory(entry + REVERIE_BATTLE_ENTRY_BATTLE_OFFSET, &ptr, sizeof(ptr));
                CopyMemory(entry + REVERIE_BATTLE_ENTRY_HP_OFFSET, hp, sizeof(hp));
                ptr = extra[j].model;
                CopyMemory(entry + REVERIE_CURRENT_ACTOR_OFFSET, &ptr, sizeof(ptr));
                const WORD id = (WORD)(65 + 2*j);
                CopyMemory(extra[j].model + REVERIE_CHARACTER_ID_OFFSET, &id, sizeof(id));
            }
            wire_count = 4;
            ptr = wire_candidates;
            CopyMemory(f.battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &wire_count, 4);
            CopyMemory(f.battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &ptr, sizeof(ptr));
            assert(online_enemy_targets_hook(queue, f.roster[i], skill, 0, 1, 0));
            assert(wire_hits[0] == wire_candidates[3] && wire_hits[1] == wire_candidates[1] &&
                   wire_hits[2] == wire_candidates[0] && wire_hits[3] == wire_candidates[2]);
            assert(online_enemy_targets_hook(queue, f.roster[i], skill, 0, 1, 0));
            assert(!memcmp(wire_hits, wire_candidates, sizeof(wire_hits)));
            wire_count = 2;
            ptr = active;
            CopyMemory(f.battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &wire_count, 4);
            CopyMemory(f.battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &ptr, sizeof(ptr));
        }
        wire_group = FALSE;
        assert(online_algo_hook(queue) == 15000);
        ids[1] = 15000;
        assert(!online_ai_available(queue, 15000));
        ids[1] = 15001;
    }
    online_host_actions = TRUE;
    online_guest_actions = FALSE;
    online_encounter_token = online_guest_active_encounter;
    for (unsigned i = 0; i < 17; ++i) assert(online_algo_hook(queue) == 15000);
    OnlineAiFrame saved;
    assert(read_online_record(L"reverie_online_ai_out.bin", &saved, sizeof(saved)));
    assert(saved.count == 16 && saved.rows[0].call == 4 && saved.rows[15].call == 19);
    assert(saved.rows[15].key == 65540 && saved.rows[15].choice == 15000);
    assert(online_enemy_targets_hook(queue, f.roster[3], skill, 0, 1, 0));
    assert(read_online_record(L"reverie_online_ai_out.bin", &saved, sizeof(saved)));
    assert(saved.rows[15].phase == 0x1000100 && saved.rows[15].choice == ((15001u << 16) | 62));
    assert(saved.rows[15].key == 65540 && saved.rows[15].call == 5);
    assert(saved.rows[15].selector == 11 && saved.rows[15].targets[0] == 62 && !saved.rows[15].targets[1]);
    wire_group = TRUE;
    skill[0x88] = 1;
    assert(online_enemy_targets_hook(queue, f.roster[3], skill, 0, 1, 0));
    assert(read_online_record(L"reverie_online_ai_out.bin", &saved, sizeof(saved)));
    assert(saved.rows[15].selector == 2 && saved.rows[15].call == 6);
    assert(saved.rows[15].targets[0] == 62 && saved.rows[15].targets[1] == 64);
    CopyMemory(f.members[2].model + REVERIE_FIELD_ACTOR_POSITION_OFFSET, centers[0], 16);
    assert(online_enemy_targets_hook(queue, f.roster[3], skill, 0, 1, 0));
    assert(read_online_record(L"reverie_online_ai_out.bin", &saved, sizeof(saved)));
    assert(saved.rows[15].call == 6); /* ambiguous center */
    puts("AT wire selection passed");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--damage-host")) {
        test_wire_damage(TRUE);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--at-wire")) {
        test_received_at_files((WORD)atoi(argv[2]));
        test_wire_damage(FALSE);
        return 0;
    }
    test_move_synchronization();
    test_committed_move_replay();
    test_committed_basic_attack();
    OnlinePartyResources opening_guest = {.count = 2, .members = {{29, 5, 1, 0}, {32, 7, 1, 0}}};
    OnlinePartyResources opening_host = {.count = 2, .members = {{32, 3, 1, 0}, {29, 2, 1, 0}}};
    DWORD opening_sources[2];
    assert(match_online_opening_queue(&opening_guest, &opening_host, opening_sources));
    assert(opening_sources[0] == 1 && opening_sources[1] == 0);
    opening_guest.turn = 1;
    opening_guest.members[1].actor = 0;
    opening_host.turn = 30;
    opening_host.members[0].actor = 0;
    opening_host.members[1].hp = 1;
    assert(match_online_opening_queue(&opening_guest, &opening_host, opening_sources));
    assert(online_opening_selected_index(&opening_host, opening_sources, 2, 0, (DWORD)-1) == 0);
    assert(online_opening_selected_index(&opening_host, opening_sources, 2, 1, (DWORD)-1) == -1);
    assert(online_opening_selected_index(&opening_host, opening_sources, 3, 0, 2) == -1);
    opening_host.members[1].hp = 2;
    assert(online_opening_selected_index(&opening_host, opening_sources, 2, 0, (DWORD)-1) == -1);
    opening_host.members[0].cp = 2;
    assert(!match_online_opening_queue(&opening_guest, &opening_host, opening_sources));
    opening_host.members[0].cp = 0;
    opening_host.members[0].actor = 29 | (1u << 16);
    assert(!match_online_opening_queue(&opening_guest, &opening_host, opening_sources));

    assert(!parry_press_in_window(499, 1000));
    assert(parry_press_in_window(500, 1000));
    assert(parry_press_in_window(999, 1000));
    assert(!parry_press_in_window(1000, 1000));
    assert(!parry_press_in_window(1001, 1000));
    assert(parry_impact_delay(0x220001, 3) == 0);
    remember_parry_impact(0x220001, 3, 1000);
    assert(parry_impact_delay(0x220001, 3) == 1000 && parry_impact_delay(0x220001, 4) == 0);
    BattleParry cue = {.expected_impact_at = 2000};
    assert(!parry_cue_can_light(&cue, 1499));
    assert(parry_cue_can_light(&cue, 1500));
    assert(parry_cue_can_light(&cue, 1999));
    assert(!parry_cue_can_light(&cue, 2000));
    cue.saw_impact = TRUE;
    assert(!parry_cue_can_light(&cue, 1999));
    assert(parry_counter_damage(1000, 25, 1200) == 250);
    assert(parry_counter_damage(1000, 100, 900) == 899);
    assert(parry_counter_damage(1000, 100, 1) == 0);
    assert(parry_counter_damage(200, 0, 600) == 0);
    assert(parry_counter_damage(200, 50, 600) == 100);
    unsigned char parry_battle[REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET + sizeof(void *)] = {0};
    unsigned char parry_fighters[4][REVERIE_BATTLE_ENTRY_HP_OFFSET + sizeof(DWORD)] = {{0}};
    unsigned char targeting_action[REVERIE_BATTLE_ACTION_TARGETS_OFFSET + sizeof(BattleTargetList)] = {0};
    void *fighter_slots[] = {parry_fighters[1], parry_fighters[2], parry_fighters[3]};
    void *active_entries = fighter_slots;
    const DWORD active_count = ARRAYSIZE(fighter_slots), live_hp = 50;
    CopyMemory(parry_battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &active_count, sizeof(active_count));
    CopyMemory(parry_battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &active_entries, sizeof(active_entries));
    for (unsigned i = 0; i < 4; ++i)
        if (i != 1) CopyMemory(parry_fighters[i] + REVERIE_BATTLE_ENTRY_HP_OFFSET, &live_hp, sizeof(live_hp));
    parry_fighters[0][REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = 1;
    void *actual_targets[] = {parry_fighters[0], parry_fighters[1], parry_fighters[3], parry_fighters[2]};
    const BattleTargetList target_list = {.count = ARRAYSIZE(actual_targets), .entries = actual_targets};
    CopyMemory(targeting_action + REVERIE_BATTLE_ACTION_TARGETS_OFFSET, &target_list, sizeof(target_list));
    void *selected = parry_fighters[2];
    CopyMemory(targeting_action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &selected, sizeof(selected));
    BattleParry preview = {.battle = parry_battle, .defender = parry_attack_target(parry_battle, targeting_action)};
    assert(preview.defender == parry_fighters[2]);
    assert(locate_parry_hud_row(&preview) && preview.row == 1 && preview.party_size == 3);
    selected = NULL;
    CopyMemory(targeting_action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &selected, sizeof(selected));
    assert(parry_attack_target(parry_battle, targeting_action) == parry_fighters[3]);
    int parry_target, parry_action;
    battle_parry = (BattleParry){.protected_target = &parry_target, .action = &parry_action,
                                .protected_damage = 200, .protected_at = GetTickCount64()};
    assert(visible_parry_damage(&parry_target, 2, 200, &parry_action) == 0);
    assert(visible_parry_damage(&parry_target, 2, 200, &parry_action) == 200);
    battle_parry = (BattleParry){0};
    assert(reaction_ep_amount(401, 5) == 21);
    assert(reaction_ep_amount(401, 0) == 0);
    unsigned char supporter[REVERIE_BATTLE_ENTRY_EP_OFFSET + 2 * sizeof(WORD)] = {0};
    const DWORD supporter_hp = 1;
    WORD supporter_ep[] = {20, 401};
    CopyMemory(supporter + REVERIE_BATTLE_ENTRY_HP_OFFSET, &supporter_hp, sizeof(supporter_hp));
    CopyMemory(supporter + REVERIE_BATTLE_ENTRY_EP_OFFSET, supporter_ep, sizeof(supporter_ep));
    BattleReaction paid_reaction = {.supporter = supporter, .ep_cost = 5};
    battle_adjust_ep = inspect_ep;
    assert(!reaction_press(&paid_reaction, TRUE, 100) && !paid_reaction.pressed_at && ep_payments == 0);
    assert(!reaction_press(&paid_reaction, FALSE, 110));
    supporter_ep[0] = 21;
    CopyMemory(supporter + REVERIE_BATTLE_ENTRY_EP_OFFSET, supporter_ep, sizeof(supporter_ep));
    assert(reaction_press(&paid_reaction, TRUE, 120) && ep_payments == 1);
    paid_reaction.accepted = TRUE;
    assert(!reaction_press(&paid_reaction, FALSE, 130));
    assert(reaction_press(&paid_reaction, TRUE, 140) && ep_payments == 1);
    battle_adjust_ep = NULL;
    WCHAR clock_text[7];
    battle_turn_hud_format(clock_text, 5000);
    assert(wcscmp(clock_text, L"05:00") == 0);
    battle_turn_hud_format(clock_text, 4985);
    assert(wcscmp(clock_text, L"04:99") == 0);
    battle_turn_hud_format(clock_text, 1);
    assert(wcscmp(clock_text, L"00:01") == 0);
    battle_turn_hud_format(clock_text, 0);
    assert(wcscmp(clock_text, L"00:00") == 0);
    battle_turn_hud_format(clock_text, 600000);
    assert(wcscmp(clock_text, L"600:00") == 0);

    POINT anchor;
    const float centered[2] = {0.0f, 0.0f};
    const float shifted[2] = {-0.25f, 0.5f};
    const float invalid[2] = {NAN, 0.0f};
    assert(battle_turn_hud_anchor(1920, 1080, centered, &anchor));
    assert(anchor.x == 1318 && anchor.y == 592);
    assert(battle_turn_hud_anchor(1920, 1080, shifted, &anchor));
    assert(anchor.x == 1078 && anchor.y == 322);
    assert(battle_turn_hud_anchor(960, 540, shifted, &anchor));
    assert(anchor.x == 539 && anchor.y == 161);
    assert(!battle_turn_hud_anchor(1920, 1080, invalid, &anchor));

    RECT orb, smaller, ultrawide, compact, last;
    assert(battle_reaction_hud_bounds(1920, 1080, 0, 4, BATTLE_REACTION_CUE, &orb));
    RECT parry_flash;
    assert(battle_reaction_hud_bounds(1920, 1080, 0, 4, BATTLE_REACTION_PARRY_FLASH, &parry_flash));
    assert(EqualRect(&orb, &parry_flash));
    assert(orb.left == 1579 && orb.top == 606 && orb.right - orb.left == 23);
    assert(battle_reaction_hud_bounds(960, 540, 0, 4, BATTLE_REACTION_CUE, &smaller));
    assert(smaller.right - smaller.left == 12);
    assert(battle_reaction_hud_bounds(2560, 1080, 0, 4, BATTLE_REACTION_CUE, &ultrawide));
    assert(ultrawide.left - orb.left == 320);
    assert(battle_reaction_hud_bounds(1920, 1080, 0, 2, BATTLE_REACTION_CUE, &compact));
    assert(compact.left == 1471 && compact.top == 831);
    assert(battle_reaction_hud_bounds(1920, 1080, 1, 2, BATTLE_REACTION_CUE, &last));
    assert(last.left == 1413 && last.top == 942);
    assert(!battle_reaction_hud_bounds(1920, 1080, 2, 2, BATTLE_REACTION_CUE, &orb));

    /* Compare the corrected second row with the measured 1440p orb. */
    RECT second_row;
    assert(battle_reaction_hud_bounds(2560, 1440, 1, 4, BATTLE_REACTION_CUE, &second_row));
    assert(second_row.left + (second_row.right - second_row.left) / 2 == 2051);
    assert(second_row.top + (second_row.bottom - second_row.top) / 2 == 972);
    assert(battle_reaction_hud_bounds(2560, 1440, 3, 4, BATTLE_REACTION_CUE, &last));
    assert(last.left + (last.right - last.left) / 2 == 1899);
    assert(last.top + (last.bottom - last.top) / 2 == 1271);
    RECT burst, defense_burst;
    assert(battle_reaction_hud_bounds(2560, 1440, 3, 4, BATTLE_REACTION_FLASH, &burst));
    assert(battle_reaction_hud_bounds(2560, 1440, 3, 4, BATTLE_REACTION_DEFENSE_FLASH, &defense_burst));
    assert(burst.right - burst.left == 76);
    assert(defense_burst.right - defense_burst.left == 3 * (burst.right - burst.left));
    assert(defense_burst.bottom - defense_burst.top == 3 * (burst.bottom - burst.top));
    assert(defense_burst.left + defense_burst.right == burst.left + burst.right);
    assert(defense_burst.top + defense_burst.bottom == burst.top + burst.bottom);

    const BYTE first_frame = battle_reaction_hud_opacity(0);
    assert(first_frame > 0);
    const BYTE appearing = battle_reaction_hud_opacity(25);
    assert(appearing > first_frame && appearing < 255);
    assert(battle_reaction_hud_opacity(85) == 255);

    RumbleRoute vibration_route = {0};
    XINPUT_VIBRATION rumble = {.left_motor_speed = 12000}, stopped = {0};
    assert(send_routed_rumble(&vibration_route, 0, &rumble, inspect_rumble) == ERROR_SUCCESS);
    assert(vibration_route.active && rumble_writes == 1 && last_rumble_pad == 0 && last_rumble_left == 12000);
    assert(send_routed_rumble(&vibration_route, 1, &stopped, inspect_rumble) == ERROR_SUCCESS);
    assert(!vibration_route.active && rumble_writes == 2 && last_rumble_pad == 0 && !last_rumble_left);
    assert(send_routed_rumble(&vibration_route, 1, &rumble, inspect_rumble) == ERROR_SUCCESS);
    assert(send_routed_rumble(&vibration_route, 0, &rumble, inspect_rumble) == ERROR_SUCCESS);
    assert(rumble_writes == 5 && last_rumble_pad == 0 && last_rumble_left == 12000);
    assert(send_routed_rumble(&vibration_route, MAXDWORD, &stopped, inspect_rumble) == ERROR_DEVICE_NOT_CONNECTED);
    assert(!vibration_route.active && rumble_writes == 6 && last_rumble_pad == 0 && !last_rumble_left);

    BattleReaction reaction = {.button_down = TRUE, .defense_enabled = TRUE};
    assert(!reaction_press(&reaction, TRUE, 900));
    assert(!reaction_press(&reaction, FALSE, 950));
    assert(reaction_press(&reaction, TRUE, 1000));
    assert(!reaction_press(&reaction, TRUE, 1100));
    assert(!reaction_defense_timed(&reaction));
    reaction.impact_at = 1500;
    assert(reaction_defense_timed(&reaction));
    assert(!reaction_impact_window(&reaction, 1499));
    assert(reaction_impact_window(&reaction, 1500));
    assert(reaction_impact_window(&reaction, 2000));
    assert(!reaction_impact_window(&reaction, 2001));
    assert(!reaction_press(&reaction, FALSE, 1950));
    assert(reaction_press(&reaction, TRUE, 2000));
    assert(reaction_defense_timed(&reaction));
    reaction.pressed_at = 2001;
    assert(!reaction_defense_timed(&reaction));
    reaction.pressed_at = 999;
    assert(!reaction_defense_timed(&reaction));
    reaction.defense_checked = TRUE;
    assert(!reaction_impact_window(&reaction, 1700));

    unsigned char damage_action[REVERIE_BATTLE_ACTION_SOURCE_OFFSET + sizeof(void *)] = {0};
    unsigned char damage_entry[REVERIE_BATTLE_ENTRY_SIDE_OFFSET + sizeof(DWORD)] = {0};
    unsigned char attacker_entry;
    void *source = &attacker_entry;
    CopyMemory(damage_action + REVERIE_BATTLE_ACTION_SOURCE_OFFSET, &source, sizeof(source));
    original_battle_show_number = inspect_show_number;
    battle_reaction = (BattleReaction){.attacker = &attacker_entry, .defense_enabled = TRUE};
    battle_reaction_show_damage(&reaction, damage_entry, 1, 50, 12, 34, damage_action);
    assert(!battle_reaction.impact_at);
    damage_entry[REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = 1;
    battle_reaction_show_damage(&reaction, damage_entry, 1, 50, 12, 34, NULL);
    assert(!battle_reaction.impact_at);
    battle_reaction_show_damage(&reaction, damage_entry, 1, 50, 12, 34, damage_action);
    assert(displayed_numbers == 3 && battle_reaction.impact_at);
    battle_reaction = (BattleReaction){0};

    _Alignas(8) unsigned char animation_model[REVERIE_BATTLE_ANIMATION_BUSY_OFFSET + sizeof(DWORD)] = {0};
    void *controller_present = animation_model;
    const DWORD animation_busy = 1;
    CopyMemory(animation_model + REVERIE_FIELD_ACTOR_ANIMATION_CONTROLLER_OFFSET,
               &controller_present, sizeof(controller_present));
    assert(!reaction_animation_active(animation_model));
    CopyMemory(animation_model + REVERIE_BATTLE_ANIMATION_BUSY_OFFSET, &animation_busy, sizeof(animation_busy));
    assert(reaction_animation_active(animation_model));
    unsigned char animation_attacker[REVERIE_BATTLE_ENTRY_ANIMATION_TASK_OFFSET + sizeof(DWORD)] = {0};
    CopyMemory(animation_attacker + REVERIE_CURRENT_ACTOR_OFFSET, &controller_present, sizeof(controller_present));
    CopyMemory(animation_attacker + REVERIE_BATTLE_ENTRY_ANIMATION_TASK_OFFSET, &animation_busy, sizeof(animation_busy));
    battle_reaction = (BattleReaction){.attacker = animation_attacker, .model = animation_model, .saw_active = TRUE};
    maintain_battle_reaction();
    assert(!battle_reaction.attacker);

    BattleHudMotion motion_filter = {0};
    POINT draw = battle_turn_hud_smooth(&motion_filter, (POINT){400, 220}, 16);
    assert(draw.x == 400 && draw.y == 220);
    draw = battle_turn_hud_smooth(&motion_filter, (POINT){401, 219}, 16);
    assert(draw.x == 400 && draw.y == 220);
    draw = battle_turn_hud_smooth(&motion_filter, (POINT){432, 220}, 16);
    assert(draw.x > 400 && draw.x < 432);
    draw = battle_turn_hud_smooth(&motion_filter, (POINT){600, 220}, 16);
    assert(draw.x == 600);

    WCHAR temp_path[MAX_PATH], settings_path[MAX_PATH];
    assert(GetTempPathW(ARRAYSIZE(temp_path), temp_path));
    assert(GetTempFileNameW(temp_path, L"rvc", 0, settings_path));
    LocalSettings settings = {
        .seconds = 0, .player1 = 2, .player2 = 3, .player2_slots = 5,
        .field_slot = 4, .defense_chance = 100, .defense_turns = 7, .visible = TRUE,
        .reaction_cp = 17, .reaction_hp = 12, .reaction_buffs = REACTION_BUFF_DEF, .reaction_strength = 25,
        .reaction_ep_cost = 13, .parry_mode = 1, .parry_counter_percent = 50
    };
    LocalSettings recovered;
    assert(!local_settings_read(settings_path, &recovered));
    assert(WritePrivateProfileStringW(L"coop", L"local_options", L"4294967296 1 2 3 5 4 50 3", settings_path));
    assert(!local_settings_read(settings_path, &recovered));
    assert(WritePrivateProfileStringW(L"coop", L"local_options", L"0 1 2 3 5+4 50 3", settings_path));
    assert(!local_settings_read(settings_path, &recovered));
    assert(WritePrivateProfileStringW(L"coop", L"local_options", L"0 1 2 3 5 4", settings_path));
    assert(local_settings_read(settings_path, &recovered) && recovered.defense_chance == 50 &&
           recovered.defense_turns == 3);
    assert(WritePrivateProfileStringW(L"coop", L"local_options", L"0 1 2 3 5 4 73", settings_path));
    assert(local_settings_read(settings_path, &recovered) && recovered.defense_chance == 73 &&
           recovered.defense_turns == 3);
    assert(WritePrivateProfileStringW(L"coop", L"local_options",
           L"0 1 2 3 5 4 73 3 0 0 0 2 1 62 0", settings_path));
    assert(local_settings_read(settings_path, &recovered) && recovered.camera == 2 &&
           recovered.camera_window.radius == 0 && !recovered.camera_window.custom_position);
    settings.camera_window = (CameraWindowLayout){4096, 3072, 1440, 810, 1, TRUE, 66, 42};
    settings.layouts[0].bindings[PAD_A - 1] = PAD_B;
    settings.layouts[0].bindings[PAD_B - 1] = PAD_A;
    settings.layouts[0].bindings[PAD_RT - 1] = PAD_Y;
    settings.layouts[0].bindings[PAD_X - 1] = PAD_RT;
    settings.layouts[0].bindings[PAD_LB - 1] = PAD_DISABLED;
    settings.layouts[0].flags = PAD_INVERT_X | PAD_INVERT_Y | PAD_SWAP_STICKS;
    settings.layouts[3].bindings[PAD_FIELD_INTERACT] = PAD_LT;
    assert(local_settings_save(settings_path, &settings));
    assert(local_settings_read(settings_path, &recovered));
    assert(recovered.reaction_cp == 17 && recovered.reaction_hp == 12 &&
           recovered.reaction_buffs == REACTION_BUFF_DEF && recovered.reaction_strength == 25 &&
           recovered.reaction_ep_cost == 13 && recovered.parry_mode == 1 &&
           recovered.parry_counter_percent == 50);
    assert(recovered.seconds == 0 && recovered.visible && recovered.player1 == 2 &&
           recovered.player2 == 3 && recovered.player2_slots == 5 && recovered.field_slot == 4 &&
           recovered.defense_chance == 100 && recovered.defense_turns == 7);
    assert(recovered.camera_window.x == 4096 && recovered.camera_window.y == 3072 &&
           recovered.camera_window.width == 1440 && recovered.camera_window.height == 810 &&
           recovered.camera_window.radius == 1 && recovered.camera_window.custom_position &&
           recovered.camera_window.edge_strength == 66 && recovered.camera_window.edge_width == 42);
    assert(memcmp(recovered.layouts, settings.layouts, sizeof(settings.layouts)) == 0);
    XINPUT_GAMEPAD pad_layout_test = {.buttons = pad_button_masks[PAD_B] | pad_button_masks[PAD_Y] |
        pad_button_masks[PAD_LB], .right_trigger = 177, .thumb_lx = -32768, .thumb_ly = 123,
        .thumb_rx = 987, .thumb_ry = -654};
    pad_remap_game(&recovered.layouts[0], &pad_layout_test);
    assert(pad_layout_test.buttons == (pad_button_masks[PAD_A] | pad_button_masks[PAD_X] | pad_button_masks[PAD_Y]));
    assert(pad_layout_test.right_trigger == 255 && pad_layout_test.thumb_rx == 32767 &&
           pad_layout_test.thumb_ry == -123 && pad_layout_test.thumb_lx == 987 && pad_layout_test.thumb_ly == -654);
    assert(pad_source(&recovered.layouts[0], PAD_FIELD_INTERACT, PAD_A) == PAD_B);
    assert(pad_source(&recovered.layouts[3], PAD_FIELD_INTERACT, PAD_A) == PAD_LT);
    assert(pad_source(&recovered.layouts[1], PAD_REACTION, PAD_B) == PAD_B);
    settings.defense_chance = 101;
    assert(!local_settings_save(settings_path, &settings));
    settings.defense_chance = 100;
    settings.defense_turns = 10;
    assert(!local_settings_save(settings_path, &settings));
    settings.player2 = settings.player1;
    assert(!local_settings_save(settings_path, &settings));
    assert(DeleteFileW(settings_path));
    if (local_build) {
        apply_local_settings(&recovered);
        assert(configured_local_settings(&settings) && settings.player2_slots == 5);
        assert(settings.camera_window.x == 4096 && settings.camera_window.y == 3072 &&
               settings.camera_window.width == 1440 && settings.camera_window.height == 810 &&
               settings.camera_window.radius == 1 && settings.camera_window.custom_position &&
               settings.camera_window.edge_strength == 66 && settings.camera_window.edge_width == 42);
        battle_apply_status = inspect_defense;
        assert(grant_reaction_buffs((unsigned char *)&settings));
        assert(defense_applications == 1 && applied_buff_masks == REACTION_DEFENSE_MASK);
        settings.reaction_buffs = REACTION_BUFF_STR | REACTION_BUFF_ATS | REACTION_BUFF_ADF;
        apply_local_settings(&settings);
        applied_buff_masks = 0;
        assert(grant_reaction_buffs((unsigned char *)&settings));
        assert(defense_applications == 4 && applied_buff_masks == 0x68000);
        settings.defense_chance = 0;
        apply_local_settings(&settings);
        assert(!grant_reaction_buffs((unsigned char *)&settings));
        assert(defense_applications == 4);
        battle_apply_status = NULL;
        assert(local_pad_index(0) == 2 && local_pad_index(1) == 3);
        assert(local_pad_index(2) == 0 && local_pad_index(3) == 1);
        LocalSettings extra = recovered;
        extra.pad3 = 1;
        extra.pad4 = 2;
        extra.owners = (2u << 4) | (3u << 6);
        assert(local_settings_valid(&extra));
        apply_local_settings(&extra);
        assert(mapped_controller(0) == 2 && mapped_controller(1) == 3);
        assert(mapped_controller(2) == MAXDWORD && mapped_controller(3) == MAXDWORD);
        extra.pad3 = 0;
        assert(!local_settings_valid(&extra));
        apply_local_settings(&settings);
        assert(character_belongs_to_player2(settings_path, 29, 0));
        assert(!character_belongs_to_player2(settings_path, 29, 1));
        assert(character_belongs_to_player2(settings_path, 29, 2));
        assert(!character_belongs_to_player2(settings_path, 29, 3));

        unsigned char reaction_battle[REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET + sizeof(void *)] = {0};
        unsigned char fighters[4][REVERIE_BATTLE_ENTRY_HP_OFFSET + sizeof(DWORD)] = {{0}};
        unsigned char *roster[] = {fighters[0], fighters[1], fighters[2], fighters[3]};
        void *roster_pointer = roster;
        const DWORD roster_count = 0x80000004;
        const DWORD hp = 100;
        CopyMemory(reaction_battle + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &roster_count, sizeof(roster_count));
        CopyMemory(reaction_battle + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &roster_pointer, sizeof(roster_pointer));
        for (unsigned i = 0; i < ARRAYSIZE(roster); ++i) {
            CopyMemory(fighters[i] + REVERIE_BATTLE_ENTRY_HP_OFFSET, &hp, sizeof(hp));
        }
        assert(select_battle_reaction(settings_path, reaction_battle, fighters[0], &reaction));
        assert(reaction.controller == 2 && reaction.row == 1 && reaction.party_size == 4);
        assert(select_battle_reaction(settings_path, reaction_battle, fighters[1], &reaction));
        assert(reaction.controller == 3 && reaction.row == 0);
        assert(select_battle_reaction(settings_path, reaction_battle, fighters[2], &reaction));
        assert(reaction.controller == 2 && reaction.row == 3);
        assert(select_battle_reaction(settings_path, reaction_battle, fighters[3], &reaction));
        assert(reaction.controller == 3 && reaction.row == 2);
        ZeroMemory(fighters[1] + REVERIE_BATTLE_ENTRY_HP_OFFSET, sizeof(hp));
        assert(select_battle_reaction(settings_path, reaction_battle, fighters[0], &reaction));
        assert(reaction.controller == 2 && reaction.row == 3);
        ZeroMemory(fighters[3] + REVERIE_BATTLE_ENTRY_HP_OFFSET, sizeof(hp));
        assert(select_battle_reaction(settings_path, reaction_battle, fighters[2], &reaction));
        assert(reaction.controller == 2 && reaction.row == 2);
        reaction_rotation_battle = NULL;
        local_settings_loaded = FALSE;
    }

    static unsigned char module[REVERIE_ROOT_POINTER_RVA + sizeof(void *)];
    static unsigned char field[REVERIE_FIELD_UI_OFFSET + sizeof(void *)];
    static unsigned char owner[REVERIE_FIELD_CONTROL_FLAGS_OFFSET + sizeof(DWORD)];
    static unsigned char controller[REVERIE_FIELD_INPUT_LOCK_OFFSET + sizeof(float)];
    static unsigned char ui[REVERIE_FIELD_UI_INPUT_OFFSET + sizeof(void *)];
    static unsigned char input[REVERIE_FIELD_UI_BLOCKED_OFFSET + sizeof(BYTE)];
    static unsigned char battle[REVERIE_BATTLE_PHASE_OFFSET + sizeof(DWORD)];
    static unsigned char actor, next_actor;
    static unsigned char reserve, third, fourth;
    void *owner_pointer = owner;
    void *ui_pointer = ui;
    void *input_pointer = input;
    void *battle_pointer = battle;
    DWORD no_attacks = 8;
    DWORD battle_phase = 1;
    float input_lock = 0.1f;

    CopyMemory(module + REVERIE_ROOT_POINTER_RVA, &owner_pointer, sizeof(owner_pointer));
    CopyMemory(field + REVERIE_FIELD_PARTY_OWNER_OFFSET, &owner_pointer, sizeof(owner_pointer));
    CopyMemory(field + REVERIE_FIELD_UI_OFFSET, &ui_pointer, sizeof(ui_pointer));
    CopyMemory(ui + REVERIE_FIELD_UI_INPUT_OFFSET, &input_pointer, sizeof(input_pointer));
    CopyMemory(owner + REVERIE_FIELD_CONTROL_FLAGS_OFFSET, &no_attacks, sizeof(no_attacks));
    controller[REVERIE_FIELD_STEERING_ENABLED_OFFSET] = 1;
    assert(field_steering_allowed(field, controller));
    assert(!field_actions_allowed(module, field, controller));

    input[REVERIE_FIELD_UI_BLOCKED_OFFSET] = 1;
    assert(!field_steering_allowed(field, controller));
    input[REVERIE_FIELD_UI_BLOCKED_OFFSET] = 0;
    CopyMemory(controller + REVERIE_FIELD_INPUT_LOCK_OFFSET, &input_lock, sizeof(input_lock));
    assert(!field_steering_allowed(field, controller));

    assert(field_battle_clear(field));
    CopyMemory(field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle_pointer, sizeof(battle_pointer));
    assert(field_battle_clear(field));
    CopyMemory(battle + REVERIE_BATTLE_PHASE_OFFSET, &battle_phase, sizeof(battle_phase));
    assert(!field_battle_clear(field));

    static unsigned char interaction_field[sizeof(field)];
    CopyMemory(interaction_field + REVERIE_FIELD_UI_OFFSET, &ui_pointer, sizeof(ui_pointer));
    CopyMemory(interaction_field + REVERIE_FIELD_PARTY_OWNER_OFFSET, &owner_pointer, sizeof(owner_pointer));
    interaction_field[REVERIE_FIELD_CONTROLLER_OFFSET + REVERIE_FIELD_STEERING_ENABLED_OFFSET] = 1;
    assert(field_interaction_allowed(interaction_field));
    assert(!field_actions_allowed(module, interaction_field, interaction_field + REVERIE_FIELD_CONTROLLER_OFFSET));
    interaction_field[REVERIE_FIELD_EVENT_LOCK_OFFSET] = 1;
    assert(!field_interaction_allowed(interaction_field));
    interaction_field[REVERIE_FIELD_EVENT_LOCK_OFFSET] = 0;
    CopyMemory(interaction_field + REVERIE_BATTLE_LAYOUT_PROC_OFFSET, &battle_pointer, sizeof(battle_pointer));
    assert(!field_interaction_allowed(interaction_field));

    static unsigned char timed_test_battle[REVERIE_BATTLE_COMMAND_STATE_OFFSET + sizeof(DWORD)];
    static unsigned char timed_test_actor[REVERIE_BATTLE_ENTRY_ACTION_OFFSET + sizeof(void *)];
    static unsigned char interrupting_actor[sizeof(timed_test_actor)];
    DWORD state = REVERIE_BATTLE_MAIN_MENU;
    DWORD pending_s_break = REVERIE_BATTLE_S_BREAK_PENDING;
    CopyMemory(timed_test_battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &state, sizeof(state));
    CopyMemory(interrupting_actor + REVERIE_BATTLE_ENTRY_TURN_FLAGS_OFFSET, &pending_s_break, sizeof(pending_s_break));
    turn_limit_ms = 5000;
    assert(!battle_turn_timed_out(timed_test_battle, timed_test_actor));
    turn_started -= 1000;
    const ULONGLONG original_start = turn_started;
    assert(!battle_turn_timed_out(timed_test_battle, interrupting_actor));
    assert(timed_actor == timed_test_actor && turn_started == original_start && turn_input_locked_at != 0);

    /* Simulate a long confirmation, then the original actor's return. */
    turn_input_locked_at -= 750;
    assert(!battle_turn_timed_out(timed_test_battle, timed_test_actor));
    assert(turn_started >= original_start + 750 && turn_input_locked_at == 0);

    bind_companion_input(field, &actor);
    companion_recall_until = 1;
    field_spawn_map = field;
    field_spawn_actor = &actor;
    field_companion_index = 1;
    assert(!field_actor_available(&actor));
    assert(field_actor_available(&next_actor));
    assert(field_companion_for(field, &actor) == &field_companions[0]);
    assert(companion_recall_until == 0 && field_spawn_actor == NULL);
    bind_companion_input(field, &next_actor);
    companion_recall_until = 2;
    field_companion_index = 0;
    assert(companion_recall_until == 1 && companion_input_actor == &actor);
    field_companions[1] = (FieldCompanionState){0};
    field_spawn_map = NULL;
    field_spawn_actor = NULL;
    companion_attack_request_until = 1;
    companion_attacking_actor = &actor;
    companion_combo_queued = TRUE;
    bind_companion_input(field, &actor);
    assert(companion_recall_until && companion_attack_request_until && companion_combo_queued);
    bind_companion_input(field, &next_actor);
    assert(!companion_recall_until && !companion_attack_request_until);
    assert(!companion_attacking_actor && !companion_combo_queued);
    bind_companion_input(NULL, NULL);
    assert(!companion_input_field && !companion_input_actor);

    assert(REVERIE_FIELD_RECALL_BUTTON == 0x0100);
    assert(REVERIE_FIELD_RUN_BUTTON == 0x0200);
    BOOL shoulder_was_down = FALSE;
    assert(consume_press(TRUE, &shoulder_was_down));
    assert(!consume_press(TRUE, &shoulder_was_down));
    assert(!consume_press(FALSE, &shoulder_was_down));
    assert(consume_press(TRUE, &shoulder_was_down));

    XINPUT_GAMEPAD analog_pad = {0};
    float analog_direction[4] = {0};
    assert(field_stick_vector(&analog_pad, analog_direction) == 0.0f);
    analog_pad.thumb_ly = 16000;
    float analog_strength = field_stick_vector(&analog_pad, analog_direction);
    assert(analog_strength > 0.0f && analog_strength < 0.65f);
    assert(analog_direction[2] > 0.0f && analog_direction[2] < 0.65f);
    analog_pad.thumb_ly = 32767;
    analog_strength = field_stick_vector(&analog_pad, analog_direction);
    assert(analog_strength > 0.99f && analog_direction[2] > 0.99f);
    CompanionCameraInput cameras = {0};
    const uint64_t qpc_frequency = 10000000;
    const unsigned source_rates[] = {30, 60, 120};
    for (unsigned i = 0; i < ARRAYSIZE(source_rates); ++i) {
        CompanionCameraPacer pacer = {0};
        const unsigned source_rate = source_rates[i];
        unsigned captured = 0;
        for (unsigned frame = 0; frame < source_rate * 10; ++frame) {
            const uint64_t ticks = qpc_frequency + frame * qpc_frequency / source_rate +
                (frame % 3 == 1 ? 7000 : 0);
            const int capture = companion_camera_frame_due(&pacer, frame + 1, ticks, qpc_frequency);
            assert(capture == (frame % (source_rate / 30) == 0));
            captured += capture;
            if (capture) assert(!companion_camera_frame_due(&pacer, frame + 1, ticks + qpc_frequency, qpc_frequency));
        }
        assert(captured == 300);
    }
    CompanionCameraPacer stalled_camera = {0};
    assert(!companion_camera_frame_due(&stalled_camera, 0, qpc_frequency, qpc_frequency));
    assert(companion_camera_frame_due(&stalled_camera, 1, qpc_frequency, qpc_frequency));
    assert(companion_camera_frame_due(&stalled_camera, 2, 3 * qpc_frequency, qpc_frequency));
    assert(!companion_camera_frame_due(&stalled_camera, 3, 3 * qpc_frequency + 100000, qpc_frequency));
    stalled_camera.deadline = 0;
    assert(companion_camera_frame_due(&stalled_camera, 3, 3 * qpc_frequency + 100000, qpc_frequency));
    assert(companion_camera_owner(&cameras, 1, 7) == 0);
    assert(companion_camera_owner(&cameras, 5, 7) == 2);
    assert(companion_camera_owner(&cameras, 5, 3) == 0);
    assert(companion_camera_owner(&cameras, 1, 7) == 0);
    assert(companion_camera_owner(&cameras, 0, 7) == COMPANION_CAMERA_NO_OWNER);
    CompanionCameraView view;
    assert(companion_camera_view(&view, (float[3]){2, 3, 4}, 0, (float[3]){3, 2, 4}, 1.8f));
    assert(view.eye[0] == 2 && view.eye[2] == 9 && fabsf(view.eye[1] - 6.8f) < 0.001f);
    assert(companion_camera_view(&view, (float[3]){2, 3, 4}, 0, (float[3]){3, 2, 4}, NAN));
    assert(fabsf(view.target[1] - 4.65f) < 0.001f);
    assert(!companion_camera_view(&view, (float[3]){0}, NAN, (float[3]){0, 2, 4}, 1.8f));
    CompanionCameraOrbit orbits[COMPANION_CAMERA_COUNT] = {0};
    float yaw = 0.0f, offset[3] = {0.0f, 2.0f, 5.0f};
    companion_camera_orbit(&orbits[0], 4000, 0, 0.1f, &yaw, offset);
    assert(!orbits[0].anchored && yaw == 0.0f && offset[2] == 5.0f);
    companion_camera_orbit(&orbits[0], 32767, 32767, 0.1f, &yaw, offset);
    assert(orbits[0].anchored && yaw < -0.27f && offset[1] < 2.0f);
    const float first_yaw = yaw;
    yaw = 0.0f;
    companion_camera_orbit(&orbits[1], -32768, 0, 0.1f, &yaw, offset);
    assert(orbits[1].anchored && yaw > 0.27f && !orbits[2].anchored);
    companion_camera_orbit(&orbits[0], 0, 0, 0.1f, &yaw, offset);
    assert(yaw == first_yaw && fabsf(hypotf(offset[0], offset[1]) - sqrtf(29.0f)) < 0.001f);
    const float starting_yaw = 1.57079633f;
    companion_camera_anchor(&orbits[2], starting_yaw, offset);
    companion_camera_anchor(&orbits[2], 0.0f, offset);
    yaw = 0.0f;
    companion_camera_orbit(&orbits[2], 0, 0, 0.1f, &yaw, offset);
    assert(yaw == starting_yaw);
    unsigned char camera_field[REVERIE_FIELD_CAMERA_VECTOR_OFFSET + 3 * sizeof(float)] = {0};
    const float leader_camera[3] = {0, 2, -5};
    CopyMemory(camera_field + REVERIE_FIELD_CAMERA_VECTOR_OFFSET, leader_camera, sizeof(leader_camera));
    int inset_actor, other_actor;
    CompanionCameraRequest movement_camera = {.field = camera_field, .actor = &inset_actor};
    const struct {
        float yaw, forward_x, forward_z, right_x, right_z;
    } headings[] = {
        {0.0f, 0.0f, -1.0f, 1.0f, 0.0f},
        {1.57079633f, -1.0f, 0.0f, 0.0f, -1.0f},
        {3.14159265f, 0.0f, 1.0f, -1.0f, 0.0f},
        {-1.57079633f, 1.0f, 0.0f, 0.0f, 1.0f}
    };
    for (unsigned i = 0; i < ARRAYSIZE(headings); ++i) {
        assert(companion_camera_view(&movement_camera.view, (float[3]){2, 3, 4}, headings[i].yaw,
                                     (float[3]){0, 2, 5}, 1.8f));
        float forward[4] = {0, 0, 0.75f, 0};
        field_project_camera(camera_field, &inset_actor, &movement_camera, forward);
        assert(fabsf(forward[0] - 0.75f * headings[i].forward_x) < 0.001f);
        assert(fabsf(forward[2] - 0.75f * headings[i].forward_z) < 0.001f);
        float right[4] = {0.5f, 0, 0, 0};
        field_project_camera(camera_field, &inset_actor, &movement_camera, right);
        assert(fabsf(right[0] - 0.5f * headings[i].right_x) < 0.001f);
        assert(fabsf(right[2] - 0.5f * headings[i].right_z) < 0.001f);
    }
    float stick[4] = {0, 0, 0.75f, 0};
    field_project_camera(camera_field, &other_actor, &movement_camera, stick);
    assert(stick[0] == 0.0f && stick[2] == 0.75f);
    field_project_camera(camera_field, &inset_actor, NULL, stick);
    assert(stick[0] == 0.0f && stick[2] == 0.75f);
    unsigned char scene_target[0x30] = {0}, scene_wrapper[0x11] = {0};
    void *scene_target_ptr = scene_target;
    DWORD scene_size[2] = {640, 360}, measured_size[2];
    CopyMemory(scene_wrapper, &scene_target_ptr, sizeof(scene_target_ptr));
    CopyMemory(scene_target + 0x28, scene_size, sizeof(scene_size));
    assert(read_scene_target_size(scene_wrapper, measured_size));
    assert(measured_size[0] == 640 && measured_size[1] == 360);
    scene_wrapper[0x10] = 1;
    assert(!read_scene_target_size(scene_wrapper, measured_size));
    unsigned char proximity_actor[REVERIE_FIELD_ACTOR_POSITION_OFFSET + 3 * sizeof(float)] = {0};
    const float target[] = {3.0f, 2.0f, 4.0f};
    assert(field_proximity_distance(proximity_actor, target, FALSE) == 29.0f);
    assert(isinf(field_proximity_distance(proximity_actor, target, TRUE)));
    for (unsigned relay = 0; relay <= 10; ++relay) {
        assert(field_proximity_site_enabled(relay, FALSE));
        assert(field_proximity_site_enabled(relay, TRUE) == (relay >= 4 && relay <= 8));
    }
    online_field_enabled = TRUE;
    online_guest_actions = TRUE;
    online_motion = (OnlineMotion){.field = proximity_actor, .actor = proximity_actor,
                                  .target = {.time = 1}, .received = 1000};
    online_extra_motion[0] = (OnlineMotion){.field = proximity_actor, .actor = proximity_actor + 1,
                                           .target = {.time = 2}, .received = 1100};
    assert(companion_pose_current(proximity_actor, proximity_actor, 1200));
    assert(companion_pose_current(proximity_actor, proximity_actor + 1, 1200));
    assert(!companion_pose_current(proximity_actor + 1, proximity_actor + 1, 1200));
    assert(!companion_pose_current(proximity_actor, proximity_actor, 1500));
    assert(!companion_is_current_for_proximity(proximity_actor, proximity_actor));
    online_field_enabled = online_guest_actions = FALSE;
    online_motion = (OnlineMotion){0};
    online_extra_motion[0] = (OnlineMotion){0};
    const float box[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, -3, -2, -4, 1};
    assert(field_box_contains(box, (float[4]){3.1f, 2.2f, 4.3f, 1}));
    assert(!field_box_contains(box, (float[4]){3.5f, 2, 4, 1}));

    static unsigned char animation_actor[REVERIE_FIELD_ACTOR_ANIMATION_INDEX_OFFSET + sizeof(int)];
    static unsigned char animation_table[0x80];
    unsigned char *animation_pointer = animation_table;
    DWORD animation_names = 0x20, animation_count = 2;
    WORD walk_name = 0x40, run_name = 0x48;
    int animation_index = 0;
    CopyMemory(animation_actor + 0xd30, &animation_pointer, sizeof(animation_pointer));
    CopyMemory(animation_actor + REVERIE_FIELD_ACTOR_ANIMATION_INDEX_OFFSET,
               &animation_index, sizeof(animation_index));
    CopyMemory(animation_table + 0x10, &animation_names, sizeof(animation_names));
    CopyMemory(animation_table + 0x14, &animation_count, sizeof(animation_count));
    CopyMemory(animation_table + animation_names, &walk_name, sizeof(walk_name));
    CopyMemory(animation_table + animation_names + sizeof(WORD), &run_name, sizeof(run_name));
    CopyMemory(animation_table + walk_name, "AniWalk", sizeof("AniWalk"));
    CopyMemory(animation_table + run_name, "AniRun", sizeof("AniRun"));
    assert(field_actor_animation_matches(animation_actor, "AniWalk"));
    assert(!field_actor_animation_matches(animation_actor, "AniRun"));
    animation_index = 1;
    CopyMemory(animation_actor + REVERIE_FIELD_ACTOR_ANIMATION_INDEX_OFFSET,
               &animation_index, sizeof(animation_index));
    assert(field_actor_animation_matches(animation_actor, "AniRun"));
    assert(sample_online_field_clip(animation_actor) == ONLINE_GAIT_RUN);
    CopyMemory(animation_table + run_name, "AniFieldAttack2", sizeof("AniFieldAttack2"));
    assert(sample_online_field_clip(animation_actor) == ONLINE_FIELD_ATTACK_SECOND);
    assert(online_clip_is_attack(ONLINE_FIELD_ATTACK_SECOND) && !online_clip_is_attack(ONLINE_GAIT_RUN));
    OnlinePose field_attack = {.battle_fighter = ONLINE_FIELD_ATTACK_SECOND};
    CopyMemory(field_attack.magic, online_gait_magic, sizeof(online_gait_magic));
    assert(valid_online_battle(&field_attack));
    field_attack.battle_fighter = ONLINE_FIELD_ASSAULT + 1;
    assert(!valid_online_battle(&field_attack));
    OnlinePose field_hit = {.scene = 27, .battle_fighter = ONLINE_GAIT_WALK};
    online_field_hits[0] = (OnlineFieldHit){.scene = 27, .serial = 4, .actor = 2001,
                                           .reaction = 6, .duration_ms = 3000, .at = 950};
    attach_online_field_event(&field_hit, 1000, 0);
    assert(valid_online_battle(&field_hit));
    assert(field_hit.battle_turn == 4 && (WORD)field_hit.remaining_ms == 2001);
    assert((field_hit.remaining_ms >> 19) == 2950);
    field_hit.remaining_ms = 2001 | (6u << 16) | (3001u << 19);
    assert(!valid_online_battle(&field_hit));
    online_field_hits[2] = (OnlineFieldHit){.scene = 27, .serial = 6, .actor = 2002,
                                           .reaction = 7, .duration_ms = 3000, .at = 980};
    for (unsigned slot = 0; slot < 3; ++slot) {
        OnlinePose first_hit = {.scene = 27}, next_hit = {.scene = 27};
        attach_online_field_event(&first_hit, 1010, slot);
        attach_online_field_event(&next_hit, 1110, slot);
        assert(valid_online_battle(&first_hit) && valid_online_battle(&next_hit));
        assert(first_hit.battle_turn != next_hit.battle_turn);
    }
    OnlinePose story = {.scene = 27};
    const OnlineStoryMarker marker = {27, 8, 201 | ONLINE_STORY_SECOND_ONLY, 6000};
    OnlineProgressFrame progress = {99, {27, 8, marker.payload}};
    assert(online_progress_frame_valid(&progress, 99, 27));
    assert(!online_progress_frame_valid(&progress, 100, 27));
    assert(!online_progress_frame_valid(&progress, 99, 28));
    progress.record.payload = ONLINE_ITEM_FLAG | (1u << 13) | 25;
    assert(!online_progress_frame_valid(&progress, 99, 27));
    progress.record.scene = 0;
    assert(online_progress_frame_valid(&progress, 99, 28));
    progress.record.serial = 0;
    assert(!online_progress_frame_valid(&progress, 99, 28));
    OnlineProgressJournal journal = {99, 2, {
        {27, 269, marker.payload}, {0, 270, ONLINE_ITEM_FLAG | (1u << 13) | 25}
    }};
    assert(!restore_online_progress_journal(&journal, 100));
    assert(restore_online_progress_journal(&journal, 99));
    assert(online_story_serial == 270);
    assert(online_story_markers[269 % ONLINE_PROGRESS_HISTORY].scene == 27);
    assert(online_story_markers[270 % ONLINE_PROGRESS_HISTORY].payload ==
           (ONLINE_ITEM_FLAG | (1u << 13) | 25));
    journal.records[1].serial = 269;
    assert(!restore_online_progress_journal(&journal, 99));
    assert(online_story_serial == 270);
    online_story_serial = 0;
    ZeroMemory(online_story_markers, sizeof(online_story_markers));
    assert(set_online_story_frame(&story, &marker, 1200) && valid_online_battle(&story));
    assert(story.battle_turn == 8 && story.remaining_ms == (201 | ONLINE_STORY_SECOND_ONLY));
    story.remaining_ms = 201 | (2u << 16);
    assert(!valid_online_battle(&story));
    story.remaining_ms = 202 | ONLINE_CHEST_OPEN_FLAG;
    assert(valid_online_battle(&story));
    story.remaining_ms = 65535;
    assert(!valid_online_battle(&story));
    assert(!set_online_story_frame(&story, &marker, 6000));
    story.scene = 28;
    assert(!set_online_story_frame(&story, &marker, 1200));
    remember_online_story_marker(100);
    assert(online_story_already_seen(100) && !online_story_already_seen(99));
    remember_online_story_marker(99);
    assert(online_story_already_seen(99) && !online_story_already_seen(101));
    remember_online_story_marker(101);
    assert(online_story_already_seen(99) && online_story_already_seen(101));
    online_story_seen = 0;
    online_story_seen_bits = 0;
    remember_online_story_marker(1);
    const DWORD delayed = 0xffffffe1u;
    assert(!online_story_already_seen(delayed));
    remember_online_story_marker(delayed);
    assert(online_story_already_seen(delayed));
    online_story_seen = 0;
    online_story_seen_bits = 0;
    online_story_markers[0] = marker;
    online_story_markers[1] = (OnlineStoryMarker){27, 9, 202, 6000};
    OnlineFieldHit saved_hits[ARRAYSIZE(online_field_hits)];
    CopyMemory(saved_hits, online_field_hits, sizeof(saved_hits));
    online_field_hits[0] = (OnlineFieldHit){.scene = 27, .serial = 5, .duration_ms = 400,
                                         .actor = 2001, .reaction = 6, .at = 1950};
    ZeroMemory(online_story_next, sizeof(online_story_next));
    OnlinePose priority_hit = {.scene = 27};
    attach_online_field_event(&priority_hit, 1980, 0);
    assert(priority_hit.battle_turn == 5);

    for (unsigned slot = 0; slot < 3; ++slot) {
        OnlinePose first_story = {.scene = 27}, second_story = {.scene = 27};
        attach_online_field_event(&first_story, 2000, slot);
        if (slot == 0) ZeroMemory(online_field_hits, sizeof(online_field_hits));
        attach_online_field_event(&second_story, 2033, slot);
        assert(first_story.battle_turn == 8 && second_story.battle_turn == 9);
    }
    ZeroMemory(online_story_markers, sizeof(online_story_markers));
    online_scene = online_host_pose.scene = 27;
    online_encounter_token = (1u << 16) | 2001;
    for (DWORD i = 0; i < 12; ++i)
        publish_online_progress_marker(ONLINE_QUARTZ_EXP_FLAG | (i << 24) | (100 + i));
    online_encounter_token = 0;
    for (unsigned slot = 0; slot < 3; ++slot) {
        unsigned received = 0;
        for (unsigned i = 0; i < 12; ++i) {
            OnlinePose frame = {.scene = 27};
            attach_online_field_event(&frame, GetTickCount64(), slot);
            assert(valid_online_battle(&frame) && (frame.remaining_ms & ONLINE_QUARTZ_EXP_FLAG));
            received |= 1u << ((frame.remaining_ms >> 24) & 0x7f);
        }
        assert(received == 0xfff);
    }
    CopyMemory(online_field_hits, saved_hits, sizeof(saved_hits));
    online_scene = online_host_pose.scene = online_story_serial = 0;
    ZeroMemory(online_story_markers, sizeof(online_story_markers));
    ZeroMemory(online_story_cursor, sizeof(online_story_cursor));
    assert(online_encounter_queue_matches(2001, 0xffff, 0xffff));
    assert(online_encounter_queue_matches(2001, 2001, 0xffff));
    assert(online_encounter_queue_matches(2001, 0xffff, 2001));
    assert(!online_encounter_queue_matches(2001, 2002, 0xffff));
    assert(!online_encounter_queue_matches(2001, 2001, 2002));
    OnlinePose attack_encounter = {.encounter = (1u << 16) | 2001, .attack = 1};
    assert(online_encounter_attack_mode(&attack_encounter) == 1);
    attack_encounter.battle_flags = ONLINE_BATTLE;
    assert(online_encounter_attack_mode(&attack_encounter) == 1);
    attack_encounter.battle_flags |= ONLINE_CLOCK;
    assert(online_encounter_attack_mode(&attack_encounter) == 0);
    attack_encounter.battle_flags = 0;
    attack_encounter.attack = 2;
    assert(online_encounter_attack_mode(&attack_encounter) == 0);
    assert(online_guest_can_bind_battle(1, 100, 8000));
    assert(online_guest_can_bind_battle(2, 100, 8000));
    assert(!online_guest_can_bind_battle(0, 100, 8000));
    assert(!online_guest_can_bind_battle(3, 100, 8000));
    assert(!online_guest_can_bind_battle(1, 100, 15100));
    assert(online_guest_awaits_battle_outcome(25, 0, 100, 10099));
    assert(!online_guest_awaits_battle_outcome(25, 0, 100, 10100));
    assert(!online_guest_awaits_battle_outcome(25, 25, 100, 500));
    assert(!online_guest_awaits_battle_outcome(0, 0, 100, 500));
    const OnlineEncounterSequence saved_sequence = {99, 312};
    assert(online_encounter_sequence_valid(&saved_sequence, 99));
    assert(!online_encounter_sequence_valid(&saved_sequence, 100));
    assert(!online_encounter_sequence_valid(&(const OnlineEncounterSequence){99, 0x10000}, 99));
    assert(classify_online_outcome(5, 2, 2) == ONLINE_OUTCOME_VICTORY);
    assert(classify_online_outcome(5, 2, 1) == ONLINE_OUTCOME_UNKNOWN);
    assert(classify_online_outcome(6, 3, 1) == ONLINE_OUTCOME_DEFEAT);
    assert(classify_online_outcome(6, 6, 3) == ONLINE_OUTCOME_UNKNOWN);
    assert(classify_online_outcome(7, 0, 4) == ONLINE_OUTCOME_ESCAPE);
    assert(classify_online_outcome(7, 0, 1) == ONLINE_OUTCOME_UNKNOWN);
    assert(online_battle_check_result(1, ONLINE_OUTCOME_VICTORY, FALSE) == ONLINE_OUTCOME_VICTORY);
    assert(online_battle_check_result(2, ONLINE_OUTCOME_DEFEAT, FALSE) == ONLINE_OUTCOME_DEFEAT);
    assert(online_battle_check_result(3, ONLINE_OUTCOME_VICTORY, FALSE) == ONLINE_OUTCOME_VICTORY);
    assert(online_battle_check_result(14, ONLINE_OUTCOME_VICTORY, FALSE) == 14);
    assert(online_battle_check_result(15, ONLINE_OUTCOME_DEFEAT, FALSE) == 15);
    assert(online_battle_check_result(1, ONLINE_OUTCOME_UNKNOWN, FALSE) == 1);
    assert(online_battle_check_result(1, ONLINE_OUTCOME_ESCAPE, FALSE) == 1);
    assert(online_battle_check_result(2, ONLINE_OUTCOME_UNKNOWN, TRUE) == 1);
    assert(online_battle_check_result(3, ONLINE_OUTCOME_UNKNOWN, TRUE) == 1);
    assert(online_battle_check_result(14, ONLINE_OUTCOME_UNKNOWN, TRUE) == 14);

    assert(online_escape_can_apply(ONLINE_OUTCOME_ESCAPE, 2, REVERIE_BATTLE_MAIN_MENU, 0, 0, FALSE));
    assert(online_escape_can_apply(ONLINE_OUTCOME_ESCAPE, 3, REVERIE_BATTLE_MAIN_MENU, 0, 0, FALSE));
    assert(!online_escape_can_apply(ONLINE_OUTCOME_ESCAPE, 4, REVERIE_BATTLE_MAIN_MENU, 0, 0, FALSE));
    assert(!online_escape_can_apply(ONLINE_OUTCOME_ESCAPE, 7, REVERIE_BATTLE_MAIN_MENU, 0, 0, FALSE));
    assert(!online_escape_can_apply(ONLINE_OUTCOME_ESCAPE, 2, REVERIE_BATTLE_MAIN_MENU, 0, 0x80, FALSE));
    assert(!online_escape_can_apply(ONLINE_OUTCOME_ESCAPE, 2, REVERIE_BATTLE_MAIN_MENU, 0, 0, TRUE));
    assert(!online_escape_can_apply(ONLINE_OUTCOME_VICTORY, 2, REVERIE_BATTLE_MAIN_MENU, 0, 0, FALSE));
    unsigned char escape_battle[REVERIE_BATTLE_COMMAND_STATE_OFFSET + sizeof(DWORD)] = {0};
    DWORD phase = REVERIE_BATTLE_ACTIVE_PHASE, command_state = 3;
    CopyMemory(escape_battle + REVERIE_BATTLE_PHASE_OFFSET, &phase, sizeof(phase));
    CopyMemory(escape_battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &command_state, sizeof(command_state));
    online_guest_escape_until = 100;
    finish_online_escape(escape_battle, 1);
    assert(online_guest_escape_until == 100);
    command_state = REVERIE_BATTLE_MAIN_MENU;
    CopyMemory(escape_battle + REVERIE_BATTLE_COMMAND_STATE_OFFSET, &command_state, sizeof(command_state));
    finish_online_escape(escape_battle, 1);
    CopyMemory(&phase, escape_battle + REVERIE_BATTLE_PHASE_OFFSET, sizeof(phase));
    assert(phase == REVERIE_BATTLE_ESCAPE_PHASE && !online_guest_escape_until);
    online_completed_encounter = (1u << 16) | 2001;
    online_completed_outcome = ONLINE_OUTCOME_ESCAPE;
    online_completion_until = 6000;
    for (unsigned slot = 0; slot < 3; ++slot) {
        OnlinePose completion = {.scene = 27}, next = {.scene = 27};
        attach_online_field_event(&completion, 1120, slot);
        attach_online_field_event(&next, 1170, slot);
        assert(completion.battle_turn == online_completed_encounter && valid_online_battle(&completion));
        assert(completion.remaining_ms == ONLINE_OUTCOME_ESCAPE);
        completion.remaining_ms = 5;
        assert(!valid_online_battle(&completion));
        assert(next.battle_turn && next.battle_turn != online_completed_encounter && valid_online_battle(&next));
    }
    online_completed_encounter = 0;
    online_completed_outcome = ONLINE_OUTCOME_UNKNOWN;
    online_field_hits[0] = (OnlineFieldHit){0};
    online_field_hits[2] = (OnlineFieldHit){0};

    float minimap_rotation[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    rotate_minimap_matrix(minimap_rotation, 1.57079637f);
    assert(fabsf(minimap_rotation[0]) < 0.001f && minimap_rotation[1] > 0.999f);
    assert(minimap_rotation[4] < -0.999f && fabsf(minimap_rotation[5]) < 0.001f);

    static unsigned char minimap_field[REVERIE_FIELD_MINIMAP_MARKER_ARRAY_OFFSET + sizeof(void *)];
    static unsigned char minimap_entries[2][REVERIE_FIELD_MINIMAP_MARKER_SIZE];
    unsigned char *minimap_pointer = &minimap_entries[0][0];
    DWORD minimap_count = 1, character_marker = 1;
    WORD leader_id = 29, companion_id = 30;
    WORD marker_style = 4, marker_icon = 7, marker_a = 11, marker_b = 12, marker_c = 13;
    MinimapMarkerTemplate minimap_template = {0};
    assert(find_companion_minimap_template(minimap_field, leader_id, companion_id,
                                           &minimap_template) == MINIMAP_MARKER_ADD);
    assert(minimap_template.style == REVERIE_FIELD_PLAYER_MARKER_STYLE &&
           minimap_template.icon == REVERIE_FIELD_COMPANION_MARKER_ID);
    CopyMemory(minimap_field + REVERIE_FIELD_MINIMAP_MARKER_COUNT_OFFSET,
               &minimap_count, sizeof(minimap_count));
    CopyMemory(minimap_field + REVERIE_FIELD_MINIMAP_MARKER_ARRAY_OFFSET,
               &minimap_pointer, sizeof(minimap_pointer));
    CopyMemory(minimap_entries[0], &character_marker, sizeof(character_marker));
    CopyMemory(minimap_entries[0] + 4, &marker_style, sizeof(marker_style));
    CopyMemory(minimap_entries[0] + 6, &marker_icon, sizeof(marker_icon));
    CopyMemory(minimap_entries[0] + 0xa, &marker_a, sizeof(marker_a));
    CopyMemory(minimap_entries[0] + 0xc, &marker_b, sizeof(marker_b));
    CopyMemory(minimap_entries[0] + 0xe, &marker_c, sizeof(marker_c));
    CopyMemory(minimap_entries[0] + 0x10, &leader_id, sizeof(leader_id));
    assert(find_companion_minimap_template(minimap_field, leader_id, companion_id,
                                           &minimap_template) == MINIMAP_MARKER_ADD);
    assert(minimap_template.style == REVERIE_FIELD_PLAYER_MARKER_STYLE &&
           minimap_template.icon == REVERIE_FIELD_COMPANION_MARKER_ID &&
           minimap_template.value_a == 0 && minimap_template.value_b == 0 &&
           minimap_template.value_c == 0);
    CopyMemory(minimap_entries[1] + 4, &minimap_template.style, sizeof(minimap_template.style));
    CopyMemory(minimap_entries[1] + 6, &minimap_template.icon, sizeof(minimap_template.icon));
    CopyMemory(minimap_entries[1], &character_marker, sizeof(character_marker));
    CopyMemory(minimap_entries[1] + 0x10, &companion_id, sizeof(companion_id));
    minimap_count = 2;
    CopyMemory(minimap_field + REVERIE_FIELD_MINIMAP_MARKER_COUNT_OFFSET,
               &minimap_count, sizeof(minimap_count));
    assert(find_companion_minimap_template(minimap_field, leader_id, companion_id,
                                           NULL) == MINIMAP_MARKER_EXISTS);
    assert(find_companion_minimap_template(minimap_field, leader_id, companion_id + 1,
                                          &minimap_template) == MINIMAP_MARKER_ADD);
    assert(minimap_template.entry == minimap_entries[1]);

    static unsigned char formation[REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET + sizeof(void *)];
    void *members[] = {&actor, &next_actor, &third, &fourth};
    void *member_list = members;
    DWORD member_count = 0x80000004;
    CopyMemory(formation + REVERIE_BATTLE_ACTIVE_COUNT_OFFSET, &member_count, sizeof(member_count));
    CopyMemory(formation + REVERIE_BATTLE_ACTIVE_ENTRIES_OFFSET, &member_list, sizeof(member_list));
    assert(active_battle_slot(formation, &actor) == 0);
    assert(active_battle_slot(formation, &next_actor) == 1);
    assert(active_battle_slot(formation, &third) == 2);
    assert(active_battle_slot(formation, &fourth) == 3);
    members[1] = &reserve;
    assert(active_battle_slot(formation, &next_actor) == -1);
    assert(active_battle_slot(formation, &reserve) == 1);

    unsigned char target_actors[4][REVERIE_BATTLE_ENTRY_SIDE_OFFSET + sizeof(DWORD)] = {{0}};
    target_actors[1][REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = 1;
    target_actors[3][REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = 1;
    void *targets[] = {target_actors[0], target_actors[1], target_actors[2], target_actors[3]};
    void *all_battle_entries = targets;
    CopyMemory(formation + REVERIE_BATTLE_ENTRIES_COUNT_OFFSET, &member_count, sizeof(member_count));
    CopyMemory(formation + REVERIE_BATTLE_ENTRIES_OFFSET, &all_battle_entries, sizeof(all_battle_entries));
    const void *enemy_entries[ONLINE_ENEMY_LIMIT];
    DWORD enemy_count;
    assert(read_online_enemy_entries(formation, enemy_entries, &enemy_count) && enemy_count == 2);
    assert(enemy_entries[0] == target_actors[1] && enemy_entries[1] == target_actors[3]);
    BattleTargetList selection = {.count = 0x80000004, .entries = targets};
    DWORD cursor = 0;
    assert(prioritize_enemy_targets(&selection, &cursor) && cursor == 0);
    assert(targets[0] == target_actors[1] && targets[1] == target_actors[3]);
    assert(targets[2] == target_actors[0] && targets[3] == target_actors[2]);
    cursor = 1;
    assert(prioritize_enemy_targets(&selection, &cursor) && cursor == 1);
    assert(pad_button_masks[PAD_B] == 0x2000);
    assert(reaction_offensive_kind(REVERIE_BATTLE_ITEM));
    assert(reaction_offensive_kind(REVERIE_BATTLE_FIRST_ART_KIND));
    assert(reaction_offensive_kind(REVERIE_BATTLE_CRAFT));
    assert(reaction_offensive_kind(REVERIE_BATTLE_S_CRAFT_KIND));
    assert(reaction_offensive_kind(REVERIE_BATTLE_UNITE_KIND));
    assert(!reaction_offensive_kind(3));
    assert(!reaction_offensive_kind(32));
    assert(!reaction_offensive_kind(34));

    _Alignas(8) unsigned char reaction_action[REVERIE_BATTLE_ACTION_TARGETS_OFFSET + sizeof(BattleTargetList)] = {0};
    void *area_targets[] = {target_actors[0], target_actors[2], target_actors[1]};
    BattleTargetList area = {.count = 3, .entries = area_targets};
    DWORD area_flags = REVERIE_BATTLE_TARGET_ALLY | REVERIE_BATTLE_TARGET_ENEMY;
    CopyMemory(reaction_action + REVERIE_BATTLE_ACTION_FLAGS_OFFSET, &area_flags, sizeof(area_flags));
    CopyMemory(reaction_action + REVERIE_BATTLE_ACTION_SELECTED_TARGET_OFFSET, &area_targets[0], sizeof(void *));
    CopyMemory(reaction_action + REVERIE_BATTLE_ACTION_TARGETS_OFFSET, &area, sizeof(area));
    assert(reaction_has_enemy_target(reaction_action, REVERIE_BATTLE_CRAFT));
    assert(reaction_has_enemy_target(reaction_action, REVERIE_BATTLE_FIRST_ART_KIND));
    assert(!reaction_has_enemy_target(reaction_action, REVERIE_BATTLE_BASIC_ATTACK));
    area_flags = REVERIE_BATTLE_TARGET_ALLY;
    CopyMemory(reaction_action + REVERIE_BATTLE_ACTION_FLAGS_OFFSET, &area_flags, sizeof(area_flags));
    assert(!reaction_has_enemy_target(reaction_action, REVERIE_BATTLE_FIRST_ART_KIND));

    assert(reaction_hp_bonus(10000, 14000, 5) == 700);
    assert(reaction_hp_bonus(13895, 14000, 5) == 105);
    assert(reaction_hp_bonus(14000, 14000, 5) == 0);
    assert(reaction_hp_bonus(0, 14000, 5) == 0);
    assert(reaction_hp_bonus(10, 0, 5) == 0);
    unsigned char hp_actor[REVERIE_BATTLE_ENTRY_HP_OFFSET + 2 * sizeof(DWORD)] = {0};
    const DWORD hp_values[] = {10000, 14000};
    CopyMemory(hp_actor + REVERIE_BATTLE_ENTRY_HP_OFFSET, hp_values, sizeof(hp_values));
    battle_adjust_hp = inspect_heal;
    grant_reaction_heal(hp_actor, 12);
    assert(heal_adjustment == -1680);
    battle_adjust_hp = NULL;

    unsigned char cp_actor[REVERIE_BATTLE_ENTRY_CP_OFFSET + 2 * sizeof(WORD)] = {0};
    WORD cp_values[] = {200, 200};
    CopyMemory(cp_actor + REVERIE_BATTLE_ENTRY_CP_OFFSET, cp_values, sizeof(cp_values));
    assert(!reaction_can_gain_cp(cp_actor));
    cp_values[0] = 175;
    CopyMemory(cp_actor + REVERIE_BATTLE_ENTRY_CP_OFFSET, cp_values, sizeof(cp_values));
    assert(reaction_can_gain_cp(cp_actor));

    const DWORD stock_attack = 0x80 | REVERIE_BATTLE_TARGET_ENEMY;
    const DWORD friendly_attack = stock_attack | REVERIE_BATTLE_TARGET_ALLY;
    assert(basic_attack_target_flags(stock_attack, targets[0]) == stock_attack);
    assert(basic_attack_target_flags(stock_attack, targets[2]) == friendly_attack);
    assert(basic_attack_target_flags(friendly_attack, targets[0]) == stock_attack);
    assert(basic_attack_target_flags(friendly_attack, NULL) == stock_attack);
    assert(basic_attack_target_flags(REVERIE_BATTLE_TARGET_ALLY, targets[0]) == REVERIE_BATTLE_TARGET_ALLY);

    target_actors[1][REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = 0;
    target_actors[3][REVERIE_BATTLE_ENTRY_SIDE_OFFSET] = 0;
    assert(!prioritize_enemy_targets(&selection, &cursor) && cursor == 1);

    OnlinePose commands = {.attack = 10, .interact = 20, .recall = 30};
    OnlineGuestActions first = {0}, other = {0};
    queue_online_actions(&first, &commands, 1000);
    assert(!first.attack && !first.interact && !first.recall);
    ++commands.attack;
    ++commands.recall;
    queue_online_actions(&first, &commands, 1050);
    queue_online_actions(&other, &commands, 1050);
    assert(take_online_attack(&first, 1050));
    assert(!take_online_attack(&first, 1050) && !other.attack && !other.recall);
    assert(take_online_action(&first.recall));
    assert(!take_online_action(&first.interact));
    queue_online_actions(&first, &commands, 1100);
    assert(!first.attack && !first.recall);
    commands.attack += 2;
    queue_online_actions(&first, &commands, 1110);
    --commands.attack;
    queue_online_actions(&first, &commands, 1120);
    ++commands.attack;
    assert(take_online_attack(&first, 1120));
    assert(take_online_attack(&first, 1121));
    assert(!take_online_attack(&first, 1122));
    ++commands.attack;
    queue_online_actions(&first, &commands, 1130);
    assert(!take_online_attack(&first, 1430));
    ++commands.interact;
    queue_online_actions(&other, &commands, 1150);
    assert(take_online_interaction(&other, 1449) && !first.interact);
    assert(!take_online_interaction(&other, 1449));
    ++commands.interact;
    queue_online_actions(&other, &commands, 1450);
    queue_online_actions(&other, &commands, 1700);
    assert(!take_online_interaction(&other, 1750));
    other.recall_ack = 10;
    reset_guest_input(&other);
    queue_online_actions(&other, &commands, 1800);
    assert(!other.interact && other.recall_ack == 10);

    OnlineMotion motion = {0};
    OnlinePose pose = {.time = 10, .orientation = {0, 6.2f, 0, 0}};
    accept_online_motion(&motion, field, &actor, &pose, 1000);
    assert(interpolate_online_pose(&motion, 1000).position[0] == 0.0f);
    assert(motion.moving_until == 0);
    pose.time = 20;
    pose.position[0] = 2.0f;
    pose.orientation[1] = 0.1f;
    accept_online_motion(&motion, field, &actor, &pose, 1050);
    const OnlinePose middle = interpolate_online_pose(&motion, 1075);
    assert(middle.position[0] > 0.8f && middle.position[0] < 1.2f);
    assert(middle.orientation[1] > 6.2f && middle.orientation[1] < 6.4f);
    assert(interpolate_online_pose(&motion, 1105).position[0] == 2.0f);
    assert(motion.moving_until == 1180);
    accept_online_motion(&motion, field, &actor, &pose, 1100);
    assert(motion.started == 1050);
    pose.time = 30;
    pose.position[0] = 18.0f;
    accept_online_motion(&motion, field, &actor, &pose, 1110);
    assert(interpolate_online_pose(&motion, 1110).position[0] == 18.0f);
    assert(motion.moving_until == 0);

    /* Irregular arrivals adjust the blend; stationary acknowledgements do not restart it. */
    pose.time = 40;
    pose.position[0] = 20.0f;
    accept_online_motion(&motion, field, &actor, &pose, 1200);
    assert(motion.duration_ms == 90);
    assert(interpolate_online_pose(&motion, 1245).position[0] == 19.0f);
    pose.time = 50;
    ++pose.attack;
    accept_online_motion(&motion, field, &actor, &pose, 1250);
    assert(motion.started == 1200 && motion.target.attack == 1);
    assert(interpolate_online_pose(&motion, 1290).position[0] == 20.0f);
    pose.time = 49;
    pose.position[0] = 16.0f;
    accept_online_motion(&motion, field, &actor, &pose, 1260);
    assert(motion.target.position[0] == 20.0f && motion.received == 1250);
    assert(online_motion_current(&motion, field, &actor, 1749));
    assert(!online_motion_current(&motion, field, &actor, 1750));
    assert(!online_motion_current(&motion, field, &next_actor, 1251));

    OnlineMotion quick_motion = {0};
    OnlinePose quick_pose = {.time = 1};
    accept_online_motion(&quick_motion, field, &actor, &quick_pose, 1000);
    ++quick_pose.time;
    quick_pose.position[0] = 1.0f;
    accept_online_motion(&quick_motion, field, &actor, &quick_pose, 1033);
    assert(interpolate_online_pose(&quick_motion, 1066).position[0] == 1.0f);
    ++quick_pose.time;
    quick_pose.position[0] = 0.0f;
    accept_online_motion(&quick_motion, field, &actor, &quick_pose, 1066);
    assert(interpolate_online_pose(&quick_motion, 1066).position[0] == 1.0f);
    assert(interpolate_online_pose(&quick_motion, 1099).position[0] == 0.0f);

    pose.time = 60;
    pose.position[0] = 21.0f;
    accept_online_motion(&motion, field, &actor, &pose, 1440);
    assert(motion.duration_ms == ONLINE_MOTION_MAX_MS);
    pose.time = 70;
    pose.position[0] = 22.0f;
    accept_online_motion(&motion, field, &actor, &pose, 1690);
    assert(interpolate_online_pose(&motion, 1690).position[0] == 22.0f);
    assert(motion.moving_until == 0);

    /* FieldMap owners live at different addresses in the two game instances. */
    static unsigned char map_owner[REVERIE_FIELD_MAP_NAME_OFFSET + REVERIE_FIELD_MAP_NAME_SIZE];
    static unsigned char peer_map_owner[sizeof(map_owner)];
    void *map_owner_pointer = map_owner;
    void *peer_map_owner_pointer = peer_map_owner;
    CopyMemory(field + REVERIE_FIELD_MAP_OWNER_OFFSET, &map_owner_pointer, sizeof(void *));
    CopyMemory(interaction_field + REVERIE_FIELD_MAP_OWNER_OFFSET, &peer_map_owner_pointer, sizeof(void *));
    CopyMemory(map_owner + REVERIE_FIELD_MAP_NAME_OFFSET, "a2001", sizeof("a2001"));
    CopyMemory(peer_map_owner + REVERIE_FIELD_MAP_NAME_OFFSET, "A2001", sizeof("A2001"));
    online_room_scope = 27;
    const DWORD first_scene = read_online_scene(field);
    assert(first_scene && read_online_scene(interaction_field) == first_scene);
    CopyMemory(peer_map_owner + REVERIE_FIELD_MAP_NAME_OFFSET, "a2003", sizeof("a2003"));
    const DWORD second_scene = read_online_scene(interaction_field);
    assert(second_scene && second_scene != first_scene);
    assert(!read_online_scene(NULL));
    assert(!online_scene_key(27, (const char[REVERIE_FIELD_MAP_NAME_SIZE]){"../a2003"}));
    assert(online_scene_key(28, (const char[REVERIE_FIELD_MAP_NAME_SIZE]){"a2003"}) != second_scene);
    assert(bind_online_map(field, first_scene));
    online_encounter_token = 0x107d1;
    online_guest_active_encounter = online_encounter_token;
    online_local_pose.scene = online_scene;
    assert(bind_online_map(field, first_scene) && online_encounter_token && online_local_pose.scene);
    /* The engine can reuse the FieldMap object when it loads a different resource. */
    assert(bind_online_map(field, second_scene));
    assert(!online_encounter_token && !online_guest_active_encounter && !online_local_pose.scene);
    assert(!bind_online_map(interaction_field, 0) && !online_scene);

    assert(!online_motion_current(&motion, interaction_field, &actor, 1690));
    pose.time = 5;
    pose.position[0] = -30.0f;
    accept_online_motion(&motion, interaction_field, &actor, &pose, 1700);
    assert(interpolate_online_pose(&motion, 1700).position[0] == -30.0f);
    assert(!online_motion_current(&motion, field, &actor, 1700));

    MSG lobby_key = {.message = WM_KEYDOWN, .wParam = VK_F8};
    companion_keyboard_message(HC_ACTION, PM_REMOVE, (LPARAM)&lobby_key);
    assert(InterlockedExchange(&f8_key_queued, 0) == 1);
    lobby_key.lParam = 1L << 30;
    companion_keyboard_message(HC_ACTION, PM_REMOVE, (LPARAM)&lobby_key);
    assert(InterlockedExchange(&f8_key_queued, 0) == 0);

    OnlinePose clock = {.time = 10000000, .encounter = 0x107d1,
                        .battle_flags = ONLINE_BATTLE | ONLINE_CLOCK,
                        .battle_turn = 10, .battle_fighter = 29, .remaining_ms = 400};
    assert(valid_online_battle(&clock));
    assert(online_remaining_ms(&clock, 11200000) == 280);
    assert(online_clock_matches(&clock, 0x107d1, 29));
    assert(!online_clock_matches(&clock, 0x207d1, 29));
    assert(!online_clock_matches(&clock, 0x107d1, 30));
    assert(online_remaining_ms(&clock, 15000000) == 0);
    clock.battle_flags |= ONLINE_PAUSED;
    assert(valid_online_battle(&clock));
    assert(online_remaining_ms(&clock, 15000000) == 400);
    clock.encounter = 0;
    assert(!valid_online_battle(&clock));

    OnlinePose readiness = {.encounter = 0x107d1, .battle_turn = 10, .battle_fighter = 29,
                            .battle_flags = ONLINE_BATTLE | ONLINE_READY};
    assert(valid_online_battle(&readiness));
    assert(online_guest_ready(&readiness, 0x107d1, 10, 29));
    assert(!online_guest_ready(&readiness, 0x207d1, 10, 29));
    assert(!online_guest_ready(&readiness, 0x107d1, 11, 29));
    assert(!online_guest_ready(&readiness, 0x107d1, 10, 30));
    const XINPUT_GAMEPAD neutral = {0};
    set_online_pad_revision(&readiness, 1);
    assert(!online_guest_ready_for_menu(&readiness, 0x107d1, 10, 29, 2));
    assert(online_guest_ready_for_menu(&readiness, 0x107d1, 10, 29, 1));
    encode_online_pad(&readiness, &neutral, REVERIE_BATTLE_MAIN_MENU, 29);
    assert(online_guest_ready_for_menu(&readiness, 0x107d1, 10, 29, 0));
    readiness.remaining_ms = 1;
    assert(!valid_online_battle(&readiness));
    readiness.battle_flags = ONLINE_BATTLE;
    assert(!online_guest_ready(&readiness, 0x107d1, 10, 29));

    OnlineBattleReadiness group = {.participants = 0x7, .deadline = 5000, .ready = 0x5};
    assert(!accept_online_battle_readiness(&group, 4999));
    assert(accept_online_battle_readiness(&group, 5000));
    assert(group.participants == 0x7 && group.expired == 0x2);
    group = (OnlineBattleReadiness){.participants = 0x7, .deadline = 9000, .ready = 0x7,
                                   .recovery_remaining = ONLINE_BATTLE_RECOVERY_MS};
    assert(accept_online_battle_readiness(&group, 5100));
    group.ready = 0x5;
    assert(!accept_online_battle_readiness(&group, 5200));
    assert(!accept_online_battle_readiness(&group, 5700));
    group.ready = 0x7;
    assert(accept_online_battle_readiness(&group, 6000));
    assert(group.expired == 0 && group.recovery_remaining == 7200);
    group.ready = 0x3;
    assert(!accept_online_battle_readiness(&group, 6100));
    assert(!accept_online_battle_readiness(&group, 13299));
    assert(accept_online_battle_readiness(&group, 13300));
    assert(group.expired == 0x4 && !group.recovery_remaining);
    group.ready = 0x7;
    assert(accept_online_battle_readiness(&group, 13500));
    assert(group.expired == 0x4);

    OnlinePartyResources resources = {.count = 2, .members = {{29, 500, 60, 100}, {32, 250, 12, 50}}};
    OnlinePose resource_turn = {.scene = 27, .encounter = 100, .battle_turn = 2};
    assert(!online_resources_match_turn(&resources, &resource_turn, 100));
    CopyMemory(resources.magic, online_resources_magic, sizeof(resources.magic));
    resources.scene = resource_turn.scene;
    resources.encounter = resource_turn.encounter;
    resources.turn = resource_turn.battle_turn;
    resources.time = 100;
    assert(online_resources_match_turn(&resources, &resource_turn, 101));
    assert(!online_resources_match_turn(&resources, &resource_turn, 99));
    assert(!online_resources_match_turn(&resources, &resource_turn, 5000101));
    const OnlineAppliedResources applied_menu = {&resources, 27, 100, 2, 1};
    OnlineCommandMenu host_menu = {0};
    assert(observe_online_command_menu(&host_menu, REVERIE_BATTLE_MAIN_MENU) && host_menu.revision == 1);
    assert(!observe_online_command_menu(&host_menu, REVERIE_BATTLE_MAIN_MENU));
    assert(!observe_online_command_menu(&host_menu, 7));
    assert(!observe_online_command_menu(&host_menu, 1));
    assert(observe_online_command_menu(&host_menu, REVERIE_BATTLE_MAIN_MENU) && host_menu.revision == 2);
    encode_online_pad(&resource_turn, &neutral, REVERIE_BATTLE_MAIN_MENU, 29);
    set_online_pad_revision(&resource_turn, 1);
    assert(online_menu_applied(&applied_menu, &resource_turn, &resources));
    assert(!online_menu_snapshot_needed(&applied_menu, &resource_turn, &resources, 2));
    assert(!online_guest_menu_needs_cancel(&applied_menu, &resource_turn, &resources, 7));
    assert(!online_resources_match_turn(&resources, &resource_turn, 101));
    resources.revision = 1;
    assert(online_resources_match_turn(&resources, &resource_turn, 101));
    set_online_pad_revision(&resource_turn, 2);
    assert(!online_menu_applied(&applied_menu, &resource_turn, &resources));
    assert(online_menu_snapshot_needed(&applied_menu, &resource_turn, &resources, 2));
    assert(!online_menu_snapshot_needed(&applied_menu, &resource_turn, &resources, 7));
    assert(!online_resources_match_turn(&resources, &resource_turn, 101));
    assert(online_guest_menu_needs_cancel(&applied_menu, &resource_turn, &resources, 7));
    assert(!online_guest_menu_needs_cancel(&applied_menu, &resource_turn, &resources, 2));
    assert(!online_guest_menu_needs_cancel(&applied_menu, &resource_turn, &resources, 12));
    resources.revision = 2;
    assert(online_resources_match_turn(&resources, &resource_turn, 101));
    set_online_pad_revision(&resource_turn, 1);
    OnlineAppliedResources newer_menu = applied_menu;
    newer_menu.revision = 2;
    assert(!online_menu_snapshot_needed(&newer_menu, &resource_turn, &resources, 2));
    ++resource_turn.battle_turn;
    assert(!online_resources_match_turn(&resources, &resource_turn, 101));
    const OnlinePartyMember current_resources[4] = {{29, 750, 55, 100}, {32, 150, 12, 80}};
    const DWORD max_hp[4] = {900, 400};
    const WORD max_ep[4] = {70, 40};
    int deltas[4][3];
    DWORD guest_slots[4];
    static unsigned char at_battle[REVERIE_BATTLE_AT_MANAGER_OFFSET + sizeof(void *)];
    unsigned char at_manager[0x338] = {0}, at_queue[0x340] = {0};
    unsigned char at_nodes[2][0x370] = {{0}};
    void *at_entries[] = {at_nodes[0], at_nodes[1]};
    const void *at_fighters[] = {&current_resources[0], &current_resources[1]};
    void *manager_ptr = at_manager, *queue_ptr = at_queue, *entries_ptr = at_entries;
    const void *at_vtable = (const unsigned char *)GetModuleHandleW(NULL) + REVERIE_BATTLE_AT_MANAGER_VTABLE_RVA;
    const DWORD at_count = ARRAYSIZE(at_entries);
    CopyMemory(at_battle + REVERIE_BATTLE_AT_MANAGER_OFFSET, &manager_ptr, sizeof(manager_ptr));
    CopyMemory(at_manager, &at_vtable, sizeof(at_vtable));
    CopyMemory(at_manager + 0x330, &queue_ptr, sizeof(queue_ptr));
    CopyMemory(at_queue + 0x330, &at_count, sizeof(at_count));
    CopyMemory(at_queue + 0x338, &entries_ptr, sizeof(entries_ptr));
    for (unsigned i = 0; i < ARRAYSIZE(at_nodes); ++i)
        CopyMemory(at_nodes[i] + 0x348, &at_fighters[i], sizeof(at_fighters[i]));
    pack_online_turn_timing(&resources.members[0], &(const OnlineAtRecord){.delay = 9, .extra = -1});
    pack_online_turn_timing(&resources.members[1], &(const OnlineAtRecord){.delay = 40, .extra = 6});
    at_nodes[1][0x368] = 2;
    assert(!apply_online_turn_queue(&resources, at_fighters, at_battle));
    assert(at_nodes[0][0x35c] == 0);
    at_nodes[1][0x368] = 0;
    assert(apply_online_turn_queue(&resources, at_fighters, at_battle));
    int repaired[2];
    CopyMemory(repaired, at_nodes[0] + 0x35c, sizeof(repaired));
    assert(repaired[0] == 9 && repaired[1] == -1);
    CopyMemory(repaired, at_nodes[1] + 0x35c, sizeof(repaired));
    assert(repaired[0] == 40 && repaired[1] == 6);
    OnlineAtQueue tied_queue;
    assert(read_online_at_queue(at_battle, &tied_queue));
    unsigned char *candidate_nodes[] = {at_nodes[0], at_nodes[1]};
    OnlineAtCandidates candidates = {ARRAYSIZE(candidate_nodes), candidate_nodes};
    OnlinePartyResources tied_host = resources;
    tied_host.members[1].ep = (1u << 16) | (WORD)tied_host.members[1].ep;
    tied_host.members[1].cp = (WORD)tied_host.members[1].cp;
    tied_queue.records[1].extra = -1;
    assert(!prefer_online_tied_turn(&candidates, &tied_queue, &tied_host, at_fighters, 32));
    assert(candidate_nodes[0] == at_nodes[0]);
    tied_queue.records[1].delay = tied_queue.records[0].delay;
    tied_queue.records[0].flags = 2;
    assert(!prefer_online_tied_turn(&candidates, &tied_queue, &tied_host, at_fighters, 32));
    tied_queue.records[0].flags = 0;
    assert(!prefer_online_tied_turn(&candidates, &tied_queue, &tied_host, at_fighters, 29));
    assert(prefer_online_tied_turn(&candidates, &tied_queue, &tied_host, at_fighters, 32));
    assert(candidate_nodes[0] == at_nodes[1] && candidate_nodes[1] == at_nodes[0]);
    assert(!prefer_online_tied_turn(&candidates, &tied_queue, &tied_host, at_fighters, 32));
    CopyMemory(repaired, at_nodes[0] + 0x35c, sizeof(repaired));
    assert(repaired[0] == 9 && repaired[1] == -1);
    assert(online_party_resource_deltas(&resources, current_resources, max_hp, max_ep, 29, deltas, guest_slots));
    assert(deltas[0][0] == 250 && deltas[0][1] == -5 && deltas[0][2] == 0);
    assert(deltas[1][0] == -100 && deltas[1][1] == 0 && deltas[1][2] == 30);
    OnlinePartyMember down[4];
    CopyMemory(down, current_resources, sizeof(down));
    down[1].hp = 0;
    assert(online_party_resource_deltas(&resources, down, max_hp, max_ep, 29, deltas, guest_slots));
    assert(deltas[1][0] == -250);
    OnlinePartyResources missing_at = resources;
    missing_at.members[1].ep &= 0xffff;
    missing_at.members[1].cp &= 0xffff;
    assert(!online_party_resource_deltas(&missing_at, down, max_hp, max_ep, 29, deltas, guest_slots));
    test_online_stats();
    test_inventory_restore();
    test_battle_positions_restore();
    test_full_at_restore();
    test_at_factory_capture();
    test_pending_at_cache_lifetime();
    test_missing_at_repair();
    test_multiple_missing_at();
    test_both_missing_at_roles();
    test_empty_at_repair();
    test_empty_at_candidate_retry();
    test_opening_at_candidates();
    test_enemy_rolls();
    test_at_ui_reconstruction();
    test_online_bp();
    const OnlineRevival revival = {
        &revival_step, inspect_revival_remove, inspect_revival_status,
        inspect_revival_motion, inspect_revival_delay, inspect_revival_knockout
    };
    unsigned char revive_target[REVERIE_BATTLE_STATUS_TABLE_OFFSET + sizeof(void *)] = {0};
    void *status_table = &revival_status;
    CopyMemory(revive_target + REVERIE_BATTLE_STATUS_TABLE_OFFSET, &status_table, sizeof(status_table));
    revival_status = REVERIE_KO_STATUS_MASK;
    assert(!apply_online_revival(&revival, revive_target, &resources.members[1], inspect_revival_heal));
    assert(revival_step == 2);
    revival_step = 0;
    revival_clear_succeeds = TRUE;
    assert(apply_online_revival(&revival, revive_target, &resources.members[1], inspect_revival_heal));
    assert(revival_step == 7 && heal_adjustment == 250);
    OnlinePartyResources reordered = resources;
    reordered.members[0] = resources.members[1];
    reordered.members[1] = resources.members[0];
    assert(online_party_resource_deltas(&reordered, current_resources, max_hp, max_ep, 29, deltas, guest_slots));
    assert(guest_slots[0] == 1 && guest_slots[1] == 0);
    assert(deltas[0][0] == -100 && deltas[0][2] == 30 && deltas[1][0] == 250);
    reordered.members[1] = reordered.members[0];
    assert(!online_party_resource_deltas(&reordered, current_resources, max_hp, max_ep, 29, deltas, guest_slots));
    resources.members[1] = (OnlinePartyMember){32, 0, 12, 50};
    assert(online_party_resource_deltas(&resources, current_resources, max_hp, max_ep, 29, deltas, guest_slots));
    assert(deltas[1][0] == 150);
    assert(!online_party_resource_deltas(&resources, current_resources, max_hp, max_ep, 32, deltas, guest_slots));
    resources.members[1] = (OnlinePartyMember){32, 250, 41, 50};
    assert(!online_party_resource_deltas(&resources, current_resources, max_hp, max_ep, 29, deltas, guest_slots));
    resources.members[1] = (OnlinePartyMember){33, 250, 20, 50};
    assert(!online_party_resource_deltas(&resources, current_resources, max_hp, max_ep, 29, deltas, guest_slots));
    OnlinePartyMember enemy_remote = {.actor = 65536 + 200, .hp = 700};
    const OnlinePartyMember enemy_current = {.actor = 65536 + 200, .hp = 800};
    int enemy_delta;
    assert(online_enemy_hp_delta(&enemy_remote, &enemy_current, 900, &enemy_delta) && enemy_delta == 100);
    enemy_remote.hp = 0;
    assert(online_enemy_hp_delta(&enemy_remote, &enemy_current, 900, &enemy_delta) && enemy_delta == 800);
    assert(!online_enemy_hp_delta(&enemy_current, &enemy_remote, 900, &enemy_delta));
    heal_adjustment = 0;
    apply_online_hp_delta(&actor, 500, -75, NULL, NULL, inspect_heal);
    assert(heal_adjustment == 75);
    apply_online_hp_delta(&actor, 0, 125, NULL, inspect_heal, NULL);
    assert(heal_adjustment == 125);
    apply_online_hp_delta(&actor, 25, 20, inspect_heal, NULL, NULL);
    assert(heal_adjustment == 20);

    static unsigned char seat_models[5][REVERIE_CHARACTER_ID_OFFSET + sizeof(WORD)];
    unsigned char seat_entries[5][REVERIE_CURRENT_ACTOR_OFFSET + sizeof(void *)] = {{0}};
    const WORD seat_ids[] = {29, 32, 33, 34, 61};
    for (unsigned i = 0; i < ARRAYSIZE(seat_ids); ++i) {
        void *model = seat_models[i];
        CopyMemory(seat_models[i] + REVERIE_CHARACTER_ID_OFFSET, &seat_ids[i], sizeof(WORD));
        CopyMemory(seat_entries[i] + REVERIE_CURRENT_ACTOR_OFFSET, &model, sizeof(model));
        if (i < ARRAYSIZE(members)) members[i] = seat_entries[i];
    }
    online_local_actor = 29;
    online_peer_actor = 32;
    online_extra_actors[0] = 33;
    online_extra_actors[1] = 34;
    online_encounter_token = 0x107d1;
    online_battle_readiness.participants = 7;
    online_battle_readiness.expired = 4;
    assert(online_owner_for_battle_position(formation, seat_entries[3], 34) == 29);
    online_battle_readiness.expired = 0;
    assert(online_owner_for_battle_position(formation, seat_entries[3], 34) == 34);
    members[3] = seat_entries[4];
    assert(online_owner_for_battle_position(formation, seat_entries[4], 61) == 34);
    online_battle_readiness.participants = 3;
    assert(online_owner_for_battle_position(formation, seat_entries[4], 61) == 29);
    ++online_encounter_token;
    online_battle_readiness.participants = 7;
    assert(online_owner_for_battle_position(formation, seat_entries[4], 61) == 29);
    online_local_actor = online_peer_actor = 0;
    online_extra_actors[0] = online_extra_actors[1] = 0xffff;
    online_encounter_token = 0;
    online_battle_readiness = (OnlineBattleReadiness){0};
    online_battle_seats = (OnlineBattleSeats){0};

    OnlineButtonPulse pulse = {0};
    XINPUT_GAMEPAD pressed = {.buttons = 0x1000, .thumb_lx = 123};
    XINPUT_GAMEPAD released = {.thumb_lx = -456};
    XINPUT_GAMEPAD held = sustain_online_buttons(&pulse, pressed, 27, 100, 2, 2, 1, 29, TRUE, 1000);
    assert(held.buttons == 0x1000 && held.thumb_lx == 123);
    held = sustain_online_buttons(&pulse, released, 27, 100, 2, 2, 1, 29, TRUE, 1010);
    assert(held.buttons == 0x1000 && held.thumb_lx == -456);
    held = sustain_online_buttons(&pulse, released, 27, 100, 2, 2, 1, 29, TRUE, 1099);
    assert(held.buttons == 0x1000);
    held = sustain_online_buttons(&pulse, released, 27, 100, 2, 2, 1, 29, TRUE, 1100);
    assert(!held.buttons);
    for (unsigned scope = 0; scope < 6; ++scope) {
        pulse = (OnlineButtonPulse){0};
        sustain_online_buttons(&pulse, pressed, 27, 100, 2, 2, 1, 29, TRUE, 2000);
        held = sustain_online_buttons(&pulse, released, scope == 0 ? 28 : 27,
            scope == 1 ? 101 : 100, scope == 2 ? 3 : 2, scope == 3 ? 4 : 2,
            scope == 4 ? 2 : 1, scope == 5 ? 32 : 29, TRUE, 2010);
        assert(!held.buttons);
    }
    pulse = (OnlineButtonPulse){0};
    sustain_online_buttons(&pulse, pressed, 27, 100, 2, 2, 1, 29, TRUE, 3000);
    held = sustain_online_buttons(&pulse, pressed, 27, 100, 2, 2, 1, 29, FALSE, 3010);
    assert(!held.buttons && !held.thumb_lx);
    held = sustain_online_buttons(&pulse, released, 27, 100, 2, 2, 1, 29, TRUE, 3020);
    assert(!held.buttons);
    const XINPUT_GAMEPAD network_pad = {.buttons = 0x1001, .left_trigger = 128,
                                       .thumb_lx = -123, .thumb_ry = 3000};
    OnlinePose pad_pose = {.time = online_time()};
    XINPUT_GAMEPAD decoded_pad = {0};
    encode_online_pad(&pad_pose, &network_pad, 2, 34);
    assert(online_pad_owner(&pad_pose) == 34);
    assert(decode_online_pad(&pad_pose, &decoded_pad, 2));
    assert(memcmp(&network_pad, &decoded_pad, sizeof(network_pad)) == 0);
    OnlinePose changed_command = pad_pose;
    ++changed_command.time;
    changed_command.remaining_ms = 4800;
    assert(!online_command_frame_changed(&pad_pose, &changed_command));
    changed_command.attack ^= 0x1000;
    assert(online_command_frame_changed(&pad_pose, &changed_command));
    changed_command = pad_pose;
    changed_command.interact ^= 0x10000;
    assert(online_command_frame_changed(&pad_pose, &changed_command));
    changed_command = pad_pose;
    changed_command.position[0] += 1;
    assert(online_command_frame_changed(&pad_pose, &changed_command));
    changed_command = pad_pose;
    encode_online_target(&changed_command, 65570, REVERIE_BATTLE_CRAFT);
    assert(online_command_frame_changed(&pad_pose, &changed_command));
    changed_command = pad_pose;
    changed_command.orientation[3] = 4;
    assert(online_command_frame_changed(&pad_pose, &changed_command));
    encode_online_target(&pad_pose, 65570, REVERIE_BATTLE_CRAFT);
    assert(decode_online_target(&pad_pose) == 65570 && pad_pose.position[3] == REVERIE_BATTLE_CRAFT);
    OnlineTargetPicker remote_picker = {.keys = {3, 65570, 8}, .count = 3};
    assert(online_target_index(&remote_picker, decode_online_target(&pad_pose)) == 1);
    remote_picker.keys[2] = 65570;
    assert(online_target_index(&remote_picker, decode_online_target(&pad_pose)) == -1);
    assert(online_target_index(&remote_picker, 0) == -1);
    assert(!decode_online_pad(&pad_pose, &decoded_pad, 4));
    pad_pose.orientation[3] = 2.5f;
    assert(!decode_online_pad(&pad_pose, &decoded_pad, 2));
    pad_pose.orientation[3] = 2.0f;
    pad_pose.time -= ONLINE_PAD_EXPIRY_MS * 10000ull;
    assert(!decode_online_pad(&pad_pose, &decoded_pad, 2));
    route_online_pad(&network_pad);
    XINPUT_STATE routed;
    assert(copy_routed_online_pad(&routed) && routed.gamepad.buttons == network_pad.buttons);
    route_online_pad(NULL);
    assert(!copy_routed_online_pad(&routed));

    GuestTurn guest = {0};
    clock.encounter = 0x107d1;
    clock.battle_flags = ONLINE_BATTLE | ONLINE_TIMEOUT;
    clock.remaining_ms = 0;
    track_online_guest_turn(&guest, battle, &actor, clock.encounter, 2);
    assert(!accept_guest_timeout(&guest, &clock, 29));
    clock.battle_flags = ONLINE_BATTLE | ONLINE_CLOCK;
    assert(!accept_guest_timeout(&guest, &clock, 29) && guest.armed_turn == 10);
    clock.battle_flags = ONLINE_BATTLE | ONLINE_TIMEOUT;
    assert(!accept_guest_timeout(&guest, &clock, 30));
    ++clock.battle_turn;
    assert(!accept_guest_timeout(&guest, &clock, 29));
    --clock.battle_turn;
    assert(accept_guest_timeout(&guest, &clock, 29));
    track_online_guest_turn(&guest, battle, &actor, clock.encounter, 1);
    assert(accept_guest_timeout(&guest, &clock, 29));
    track_online_guest_turn(&guest, battle, &actor, clock.encounter, 0);
    track_online_guest_turn(&guest, battle, &actor, clock.encounter, 2);
    clock.battle_flags = ONLINE_BATTLE | ONLINE_CLOCK;
    assert(!accept_guest_timeout(&guest, &clock, 29) && guest.armed_turn == 0);
    assert(guest.retired_turn == 10);
    ++clock.battle_turn;
    clock.battle_flags |= ONLINE_PAUSED;
    clock.orientation[3] = (float)REVERIE_BATTLE_MAIN_MENU;
    CopyMemory(clock.magic, online_pad_magic, sizeof(clock.magic));
    assert(online_guest_expects_next_turn(&guest, &clock));
    ++clock.battle_turn;
    assert(!online_guest_expects_next_turn(&guest, &clock));
    --clock.battle_turn;
    guest.preferred_turn = clock.battle_turn;
    assert(!online_guest_expects_next_turn(&guest, &clock));
    guest.preferred_turn = 0;
    clock.battle_flags &= ~ONLINE_PAUSED;
    assert(!online_guest_expects_next_turn(&guest, &clock));
    assert(!accept_guest_timeout(&guest, &clock, 29) && guest.armed_turn == 11);
    track_online_guest_turn(&guest, battle, &next_actor, clock.encounter, 2);
    clock.battle_flags = ONLINE_BATTLE | ONLINE_TIMEOUT;
    assert(!accept_guest_timeout(&guest, &clock, 29));

    puts("Field input smoke test passed");
    return 0;
}
