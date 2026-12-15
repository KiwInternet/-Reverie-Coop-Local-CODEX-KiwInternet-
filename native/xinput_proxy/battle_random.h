#ifndef REVERIE_BATTLE_RANDOM_H
#define REVERIE_BATTLE_RANDOM_H
#include <windows.h>
#include <stdint.h>

typedef struct BattleRandomScope {
    DWORD counter;
    struct BattleRandomScope *previous;
    BOOL entered;
} BattleRandomScope;

typedef struct BattleRandomSite {
    DWORD rva;
    BYTE size, reg, writing;
    BYTE original[7];
} BattleRandomSite;

BOOL battle_random_initialize(void);
BOOL battle_random_enter(BattleRandomScope *scope, DWORD seed);
void battle_random_leave(BattleRandomScope *scope);
DWORD battle_random_read(DWORD *native_counter);
void battle_random_write(DWORD *native_counter, DWORD value);
/* Register IDs follow x86 encoding: EAX=0, ECX=1, ... R15D=15. RSP is invalid. */
SIZE_T battle_random_relay(BYTE *output, SIZE_T capacity, DWORD *native_counter, BYTE reg, BOOL writing);
DWORD battle_random_mix(DWORD value);
#endif
