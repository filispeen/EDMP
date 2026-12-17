#include "d3d11_overlay_host.h"
#include "imgui_overlay.h"
#include "wwise_recon.h"

#include <algorithm>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <objbase.h>
#include <wincodec.h>

#ifdef EDMP_HAS_MINHOOK
#include <MinHook.h>
#endif

#ifdef EDMP_HAS_IMGUI
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam,
                                                             LPARAM lParam);
#endif
#endif

namespace edmp {

namespace {

inline constexpr std::uint32_t kMaxArtworkDimension = 2048u;
inline constexpr std::size_t kMaxArtworkPayloadBytes = 16u * 1024u * 1024u;

#ifdef _WIN32
bool DecodeWithWic(const std::uint8_t* data, std::size_t size, DecodedArtwork& out) {
    if (!data || size == 0u || size > kMaxArtworkPayloadBytes) {
        return false;
    }

    const HRESULT co_hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool did_co_init = SUCCEEDED(co_hr);
    if (FAILED(co_hr) && co_hr != RPC_E_CHANGED_MODE) {
        return false;
    }

    auto cleanup_com = [did_co_init]() {
        if (did_co_init) {
            ::CoUninitialize();
        }
    };

    IWICImagingFactory* factory = nullptr;
    HRESULT hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) {
        cleanup_com();
        return false;
    }

    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    bool ok = false;

    do {
        hr = factory->CreateStream(&stream);
        if (FAILED(hr) || !stream) break;

        hr = stream->InitializeFromMemory(const_cast<BYTE*>(reinterpret_cast<const BYTE*>(data)),
                                          static_cast<DWORD>(size));
        if (FAILED(hr)) break;

        hr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad,
                                              &decoder);
        if (FAILED(hr) || !decoder) break;

        hr = decoder->GetFrame(0u, &frame);
        if (FAILED(hr) || !frame) break;

        UINT w = 0u;
        UINT h = 0u;
        hr = frame->GetSize(&w, &h);
        if (FAILED(hr) || w == 0u || h == 0u || w > kMaxArtworkDimension ||
            h > kMaxArtworkDimension) {
            break;
        }

        hr = factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter) break;

        hr = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                   nullptr, 0.0, WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) break;

        const std::size_t stride = static_cast<std::size_t>(w) * 4u;
        const std::size_t total_bytes = stride * static_cast<std::size_t>(h);
        out.rgba.resize(total_bytes);
        hr = converter->CopyPixels(nullptr, static_cast<UINT>(stride),
                                   static_cast<UINT>(total_bytes), out.rgba.data());
        if (FAILED(hr)) {
            out.rgba.clear();
            break;
        }

        out.width = static_cast<std::uint32_t>(w);
        out.height = static_cast<std::uint32_t>(h);
        ok = true;
    } while (false);

    if (converter) converter->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (stream) stream->Release();
    factory->Release();
    cleanup_com();
    return ok;
}
#endif

}  // namespace

bool DecodeArtworkToRgba8(const ArtworkSnapshot& snap, DecodedArtwork& out) {
    out.width = 0u;
    out.height = 0u;
    out.rgba.clear();

    if (snap.format == ArtworkFormat::None || snap.bytes.empty() ||
        snap.bytes.size() > kMaxArtworkPayloadBytes) {
        return false;
    }

    if (snap.format == ArtworkFormat::Rgba8) {
        if (snap.width == 0u || snap.height == 0u || snap.width > kMaxArtworkDimension ||
            snap.height > kMaxArtworkDimension) {
            return false;
        }
        const std::size_t expected =
            static_cast<std::size_t>(snap.width) * static_cast<std::size_t>(snap.height) * 4u;
        if (snap.bytes.size() != expected) {
            return false;
        }
        out.width = snap.width;
        out.height = snap.height;
        out.rgba = snap.bytes;
        return true;
    }

#ifdef _WIN32
    if (snap.format == ArtworkFormat::Png || snap.format == ArtworkFormat::Jpeg) {
        return DecodeWithWic(snap.bytes.data(), snap.bytes.size(), out);
    }
#endif
    return false;
}

