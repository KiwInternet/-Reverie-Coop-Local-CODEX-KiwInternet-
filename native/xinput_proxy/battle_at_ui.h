#ifndef REVERIE_BATTLE_AT_UI_H
#define REVERIE_BATTLE_AT_UI_H
#include <windows.h>
#include <stddef.h>

typedef BOOL (*AtUiReadFn)(const void *, void *, SIZE_T);
typedef struct AtUiApi {
    const void *root_slot;
    void *(*allocate)(size_t);
    void *(*construct)(void *, void *, void *, void *);
    DWORD (*append)(void *, const void *);
    void (*destroy)(void **);
} AtUiApi;
typedef struct AtUiLinks {
    DWORD count;
    void *links[64];
} AtUiLinks;
typedef struct AtUiAssets { float width; } AtUiAssets;
typedef enum AtUiResult { AT_UI_NOT_READY, AT_UI_CREATED, AT_UI_NATIVE_FAILED } AtUiResult;

BOOL at_ui_read_links(const void *manager, AtUiReadFn read, AtUiLinks *links);
BOOL at_ui_read_assets(const AtUiApi *api, const void *battle, AtUiReadFn read, AtUiAssets *assets);
AtUiResult at_ui_create_link(const AtUiApi *api, void *battle, void *manager, void *fighter,
                            void *role0, void *role1, const AtUiLinks *before,
                            AtUiReadFn read, void **created);
#endif
