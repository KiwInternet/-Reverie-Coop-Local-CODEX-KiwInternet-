#include "battle_random.h"
#include <string.h>

static DWORD random_tls = TLS_OUT_OF_INDEXES;

BOOL battle_random_initialize(void) {
    if (random_tls == TLS_OUT_OF_INDEXES) random_tls = TlsAlloc();
    return random_tls != TLS_OUT_OF_INDEXES;
}

static BattleRandomScope *current_scope(void) {
    if (random_tls == TLS_OUT_OF_INDEXES) return NULL;
    const DWORD error = GetLastError();
    BattleRandomScope *scope = TlsGetValue(random_tls);
    SetLastError(error);
    return scope;
}

BOOL battle_random_enter(BattleRandomScope *scope, DWORD seed) {
    if (random_tls == TLS_OUT_OF_INDEXES) return FALSE;
    const DWORD error = GetLastError();
    *scope = (BattleRandomScope){.counter = seed, .previous = current_scope()};
    scope->entered = TlsSetValue(random_tls, scope);
    SetLastError(error);
    return scope->entered;
}

void battle_random_leave(BattleRandomScope *scope) {
    if (!scope->entered) return;
    const DWORD error = GetLastError();
    TlsSetValue(random_tls, scope->previous);
    scope->entered = FALSE;
    SetLastError(error);
}

DWORD battle_random_read(DWORD *native_counter) {
    BattleRandomScope *scope = current_scope();
    return scope ? scope->counter : *native_counter;
}

void battle_random_write(DWORD *native_counter, DWORD value) {
    BattleRandomScope *scope = current_scope();
    if (scope) scope->counter = value;
    else *native_counter = value;
}

DWORD battle_random_mix(DWORD value) {
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

SIZE_T battle_random_relay(BYTE *output, SIZE_T capacity, DWORD *native_counter, BYTE reg, BOOL writing) {
    if (!output || capacity < 256 || reg > 15 || reg == 4) return 0;
    BYTE *p = output;
    /* Preserve flags, all volatile integer registers and XMM0..5. Align dynamically:
       RNG instructions also occur in leaf functions with a different stack alignment. */
    const BYTE start[] = {0x9c, 0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52,
        0x41, 0x53, 0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xe4, 0xf0,
        0x48, 0x81, 0xec, 0x80, 0, 0, 0};
    memcpy(p, start, sizeof(start)); p += sizeof(start);
    for (BYTE i = 0; i < 6; ++i) {
        const BYTE save[] = {0xf3, 0x0f, 0x7f, (BYTE)(0x44 | (i << 3)), 0x24, (BYTE)(0x20 + i * 16)};
        memcpy(p, save, sizeof(save)); p += sizeof(save);
    }
    /* Saved register slots relative to RBP. -1 denotes a nonvolatile register
       not otherwise saved by this relay; RBP itself lives at offset zero. */
    static const signed char slots[16] = {56, 48, 40, -1, -1, 0, -1, -1, 32, 24, 16, 8, -1, -1, -1, -1};
    const signed char slot = slots[reg];
    if (writing) {
        if (slot >= 0) {
            const BYTE source[] = {0x8b, 0x55, (BYTE)slot}; /* mov edx,[rbp+saved source] */
            memcpy(p, source, sizeof(source)); p += sizeof(source);
        } else {
            if (reg >= 8) *p++ = 0x41;
            *p++ = 0x8b; *p++ = (BYTE)(0xd0 | (reg & 7));
        }
    }
    *p++ = 0x48; *p++ = 0xb9; /* mov rcx,native counter */
    const uintptr_t address = (uintptr_t)native_counter;
    memcpy(p, &address, 8); p += 8;
    *p++ = 0x48; *p++ = 0xb8;
    const uintptr_t callback = writing ? (uintptr_t)battle_random_write : (uintptr_t)battle_random_read;
    memcpy(p, &callback, 8); p += 8;
    *p++ = 0xff; *p++ = 0xd0;
    if (!writing) {
        *p++ = 0x89; *p++ = 0xc0; /* mov eax,eax: native MOV r32 zero-extends */
        if (slot >= 0) {
            const BYTE result[] = {0x48, 0x89, 0x45, (BYTE)slot};
            memcpy(p, result, sizeof(result)); p += sizeof(result);
        } else {
            if (reg >= 8) *p++ = 0x41;
            *p++ = 0x89; *p++ = (BYTE)(0xc0 | (reg & 7));
        }
    }
    for (BYTE i = 0; i < 6; ++i) {
        const BYTE restore[] = {0xf3, 0x0f, 0x6f, (BYTE)(0x44 | (i << 3)), 0x24, (BYTE)(0x20 + i * 16)};
        memcpy(p, restore, sizeof(restore)); p += sizeof(restore);
    }
    const BYTE finish[] = {0x48, 0x89, 0xec, 0x5d, 0x41, 0x5b, 0x41, 0x5a,
        0x41, 0x59, 0x41, 0x58, 0x5a, 0x59, 0x58, 0x9d, 0xc3};
    memcpy(p, finish, sizeof(finish)); p += sizeof(finish);
    return (SIZE_T)(p - output);
}