ArtworkCacheState::UpdateOutcome ArtworkCacheState::SyncSnapshot(const ArtworkSnapshot& snap,
                                                                 DecodedArtwork& out_decoded) {
    if (snap.generation == last_generation_) {
        return UpdateOutcome::Unchanged;
    }
    last_generation_ = snap.generation;

    if (snap.format == ArtworkFormat::None || snap.bytes.empty()) {
        has_valid_artwork_ = false;
        width_ = 0u;
        height_ = 0u;
        return UpdateOutcome::ClearedOrFallback;
    }

    ++decode_count_;
    if (DecodeArtworkToRgba8(snap, out_decoded)) {
        has_valid_artwork_ = true;
        width_ = out_decoded.width;
        height_ = out_decoded.height;
        return UpdateOutcome::DecodedNew;
    }

    has_valid_artwork_ = false;
    width_ = 0u;
    height_ = 0u;
    return UpdateOutcome::ClearedOrFallback;
}

#if defined(_WIN32) && defined(EDMP_HAS_MINHOOK) && defined(EDMP_HAS_IMGUI)
namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT,
                                                    UINT);

std::mutex g_render_mutex;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_shutting_down{false};
OverlayInputState g_input_state{};

EdmpEngine* g_engine = nullptr;
ProviderRegistry* g_registry = nullptr;

void* g_present_target = nullptr;
void* g_resize_target = nullptr;
PresentFn g_orig_present = nullptr;
ResizeBuffersFn g_orig_resize_buffers = nullptr;

HWND g_hwnd = nullptr;
std::atomic<WNDPROC> g_orig_wndproc{nullptr};

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
ImGuiContext* g_imgui_ctx = nullptr;
bool g_d3d_initialized = false;

ArtworkCacheState g_artwork_cache{};
ArtworkSnapshot g_artwork_snap{};
std::uint64_t g_artwork_snap_gen = 0u;
const IMediaProvider* g_artwork_last_provider = nullptr;
ID3D11ShaderResourceView* g_artwork_srv = nullptr;

void ReleaseArtworkSrvLocked() noexcept {
    if (g_artwork_srv) {
        g_artwork_srv->Release();
        g_artwork_srv = nullptr;
    }
}

void ReleaseRenderTargetLocked() noexcept {
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

bool CreateRenderTargetLocked(IDXGISwapChain* swap_chain) noexcept {
    ReleaseRenderTargetLocked();
    if (!swap_chain || !g_device) {
        return false;
    }
    ID3D11Texture2D* back_buffer = nullptr;
    if (FAILED(swap_chain->GetBuffer(0u, __uuidof(ID3D11Texture2D),
                                     reinterpret_cast<void**>(&back_buffer))) ||
        !back_buffer) {
        return false;
    }
    const HRESULT hr = g_device->CreateRenderTargetView(back_buffer, nullptr, &g_rtv);
    back_buffer->Release();
    return SUCCEEDED(hr) && g_rtv != nullptr;
}

bool UploadArtworkRgbaLocked(const DecodedArtwork& img) noexcept {
    ReleaseArtworkSrvLocked();
    if (!g_device || img.width == 0u || img.height == 0u ||
        img.rgba.size() != static_cast<std::size_t>(img.width) * img.height * 4u) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = img.width;
    desc.Height = img.height;
    desc.MipLevels = 1u;
    desc.ArraySize = 1u;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1u;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = img.rgba.data();
    init_data.SysMemPitch = img.width * 4u;

    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_device->CreateTexture2D(&desc, &init_data, &tex)) || !tex) {
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = desc.Format;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels = 1u;

    const HRESULT hr = g_device->CreateShaderResourceView(tex, &srv_desc, &g_artwork_srv);
    tex->Release();
    if (FAILED(hr) || !g_artwork_srv) {
        ReleaseArtworkSrvLocked();
        return false;
    }
    return true;
}

