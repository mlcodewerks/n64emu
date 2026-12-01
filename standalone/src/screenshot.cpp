#include "screenshot.h"
#include <memory>
#include <wincodec.h>

void write_screenshot(const fs::path &path, BYTE *pixels, unsigned width, unsigned height, unsigned stride) {
    const auto extension = path.extension().wstring();
    const GUID *container;
    if (extension.empty() || _wcsicmp(extension.c_str(), L".bmp") == 0)
        container = &GUID_ContainerFormatBmp;
    else if (_wcsicmp(extension.c_str(), L".png") == 0)
        container = &GUID_ContainerFormatPng;
    else if (_wcsicmp(extension.c_str(), L".jpg") == 0 || _wcsicmp(extension.c_str(), L".jpeg") == 0)
        container = &GUID_ContainerFormatJpeg;
    else
        throw std::runtime_error("Screenshot filenames must use .png, .jpg, .jpeg or .bmp");
    if (uint64_t(stride) * height > std::numeric_limits<UINT>::max())
        throw std::runtime_error("Screenshot exceeds the Windows Imaging Component size limit");

    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(factory.GetAddressOf())), "Create WIC imaging factory");
    ComPtr<IWICBitmap> bitmap;
    check(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGR, stride,
                                         stride * height, pixels, bitmap.GetAddressOf()), "Create WIC screenshot bitmap");
    ComPtr<IStream> stream;
    check(CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf()), "Create screenshot stream");
    ComPtr<IWICBitmapEncoder> encoder;
    check(factory->CreateEncoder(*container, nullptr, encoder.GetAddressOf()), "Create WIC screenshot encoder");
    check(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache), "Initialize WIC screenshot encoder");
    ComPtr<IWICBitmapFrameEncode> frame;
    check(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr), "Create WIC screenshot frame");
    check(frame->Initialize(nullptr), "Initialize WIC screenshot frame");
    auto format = container == &GUID_ContainerFormatBmp ? GUID_WICPixelFormat32bppBGR : GUID_WICPixelFormat24bppBGR;
    check(frame->SetPixelFormat(&format), "Set WIC screenshot pixel format");
    ComPtr<IWICBitmapSource> source;
    check(WICConvertBitmapSource(format, bitmap.Get(), source.GetAddressOf()), "Convert WIC screenshot pixels");
    check(frame->WriteSource(source.Get(), nullptr), "Encode WIC screenshot");
    check(frame->Commit(), "Commit WIC screenshot frame");
    check(encoder->Commit(), "Commit WIC screenshot");

    STATSTG info{};
    check(stream->Stat(&info, STATFLAG_NONAME), "Get encoded screenshot size");
    HGLOBAL memory = nullptr;
    check(GetHGlobalFromStream(stream.Get(), &memory), "Get encoded screenshot data");
    const auto unlock = [memory](void *) { GlobalUnlock(memory); };
    std::unique_ptr<void, decltype(unlock)> data(GlobalLock(memory), unlock);
    if (!data) throw std::runtime_error("Cannot read encoded screenshot data");
    write_file(path, data.get(), static_cast<size_t>(info.cbSize.QuadPart));
}
