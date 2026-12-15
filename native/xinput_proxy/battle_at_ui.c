#include "battle_at_ui.h"
#include <stdint.h>
#include <string.h>

static BOOL pointer(AtUiReadFn read, const void *base, size_t offset, void **out) {
    return base && read((const unsigned char *)base + offset, out, sizeof(*out));
}

BOOL at_ui_read_links(const void *manager, AtUiReadFn read, AtUiLinks *out) {
    void *items;
    DWORD count;
    if (!manager || !read || !read((const unsigned char *)manager + 0x338, &count, 4) ||
        !pointer(read, manager, 0x340, &items)) return FALSE;
    count &= 0x7fffffffu;
    if (count > 64 || (count && !items)) return FALSE;
    *out = (AtUiLinks){.count = count};
    if (count && !read(items, out->links, count * sizeof(void *))) return FALSE;
    for (DWORD i = 0; i < count; ++i) if (!out->links[i]) return FALSE;
    return TRUE;
}

BOOL at_ui_read_assets(const AtUiApi *api, const void *battle, AtUiReadFn read, AtUiAssets *assets) {
    static const WORD wanted[] = {0x274f,0x2748,0x2749,0x2750,0x285b,0x2751};
    void *root, *field, *current, *table, *records, *bank;
    DWORD count;
    if (!api || !api->root_slot || !read || !battle ||
        !read(api->root_slot, &root, sizeof(root)) || !pointer(read, root, 0x1da8, &field) ||
        !pointer(read, field, 0x6cb70, &current) || current != battle ||
        !pointer(read, battle, 0x60, &table) || !table ||
        !read((unsigned char *)table + 0x38, &count, 4) || !pointer(read, table, 0x40, &records) || !records ||
        !pointer(read, battle, 0x8150, &bank) || !bank) return FALSE;
    count &= 0x7fffffffu;
    if (!count || count > 65536) return FALSE;
    BYTE found[6] = {0}, descriptors[6][24];
    for (DWORD i = 0; i < count; ++i) {
        WORD id;
        const unsigned char *record = (unsigned char *)records + i * 24;
        if (!read(record, &id, sizeof(id))) return FALSE;
        for (unsigned j = 0; j < 6; ++j) if (wanted[j] == id) {
            if (found[j] || !read(record, descriptors[j], 24)) return FALSE;
            found[j] = 1;
        }
    }
    for (unsigned i = 0; i < 6; ++i) if (!found[i]) return FALSE;
    for (unsigned i = 1; i <= 3; ++i) {
        WORD index;
        void *texture, *header;
        memcpy(&index, descriptors[i] + 0x16, 2);
        if (!pointer(read, bank, 0x3240 + (size_t)index * 8, &texture) || !texture ||
            !read(texture, &header, sizeof(header))) return FALSE;
    }
    SHORT left, right;
    memcpy(&left, descriptors[0] + 2, 2); memcpy(&right, descriptors[0] + 6, 2);
    assets->width = (float)((int)right - left);
    return TRUE;
}

static BOOL same_links(const AtUiLinks *a, const AtUiLinks *b) {
    return a->count == b->count && !memcmp(a->links, b->links, a->count * sizeof(void *));
}

AtUiResult at_ui_create_link(const AtUiApi *api, void *battle, void *manager, void *fighter,
                            void *role0, void *role1, const AtUiLinks *before,
                            AtUiReadFn read, void **created) {
    AtUiAssets assets;
    AtUiLinks current;
    *created = NULL;
    if (!api || !api->allocate || !api->construct || !api->append || !api->destroy ||
        !fighter || !role0 || !role1 || role0 == role1 || before->count >= 64 ||
        !at_ui_read_assets(api, battle, read, &assets) || !at_ui_read_links(manager, read, &current) ||
        !same_links(before, &current)) return AT_UI_NOT_READY;
    void *raw = api->allocate(0x60);
    if (!raw) return AT_UI_NATIVE_FAILED;
    unsigned char *object = (unsigned char *)(((uintptr_t)raw + 8 + 15) & ~(uintptr_t)15);
    memcpy(object - 8, &raw, sizeof(raw));
    memset(object, 0, 0x48);
    /* Preserve the game's allocator/header convention for its destructor. */
    if (api->construct(object, fighter, role0, role1) != object) return AT_UI_NATIVE_FAILED;
    void *owner, *nodes[2], *child;
    float width;
    if (!pointer(read, object, 0x28, &owner) || owner != fighter ||
        !read(object + 0x30, nodes, sizeof(nodes)) || nodes[0] != role0 || nodes[1] != role1 ||
        !read(object + 0x40, &width, sizeof(width)) || width != assets.width) return AT_UI_NATIVE_FAILED;
    for (unsigned i = 0; i < 4; ++i) {
        void *header;
        if (!pointer(read, object, 8 + i * 8, &child) || !child || !read(child, &header, sizeof(header)))
            return AT_UI_NATIVE_FAILED;
    }
    void *link = object;
    const DWORD result = api->append((unsigned char *)manager + 0x338, &link);
    if (!at_ui_read_links(manager, read, &current)) return AT_UI_NATIVE_FAILED;
    if (result) {
        /* Destroy only an object whose ownership was not transferred. */
        if (same_links(before, &current)) api->destroy(&link);
        return AT_UI_NATIVE_FAILED;
    }
    if (current.count != before->count + 1 || current.links[before->count] != object ||
        memcmp(current.links, before->links, before->count * sizeof(void *))) return AT_UI_NATIVE_FAILED;
    *created = object;
    return AT_UI_CREATED;
}
