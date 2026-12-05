#include "kibo/product_icon.hpp"
#include "embedded_icon.hpp"
#include <Windows.h>
#include <d3d11.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <vector>

namespace kibo {
ID3D11ShaderResourceView* CreateProductIcon(ID3D11Device* device) noexcept {
    if (!device) return nullptr;
    try {
        struct Apartment {
            HRESULT result{CoInitializeEx(nullptr, COINIT_MULTITHREADED)};
            ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
        } apartment;
        if (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE) return nullptr;
        using Microsoft::WRL::ComPtr;
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&factory)))) return nullptr;
        ComPtr<IWICStream> stream;
        if (FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(assets::logo_png), static_cast<DWORD>(sizeof(assets::logo_png))))) return nullptr;
        ComPtr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder))) return nullptr;
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, &frame))) return nullptr;
        UINT width{}, height{};
        if (FAILED(frame->GetSize(&width, &height)) || !width || !height) return nullptr;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) || FAILED(converter->Initialize(frame.Get(),
            GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return nullptr;
        const UINT stride = width * 4;
        std::vector<BYTE> pixels(static_cast<std::size_t>(stride) * height);
        if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data()))) return nullptr;
        D3D11_TEXTURE2D_DESC description{};
        description.Width = width; description.Height = height;
        description.MipLevels = description.ArraySize = description.SampleDesc.Count = 1;
        description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        description.Usage = D3D11_USAGE_IMMUTABLE;
        description.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data{pixels.data(), stride, 0};
        ComPtr<ID3D11Texture2D> texture;
        if (FAILED(device->CreateTexture2D(&description, &data, &texture))) return nullptr;
        ComPtr<ID3D11ShaderResourceView> view;
        if (FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view))) return nullptr;
        return view.Detach();
    } catch (...) { return nullptr; }
}
}
