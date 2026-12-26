// Standalone libnx integration check for static D3D11, DXGI and Mesa NVK.
#include <d3d11.h>
#include <cstdio>
#include <cstdlib>

extern "C" {
struct NWindow;
NWindow* nwindowGetDefault();
}

static void mark(const char* stage, HRESULT result) {
    if (auto* file = std::fopen("sdmc:/radical-dxvk.log", "a")) {
        std::fprintf(file, "%s %08x\n", stage, unsigned(result));
        std::fclose(file);
    }
}

int main() {
    std::remove("sdmc:/radical-dxvk.log");
    mark("startup", S_OK);
    DXGI_SWAP_CHAIN_DESC params{};
    params.BufferDesc.Width = 1280;
    params.BufferDesc.Height = 720;
    params.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    params.SampleDesc.Count = 1;
    params.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    params.BufferCount = 2;
    params.OutputWindow = nwindowGetDefault();
    params.Windowed = TRUE;
    params.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swap = nullptr;
    D3D_FEATURE_LEVEL level;
    auto result = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
        nullptr, 0, D3D11_SDK_VERSION, &params, &swap, &device, &level, &context);
    mark("create", result);
    if (FAILED(result)) return 1;

    ID3D11Texture2D* back = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11Texture2D* readback = nullptr;
    result = swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
    if (SUCCEEDED(result)) result = device->CreateRenderTargetView(back, nullptr, &rtv);
    if (SUCCEEDED(result)) {
        D3D11_TEXTURE2D_DESC desc{};
        back->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.MiscFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        result = device->CreateTexture2D(&desc, nullptr, &readback);
    }
    mark("resources", result);
    if (SUCCEEDED(result)) {
        const float green[] = {0.f, 1.f, 0.f, 1.f};
        context->ClearRenderTargetView(rtv, green);
        context->CopyResource(readback, back);
        D3D11_MAPPED_SUBRESOURCE data{};
        result = context->Map(readback, 0, D3D11_MAP_READ, 0, &data);
        if (SUCCEEDED(result)) {
            const auto pixel = *static_cast<const uint32_t*>(data.pData);
            mark("pixel", HRESULT(pixel));
            if (pixel != 0xff00ff00u) result = E_FAIL;
            context->Unmap(readback, 0);
        }
        mark("green", result);
        if (SUCCEEDED(result)) {
            result = swap->Present(1, 0);
            mark("present", result);
        }
    }
    if (readback) readback->Release();
    if (rtv) rtv->Release();
    if (back) back->Release();
    swap->Release();
    context->Release();
    device->Release();
    mark("done", result);
    return FAILED(result) ? 1 : 0;
}
