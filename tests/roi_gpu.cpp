#include "capture/device.h"
#include "roi/backend.h"

#include <fstream>
#include <vector>

using namespace flux::roi;

extern "C" __declspec(dllimport) bool flux_ai_open_v1(ID3D11Device*, const wchar_t*, Backend*) noexcept;

// Offline parity probe only. Feed full-resolution synthetic Y planes and
// compare the actual D3D11 -> CUDA -> CUB maps with the Python engine.
int wmain(int argc, wchar_t** argv)
{
    if (argc != 4)
        return 2;
    auto gpu = flux::create_device();
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_NV12;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(gpu.device->CreateTexture2D(&desc, nullptr, &texture)))
        return 3;
    Backend backend;
    if (!flux_ai_open_v1(gpu.device.Get(), argv[1], &backend))
        return 4;
    std::unique_ptr<void, decltype(backend.close)> worker(backend.context, backend.close);
    std::ifstream input(argv[2], std::ios::binary);
    std::ofstream output(argv[3], std::ios::binary);
    std::vector<char> nv12(width * height * 3 / 2, static_cast<char>(128));
    unsigned count = 0;
    while (input.read(nv12.data(), width * height)) {
        gpu.context->UpdateSubresource(texture.Get(), 0, nullptr, nv12.data(), width, 0);
        if (!backend.start(worker.get(), texture.Get(), 0))
            return 5;
        int status = 0;
        Timing timing{};
        Map result{};
        for (int i = 0; i < 5000 && !status; ++i) {
            status = backend.poll(worker.get(), result.data(), &timing);
            if (!status)
                Sleep(1);
        }
        if (status != 1 || timing.slot != (++count % 2))
            return 6;
        output.write(reinterpret_cast<const char*>(result.data()), result.size());
    }
    return count && input.eof() && !input.gcount() && output.flush() ? 0 : 7;
}
