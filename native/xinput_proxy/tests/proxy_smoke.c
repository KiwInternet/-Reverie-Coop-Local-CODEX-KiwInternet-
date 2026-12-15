#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdint.h>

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

typedef struct COOP_XINPUT_ROUTING_STATE {
    DWORD structure_version;
    DWORD exclusive_enabled;
    DWORD physical_controller;
} COOP_XINPUT_ROUTING_STATE;

typedef DWORD(WINAPI *GetStateFn)(DWORD, XINPUT_STATE *);
typedef DWORD(WINAPI *SetExclusiveFn)(DWORD);
typedef DWORD(WINAPI *DisableExclusiveFn)(void);
typedef DWORD(WINAPI *GetRoutingFn)(COOP_XINPUT_ROUTING_STATE *);

static int state_is_zero(const XINPUT_STATE *state) {
    const unsigned char *bytes = (const unsigned char *)state;
    size_t index;
    for (index = 0; index < sizeof(*state); ++index) {
        if (bytes[index] != 0) {
            return 0;
        }
    }
    return 1;
}

static FARPROC require_export(HMODULE module, const char *name) {
    FARPROC address = GetProcAddress(module, name);
    if (address == NULL) {
        fprintf(stderr, "missing export: %s\n", name);
    }
    return address;
}

static int make_test_input_path(const wchar_t *dll_path, wchar_t path[MAX_PATH]) {
    wchar_t *cursor;
    static const wchar_t file_name[] = L"reverie_coop_test.ini";
    DWORD full_length = GetFullPathNameW(dll_path, MAX_PATH, path, NULL);
    if (full_length == 0 || full_length >= MAX_PATH) {
        return 0;
    }
    cursor = path + full_length;
    while (cursor != path && cursor[-1] != L'\\' && cursor[-1] != L'/') {
        --cursor;
    }
    if ((size_t)(cursor - path) + (sizeof(file_name) / sizeof(file_name[0])) > MAX_PATH) {
        return 0;
    }
    lstrcpyW(cursor, file_name);
    return 1;
}

static int check_two_test_controllers(
    const wchar_t *path,
    GetStateFn get_state,
    GetStateFn get_physical_state,
    SetExclusiveFn set_exclusive,
    DisableExclusiveFn disable_exclusive
) {
    XINPUT_STATE state;
    int passed =
        WritePrivateProfileStringW(L"xinput", L"enabled", L"0", path) &&
        WritePrivateProfileStringW(L"xinput.physical0", L"enabled", L"1", path) &&
        WritePrivateProfileStringW(L"xinput.physical0", L"thumb_lx", L"20000", path) &&
        WritePrivateProfileStringW(L"xinput.physical1", L"enabled", L"1", path) &&
        WritePrivateProfileStringW(L"xinput.physical1", L"thumb_lx", L"-21000", path) &&
        get_state(0, &state) == ERROR_SUCCESS && state.gamepad.thumb_lx == 20000 &&
        get_state(1, &state) == ERROR_SUCCESS && state.gamepad.thumb_lx == -21000 &&
        set_exclusive(1) == ERROR_SUCCESS &&
        get_state(0, &state) == ERROR_SUCCESS && state.gamepad.thumb_lx == -21000 &&
        get_state(1, &state) == ERROR_DEVICE_NOT_CONNECTED && state_is_zero(&state) &&
        get_physical_state(0, &state) == ERROR_SUCCESS && state.gamepad.thumb_lx == 20000;
    return disable_exclusive() == ERROR_SUCCESS && passed;
}

