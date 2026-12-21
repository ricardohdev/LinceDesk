#include "videoview.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <algorithm>
#include <cstring>

namespace {

template <class T> void safeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

// Every output pixel averages the source area it covers (at least one source pixel wide, which is bilinear when
// enlarging and an exact copy at 100%). NV12 is BT.601 full range, like h264::nv12ToBgra.
const char kShader[] = R"(
cbuffer C : register(b0) { float2 org; float2 src; float2 dst; float nv12; float pad; };
Texture2D<float4> t0 : register(t0);
Texture2D<float4> t1 : register(t1);
float4 vs(uint i : SV_VertexID) : SV_Position {
    return float4(float2((i << 1) & 2, i & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 ps(float4 pos : SV_Position) : SV_Target {
    float2 ratio = src / dst, size = max(ratio, 1.0);
    float2 a = (pos.xy - org) * ratio - size * 0.5, b = a + size;
    int2 i0 = int2(floor(a)), i1 = int2(ceil(b)), last = int2(src) - 1;
    float3 sum = 0;
    float total = 0;
    [loop] for (int y = i0.y; y < i1.y; ++y) {
        float wy = max(0.0, min(b.y, y + 1.0) - max(a.y, float(y)));
        [loop] for (int x = i0.x; x < i1.x; ++x) {
            float w = wy * max(0.0, min(b.x, x + 1.0) - max(a.x, float(x)));
            int2 p = clamp(int2(x, y), int2(0, 0), last);
            float3 c = t0.Load(int3(p, 0)).rgb;
            if (nv12 > 0.5) c.yz = t1.Load(int3(p >> 1, 0)).rg;
            sum += c * w;
            total += w;
        }
    }
    sum /= max(total, 1e-6);
    if (nv12 > 0.5) {
        float u = sum.y - 128.0 / 255.0, v = sum.z - 128.0 / 255.0;
        sum = float3(sum.x + v * 359.0 / 256.0, sum.x - u * 88.0 / 256.0 - v * 183.0 / 256.0, sum.x + u * 454.0 / 256.0);
    }
    return float4(saturate(sum), 1);
}
)";

struct Constants { float org[2], src[2], dst[2], nv12, pad; };

LRESULT CALLBACK childProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, m, w, l);
}

ID3DBlob* compile(const char* entry, const char* target) {
    static const pD3DCompile fn = [] {
        HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return dll ? reinterpret_cast<pD3DCompile>(reinterpret_cast<void*>(GetProcAddress(dll, "D3DCompile"))) : nullptr;
    }();
    ID3DBlob *code = nullptr, *errors = nullptr;
    if (!fn) return nullptr;
    const HRESULT hr = fn(kShader, sizeof(kShader) - 1, nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
        safeRelease(code);
    }
    safeRelease(errors);
    return code;
}

} // namespace

bool VideoView::create(HWND parent, HINSTANCE inst) {
    destroy();
    wchar_t mode[8] = {};
    if (GetEnvironmentVariableW(L"LINCEDESK_RENDER", mode, 8) > 0 && lstrcmpiW(mode, L"gdi") == 0) return false;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = childProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"LinceDeskVideo";
    RegisterClassExW(&wc); // fails harmlessly when already registered
    // Disabled: mouse input and file drops belong to the parent.
    hwnd_ = CreateWindowExW(WS_EX_NOPARENTNOTIFY, wc.lpszClassName, L"", WS_CHILD | WS_DISABLED, 0, 0, 16, 16, parent, nullptr, inst, nullptr);
    if (hwnd_ && createDevice()) return true;
    destroy();
    return false;
}

bool VideoView::createDevice() {
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL level{};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                                 D3D11_SDK_VERSION, &dev_, &level, &ctx_))) return false;
    IDXGIDevice1* dxgi = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    bool ok = SUCCEEDED(dev_->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgi))) &&
              SUCCEEDED(dxgi->GetAdapter(&adapter)) &&
              SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory)));
    if (ok) {
        DXGI_ADAPTER_DESC ad{};
        adapter->GetDesc(&ad);
        ok = !(ad.VendorId == 0x1414 && ad.DeviceId == 0x8C); // Microsoft's software renderer: GDI is cheaper
    }
    if (ok) {
        dxgi->SetMaximumFrameLatency(1);
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = sd.Height = 16;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_NONE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        ok = SUCCEEDED(factory->CreateSwapChainForHwnd(dev_, hwnd_, &sd, nullptr, nullptr, &swap_));
        if (ok) factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
    }
    safeRelease(factory);
    safeRelease(adapter);
    safeRelease(dxgi);
    if (!ok) return false;

    ID3DBlob* v = compile("vs", "vs_4_0");
    ID3DBlob* p = compile("ps", "ps_4_0");
    ok = v && p && SUCCEEDED(dev_->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs_)) &&
         SUCCEEDED(dev_->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps_));
    safeRelease(v);
    safeRelease(p);
    if (!ok) return false;
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = sizeof(Constants);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.ScissorEnable = TRUE;
    rd.DepthClipEnable = TRUE;
    return SUCCEEDED(dev_->CreateBuffer(&bd, nullptr, &cb_)) && SUCCEEDED(dev_->CreateRasterizerState(&rd, &raster_));
}

void VideoView::releaseTextures() {
    for (int i = 0; i < 2; ++i) { safeRelease(srv_[i]); safeRelease(tex_[i]); }
    texW_ = texH_ = 0;
    serial_ = 0;
}

