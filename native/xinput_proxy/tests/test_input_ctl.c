#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>

static int write_value(
    const wchar_t *path,
    const wchar_t *key,
    const wchar_t *value
) {
    if (!WritePrivateProfileStringW(L"xinput", key, value, path)) {
        fwprintf(stderr, L"failed to write %ls (error %lu)\n", key, GetLastError());
        return 0;
    }
    return 1;
}

static int set_input(const wchar_t *path, unsigned long buttons, int enabled) {
    wchar_t value[32];
    swprintf(value, sizeof(value) / sizeof(value[0]), L"%lu", buttons);
    if (!write_value(path, L"buttons", value)) {
        return 0;
    }
    if (!write_value(path, L"enabled", enabled ? L"1" : L"0")) {
        return 0;
    }
    WritePrivateProfileStringW(NULL, NULL, NULL, path);
    return 1;
}

int wmain(int argc, wchar_t **argv) {
    wchar_t *end = NULL;
    unsigned long buttons;
    unsigned long duration_ms;

    if (argc == 6 && _wcsicmp(argv[1], L"set-value") == 0) {
        if (!WritePrivateProfileStringW(argv[3], argv[4], argv[5], argv[2])) {
            fwprintf(stderr, L"failed to write profile value (error %lu)\n", GetLastError());
            return 7;
        }
        WritePrivateProfileStringW(NULL, NULL, NULL, argv[2]);
        return 0;
    }

    if ((argc != 4 && argc != 5) || _wcsicmp(argv[1], L"pulse") != 0) {
        fwprintf(
            stderr,
            L"usage:\n"
            L"  %ls pulse <ini-path> <buttons> [duration-ms]\n"
            L"  %ls set-value <ini-path> <section> <key> <value>\n",
            argv[0],
            argv[0]
        );
        return 2;
    }

    buttons = wcstoul(argv[3], &end, 0);
    if (end == argv[3] || *end != L'\0' || buttons > 0xfffful) {
        fwprintf(stderr, L"invalid XInput button mask: %ls\n", argv[3]);
        return 3;
    }

    duration_ms = 120;
    if (argc == 5) {
        duration_ms = wcstoul(argv[4], &end, 10);
        if (end == argv[4] || *end != L'\0' ||
            duration_ms < 16 || duration_ms > 5000) {
            fwprintf(stderr, L"invalid pulse duration: %ls\n", argv[4]);
            return 6;
        }
    }
    if (!set_input(argv[2], buttons, 1)) {
        return 4;
    }
    Sleep(duration_ms);
    if (!set_input(argv[2], 0, 0)) {
        return 5;
    }
    return 0;
}
