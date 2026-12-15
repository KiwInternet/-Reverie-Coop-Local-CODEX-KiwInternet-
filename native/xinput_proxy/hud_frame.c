#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include "hud_frame.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct HudLayer {
    HWND owner;
    POINT origin;
    SIZE size;
    ULONGLONG visible_until;
    unsigned char *pixels;
    size_t capacity;
    ID3D11ShaderResourceView *view;
    ID3D11Texture2D *texture;
    SIZE texture_size;
} HudLayer;

static HudLayer layers[HUD_FRAME_LAYERS];
static HWND camera_owner;
static ULONGLONG camera_visible_until, camera_opened_at;
static ID3D11ShaderResourceView *camera_view;
static ID3D11Texture2D *camera_copy;
static ID3D11ShaderResourceView *camera_copy_view;
static ID3D11Device *camera_copy_device;
static D3D11_TEXTURE2D_DESC camera_copy_desc;
static volatile LONG camera_style = 62 << 2;
static SRWLOCK layers_lock = SRWLOCK_INIT;
static CameraWindowLayout camera_layout;
static volatile LONG enabled, in_game;
static volatile LONG64 presented_frames;
static ID3D11Device *device;
static ID3D11DeviceContext *immediate, *deferred;
static ID3D11VertexShader *vertex_shader;
static ID3D11PixelShader *pixel_shader;
static ID3D11PixelShader *camera_shader;
static ID3D11Buffer *camera_constants;
static ID3D11BlendState *blend;
static ID3D11SamplerState *sampler;
static ID3D11RasterizerState *raster;
static BOOL ready;

void hud_frame_enable(void) {
    InterlockedExchange(&enabled, TRUE);
}

BOOL hud_frame_visible_in_game(void) {
    return InterlockedCompareExchange(&in_game, 0, 0) != 0;
}

ULONGLONG hud_frame_present_count(void) {
    return (ULONGLONG)InterlockedCompareExchange64(&presented_frames, 0, 0);
}

BOOL hud_frame_update(enum HudFrameLayer slot, HWND owner, POINT origin, SIZE size,
                      const unsigned char *bgra, BYTE opacity, ULONGLONG visible_until) {
    if (!InterlockedCompareExchange(&enabled, 0, 0) || size.cx <= 0 || size.cy <= 0 ||
        size.cx > 8192 || size.cy > 8192) return FALSE;
    const size_t bytes = (size_t)size.cx * size.cy * 4;
    AcquireSRWLockExclusive(&layers_lock);
    HudLayer *layer = &layers[slot];
    if (layer->capacity < bytes) {
        HANDLE heap = GetProcessHeap();
        void *next = layer->pixels ? HeapReAlloc(heap, 0, layer->pixels, bytes) : HeapAlloc(heap, 0, bytes);
        if (!next) {
            layer->owner = NULL;
            InterlockedExchange(&in_game, FALSE);
            ReleaseSRWLockExclusive(&layers_lock);
            return FALSE;
        }
        layer->capacity = bytes;
        layer->pixels = next;
    }
    if (opacity == 255) {
        memcpy(layer->pixels, bgra, bytes);
    } else {
        for (size_t i = 0; i < bytes; ++i) layer->pixels[i] = (bgra[i] * opacity + 127) / 255;
    }
    layer->owner = owner;
    layer->origin = origin;
    layer->size = size;
    layer->visible_until = visible_until;
    ReleaseSRWLockExclusive(&layers_lock);
    return TRUE;
}

void hud_frame_hide(enum HudFrameLayer slot) {
    if (!InterlockedCompareExchange(&enabled, 0, 0)) return;
    AcquireSRWLockExclusive(&layers_lock);
    layers[slot].owner = NULL;
    ReleaseSRWLockExclusive(&layers_lock);
}

#define RELEASE(type, resource) do { if (resource) { type##_Release(resource); resource = NULL; } } while (0)

/* Called with layers_lock held. Views published to Present own a separate reference. */
static void publish_camera(HWND owner, ID3D11ShaderResourceView *view, ULONGLONG visible_until) {
    if (view && (!camera_view || camera_owner != owner)) camera_opened_at = GetTickCount64();
    if (view != camera_view) {
        if (view) ID3D11ShaderResourceView_AddRef(view);
        RELEASE(ID3D11ShaderResourceView, camera_view);
        camera_view = view;
    }
    camera_owner = view ? owner : NULL;
    camera_visible_until = view ? visible_until : 0;
}