int wmain(int argc, wchar_t **argv) {
    HMODULE module;
    GetStateFn get_state;
    GetStateFn get_physical_state;
    SetExclusiveFn set_exclusive;
    DisableExclusiveFn disable_exclusive;
    GetRoutingFn get_routing;
    COOP_XINPUT_ROUTING_STATE routing;
    XINPUT_STATE hidden_state;
    wchar_t test_input_path[MAX_PATH];
    DWORD passthrough_result;
    DWORD physical_result;

    if (argc != 2) {
        fwprintf(stderr, L"usage: %ls <proxy.dll>\n", argv[0]);
        return 2;
    }

    module = LoadLibraryW(argv[1]);
    if (module == NULL) {
        fwprintf(stderr, L"LoadLibraryW failed: %lu\n", GetLastError());
        return 3;
    }

    get_state = (GetStateFn)(uintptr_t)require_export(module, "XInputGetState");
    get_physical_state = (GetStateFn)(uintptr_t)require_export(
        module,
        "CoopXInputGetPhysicalState"
    );
    set_exclusive = (SetExclusiveFn)(uintptr_t)require_export(
        module,
        "CoopXInputSetExclusiveController"
    );
    disable_exclusive = (DisableExclusiveFn)(uintptr_t)require_export(
        module,
        "CoopXInputDisableExclusive"
    );
    get_routing = (GetRoutingFn)(uintptr_t)require_export(
        module,
        "CoopXInputGetRoutingState"
    );
    if (get_state == NULL || get_physical_state == NULL ||
        set_exclusive == NULL || disable_exclusive == NULL ||
        get_routing == NULL) {
        FreeLibrary(module);
        return 4;
    }

    if (!make_test_input_path(argv[1], test_input_path) ||
        GetFileAttributesW(test_input_path) != INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "expected a fresh path for the opt-in test input file\n");
        FreeLibrary(module);
        return 10;
    }
    if (
        !WritePrivateProfileStringW(L"xinput", L"enabled", L"1", test_input_path) ||
        !WritePrivateProfileStringW(L"xinput", L"buttons", L"4096", test_input_path)) {
        fprintf(stderr, "failed to create the opt-in test input file\n");
        DeleteFileW(test_input_path);
        FreeLibrary(module);
        return 10;
    }
    ZeroMemory(&hidden_state, sizeof(hidden_state));
    if (get_state(0, &hidden_state) != ERROR_SUCCESS ||
        (hidden_state.gamepad.buttons & 0x1000u) == 0) {
        fprintf(stderr, "test input did not produce an XInput A press\n");
        DeleteFileW(test_input_path);
        FreeLibrary(module);
        return 11;
    }
    if (!check_two_test_controllers(
            test_input_path, get_state, get_physical_state,
            set_exclusive, disable_exclusive
        )) {
        fprintf(stderr, "test controllers were not independent\n");
        DeleteFileW(test_input_path);
        FreeLibrary(module);
        return 13;
    }
    if (!DeleteFileW(test_input_path)) {
        fprintf(stderr, "failed to remove the opt-in test input file\n");
        FreeLibrary(module);
        return 12;
    }

    if (set_exclusive(4) != ERROR_INVALID_PARAMETER) {
        fprintf(stderr, "invalid controller index was accepted\n");
        FreeLibrary(module);
        return 5;
    }
    if (set_exclusive(2) != ERROR_SUCCESS ||
        get_routing(&routing) != ERROR_SUCCESS ||
        routing.structure_version != 1 ||
        routing.exclusive_enabled != 1 ||
        routing.physical_controller != 2) {
        fprintf(stderr, "exclusive routing state is incorrect\n");
        FreeLibrary(module);
        return 6;
    }

    FillMemory(&hidden_state, sizeof(hidden_state), 0xA5);
    if (get_state(1, &hidden_state) != ERROR_DEVICE_NOT_CONNECTED ||
        !state_is_zero(&hidden_state)) {
        fprintf(stderr, "exclusive mode did not hide logical slot 1\n");
        FreeLibrary(module);
        return 7;
    }

    if (disable_exclusive() != ERROR_SUCCESS ||
        get_routing(&routing) != ERROR_SUCCESS ||
        routing.exclusive_enabled != 0) {
        fprintf(stderr, "pass-through routing was not restored\n");
        FreeLibrary(module);
        return 8;
    }

    ZeroMemory(&hidden_state, sizeof(hidden_state));
    passthrough_result = get_state(0, &hidden_state);
    ZeroMemory(&hidden_state, sizeof(hidden_state));
    physical_result = get_physical_state(0, &hidden_state);
    if (passthrough_result != physical_result) {
        fprintf(stderr, "physical and pass-through backends disagree\n");
        FreeLibrary(module);
        return 9;
    }

    printf(
        "proxy smoke test passed; controller 0 result=%lu\n",
        passthrough_result
    );
    FreeLibrary(module);
    return 0;
}
