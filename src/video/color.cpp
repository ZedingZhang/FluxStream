#include "color.h"
#include "session/startup.h"

#include <stdexcept>
#include <utility>
#include <winrt/base.h>

namespace flux {
using Microsoft::WRL::ComPtr;
using winrt::check_hresult;

namespace {
constexpr auto inputFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
constexpr auto inputSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
constexpr auto outputFormat = DXGI_FORMAT_NV12;
constexpr auto outputSpace = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

ColorConverter::ColorConverter(const Device& gpu, unsigned width, unsigned height, unsigned fps)
    try : width_(width), height_(height)
{
    if (!fps || !width || !height || (width | height) % 2)
        throw std::invalid_argument("NV12 requires positive, even dimensions");
    if (!gpu.device || !gpu.context)
        throw std::invalid_argument("Video conversion requires a D3D11 device and context");
    check_hresult(gpu.device.As(&video_));
    check_hresult(gpu.context.As(&context_));
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    content.InputFrameRate = content.OutputFrameRate = {fps, 1};
    content.InputWidth = content.OutputWidth = width;
    content.InputHeight = content.OutputHeight = height;
    content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    check_hresult(video_->CreateVideoProcessorEnumerator(&content, &formats_));
    ComPtr<ID3D11VideoProcessorEnumerator1> conversions;
    check_hresult(formats_.As(&conversions));
    BOOL supported = FALSE;
    check_hresult(conversions->CheckVideoProcessorFormatConversion(
        inputFormat, inputSpace, outputFormat, outputSpace, &supported));
    if (!supported)
        throw std::runtime_error("D3D11 video processor cannot convert BGRA to BT.709 limited NV12");

    check_hresult(video_->CreateVideoProcessor(formats_.Get(), 0, &processor_));
    context_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
    context_->VideoProcessorSetStreamFrameFormat(processor_.Get(), 0, content.InputFrameFormat);
    context_->VideoProcessorSetStreamColorSpace1(processor_.Get(), 0, inputSpace);
    context_->VideoProcessorSetOutputColorSpace1(processor_.Get(), outputSpace);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = outputFormat;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &output_));
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
    view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    check_hresult(video_->CreateVideoProcessorOutputView(output_.Get(), formats_.Get(), &view, &outputView_));
} catch (const winrt::hresult_error& error) {
    startup::failure("color_converter_init", error.code(), gpu.device.Get());
    throw;
}

ID3D11Texture2D* ColorConverter::convert(ID3D11Texture2D* bgra)
{
    if (GetCurrentThreadId() != owner_)
        throw std::logic_error("Video conversion requires the D3D11 owner thread");
    if (!bgra)
        throw std::invalid_argument("Missing BGRA input");
    if (bgra != input_.Get()) {
        D3D11_TEXTURE2D_DESC desc{};
        bgra->GetDesc(&desc);
        if (desc.Width != width_ || desc.Height != height_ || desc.Format != inputFormat ||
            desc.SampleDesc.Count != 1 || desc.Usage != D3D11_USAGE_DEFAULT || desc.ArraySize != 1)
            throw std::invalid_argument("Expected a matching single-sample BGRA8 texture");
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> next;
        check_hresult(video_->CreateVideoProcessorInputView(bgra, formats_.Get(), &view, &next));
        inputView_ = std::move(next);
        input_ = bgra;
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.InputFrameOrField = frame_;
    stream.pInputSurface = inputView_.Get();
    check_hresult(context_->VideoProcessorBlt(processor_.Get(), outputView_.Get(), frame_, 1, &stream));
    ++frame_;
    return output_.Get();
}

} // namespace flux