static void release_camera_copy(void) {
    RELEASE(ID3D11ShaderResourceView, camera_copy_view);
    RELEASE(ID3D11Texture2D, camera_copy);
    camera_copy_device = NULL;
}

BOOL hud_frame_camera(HWND owner, ID3D11ShaderResourceView *view, ULONGLONG visible_until) {
    if (view) {
        if (!owner || !InterlockedCompareExchange(&enabled, 0, 0)) return FALSE;
        D3D11_SHADER_RESOURCE_VIEW_DESC desc;
        ID3D11ShaderResourceView_GetDesc(view, &desc);
        if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) return FALSE;
    }
    AcquireSRWLockExclusive(&layers_lock);
    publish_camera(owner, view, visible_until);
    if (!view) release_camera_copy();
    ReleaseSRWLockExclusive(&layers_lock);
    return TRUE;
}

void hud_frame_camera_layout(const CameraWindowLayout *layout) {
    AcquireSRWLockExclusive(&layers_lock);
    camera_layout = *layout;
    ReleaseSRWLockExclusive(&layers_lock);
}

void hud_frame_camera_style(unsigned corner, unsigned opacity) {
    if (opacity < 10 || opacity > 100) opacity = 62;
    InterlockedExchange(&camera_style, (LONG)((opacity << 2) | (corner & 3)));
}

BOOL hud_frame_copy_camera(HWND owner, ID3D11Texture2D *source, ULONGLONG visible_until) {
    if (!owner || !source || !InterlockedCompareExchange(&enabled, 0, 0)) return FALSE;
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(source, &desc);
    if (desc.ArraySize != 1 || desc.SampleDesc.Count != 1 || !desc.Width || !desc.Height) return FALSE;
    ID3D11Device *gpu = NULL;
    ID3D11DeviceContext *context = NULL;
    ID3D11Texture2D_GetDevice(source, &gpu);
    if (!gpu) return FALSE;
    ID3D11Device_GetImmediateContext(gpu, &context);
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = desc.MiscFlags = 0;
    AcquireSRWLockExclusive(&layers_lock);
    if (context && (camera_copy_device != gpu || camera_copy_desc.Width != desc.Width ||
                    camera_copy_desc.Height != desc.Height || camera_copy_desc.Format != desc.Format ||
                    camera_copy_desc.MipLevels != desc.MipLevels)) {
        release_camera_copy();
        if (SUCCEEDED(ID3D11Device_CreateTexture2D(gpu, &desc, NULL, &camera_copy)) &&
            SUCCEEDED(ID3D11Device_CreateShaderResourceView(gpu, (ID3D11Resource *)camera_copy, NULL,
                                                          &camera_copy_view))) {
            camera_copy_device = gpu;
            camera_copy_desc = desc;
        } else {
            release_camera_copy();
        }
    }
    const BOOL ok = context && camera_copy_view && source != camera_copy;
    if (ok) {
        ID3D11DeviceContext_CopyResource(context, (ID3D11Resource *)camera_copy, (ID3D11Resource *)source);
        publish_camera(owner, camera_copy_view, visible_until);
    }
    ReleaseSRWLockExclusive(&layers_lock);
    RELEASE(ID3D11DeviceContext, context);
    RELEASE(ID3D11Device, gpu);
    return ok;
}

static void release_device(void) {
    ready = FALSE;
    for (unsigned i = 0; i < HUD_FRAME_LAYERS; ++i) {
        RELEASE(ID3D11ShaderResourceView, layers[i].view);
        RELEASE(ID3D11Texture2D, layers[i].texture);
    }
    RELEASE(ID3D11RasterizerState, raster);
    RELEASE(ID3D11SamplerState, sampler);
    RELEASE(ID3D11BlendState, blend);
    RELEASE(ID3D11PixelShader, pixel_shader);
    RELEASE(ID3D11PixelShader, camera_shader);
    RELEASE(ID3D11Buffer, camera_constants);
    RELEASE(ID3D11VertexShader, vertex_shader);
    RELEASE(ID3D11DeviceContext, deferred);
    RELEASE(ID3D11DeviceContext, immediate);
    RELEASE(ID3D11Device, device);
}

