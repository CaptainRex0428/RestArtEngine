#pragma once
#include <Windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include <utility>
#pragma comment(lib, "windowscodecs.lib")

namespace rae::platform::windows {
using Microsoft::WRL::ComPtr;
inline std::string pathText(const std::filesystem::path& path) {
    const auto utf8 = path.generic_u8string();
    return {reinterpret_cast<const char*>(utf8.data()), utf8.size()};
}

struct DecodedImage {
    std::uint32_t width = 0, height = 0;
    std::vector<std::byte> pixels;
};

// WIC decoding is shared by the two uploads; it never creates a graphics device.
inline bool decodeImage(const std::filesystem::path& image, DecodedImage& result, std::string& error) {
    std::error_code fileError;
    if (!std::filesystem::is_regular_file(image, fileError)) {
        error = "Image not found: " + pathText(image);
        return false;
    }
    const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(com) && com != RPC_E_CHANGED_MODE) {
        error = "Cannot initialize COM for the image decoder.";
        return false;
    }
    struct ApartmentScope {
        HRESULT status;
        ~ApartmentScope() { if (SUCCEEDED(status)) ::CoUninitialize(); }
    } apartment{com};
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
        error = "Windows Imaging Component is unavailable.";
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromFilename(image.c_str(), nullptr, GENERIC_READ,
        WICDecodeMetadataCacheOnDemand, &decoder))) {
        error = "Cannot decode image: " + pathText(image);
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) {
        error = "Image has no decodable frame.";
        return false;
    }
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
            nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        error = "Cannot convert the image to RGBA.";
        return false;
    }
    UINT width = 0, height = 0;
    if (FAILED(converter->GetSize(&width, &height)) || width == 0 || height == 0) {
        error = "Image has invalid dimensions.";
        return false;
    }
    if (width > 16384 || height > 16384) {
        error = "Image exceeds the maximum 2D texture dimension of 16384 pixels.";
        return false;
    }
    std::vector<std::byte> pixels(static_cast<std::size_t>(width) * height * 4u);
    if (FAILED(converter->CopyPixels(nullptr, width * 4u, static_cast<UINT>(pixels.size()),
        reinterpret_cast<BYTE*>(pixels.data())))) {
        error = "Cannot read image pixels.";
        return false;
    }
    result.width = width;
    result.height = height;
    result.pixels = std::move(pixels);
    return true;
}

} // namespace rae::platform::windows