void VideoView::destroy() {
    releaseTextures();
    if (ctx_) ctx_->ClearState();
    safeRelease(raster_);
    safeRelease(cb_);
    safeRelease(ps_);
    safeRelease(vs_);
    safeRelease(rtv_);
    safeRelease(swap_);
    if (ctx_) ctx_->Flush();
    safeRelease(ctx_);
    safeRelease(dev_);
    if (hwnd_) DestroyWindow(hwnd_);
    hwnd_ = nullptr;
    backW_ = backH_ = 0;
    shown_ = false;
}

bool VideoView::resize(int w, int h) {
    if (rtv_ && w == backW_ && h == backH_) return true;
    ctx_->OMSetRenderTargets(0, nullptr, nullptr);
    safeRelease(rtv_);
    if (FAILED(swap_->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN, 0))) return false;
    ID3D11Texture2D* back = nullptr;
    if (FAILED(swap_->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) return false;
    const bool ok = SUCCEEDED(dev_->CreateRenderTargetView(back, nullptr, &rtv_));
    back->Release();
    backW_ = w;
    backH_ = h;
    return ok;
}

bool VideoView::upload(const VideoFrame& f) {
    const int planes = f.nv12 ? 2 : 1;
    const UINT cw = UINT(f.w + 1) / 2, ch = UINT(f.h + 1) / 2;
    if (f.data->size() < (f.nv12 ? size_t(f.w) * f.h + size_t(cw) * 2 * ch : size_t(f.w) * f.h * 4)) return false;
    if (texW_ != f.w || texH_ != f.h || texNv12_ != f.nv12) {
        releaseTextures();
        for (int i = 0; i < planes; ++i) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = i ? cw : UINT(f.w);
            td.Height = i ? ch : UINT(f.h);
            td.MipLevels = td.ArraySize = 1;
            td.Format = !f.nv12 ? DXGI_FORMAT_B8G8R8A8_UNORM : (i ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM);
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DYNAMIC;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(dev_->CreateTexture2D(&td, nullptr, &tex_[i])) ||
                FAILED(dev_->CreateShaderResourceView(tex_[i], nullptr, &srv_[i]))) return false;
        }
        texW_ = f.w;
        texH_ = f.h;
        texNv12_ = f.nv12;
    }
    const uint8_t* src = f.data->data();
    for (int i = 0; i < planes; ++i) {
        const size_t row = i ? size_t(cw) * 2 : size_t(f.w) * (f.nv12 ? 1 : 4);
        const int rows = i ? int(ch) : f.h;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx_->Map(tex_[i], 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return false;
        for (int y = 0; y < rows; ++y, src += row) memcpy(static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch, src, row);
        ctx_->Unmap(tex_[i], 0);
    }
    serial_ = f.serial;
    return true;
}

bool VideoView::draw(const VideoFrame& frame, const RECT& view, const RECT& image, const Overlay& overlay) {
    if (!active()) return false;
    const int vw = int(view.right - view.left), vh = int(view.bottom - view.top);
    const int iw = int(image.right - image.left), ih = int(image.bottom - image.top);
    if (vw <= 0 || vh <= 0 || iw <= 0 || ih <= 0) return true; // minimized
    if (frame.data && (texW_ == 0 || frame.serial != serial_) && !upload(frame)) return false;
    if (texW_ == 0) return true;
    SetWindowPos(hwnd_, nullptr, view.left, view.top, vw, vh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOREDRAW);
    if (!resize(vw, vh)) return false;

    Constants c{};
    c.org[0] = float(image.left - view.left);
    c.org[1] = float(image.top - view.top);
    c.src[0] = float(texW_); c.src[1] = float(texH_);
    c.dst[0] = float(iw); c.dst[1] = float(ih);
    c.nv12 = texNv12_ ? 1.0f : 0.0f;
    ctx_->UpdateSubresource(cb_, 0, nullptr, &c, 0, 0);
    const float bg[4] = { 4 / 255.0f, 7 / 255.0f, 13 / 255.0f, 1 };
    ctx_->ClearRenderTargetView(rtv_, bg);
    const D3D11_VIEWPORT vp{ 0, 0, float(vw), float(vh), 0, 1 };
    const D3D11_RECT clip{ std::max(0L, image.left - view.left), std::max(0L, image.top - view.top),
                           std::min(LONG(vw), image.right - view.left), std::min(LONG(vh), image.bottom - view.top) };
    ctx_->OMSetRenderTargets(1, &rtv_, nullptr); // flip model unbinds it at every Present
    ctx_->RSSetViewports(1, &vp);
    ctx_->RSSetScissorRects(1, &clip);
    ctx_->RSSetState(raster_);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(vs_, nullptr, 0);
    ctx_->PSSetShader(ps_, nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, &cb_);
    ctx_->PSSetShaderResources(0, 2, srv_);
    ctx_->Draw(3, 0);

    if (overlay.bgra && overlay.x >= 0 && overlay.y >= 0 && overlay.w > 0 && overlay.h > 0 &&
        overlay.x + overlay.w <= vw && overlay.y + overlay.h <= vh) {
        ID3D11Resource* back = nullptr;
        rtv_->GetResource(&back);
        const D3D11_BOX box{ UINT(overlay.x), UINT(overlay.y), 0, UINT(overlay.x + overlay.w), UINT(overlay.y + overlay.h), 1 };
        ctx_->UpdateSubresource(back, 0, &box, overlay.bgra->data(), UINT(overlay.w) * 4, 0);
        back->Release();
    }
    if (FAILED(swap_->Present(0, 0))) return false; // never waits; the desktop compositor avoids tearing
    if (!shown_) {
        ShowWindow(hwnd_, SW_SHOWNA);
        shown_ = true;
    }
    return true;
}