void LoadOverlayFonts(ImGuiIO& io) {
    char win_dir[MAX_PATH]{};
    const UINT len = ::GetWindowsDirectoryA(win_dir, MAX_PATH);
    if (len == 0u || len >= MAX_PATH - 32u) {
        io.Fonts->AddFontDefault();
        return;
    }

    const std::string fonts_dir = std::string(win_dir) + "\\Fonts\\";
    const std::string segoe = fonts_dir + "segoeui.ttf";
    const float font_size = 16.0f;

    ImFontConfig base_cfg{};
    base_cfg.OversampleH = 2;
    base_cfg.OversampleV = 1;

    static const ImWchar kBaseRanges[] = {
        0x0020, 0x00FF,  // Basic Latin + Latin Supplement
        0x0400, 0x052F,  // Cyrillic + Cyrillic Supplement
        0x2000, 0x206F,  // General Punctuation
        0x2DE0, 0x2DFF,  // Cyrillic Extended-A
        0xA640, 0xA69F,  // Cyrillic Extended-B
        0,
    };

    ImFont* loaded = nullptr;
    if (::GetFileAttributesA(segoe.c_str()) != INVALID_FILE_ATTRIBUTES) {
        loaded = io.Fonts->AddFontFromFileTTF(segoe.c_str(), font_size, &base_cfg, kBaseRanges);
    }
    if (!loaded) {
        io.Fonts->AddFontDefault();
    }

    // Merge Japanese / CJK fallback glyphs so tracks with CJK titles render cleanly instead of '???'.
    ImFontConfig merge_cfg{};
    merge_cfg.MergeMode = true;
    merge_cfg.OversampleH = 1;
    merge_cfg.OversampleV = 1;

    const char* cjk_candidates[] = {
        "YuGothM.ttc",
        "meiryo.ttc",
        "msgothic.ttc",
        "malgun.ttf",
    };
    for (const char* name : cjk_candidates) {
        const std::string path = fonts_dir + name;
        if (::GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            if (io.Fonts->AddFontFromFileTTF(path.c_str(), font_size, &merge_cfg,
                                             io.Fonts->GetGlyphRangesJapanese()) != nullptr) {
                break;
            }
        }
    }
}

void TeardownD3D11Locked(bool restore_wndproc) noexcept {
    WNDPROC orig_wp = g_orig_wndproc.exchange(nullptr, std::memory_order_acq_rel);
    if (restore_wndproc && g_hwnd && orig_wp && ::IsWindow(g_hwnd)) {
        ::SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_wp));
    }
    g_hwnd = nullptr;

    ReleaseArtworkSrvLocked();
    g_artwork_cache.Reset();
    g_artwork_snap = {};
    g_artwork_snap_gen = 0u;
    g_artwork_last_provider = nullptr;

    ReleaseRenderTargetLocked();

    if (g_imgui_ctx) {
        ImGuiContext* ctx_to_destroy = g_imgui_ctx;
        g_imgui_ctx = nullptr;
        ImGuiContext* prev = ImGui::GetCurrentContext();
        ImGui::SetCurrentContext(ctx_to_destroy);
        if (g_d3d_initialized) {
            ImGui_ImplDX11_Shutdown();
            ImGui_ImplWin32_Shutdown();
        }
        ImGui::DestroyContext(ctx_to_destroy);
        ImGui::SetCurrentContext(prev == ctx_to_destroy ? nullptr : prev);
    }

    if (g_context) {
        g_context->Release();
        g_context = nullptr;
    }
    if (g_device) {
        g_device->Release();
        g_device = nullptr;
    }
    g_d3d_initialized = false;
}

bool IsInputMessageToSwallow(UINT msg) noexcept {
    switch (msg) {
        case WM_MOUSEMOVE:
        case WM_NCMOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MBUTTONDBLCLK:
        case WM_XBUTTONDOWN:
        case WM_XBUTTONUP:
        case WM_XBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_INPUT:
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP:
        case WM_CHAR:
        case WM_SYSCHAR:
        case WM_UNICHAR:
            return true;
        default:
            return false;
    }
}

LRESULT CALLBACK HookedWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WNDPROC orig = g_orig_wndproc.load(std::memory_order_acquire);
    if (g_shutting_down.load(std::memory_order_acquire) || !orig) {
        return orig ? ::CallWindowProcW(orig, hwnd, msg, wParam, lParam)
                    : ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (g_engine) {
        g_input_state.SetHotkey(g_engine->OverlayHotkey());
    }

    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        const bool is_repeat = (lParam & (static_cast<LPARAM>(1) << 30)) != 0;
        const OverlayKeyAction act =
            g_input_state.OnKeyDown(static_cast<std::uint32_t>(wParam), is_repeat);
        if (act == OverlayKeyAction::ConsumeToggleOpened ||
            act == OverlayKeyAction::ConsumeToggleClosed) {
            return 0;
        }
    }

    // Transparent 100% passthrough when overlay is closed.
    if (!g_input_state.ShouldInterceptInput()) {
        return ::CallWindowProcW(orig, hwnd, msg, wParam, lParam);
    }

    {
        std::unique_lock<std::mutex> lk(g_render_mutex, std::try_to_lock);
        if (lk.owns_lock() && g_imgui_ctx) {
            ImGuiContext* prev_ctx = ImGui::GetCurrentContext();
            ImGui::SetCurrentContext(g_imgui_ctx);
            (void)ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam);
            ImGui::SetCurrentContext(prev_ctx);
        }
    }

    if (msg == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT) {
        ::SetCursor(::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
        return TRUE;
    }

    if (IsInputMessageToSwallow(msg)) {
        return 0;
    }

    return ::CallWindowProcW(orig, hwnd, msg, wParam, lParam);
}

