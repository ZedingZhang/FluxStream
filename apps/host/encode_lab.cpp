#include "encode_lab.h"
#include "canvas.h"
#include "video/annex_b.h"

#include <format>
#include <stdexcept>
#include <winrt/base.h>

namespace flux {
using Microsoft::WRL::ComPtr;
using Path = std::filesystem::path;

ComPtr<ID3D11Texture2D> bgra_surface(const Device& gpu, UINT width, UINT height)
{
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> texture;
    winrt::check_hresult(gpu.device->CreateTexture2D(&desc, nullptr, &texture));
    return texture;
}

EncodedStream::EncodedStream(const Device& gpu, const Path& base, EncoderConfig config, DXGI_FORMAT source)
    : base_(base), config_(config), reads_(gpu.reads), initial_(*reads_), encoder_(gpu, config)
{
    if (!config.bgra && source == DXGI_FORMAT_B8G8R8A8_UNORM)
        converter_.emplace(gpu, config.width, config.height);
    stream_.exceptions(std::ios::badbit | std::ios::failbit);
    timing_.exceptions(std::ios::badbit | std::ios::failbit);
    stream_.open(Path(base_).replace_extension(".h264"), std::ios::binary);
    timing_.open(Path(base_).replace_extension(".csv"));
    timing_ << "frame,slot,requested,idr,average_qp,bytes,received_us,conversion_us,copy_us,submit_us,ready_us,output_us\n";
}

void EncodedStream::write(const AccessUnit& unit)
{
    if (stamps_.empty() || unit.frame != stamps_.front().frame)
        throw std::runtime_error("Out-of-order NVENC access unit");
    const auto stamp = stamps_.front();
    if ((stamp.keyframe && !unit.idr) || !nal_types(unit.bytes).complete(unit.idr))
        throw std::runtime_error("Invalid Annex B access unit or missing SPS/PPS on IDR");
    stream_.write(reinterpret_cast<const char*>(unit.bytes.data()), unit.bytes.size());
    timing_ << std::format("{},{},{},{},{},{},{},{},{},{},{},{}\n",
        unit.frame, unit.slot, int(stamp.keyframe), int(unit.idr), unit.average_qp, unit.bytes.size(),
        stamp.received, stamp.conversion, unit.copy_us, unit.submit_us, unit.ready_us, unit.output_us);
    bytes_ += unit.bytes.size();
    ++emitted_;
    idrs_ += unit.idr;
    stamps_.pop_front();
}

void EncodedStream::poll()
{
    while (auto unit = encoder_.receive(false))
        write(*unit);
}

void EncodedStream::send(ID3D11Texture2D* image, std::uint64_t frame, Micros received, bool keyframe,
                         std::span<const std::int8_t> qp)
{
    // Deterministic replay may block. The live caller checks has_space first.
    if (!has_space())
        write(encoder_.receive(true).value());
    const auto start = now_us();
    auto input = converter_ ? converter_->convert(image) : image;
    encoder_.submit(input, frame, keyframe, qp);
    stamps_.push_back({frame, received, start, keyframe});
    ++submitted_;
    if (!config_.async)
        write(encoder_.receive(true).value());
}

void EncodedStream::finish(unsigned overwritten, Micros elapsed)
{
    encoder_.finish();
    while (auto unit = encoder_.receive(true))
        write(*unit);
    if (!submitted_ || !stamps_.empty() || submitted_ != emitted_ || !idrs_)
        throw std::runtime_error("NVENC output incomplete after EOS");
    stream_.close();
    timing_.close();
    std::ofstream summary;
    summary.exceptions(std::ios::badbit | std::ios::failbit);
    summary.open(Path(base_).replace_extension(".json"));
    const auto reads = reads_->since(initial_);
    summary << std::format(
        "{{\"encoder\":{},\"submitted\":{},\"emitted\":{},\"bytes\":{},\"idrs\":{},"
        "\"overwritten\":{},\"marker_reads\":{},\"marker_bytes\":{},"
        "\"cpu_frame_readbacks\":{},\"cpu_frame_bytes\":{},\"elapsed_us\":{}}}\n",
        encoder_.capabilities_json(), submitted_, emitted_, bytes_, idrs_, overwritten,
        reads.markers, reads.markerBytes, reads.frames, reads.frameBytes, elapsed);
    summary.close();
}

void offline_probes(const Device& gpu, const Path& directory, unsigned seed)
{
    auto image = bgra_surface(gpu, 1280, 720);
    ComPtr<IDXGISurface> surface;
    winrt::check_hresult(image.As(&surface));
    Canvas canvas;
    for (bool direct : {false, true}) {
        EncodedStream stream(gpu, directory / (direct ? "direct" : "serial"),
                             {1280, 720, 2'000'000, 30, false, false, direct});
        for (unsigned frame = 1; frame <= 30; ++frame) {
            canvas.render(surface.Get(), frame, 0, seed);
            stream.send(image.Get(), frame, now_us(), frame == 1 || frame == 16);
        }
        stream.finish();
    }

    // Withhold polling so four slots stay occupied. Only the newest of eight
    // additional candidates should survive the drain.
    LiveProbe burst(gpu, directory / "burst", seed);
    for (unsigned frame = 1; frame <= 12; ++frame) {
        canvas.render(surface.Get(), frame, 0, seed);
        burst.offer(image.Get(), frame, now_us());
    }
    burst.finish(0);
}

LiveProbe::LiveProbe(const Device& gpu, const Path& base, unsigned seed)
    : seed(seed), gpu_(gpu), stream_(gpu, base, {1280, 720}),
      pending_(bgra_surface(gpu, 1280, 720)) {}

void LiveProbe::send_latest(ID3D11Texture2D* image)
{
    const auto n = stream_.submitted();
    stream_.send(image, last_, received_, n == 0 || n == 45);
    waiting_ = false;
}

void LiveProbe::offer(ID3D11Texture2D* bgra, std::uint32_t frame, Micros received)
{
    if (frame <= last_)
        return;
    last_ = frame;
    received_ = received;
    if (waiting_)
        ++overwritten_;
    if (stream_.has_space()) {
        send_latest(bgra);
    } else {
        // WGC reuses its texture on the next acquire. Keep at most one owned candidate.
        gpu_.context->CopyResource(pending_.Get(), bgra);
        waiting_ = true;
    }
}

void LiveProbe::poll()
{
    stream_.poll();
    if (waiting_ && stream_.has_space())
        send_latest(pending_.Get());
}

void LiveProbe::finish(Micros elapsed)
{
    if (waiting_)
        send_latest(pending_.Get());
    stream_.finish(overwritten_, elapsed);
}

} // namespace flux
