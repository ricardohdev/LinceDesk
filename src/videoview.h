#pragma once
#include <windows.h>
#include <cstdint>
#include <vector>
#include "client.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;
struct ID3D11VertexShader;
struct ID3D11PixelShader;
struct ID3D11Buffer;
struct ID3D11RasterizerState;
struct IDXGISwapChain1;

// Child window that shows the remote picture with Direct3D 11: the video card does the color conversion and the
// scaling (same area/bilinear filter as FastScaler). Mouse and dropped files go through to the parent window.
// All methods belong to the UI thread. When something fails, active() becomes false and the caller draws with GDI.
class VideoView {
public:
    ~VideoView() { destroy(); }

    bool create(HWND parent, HINSTANCE inst);
    void destroy();
    bool active() const { return swap_ != nullptr; }
    bool hasPicture() const { return active() && texW_ > 0; }

    struct Overlay {
        const std::vector<uint8_t>* bgra = nullptr; // opaque, top-down
        int x = 0, y = 0, w = 0, h = 0;             // relative to view
    };

    // Shows frame (or the last one again, when frame has no data) at image, clipped to view. Both in parent coordinates.
    bool draw(const VideoFrame& frame, const RECT& view, const RECT& image, const Overlay& overlay);

private:
    bool createDevice();
    bool upload(const VideoFrame& f);
    bool resize(int w, int h);
    void releaseTextures();

    HWND hwnd_ = nullptr;
    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    IDXGISwapChain1* swap_ = nullptr;
    ID3D11RenderTargetView* rtv_ = nullptr;
    ID3D11VertexShader* vs_ = nullptr;
    ID3D11PixelShader* ps_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11RasterizerState* raster_ = nullptr;
    ID3D11Texture2D* tex_[2] = {};           // BGRA, or Y + UV
    ID3D11ShaderResourceView* srv_[2] = {};
    int texW_ = 0, texH_ = 0, backW_ = 0, backH_ = 0;
    bool texNv12_ = false, shown_ = false;
    uint64_t serial_ = 0;
};