static BOOL create_shaders(void) {
    static const char source[] =
        "Texture2D glyph : register(t0); SamplerState linearSampler : register(s0);"
        "cbuffer CameraStyle : register(b0) { float4 cameraStyle; float2 edge; };"
        "struct V { float4 p : SV_POSITION; float2 uv : TEXCOORD0; };"
        "V vs(uint id : SV_VertexID) { V o; o.uv=float2((id<<1)&2,id&2);"
        "o.p=float4(2*o.uv.x-1,1-2*o.uv.y,0,1); return o; }"
        "float4 ps(V v) : SV_TARGET { return glyph.Sample(linearSampler,v.uv); }"
        "float4 camera(V v) : SV_TARGET {"
        "float2 halfSize=0.5*cameraStyle.yz;"
        "float radius=min(cameraStyle.w,min(halfSize.x,halfSize.y));"
        "float2 q=abs((v.uv-0.5)*cameraStyle.yz)-halfSize+radius;"
        "float d=length(max(q,0))+min(max(q.x,q.y),0)-radius;"
        "float shortSide=min(cameraStyle.y,cameraStyle.z);"
        "float fade=min(shortSide*0.20,clamp(shortSide*0.075,2.0,32.0));"
        "float sharp=radius>0?saturate(0.5-d/max(fwidth(d),0.0001)):1.0;"
        "fade=edge.y>0?min(edge.y,shortSide*0.5):fade;"
        "float coverage=lerp(sharp,smoothstep(0.0,fade,-d),edge.x);"
        "float alpha=cameraStyle.x*coverage;"
        "return float4(glyph.Sample(linearSampler,v.uv).rgb*alpha,alpha); }";
    HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!compiler) return FALSE;
    typedef HRESULT (WINAPI *Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *,
                                     LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
    Compile compile = (Compile)(uintptr_t)GetProcAddress(compiler, "D3DCompile");
    ID3DBlob *vs = NULL, *ps = NULL, *camera = NULL;
    const BOOL ok = compile &&
        SUCCEEDED(compile(source, sizeof(source) - 1, NULL, NULL, NULL, "vs", "vs_4_0", 0, 0, &vs, NULL)) &&
        SUCCEEDED(compile(source, sizeof(source) - 1, NULL, NULL, NULL, "ps", "ps_4_0", 0, 0, &ps, NULL)) &&
        SUCCEEDED(compile(source, sizeof(source) - 1, NULL, NULL, NULL, "camera", "ps_4_0", 0, 0, &camera, NULL)) &&
        SUCCEEDED(ID3D11Device_CreateVertexShader(device, ID3D10Blob_GetBufferPointer(vs),
            ID3D10Blob_GetBufferSize(vs), NULL, &vertex_shader)) &&
        SUCCEEDED(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(ps),
            ID3D10Blob_GetBufferSize(ps), NULL, &pixel_shader)) &&
        SUCCEEDED(ID3D11Device_CreatePixelShader(device, ID3D10Blob_GetBufferPointer(camera),
            ID3D10Blob_GetBufferSize(camera), NULL, &camera_shader));
    RELEASE(ID3D10Blob, vs);
    RELEASE(ID3D10Blob, ps);
    RELEASE(ID3D10Blob, camera);
    FreeLibrary(compiler);
    return ok;
}

static BOOL prepare_device(IDXGISwapChain *swap) {
    ID3D11Device *owner = NULL;
    if (FAILED(IDXGISwapChain_GetDevice(swap, &IID_ID3D11Device, (void **)&owner))) return FALSE;
    if (owner == device) {
        ID3D11Device_Release(owner);
        return ready;
    }
    release_device();
    device = owner;
    ID3D11Device_GetImmediateContext(device, &immediate);
    const D3D11_BLEND_DESC blend_desc = {.RenderTarget = {{
        .BlendEnable = TRUE, .SrcBlend = D3D11_BLEND_ONE, .DestBlend = D3D11_BLEND_INV_SRC_ALPHA,
        .BlendOp = D3D11_BLEND_OP_ADD, .SrcBlendAlpha = D3D11_BLEND_ONE,
        .DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA, .BlendOpAlpha = D3D11_BLEND_OP_ADD,
        .RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL
    }}};
    const D3D11_SAMPLER_DESC sampling = {
        .Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
        .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
        .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .MaxAnisotropy = 1, .ComparisonFunc = D3D11_COMPARISON_NEVER
    };
    const D3D11_RASTERIZER_DESC raster_desc = {
        .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE
    };
    const D3D11_BUFFER_DESC camera_buffer = {
        .ByteWidth = 32, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER
    };
    ready = immediate && SUCCEEDED(ID3D11Device_CreateDeferredContext(device, 0, &deferred)) &&
        SUCCEEDED(ID3D11Device_CreateBuffer(device, &camera_buffer, NULL, &camera_constants)) &&
        SUCCEEDED(ID3D11Device_CreateBlendState(device, &blend_desc, &blend)) &&
        SUCCEEDED(ID3D11Device_CreateSamplerState(device, &sampling, &sampler)) &&
        SUCCEEDED(ID3D11Device_CreateRasterizerState(device, &raster_desc, &raster)) && create_shaders();
    return ready;
}