bool LazyInitD3D11Locked(IDXGISwapChain* swap_chain) {
    if (g_d3d_initialized) {
        return true;
    }
    if (!swap_chain) {
        return false;
    }

    if (FAILED(swap_chain->GetDevice(__uuidof(ID3D11Device),
                                     reinterpret_cast<void**>(&g_device))) ||
        !g_device) {
        return false;
    }
    g_device->GetImmediateContext(&g_context);
    if (!g_context) {
        TeardownD3D11Locked(/*restore_wndproc=*/false);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    if (FAILED(swap_chain->GetDesc(&sd)) || !sd.OutputWindow) {
        TeardownD3D11Locked(/*restore_wndproc=*/false);
        return false;
    }
    g_hwnd = sd.OutputWindow;

    if (!CreateRenderTargetLocked(swap_chain)) {
        TeardownD3D11Locked(/*restore_wndproc=*/false);
        return false;
    }

    ImGuiContext* prev_ctx = ImGui::GetCurrentContext();
    g_imgui_ctx = ImGui::CreateContext();
    if (!g_imgui_ctx) {
        ImGui::SetCurrentContext(prev_ctx);
        TeardownD3D11Locked(/*restore_wndproc=*/false);
        return false;
    }
    ImGui::SetCurrentContext(g_imgui_ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = "edmp_imgui.ini";
    LoadOverlayFonts(io);

    if (!ImGui_ImplWin32_Init(g_hwnd) || !ImGui_ImplDX11_Init(g_device, g_context)) {
        ImGui::SetCurrentContext(prev_ctx);
        TeardownD3D11Locked(/*restore_wndproc=*/false);
        return false;
    }
    ImGui::SetCurrentContext(prev_ctx);

    g_orig_wndproc.store(
        reinterpret_cast<WNDPROC>(
            ::SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc))),
        std::memory_order_release);
    g_d3d_initialized = true;
    WwiseRecon::LogLine("D3D11OverlayHost: initialized ImGui DX11/Win32 context on game swapchain");
    return true;
}

void SyncArtworkTextureLocked() {
    IMediaProvider* active = g_registry ? g_registry->ActiveProvider() : nullptr;
    if (active != g_artwork_last_provider) {
        g_artwork_last_provider = active;
        g_artwork_snap = {};
        g_artwork_snap_gen = 0u;
        g_artwork_cache.Reset();
        ReleaseArtworkSrvLocked();
    }
    if (!active) {
        return;
    }
    if (!active->CopyArtwork(g_artwork_snap, g_artwork_snap_gen)) {
        return;
    }

    DecodedArtwork decoded{};
    const auto outcome = g_artwork_cache.SyncSnapshot(g_artwork_snap, decoded);
    if (outcome == ArtworkCacheState::UpdateOutcome::DecodedNew) {
        (void)UploadArtworkRgbaLocked(decoded);
    } else if (outcome == ArtworkCacheState::UpdateOutcome::ClearedOrFallback) {
        ReleaseArtworkSrvLocked();
    }
}

