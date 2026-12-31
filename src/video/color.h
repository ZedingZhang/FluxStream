#pragma once

#include "capture/device.h"
#include <d3d11_1.h>

namespace flux {

// Use on the immediate-context owner thread. The returned NV12 surface belongs
// to the converter. Copy it into an encoder slot before converting another frame.
class ColorConverter {
public:
    ColorConverter(const Device& gpu, unsigned width, unsigned height, unsigned fps = 30);
    ColorConverter(const ColorConverter&) = delete;
    ColorConverter& operator=(const ColorConverter&) = delete;
    ID3D11Texture2D* convert(ID3D11Texture2D* bgra);

private:
    const unsigned width_, height_;
    const DWORD owner_ = GetCurrentThreadId();
    UINT frame_ = 0;
    Microsoft::WRL::ComPtr<ID3D11VideoDevice> video_;
    Microsoft::WRL::ComPtr<ID3D11VideoContext1> context_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator> formats_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessor> processor_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> input_, output_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView> inputView_;
    Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView> outputView_;
};

} // namespace flux
