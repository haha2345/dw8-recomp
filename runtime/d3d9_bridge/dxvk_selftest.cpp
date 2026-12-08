/*
 * runtime/d3d9_bridge/dxvk_selftest.cpp
 *
 * Standalone self-test verifying that dxvk-native (libdxvk_d3d9.so) with SDL2 WSI
 * initializes IDirect3D9 + IDirect3DDevice9 on an SDL_Window under Vulkan/lavapipe,
 * clears the backbuffer, draws a colored triangle from a vertex buffer, reads back
 * the rendered frame, verifies pixel colors, and writes a binary PPM (P6) image.
 */
#include <SDL.h>
#include <d3d9.h>
#include <wsi/native_sdl2.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct TransformedVertex {
    float    x, y, z, rhw;
    D3DCOLOR color;
};

static const DWORD kVertexFVF = D3DFVF_XYZRHW | D3DFVF_DIFFUSE;

int main(int argc, char **argv) {
    const char *ppm_path = (argc > 1 && argv[1] && argv[1][0])
                               ? argv[1]
                               : "/tmp/dxvk_selftest_frame.ppm";
    const uint32_t kWidth = 320;
    const uint32_t kHeight = 240;

    setenv("DXVK_WSI_DRIVER", "SDL2", 0);

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "[dxvk_selftest] SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *window = SDL_CreateWindow(
        "dw8-recomp dxvk-native selftest",
        SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
        static_cast<int>(kWidth), static_cast<int>(kHeight),
        SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN);
    if (!window) {
        std::fprintf(stderr, "[dxvk_selftest] SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    if (!d3d) {
        std::fprintf(stderr, "[dxvk_selftest] Direct3DCreate9 failed!\n");
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    D3DADAPTER_IDENTIFIER9 ident{};
    if (SUCCEEDED(d3d->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &ident))) {
        std::fprintf(stderr, "[dxvk_selftest] Adapter: %s (Vendor=0x%04X Device=0x%04X)\n",
                     ident.Description, ident.VendorId, ident.DeviceId);
    }

    D3DCAPS9 caps{};
    if (SUCCEEDED(d3d->GetDeviceCaps(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps))) {
        std::fprintf(stderr, "[dxvk_selftest] Caps: VS=0x%08X PS=0x%08X MaxTex=%ux%u\n",
                     caps.VertexShaderVersion, caps.PixelShaderVersion,
                     caps.MaxTextureWidth, caps.MaxTextureHeight);
    }

    HWND hwnd = dxvk::wsi::toHwnd(window);

    D3DPRESENT_PARAMETERS pp{};
    pp.BackBufferWidth        = kWidth;
    pp.BackBufferHeight       = kHeight;
    pp.BackBufferFormat       = D3DFMT_X8R8G8B8;
    pp.BackBufferCount        = 1;
    pp.SwapEffect             = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow          = hwnd;
    pp.Windowed               = TRUE;
    pp.EnableAutoDepthStencil = FALSE;
    pp.PresentationInterval   = D3DPRESENT_INTERVAL_IMMEDIATE;

    IDirect3DDevice9 *dev = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                   D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr) || !dev) {
        std::fprintf(stderr, "[dxvk_selftest] CreateDevice failed (hr=0x%08X)\n",
                     static_cast<uint32_t>(hr));
        d3d->Release();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    /* Create vertex buffer with a bright RGB triangle */
    const TransformedVertex verts[3] = {
        { 160.0f,  30.0f, 0.5f, 1.0f, D3DCOLOR_XRGB(255,  32,  32) }, /* Top: Red */
        { 280.0f, 210.0f, 0.5f, 1.0f, D3DCOLOR_XRGB( 32, 255,  32) }, /* Bottom-right: Green */
        {  40.0f, 210.0f, 0.5f, 1.0f, D3DCOLOR_XRGB( 32,  32, 255) }, /* Bottom-left: Blue */
    };

    IDirect3DVertexBuffer9 *vb = nullptr;
    hr = dev->CreateVertexBuffer(sizeof(verts), 0, kVertexFVF, D3DPOOL_DEFAULT, &vb, nullptr);
    if (FAILED(hr) || !vb) {
        std::fprintf(stderr, "[dxvk_selftest] CreateVertexBuffer failed (hr=0x%08X)\n",
                     static_cast<uint32_t>(hr));
        dev->Release();
        d3d->Release();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    void *vb_ptr = nullptr;
    hr = vb->Lock(0, sizeof(verts), &vb_ptr, 0);
    if (FAILED(hr) || !vb_ptr) {
        std::fprintf(stderr, "[dxvk_selftest] VB::Lock failed (hr=0x%08X)\n", static_cast<uint32_t>(hr));
        vb->Release();
        dev->Release();
        d3d->Release();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    std::memcpy(vb_ptr, verts, sizeof(verts));
    vb->Unlock();

    /* Render frame: clear to steel-blue (16, 48, 96) and draw triangle */
    dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    dev->SetRenderState(D3DRS_LIGHTING, FALSE);
    dev->SetRenderState(D3DRS_ZENABLE, FALSE);

    hr = dev->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(16, 48, 96), 1.0f, 0);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[dxvk_selftest] Clear failed (hr=0x%08X)\n", static_cast<uint32_t>(hr));
        return 1;
    }

    dev->BeginScene();
    dev->SetFVF(kVertexFVF);
    dev->SetStreamSource(0, vb, 0, sizeof(TransformedVertex));
    hr = dev->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1);
    dev->EndScene();
    if (FAILED(hr)) {
        std::fprintf(stderr, "[dxvk_selftest] DrawPrimitive failed (hr=0x%08X)\n", static_cast<uint32_t>(hr));
        return 1;
    }

    /* Read back backbuffer BEFORE Present() */
    IDirect3DSurface9 *bb = nullptr;
    IDirect3DSurface9 *sys = nullptr;
    hr = dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr) || !bb) {
        std::fprintf(stderr, "[dxvk_selftest] GetBackBuffer failed (hr=0x%08X)\n", static_cast<uint32_t>(hr));
        return 1;
    }
    hr = dev->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr);
    if (FAILED(hr) || !sys) {
        std::fprintf(stderr, "[dxvk_selftest] CreateOffscreenPlainSurface failed (hr=0x%08X)\n", static_cast<uint32_t>(hr));
        return 1;
    }
    hr = dev->GetRenderTargetData(bb, sys);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[dxvk_selftest] GetRenderTargetData failed (hr=0x%08X)\n", static_cast<uint32_t>(hr));
        return 1;
    }

    D3DLOCKED_RECT lr{};
    hr = sys->LockRect(&lr, nullptr, D3DLOCK_READONLY);
    if (FAILED(hr) || !lr.pBits) {
        std::fprintf(stderr, "[dxvk_selftest] LockRect failed (hr=0x%08X)\n", static_cast<uint32_t>(hr));
        return 1;
    }

    FILE *fp = std::fopen(ppm_path, "wb");
    if (!fp) {
        std::fprintf(stderr, "[dxvk_selftest] Failed to open %s for writing\n", ppm_path);
        return 1;
    }
    std::fprintf(fp, "P6\n%u %u\n255\n", kWidth, kHeight);

    uint32_t bg_pixels = 0;
    uint32_t tri_pixels = 0;
    uint32_t non_black = 0;
    uint8_t center_rgb[3] = {0, 0, 0};
    uint8_t corner_rgb[3] = {0, 0, 0};

    std::vector<uint8_t> row_rgb(kWidth * 3u);
    const uint8_t *base = static_cast<const uint8_t *>(lr.pBits);
    for (uint32_t y = 0; y < kHeight; ++y) {
        const uint8_t *row = base + static_cast<size_t>(y) * static_cast<size_t>(lr.Pitch);
        for (uint32_t x = 0; x < kWidth; ++x) {
            uint8_t b = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t r = row[x * 4 + 2];
            row_rgb[x * 3 + 0] = r;
            row_rgb[x * 3 + 1] = g;
            row_rgb[x * 3 + 2] = b;

            if (r || g || b) ++non_black;
            if (r == 16 && g == 48 && b == 96) ++bg_pixels;
            else if (r > 60 || g > 60 || b > 110) ++tri_pixels;

            if (x == 4 && y == 4) { corner_rgb[0] = r; corner_rgb[1] = g; corner_rgb[2] = b; }
            if (x == 160 && y == 140) { center_rgb[0] = r; center_rgb[1] = g; center_rgb[2] = b; }
        }
        std::fwrite(row_rgb.data(), 1, row_rgb.size(), fp);
    }
    std::fclose(fp);
    sys->UnlockRect();

    hr = dev->Present(nullptr, nullptr, nullptr, nullptr);
    std::fprintf(stderr,
                 "[dxvk_selftest] Present hr=0x%08X | PPM=%s (%ux%u)\n"
                 "[dxvk_selftest] Pixels: non_black=%u/%u bg=%u tri=%u | corner=(%u,%u,%u) center=(%u,%u,%u)\n",
                 static_cast<uint32_t>(hr), ppm_path, kWidth, kHeight,
                 non_black, kWidth * kHeight, bg_pixels, tri_pixels,
                 corner_rgb[0], corner_rgb[1], corner_rgb[2],
                 center_rgb[0], center_rgb[1], center_rgb[2]);

    sys->Release();
    bb->Release();
    vb->Release();
    dev->Release();
    d3d->Release();
    SDL_DestroyWindow(window);
    SDL_Quit();

    if (non_black < kWidth * kHeight / 2 || bg_pixels < 10000 || tri_pixels < 5000) {
        std::fprintf(stderr, "[dxvk_selftest] FAIL: pixel verification failed!\n");
        return 1;
    }

    std::fprintf(stderr, "[dxvk_selftest] PASS: Real D3D9 frame rendered via dxvk-native + Vulkan/lavapipe!\n");
    return 0;
}