HRESULT STDMETHODCALLTYPE HookedPresent(IDXGISwapChain* swap_chain, UINT sync_interval,
                                        UINT flags) {
    if (!g_shutting_down.load(std::memory_order_acquire) && g_engine && g_registry) {
        std::unique_lock<std::mutex> lk(g_render_mutex, std::try_to_lock);
        if (lk.owns_lock()) {
            if (!g_d3d_initialized) {
                (void)LazyInitD3D11Locked(swap_chain);
            }
            if (g_d3d_initialized && g_device && g_context && g_imgui_ctx) {
                if (FAILED(g_device->GetDeviceRemovedReason())) {
                    WwiseRecon::LogLine(
                        "D3D11OverlayHost: device removed detected; releasing overlay resources");
                    TeardownD3D11Locked(/*restore_wndproc=*/true);
                } else {
                    if (!g_rtv) {
                        (void)CreateRenderTargetLocked(swap_chain);
                    }
                    bool open = g_input_state.IsOpen();
                    if (open && g_rtv) {
                        SyncArtworkTextureLocked();

                        ImGuiContext* prev_ctx = ImGui::GetCurrentContext();
                        ImGui::SetCurrentContext(g_imgui_ctx);
                        ImGui::GetIO().MouseDrawCursor = true;

                        ImGui_ImplDX11_NewFrame();
                        ImGui_ImplWin32_NewFrame();
                        ImGui::NewFrame();

                        OverlayRenderContext rctx{};
                        rctx.overlay_open = &open;
                        rctx.artwork_texture_id = g_artwork_srv;
                        rctx.artwork_width = g_artwork_cache.Width();
                        rctx.artwork_height = g_artwork_cache.Height();
                        RenderEdmpOverlay(*g_engine, *g_registry, &rctx);

                        ImGui::Render();

                        ID3D11RenderTargetView* prev_rtv = nullptr;
                        ID3D11DepthStencilView* prev_dsv = nullptr;
                        g_context->OMGetRenderTargets(1u, &prev_rtv, &prev_dsv);

                        g_context->OMSetRenderTargets(1u, &g_rtv, nullptr);
                        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

                        g_context->OMSetRenderTargets(1u, &prev_rtv, prev_dsv);
                        if (prev_rtv) prev_rtv->Release();
                        if (prev_dsv) prev_dsv->Release();

                        ImGui::SetCurrentContext(prev_ctx);

                        if (!open) {
                            g_input_state.SetOpen(false);
                        }
                    }
                }
            }
        }
    }

    return g_orig_present ? g_orig_present(swap_chain, sync_interval, flags) : S_OK;
}

HRESULT STDMETHODCALLTYPE HookedResizeBuffers(IDXGISwapChain* swap_chain, UINT buffer_count,
                                              UINT width, UINT height, DXGI_FORMAT new_format,
                                              UINT swap_chain_flags) {
    if (!g_shutting_down.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lk(g_render_mutex);
        ReleaseRenderTargetLocked();
    }
    return g_orig_resize_buffers
               ? g_orig_resize_buffers(swap_chain, buffer_count, width, height, new_format,
                                       swap_chain_flags)
               : S_OK;
}

bool ResolveSwapChainVtable(void*& out_present, void*& out_resize_buffers) {
    out_present = nullptr;
    out_resize_buffers = nullptr;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"EDMP_DummyDX11OverlayWnd";
    ::RegisterClassExW(&wc);

    HWND dummy_hwnd = ::CreateWindowExW(0u, wc.lpszClassName, L"EDMP_Dummy", WS_OVERLAPPEDWINDOW,
                                        0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummy_hwnd) {
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return false;
    }

    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1u;
    sd.BufferDesc.Width = 100u;
    sd.BufferDesc.Height = 100u;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = dummy_hwnd;
    sd.SampleDesc.Count = 1u;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* dummy_sc = nullptr;
    ID3D11Device* dummy_dev = nullptr;
    ID3D11DeviceContext* dummy_ctx = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};

    HRESULT hr = ::D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0u, fls, 2u, D3D11_SDK_VERSION, &sd, &dummy_sc,
        &dummy_dev, &fl, &dummy_ctx);
    if (FAILED(hr)) {
        hr = ::D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0u, fls, 2u,
                                             D3D11_SDK_VERSION, &sd, &dummy_sc, &dummy_dev, &fl,
                                             &dummy_ctx);
    }

    if (SUCCEEDED(hr) && dummy_sc) {
        void** vtable = *reinterpret_cast<void***>(dummy_sc);
        out_present = vtable[8];
        out_resize_buffers = vtable[13];
    }

    if (dummy_ctx) dummy_ctx->Release();
    if (dummy_dev) dummy_dev->Release();
    if (dummy_sc) dummy_sc->Release();
    ::DestroyWindow(dummy_hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return (out_present != nullptr && out_resize_buffers != nullptr);
}

}  // namespace

