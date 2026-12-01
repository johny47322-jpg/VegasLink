// present.cpp - the window (see present.h).
#include "present.h"

#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace present {
namespace {

// the latest frame, handed from the GPU thread to the window's thread
std::mutex g_lock;
std::condition_variable g_cv;
std::vector<uint8_t> g_pixels;
uint32_t g_w = 0, g_h = 0;
bool g_new = false;
std::string g_status;                     // (for the title; set from the GPU thread)
bool g_status_new = false;
std::atomic<bool> g_started{false};

LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) {
        ExitProcess(0);                       // (closing the window ends the game)
    }
    return DefWindowProcW(h, m, w, l);
}

void window_thread() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"VegasLink";
    RegisterClassW(&wc);
    RECT r = {0, 0, 1280, 720};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowW(L"VegasLink", L"VegasLink", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                              r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 1280;
    sd.BufferDesc.Height = 720;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain* swap = nullptr;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd,
                                             &swap, &dev, nullptr, &ctx))) {
        // (no GPU that can: Windows' software device)
        if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd,
                                                 &swap, &dev, nullptr, &ctx)))
            return;
    }
    ID3D11Texture2D* frame_tex = nullptr;
    uint32_t tex_w = 0, tex_h = 0;
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        {
            std::unique_lock<std::mutex> lk(g_lock);
            g_cv.wait_for(lk, std::chrono::milliseconds(16), [] { return g_new || g_status_new; });
            if (g_status_new) {
                g_status_new = false;
                const std::string title = "VegasLink - " + g_status;
                SetWindowTextA(hwnd, title.c_str());
            }
            if (!g_new) continue;
            px.swap(g_pixels);
            w = g_w;
            h = g_h;
            g_new = false;
        }
        if (!frame_tex || tex_w != w || tex_h != h) {
            if (frame_tex) frame_tex->Release();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = w;
            td.Height = h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &frame_tex))) return;
            tex_w = w;
            tex_h = h;
        }
        ctx->UpdateSubresource(frame_tex, 0, nullptr, px.data(), w * 4, 0);
        ID3D11Texture2D* back = nullptr;
        if (SUCCEEDED(swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back))) {
            // (same size: copied; the 360's front buffer is 1280x720 like the swap chain)
            if (w == 1280 && h == 720) ctx->CopyResource(back, frame_tex);
            else {
                D3D11_BOX box = {0, 0, 0, w < 1280 ? w : 1280, h < 720 ? h : 720, 1};
                ctx->CopySubresourceRegion(back, 0, 0, 0, 0, frame_tex, 0, &box);
            }
            back->Release();
        }
        swap->Present(1, 0);
    }
}

}  // namespace

bool available() { return true; }

void frame(const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (!g_started.exchange(true)) std::thread(window_thread).detach();
    std::lock_guard<std::mutex> lk(g_lock);
    g_pixels.assign(rgba, rgba + (size_t)width * height * 4);
    g_w = width;
    g_h = height;
    g_new = true;
    g_cv.notify_one();
}

void status(const char* text) {
    std::lock_guard<std::mutex> lk(g_lock);
    g_status = text;
    g_status_new = true;
    g_cv.notify_one();
}

}  // namespace present

#else

namespace present {
bool available() { return false; }
void frame(const uint8_t*, uint32_t, uint32_t) {}
void status(const char*) {}
}  // namespace present

#endif
