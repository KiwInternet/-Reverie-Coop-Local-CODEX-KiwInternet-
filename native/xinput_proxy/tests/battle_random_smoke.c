#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../battle_random.h"

typedef struct ObservedState { ULONGLONG flags; BYTE xmm[6][16]; } ObservedState;

static DWORD run_relay(BYTE *memory, DWORD *native_counter, BYTE reg, BOOL writing, BOOL leaf_alignment,
                        ObservedState *observed) {
    assert(battle_random_relay(memory, 256, native_counter, reg, writing));
    BYTE *begin = memory + 512, *p = begin;
    const BYTE save[] = {0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57};
    memcpy(p, save, sizeof(save)); p += sizeof(save);
    const BYTE stack = leaf_alignment ? 0x20 : 0x28;
    const BYTE allocate[] = {0x48, 0x83, 0xec, stack};
    memcpy(p, allocate, sizeof(allocate)); p += sizeof(allocate);
    for (BYTE i = 0; i < 6; ++i) {
        const BYTE load[] = {0xf3, 0x0f, 0x6f, (BYTE)(0x05 | i << 3)};
        memcpy(p, load, sizeof(load)); p += sizeof(load);
        int32_t relative = (int32_t)((memory + 2048 + i * 16) - (p + 4));
        memcpy(p, &relative, 4); p += 4;
        for (BYTE j = 0; j < 16; ++j) memory[2048 + i * 16 + j] = (BYTE)(i * 17 + j);
    }
    if (reg >= 8) *p++ = 0x41;
    *p++ = (BYTE)(0xb8 | (reg & 7));
    const DWORD value = 0x87654321;
    memcpy(p, &value, 4); p += 4;
    *p++ = 0xf9; /* stc: MOV replacement must preserve flags */
    *p++ = 0xff; *p++ = 0x15;
    BYTE *displacement = p; p += 4;
    if (reg >= 8) *p++ = 0x41;
    *p++ = 0x8b; *p++ = (BYTE)(0xc0 | (reg & 7)); /* mov eax,source */
    *p++ = 0x9c; *p++ = 0x5a; /* capture flags without a C call */
    *p++ = 0x48; *p++ = 0xb9;
    const uintptr_t result = (uintptr_t)observed;
    memcpy(p, &result, 8); p += 8;
    const BYTE store_flags[] = {0x48, 0x89, 0x11};
    memcpy(p, store_flags, sizeof(store_flags)); p += sizeof(store_flags);
    for (BYTE i = 0; i < 6; ++i) {
        const BYTE store[] = {0xf3, 0x0f, 0x7f, (BYTE)(0x41 | i << 3), (BYTE)(8 + i * 16)};
        memcpy(p, store, sizeof(store)); p += sizeof(store);
    }
    const BYTE finish[] = {0x48, 0x83, 0xc4, stack, 0x41, 0x5f, 0x41, 0x5e,
        0x41, 0x5d, 0x41, 0x5c, 0x5f, 0x5e, 0x5d, 0x5b, 0xc3};
    memcpy(p, finish, sizeof(finish)); p += sizeof(finish);
    int32_t relative = (int32_t)(p - (displacement + 4));
    memcpy(displacement, &relative, 4);
    const uintptr_t destination = (uintptr_t)memory;
    memcpy(p, &destination, 8);
    FlushInstructionCache(GetCurrentProcess(), memory, 4096);
    return ((DWORD (*)(void))begin)();
}

static DWORD WINAPI other_thread(void *argument) {
    DWORD *counter = argument;
    const DWORD value = battle_random_read(counter);
    battle_random_write(counter, value + 3);
    return value;
}

int main(void) {
    assert(battle_random_initialize());
    DWORD native = 0xfedcba98;
    BYTE *memory = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    assert(memory);
    for (BYTE alignment = 0; alignment < 2; ++alignment) {
        for (BYTE reg = 0; reg < 16; ++reg) {
            if (reg == 4) continue;
            for (BYTE writing = 0; writing < 2; ++writing) {
                ObservedState state = {0};
                native = 0xfedcba98;
                const DWORD result = run_relay(memory, &native, reg, writing, alignment, &state);
                assert(result == (writing ? 0x87654321 : 0xfedcba98));
                assert(native == (writing ? 0x87654321 : 0xfedcba98));
                assert(state.flags & 1);
                for (BYTE i = 0; i < 6; ++i)
                    for (BYTE j = 0; j < 16; ++j) assert(state.xmm[i][j] == (BYTE)(i * 17 + j));
            }
        }
    }
    native = 123;
    BattleRandomScope outer, inner;
    SetLastError(0x1234);
    assert(battle_random_enter(&outer, 77));
    assert(GetLastError() == 0x1234 && battle_random_read(&native) == 77);
    battle_random_write(&native, 78);
    assert(native == 123 && battle_random_read(&native) == 78);
    assert(battle_random_enter(&inner, 999));
    battle_random_write(&native, 1000);
    battle_random_leave(&inner);
    assert(battle_random_read(&native) == 78 && native == 123);
    HANDLE thread = CreateThread(NULL, 0, other_thread, &native, 0, NULL);
    assert(thread && WaitForSingleObject(thread, 3000) == WAIT_OBJECT_0);
    DWORD value;
    assert(GetExitCodeThread(thread, &value) && value == 123 && native == 126);
    CloseHandle(thread);
    ObservedState state;
    assert(run_relay(memory, &native, 1, FALSE, FALSE, &state) == 78);
    assert(run_relay(memory, &native, 9, TRUE, TRUE, &state) == 0x87654321);
    assert(battle_random_read(&native) == 0x87654321 && native == 126);
    battle_random_leave(&outer);
    assert(battle_random_read(&native) == 126);
    VirtualFree(memory, 0, MEM_RELEASE);
    puts("Battle RNG relay smoke test passed (registers, flags, SIMD, stack alignment, TLS isolation)");
    return 0;
}
