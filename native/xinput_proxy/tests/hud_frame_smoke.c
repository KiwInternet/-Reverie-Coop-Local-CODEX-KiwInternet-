#include <assert.h>
#include <stdio.h>
#include "../hud_frame.c"

int main(void) {
    enum { WIDTH = 64, HEIGHT = 64 };
    HWND window = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, WIDTH, HEIGHT,
                                  NULL, NULL, GetModuleHandleW(NULL), NULL);
    assert(window);

    DXGI_SWAP_CHAIN_DESC desc = {
        .BufferDesc = {.Width = WIDTH, .Height = HEIGHT, .Format = DXGI_FORMAT_R8G8B8A8_UNORM},
        .SampleDesc = {1, 0}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 1,
        .OutputWindow = window, .Windowed = TRUE, .SwapEffect = DXGI_SWAP_EFFECT_DISCARD
    };
    IDXGISwapChain *swap = NULL;
    ID3D11Device *gpu = NULL;
    ID3D11DeviceContext *ctx = NULL;
    assert(SUCCEEDED(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0,
        NULL, 0, D3D11_SDK_VERSION, &desc, &swap, &gpu, NULL, &ctx)));

    ID3D11Texture2D *surface = NULL;
    ID3D11RenderTargetView *view = NULL;
    assert(SUCCEEDED(IDXGISwapChain_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&surface)));
    assert(SUCCEEDED(ID3D11Device_CreateRenderTargetView(gpu, (ID3D11Resource *)surface, NULL, &view)));
    const float black[] = {0, 0, 0, 1};
    ID3D11DeviceContext_ClearRenderTargetView(ctx, view, black);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_LINELIST);

    const unsigned char red[] = {0, 0, 255, 255};
    const unsigned char green[] = {0, 255, 0, 255};
    const unsigned char blue[] = {255, 0, 0, 255};
    hud_frame_enable();
    const D3D11_TEXTURE2D_DESC camera_desc = {
        .Width = 1, .Height = 1, .MipLevels = 1, .ArraySize = 1,
        .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0},
        .Usage = D3D11_USAGE_IMMUTABLE, .BindFlags = D3D11_BIND_SHADER_RESOURCE
    };
    const unsigned char camera_pixel[] = {80, 120, 200, 255};
    const D3D11_SUBRESOURCE_DATA camera_data = {.pSysMem = camera_pixel, .SysMemPitch = 4};
    ID3D11Texture2D *camera_texture = NULL;
    assert(SUCCEEDED(ID3D11Device_CreateTexture2D(gpu, &camera_desc, &camera_data, &camera_texture)));
    assert(hud_frame_copy_camera(window, camera_texture, 500));
    camera_opened_at = 200;
    assert(camera_open_opacity(200, 200) == 0.0f);
    assert(camera_open_opacity(310, 200) == 0.5f);
    assert(camera_open_opacity(420, 200) == 1.0f);
    ID3D11Texture2D_Release(camera_texture);
    hud_frame_update(HUD_FRAME_CLOCK, window, (POINT){4, 5}, (SIZE){1, 1}, red, 255, 1000);
    hud_frame_update(HUD_FRAME_TIMEOUT, window, (POINT){8, 10}, (SIZE){1, 1}, green, 255, 1000);
    hud_frame_update(HUD_FRAME_REACTION, window, (POINT){14, 16}, (SIZE){1, 1}, blue, 128, 500);
    const RECT client = {0, 0, WIDTH, HEIGHT};
    assert(draw_hud(swap, window, &client, 499));
    D3D11_PRIMITIVE_TOPOLOGY topology;
    ID3D11DeviceContext_IAGetPrimitiveTopology(ctx, &topology);
    assert(topology == D3D11_PRIMITIVE_TOPOLOGY_LINELIST);

    D3D11_TEXTURE2D_DESC readback_desc;
    ID3D11Texture2D_GetDesc(surface, &readback_desc);
    readback_desc.Usage = D3D11_USAGE_STAGING;
    readback_desc.BindFlags = 0;
    readback_desc.MiscFlags = 0;
    readback_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *readback = NULL;
    assert(SUCCEEDED(ID3D11Device_CreateTexture2D(gpu, &readback_desc, NULL, &readback)));
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)readback, (ID3D11Resource *)surface);
    D3D11_MAPPED_SUBRESOURCE mapped;
    assert(SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped)));
    const unsigned char *pixels = mapped.pData;
    assert(pixels[5 * mapped.RowPitch + 4 * 4] == 255);
    assert(pixels[10 * mapped.RowPitch + 8 * 4 + 1] == 255);
    assert(pixels[16 * mapped.RowPitch + 14 * 4 + 2] == 128);
    assert(pixels[16 * mapped.RowPitch + 15 * 4 + 2] == 0);
    assert(pixels[6 * mapped.RowPitch + 50 * 4] >= 49 &&
           pixels[6 * mapped.RowPitch + 50 * 4] <= 51);
    assert(pixels[6 * mapped.RowPitch + 40 * 4] == 0);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)readback, 0);

    hud_frame_camera_style(3, 25);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, view, black);
    assert(draw_hud(swap, window, &client, 499));
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)readback, (ID3D11Resource *)surface);
    assert(SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped)));
    pixels = mapped.pData;
    assert(pixels[57 * mapped.RowPitch + 11 * 4] >= 19 &&
           pixels[57 * mapped.RowPitch + 11 * 4] <= 21);
    assert(pixels[6 * mapped.RowPitch + 50 * 4] == 0);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)readback, 0);

    CameraWindowLayout layout = {.x = 23, .y = 24, .width = 12, .height = 9,
                                 .radius = 1, .custom_position = TRUE};
    hud_frame_camera_layout(&layout);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, view, black);
    assert(draw_hud(swap, window, &client, 499));
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)readback, (ID3D11Resource *)surface);
    assert(SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped)));
    pixels = mapped.pData;
    assert(pixels[24 * mapped.RowPitch + 23 * 4] < 10);
    assert(pixels[32 * mapped.RowPitch + 34 * 4] < 10);
    assert(pixels[28 * mapped.RowPitch + 29 * 4] == 20);
    assert(pixels[24 * mapped.RowPitch + 22 * 4] == 0);
    assert(pixels[32 * mapped.RowPitch + 35 * 4] == 0);
    assert(pixels[33 * mapped.RowPitch + 34 * 4] == 0);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)readback, 0);

    layout.radius = 5;
    hud_frame_camera_layout(&layout);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, view, black);
    assert(draw_hud(swap, window, &client, 499));
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)readback, (ID3D11Resource *)surface);
    assert(SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped)));
    pixels = mapped.pData;
    assert(pixels[24 * mapped.RowPitch + 23 * 4] == 0);
    assert(pixels[28 * mapped.RowPitch + 29 * 4] == 20);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)readback, 0);

    layout.radius = 1;
    layout.edge_strength = 1; /* 0% edge fade. */
    layout.edge_width = 4;
    hud_frame_camera_layout(&layout);
    ID3D11Texture2D *cached = camera_copy;
    const unsigned char next_pixel[] = {160, 120, 200, 255};
    const D3D11_SUBRESOURCE_DATA next_data = {.pSysMem = next_pixel, .SysMemPitch = 4};
    assert(SUCCEEDED(ID3D11Device_CreateTexture2D(gpu, &camera_desc, &next_data, &camera_texture)));
    assert(hud_frame_copy_camera(window, camera_texture, 500));
    assert(camera_opened_at == 200);
    ID3D11Texture2D_Release(camera_texture);
    assert(camera_copy == cached);
    ID3D11DeviceContext_ClearRenderTargetView(ctx, view, black);
    assert(draw_hud(swap, window, &client, 499));
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)readback, (ID3D11Resource *)surface);
    assert(SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped)));
    pixels = mapped.pData;
    assert(pixels[28 * mapped.RowPitch + 29 * 4] == 40);
    assert(pixels[24 * mapped.RowPitch + 23 * 4] == 40);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)readback, 0);

    ID3D11DeviceContext_ClearRenderTargetView(ctx, view, black);
    assert(draw_hud(swap, window, &client, 500));
    ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)readback, (ID3D11Resource *)surface);
    assert(SUCCEEDED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)readback, 0, D3D11_MAP_READ, 0, &mapped)));
    pixels = mapped.pData;
    assert(pixels[5 * mapped.RowPitch + 4 * 4] == 255);
    assert(pixels[16 * mapped.RowPitch + 14 * 4 + 2] == 0);
    assert(pixels[6 * mapped.RowPitch + 50 * 4] == 0);
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)readback, 0);

    hud_frame_hide(HUD_FRAME_CLOCK);
    hud_frame_hide(HUD_FRAME_TIMEOUT);
    hud_frame_hide(HUD_FRAME_REACTION);
    assert(!layers[0].owner && !layers[1].owner && !layers[2].owner);
    assert(hud_frame_camera(NULL, NULL, 0));
    assert(!camera_copy && !camera_copy_view);
    release_device();
    for (unsigned i = 0; i < HUD_FRAME_LAYERS; ++i) HeapFree(GetProcessHeap(), 0, layers[i].pixels);
    ID3D11Texture2D_Release(readback);
    ID3D11RenderTargetView_Release(view);
    ID3D11Texture2D_Release(surface);
    ID3D11DeviceContext_Release(ctx);
    ID3D11Device_Release(gpu);
    IDXGISwapChain_Release(swap);
    DestroyWindow(window);
    puts("HUD pixels verified in D3D11 back buffer");
    return 0;
}