static BOOL upload_layer(HudLayer *layer) {
    const SIZE size = layer->size;
    if (!layer->texture || size.cx != layer->texture_size.cx || size.cy != layer->texture_size.cy) {
        RELEASE(ID3D11ShaderResourceView, layer->view);
        RELEASE(ID3D11Texture2D, layer->texture);
        const D3D11_TEXTURE2D_DESC desc = {
            .Width = (UINT)size.cx, .Height = (UINT)size.cy, .MipLevels = 1, .ArraySize = 1,
            .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0},
            .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE
        };
        if (FAILED(ID3D11Device_CreateTexture2D(device, &desc, NULL, &layer->texture))) return FALSE;
        if (FAILED(ID3D11Device_CreateShaderResourceView(device, (ID3D11Resource *)layer->texture, NULL, &layer->view))) {
            RELEASE(ID3D11Texture2D, layer->texture);
            return FALSE;
        }
        layer->texture_size = size;
    }
    ID3D11DeviceContext_UpdateSubresource(deferred, (ID3D11Resource *)layer->texture, 0, NULL,
                                         layer->pixels, (UINT)size.cx * 4, 0);
    return TRUE;
}

static float camera_open_opacity(ULONGLONG now, ULONGLONG opened) {
    const float t = now <= opened ? 0.0f : fminf(1.0f, (now - opened) / 220.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void draw_camera_inset(ID3D11Texture2D *back_buffer, HWND owner,
                              const RECT *client, float sx, float sy, ULONGLONG now) {
    if (!camera_view || camera_owner != owner || now >= camera_visible_until) return;
    ID3D11Device *source_device = NULL;
    ID3D11Resource *source = NULL;
    ID3D11ShaderResourceView_GetDevice(camera_view, &source_device);
    ID3D11ShaderResourceView_GetResource(camera_view, &source);
    const BOOL compatible = source_device == device && source != (ID3D11Resource *)back_buffer;
    RELEASE(ID3D11Resource, source);
    RELEASE(ID3D11Device, source_device);
    if (!compatible) return;
    const float auto_width = client->right * 0.31f;
    const float width = fminf(client->right, camera_layout.width ? camera_layout.width : auto_width);
    const float height = fminf(client->bottom, camera_layout.height ? camera_layout.height : width * 9.0f / 16.0f);
    const float margin = client->bottom * 0.0125f;
    const DWORD style = (DWORD)InterlockedCompareExchange(&camera_style, 0, 0);
    const float anchor_x = (style & 1) ? margin : client->right - width - margin;
    const float anchor_y = (style & 2) ? client->bottom - height - margin : margin;
    const float x = fmaxf(0, fminf(client->right - width, camera_layout.custom_position ? camera_layout.x : anchor_x));
    const float y = fmaxf(0, fminf(client->bottom - height, camera_layout.custom_position ? camera_layout.y : anchor_y));
    const float radius = camera_layout.radius ? camera_layout.radius - 1 : height * 0.06f;
    const float opacity = (style >> 2) / 100.0f * camera_open_opacity(now, camera_opened_at);
    const float strength = camera_layout.edge_strength ? (camera_layout.edge_strength - 1) / 100.0f : 1.0f;
    const float constants[8] = {opacity, width, height, radius, strength, (float)camera_layout.edge_width};
    const D3D11_VIEWPORT viewport = {
        x * sx, y * sy, width * sx, height * sy, 0.0f, 1.0f
    };
    ID3D11DeviceContext_UpdateSubresource(deferred, (ID3D11Resource *)camera_constants, 0, NULL, constants, 0, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(deferred, 0, 1, &camera_constants);
    ID3D11DeviceContext_PSSetShader(deferred, camera_shader, NULL, 0);
    ID3D11DeviceContext_RSSetViewports(deferred, 1, &viewport);
    ID3D11DeviceContext_PSSetShaderResources(deferred, 0, 1, &camera_view);
    ID3D11DeviceContext_Draw(deferred, 3, 0);
    ID3D11DeviceContext_PSSetShader(deferred, pixel_shader, NULL, 0);
}

/* Only called on the game's Present path, before any external capture hook. */
static BOOL draw_hud(IDXGISwapChain *swap, HWND owner, const RECT *client, ULONGLONG now) {
    if (!prepare_device(swap)) return FALSE;
    ID3D11Texture2D *back_buffer = NULL;
    ID3D11RenderTargetView *target = NULL;
    if (FAILED(IDXGISwapChain_GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&back_buffer))) return FALSE;
    const HRESULT view = ID3D11Device_CreateRenderTargetView(device, (ID3D11Resource *)back_buffer, NULL, &target);
    D3D11_TEXTURE2D_DESC desc;
    ID3D11Texture2D_GetDesc(back_buffer, &desc);
    if (FAILED(view)) {
        ID3D11Texture2D_Release(back_buffer);
        return FALSE;
    }

    ID3D11DeviceContext_OMSetRenderTargets(deferred, 1, &target, NULL);
    ID3D11DeviceContext_OMSetBlendState(deferred, blend, NULL, UINT32_MAX);
    ID3D11DeviceContext_RSSetState(deferred, raster);
    ID3D11DeviceContext_IASetPrimitiveTopology(deferred, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(deferred, vertex_shader, NULL, 0);
    ID3D11DeviceContext_PSSetShader(deferred, pixel_shader, NULL, 0);
    ID3D11DeviceContext_PSSetSamplers(deferred, 0, 1, &sampler);
    const float sx = (float)desc.Width / client->right;
    const float sy = (float)desc.Height / client->bottom;
    draw_camera_inset(back_buffer, owner, client, sx, sy, now);
    ID3D11Texture2D_Release(back_buffer);
    BOOL all_drawn = TRUE;
    for (unsigned i = 0; i < HUD_FRAME_LAYERS; ++i) {
        HudLayer *layer = &layers[i];
        if (layer->owner != owner || now >= layer->visible_until) continue;
        if (!upload_layer(layer)) {
            all_drawn = FALSE;
            break;
        }
        const D3D11_VIEWPORT viewport = {
            layer->origin.x * sx, layer->origin.y * sy,
            layer->size.cx * sx, layer->size.cy * sy, 0.0f, 1.0f
        };
        ID3D11DeviceContext_RSSetViewports(deferred, 1, &viewport);
        ID3D11DeviceContext_PSSetShaderResources(deferred, 0, 1, &layer->view);
        ID3D11DeviceContext_Draw(deferred, 3, 0);
    }
    ID3D11CommandList *commands = NULL;
    const HRESULT recorded = ID3D11DeviceContext_FinishCommandList(deferred, FALSE, &commands);
    if (all_drawn && SUCCEEDED(recorded)) {
        ID3D11DeviceContext_ExecuteCommandList(immediate, commands, TRUE);
    }
    RELEASE(ID3D11CommandList, commands);
    ID3D11RenderTargetView_Release(target);
    return all_drawn && SUCCEEDED(recorded);
}

HRESULT STDMETHODCALLTYPE hud_frame_present(void *swap_chain, UINT interval, UINT flags) {
    IDXGISwapChain *swap = swap_chain;
    if (!(flags & DXGI_PRESENT_TEST) && InterlockedCompareExchange(&enabled, 0, 0)) {
        InterlockedIncrement64(&presented_frames);
        AcquireSRWLockExclusive(&layers_lock);
        HWND owner = GetForegroundWindow();
        const ULONGLONG now = GetTickCount64();
        if (camera_view && now >= camera_visible_until) {
            publish_camera(NULL, NULL, 0);
            release_camera_copy();
        }
        BOOL active = owner && camera_view && camera_owner == owner;
        for (unsigned i = 0; owner && i < HUD_FRAME_LAYERS; ++i) {
            active |= layers[i].owner == owner && now < layers[i].visible_until;
        }
        if (active) {
            RECT client;
            DXGI_SWAP_CHAIN_DESC info;
            if (SUCCEEDED(IDXGISwapChain_GetDesc(swap, &info)) && info.OutputWindow == owner &&
                GetClientRect(owner, &client) && client.right > 0 && client.bottom > 0) {
                InterlockedExchange(&in_game, draw_hud(swap, owner, &client, now));
            }
        }
        ReleaseSRWLockExclusive(&layers_lock);
    }
    return IDXGISwapChain_Present(swap, interval & 0xff, flags);
}
