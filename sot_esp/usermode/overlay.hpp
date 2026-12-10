#pragma once

#include <Windows.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include "imgui.h"
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"

#include "config.hpp"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwmapi.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace overlay {

using Microsoft::WRL::ComPtr;

struct Overlay {
    HWND  hwnd = nullptr;
    HINSTANCE hinst = nullptr;
    ATOM  wnd_class = 0;
    int   width = 0, height = 0;

    ComPtr<ID3D11Device>           device;
    ComPtr<ID3D11DeviceContext>    context;
    ComPtr<IDXGISwapChain>         swap;
    ComPtr<ID3D11RenderTargetView> rtv;

    bool initialized = false;
    bool want_resize = false;

    static constexpr int kHotkeyMenu = 0xB001;
    static constexpr int kHotkeyQuit = 0xB002;
    volatile LONG hotkey_toggle_pending = 0;
    volatile LONG hotkey_quit_pending   = 0;

    bool consume_hotkey_toggle() { return InterlockedExchange(&hotkey_toggle_pending, 0) != 0; }
    bool consume_hotkey_quit()   { return InterlockedExchange(&hotkey_quit_pending,   0) != 0; }

    bool visible_shown = false;
    void set_visible(bool on) {
        if (!hwnd) return;
        if (on == visible_shown) return;
        ShowWindow(hwnd, on ? SW_SHOWNOACTIVATE : SW_HIDE);
        visible_shown = on;
    }

    ~Overlay() { destroy(); }

    static LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
        if (ImGui::GetCurrentContext() &&
            ImGui_ImplWin32_WndProcHandler(h, msg, w, l))
            return 0;
        auto* self = reinterpret_cast<Overlay*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        switch (msg) {
            case WM_SIZE:
                if (self && w != SIZE_MINIMIZED) {
                    self->width  = LOWORD(l);
                    self->height = HIWORD(l);
                    self->want_resize = true;
                }
                return 0;
            case WM_HOTKEY:
                if (self) {
                    if (static_cast<int>(w) == kHotkeyMenu) InterlockedExchange(&self->hotkey_toggle_pending, 1);
                    if (static_cast<int>(w) == kHotkeyQuit) InterlockedExchange(&self->hotkey_quit_pending,   1);
                }
                return 0;
            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(h, msg, w, l);
    }

    bool create(const wchar_t* title) {
        hinst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style         = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc   = wnd_proc;
        wc.hInstance     = hinst;
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = cfg::kOverlayClassName;
        wnd_class = RegisterClassExW(&wc);
        if (!wnd_class) return false;

        const DWORD ex_style = WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
        const int sw = GetSystemMetrics(SM_CXSCREEN);
        const int sh = GetSystemMetrics(SM_CYSCREEN);
        width = sw; height = sh;

        (void)title;
        hwnd = CreateWindowExW(ex_style, cfg::kOverlayClassName, cfg::kOverlayTitle,
                               WS_POPUP, 0, 0, sw, sh,
                               nullptr, nullptr, hinst, nullptr);
        if (!hwnd) return false;

        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        SetLayeredWindowAttributes(hwnd, 0, 0, 0);

        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);

        MARGINS m{ -1, -1, -1, -1 };
        DwmExtendFrameIntoClientArea(hwnd, &m);

        if (!create_device()) return false;

        UpdateWindow(hwnd);

        RegisterHotKey(hwnd, kHotkeyMenu, 0, VK_INSERT);
        RegisterHotKey(hwnd, kHotkeyQuit, 0, VK_END);

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGui::StyleColorsDark();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        ImGui_ImplWin32_Init(hwnd);
        ImGui_ImplDX11_Init(device.Get(), context.Get());

        initialized = true;
        return true;
    }

    bool create_device() {
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount       = 2;
        sd.BufferDesc.Width  = width;
        sd.BufferDesc.Height = height;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferDesc.RefreshRate.Numerator = 60;
        sd.BufferDesc.RefreshRate.Denominator = 1;
        sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow      = hwnd;
        sd.SampleDesc.Count  = 1;
        sd.Windowed          = TRUE;
        sd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;

        D3D_FEATURE_LEVEL got;
        const D3D_FEATURE_LEVEL want[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };

        HRESULT hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            want, 2, D3D11_SDK_VERSION, &sd,
            swap.GetAddressOf(), device.GetAddressOf(), &got, context.GetAddressOf());
        if (FAILED(hr)) return false;

        return create_rtv();
    }

    bool create_rtv() {
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(back.GetAddressOf())))) return false;
        return SUCCEEDED(device->CreateRenderTargetView(back.Get(), nullptr, rtv.GetAddressOf()));
    }

    void handle_resize() {
        if (!want_resize || !swap) return;
        want_resize = false;
        rtv.Reset();
        if (FAILED(swap->ResizeBuffers(0, width, height, DXGI_FORMAT_R8G8B8A8_UNORM, 0))) {
            recreate_device();
            return;
        }
        if (!create_rtv()) recreate_device();
    }

    void recreate_device() {
        rtv.Reset();
        swap.Reset();
        context.Reset();
        device.Reset();
        create_device();
    }

    void begin_frame() {
        handle_resize();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
    }

    void end_frame() {
        ImGui::Render();
        const float clear[4]{ 0, 0, 0, 0 };
        context->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        context->ClearRenderTargetView(rtv.Get(), clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        HRESULT hr = swap->Present(1, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            recreate_device();
        }
    }

    void set_clickable(bool clickable) {
        if (!hwnd) return;
        LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if (clickable) ex &= ~WS_EX_TRANSPARENT;
        else           ex |=  WS_EX_TRANSPARENT;
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    }

    bool pump() {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return true;
    }

    void destroy() {
        if (hwnd) {
            UnregisterHotKey(hwnd, kHotkeyMenu);
            UnregisterHotKey(hwnd, kHotkeyQuit);
        }
        if (initialized) {
            ImGui_ImplDX11_Shutdown();
            ImGui_ImplWin32_Shutdown();
            ImGui::DestroyContext();
            initialized = false;
        }
        rtv.Reset();
        swap.Reset();
        context.Reset();
        device.Reset();
        if (hwnd) { DestroyWindow(hwnd); hwnd = nullptr; }
        if (wnd_class) { UnregisterClassW(cfg::kOverlayClassName, hinst); wnd_class = 0; }
    }
};

} // namespace overlay