bool D3D11OverlayHost::Install(EdmpEngine& engine, ProviderRegistry& registry) {
    if (g_installed.load(std::memory_order_acquire)) {
        return true;
    }

    void* present_addr = nullptr;
    void* resize_addr = nullptr;
    if (!ResolveSwapChainVtable(present_addr, resize_addr)) {
        WwiseRecon::LogLine("D3D11OverlayHost: failed to resolve IDXGISwapChain vtable");
        return false;
    }

    const MH_STATUS mh_init = MH_Initialize();
    if (mh_init != MH_OK && mh_init != MH_ERROR_ALREADY_INITIALIZED) {
        WwiseRecon::LogLine("D3D11OverlayHost: MH_Initialize failed");
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_render_mutex);
        g_engine = &engine;
        g_registry = &registry;
        g_input_state.SetHotkey(engine.OverlayHotkey());
        g_input_state.SetOpen(false);
        g_shutting_down.store(false, std::memory_order_release);
        g_present_target = present_addr;
        g_resize_target = resize_addr;
    }

    if (MH_CreateHook(present_addr, reinterpret_cast<LPVOID>(&HookedPresent),
                      reinterpret_cast<LPVOID*>(&g_orig_present)) != MH_OK ||
        MH_CreateHook(resize_addr, reinterpret_cast<LPVOID>(&HookedResizeBuffers),
                      reinterpret_cast<LPVOID*>(&g_orig_resize_buffers)) != MH_OK) {
        WwiseRecon::LogLine("D3D11OverlayHost: MH_CreateHook failed for SwapChain Present/Resize");
        (void)MH_RemoveHook(present_addr);
        (void)MH_RemoveHook(resize_addr);
        return false;
    }

    if (MH_EnableHook(present_addr) != MH_OK || MH_EnableHook(resize_addr) != MH_OK) {
        WwiseRecon::LogLine("D3D11OverlayHost: MH_EnableHook failed for SwapChain Present/Resize");
        (void)MH_DisableHook(present_addr);
        (void)MH_DisableHook(resize_addr);
        (void)MH_RemoveHook(present_addr);
        (void)MH_RemoveHook(resize_addr);
        return false;
    }

    g_installed.store(true, std::memory_order_release);
    WwiseRecon::LogLine("D3D11OverlayHost: SwapChain Present & ResizeBuffers hooks installed");
    return true;
}

void D3D11OverlayHost::Shutdown(bool process_terminating) noexcept {
    g_shutting_down.store(true, std::memory_order_release);
    g_input_state.SetOpen(false);

    if (process_terminating) {
        // Under Loader Lock during process exit: never acquire locks, unhook, or call D3D11 Release.
        g_installed.store(false, std::memory_order_release);
        return;
    }

    if (!g_installed.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    if (g_present_target) {
        (void)MH_DisableHook(g_present_target);
        (void)MH_RemoveHook(g_present_target);
        g_present_target = nullptr;
    }
    if (g_resize_target) {
        (void)MH_DisableHook(g_resize_target);
        (void)MH_RemoveHook(g_resize_target);
        g_resize_target = nullptr;
    }

    std::lock_guard<std::mutex> lk(g_render_mutex);
    TeardownD3D11Locked(/*restore_wndproc=*/true);
    g_orig_present = nullptr;
    g_orig_resize_buffers = nullptr;
    g_engine = nullptr;
    g_registry = nullptr;
}

bool D3D11OverlayHost::IsInstalled() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

bool D3D11OverlayHost::IsOverlayOpen() noexcept {
    return g_input_state.IsOpen();
}

void D3D11OverlayHost::SetOverlayOpen(bool open) noexcept {
    g_input_state.SetOpen(open);
}

#else

bool D3D11OverlayHost::Install(EdmpEngine&, ProviderRegistry&) {
    return false;
}

void D3D11OverlayHost::Shutdown(bool) noexcept {}

bool D3D11OverlayHost::IsInstalled() noexcept {
    return false;
}

bool D3D11OverlayHost::IsOverlayOpen() noexcept {
    return false;
}

void D3D11OverlayHost::SetOverlayOpen(bool) noexcept {}

#endif

}  // namespace edmp
