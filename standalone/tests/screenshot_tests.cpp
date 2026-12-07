#include "screenshot.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <wincodec.h>

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    try {
        check(initialized, "Initialize WIC test COM");
        ComPtr<IWICImagingFactory> factory;
        check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                               IID_PPV_ARGS(factory.GetAddressOf())), "Create WIC test factory");
        constexpr unsigned width = 32, height = 32, stride = width * 4 + 4;
        constexpr BYTE colors[][4] = {
            {24, 56, 210, 0}, {54, 190, 54, 255}, {191, 48, 73, 128}, {99, 122, 138, 15},
        };
        std::array<BYTE, stride * height> pixels{};
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x)
                std::memcpy(pixels.data() + y * stride + x * 4, colors[2 * (y / 16) + x / 16], 4);
        const struct { const wchar_t *extension; const GUID &container; } codecs[] = {
            {L".png", GUID_ContainerFormatPng}, {L".bmp", GUID_ContainerFormatBmp},
            {L".jpg", GUID_ContainerFormatJpeg}, {L".JPEG", GUID_ContainerFormatJpeg},
        };
        for (const auto &codec : codecs) {
            auto path = fs::u8path(argv[1]);
            path += codec.extension;
            write_screenshot(path, pixels.data(), width, height, stride);
            ComPtr<IWICBitmapDecoder> decoder;
            check(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                WICDecodeMetadataCacheOnLoad, decoder.GetAddressOf()), "Decode screenshot");
            GUID format{};
            check(decoder->GetContainerFormat(&format), "Read screenshot format");
            if (format != codec.container)
                throw std::runtime_error("Screenshot format did not match the extension");
            ComPtr<IWICBitmapFrameDecode> frame;
            check(decoder->GetFrame(0, frame.GetAddressOf()), "Read screenshot frame");
            UINT w = 0, h = 0;
            check(frame->GetSize(&w, &h), "Read screenshot dimensions");
            if (w != width || h != height) throw std::runtime_error("Screenshot dimensions changed");
            ComPtr<IWICBitmapSource> converted;
            check(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), converted.GetAddressOf()),
                  "Convert decoded screenshot pixels");
            std::array<BYTE, width * height * 4> actual{};
            check(converted->CopyPixels(nullptr, width * 4, actual.size(), actual.data()), "Read screenshot pixels");
            const bool jpeg = format == GUID_ContainerFormatJpeg;
            for (unsigned y = 0; y < height; ++y) {
                for (unsigned x = 0; x < width; ++x) {
                    // Sample JPEG in the center of each color block, clear of subsampled edges.
                    if (jpeg && (x % 16 != 8 || y % 16 != 8)) continue;
                    for (unsigned channel = 0; channel < 4; ++channel) {
                        const int expected = channel == 3 ? 255 : pixels[y * stride + x * 4 + channel];
                        const int tolerance = jpeg && channel < 3 ? 6 : 0;
                        if (std::abs(actual[(y * width + x) * 4 + channel] - expected) > tolerance)
                            throw std::runtime_error("Screenshot changed the pixel order, colors or opacity");
                    }
                }
            }
        }
    } catch (const std::exception &e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        if (SUCCEEDED(initialized)) CoUninitialize();
        return 1;
    }
    CoUninitialize();
    return 0;
}
