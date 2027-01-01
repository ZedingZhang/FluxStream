#pragma once

#include "video/color.h"
#include "video/nvenc.h"
#include <deque>
#include <filesystem>
#include <fstream>
#include <string_view>

namespace flux {

Microsoft::WRL::ComPtr<ID3D11Texture2D> bgra_surface(const Device& gpu, UINT width, UINT height);

// One raw Annex B file and one timing row per emitted access unit.
class EncodedStream {
public:
    EncodedStream(const Device& gpu, const std::filesystem::path& base, EncoderConfig config,
                  DXGI_FORMAT source = DXGI_FORMAT_B8G8R8A8_UNORM);
    bool has_space() const { return encoder_.can_submit(); }
    void send(ID3D11Texture2D* image, std::uint64_t frame, Micros received, bool keyframe,
              std::span<const std::int8_t> qp = {});
    void poll();
    void finish(unsigned overwritten = 0, Micros elapsed = 0);
    unsigned submitted() const { return submitted_; }

private:
    struct Stamp {
        std::uint64_t frame;
        Micros received, conversion;
        bool keyframe;
    };
    void write(const AccessUnit& unit);

    const std::filesystem::path base_;
    const EncoderConfig config_;
    std::shared_ptr<ReadTotals> reads_;
    ReadTotals initial_;
    std::optional<ColorConverter> converter_;
    NvEncoder encoder_;
    std::ofstream stream_, timing_;
    std::deque<Stamp> stamps_;
    unsigned submitted_ = 0, emitted_ = 0, idrs_ = 0;
    std::uint64_t bytes_ = 0;
};

void offline_probes(const Device& gpu, const std::filesystem::path& directory, unsigned seed);

class LiveProbe {
public:
    LiveProbe(const Device& gpu, const std::filesystem::path& base, unsigned seed);
    void offer(ID3D11Texture2D* bgra, std::uint32_t frame, Micros received);
    void poll();
    void finish(Micros elapsed);
    const unsigned seed;
private:
    void send_latest(ID3D11Texture2D* image);
    Device gpu_;
    EncodedStream stream_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> pending_;
    bool waiting_ = false;
    unsigned overwritten_ = 0;
    std::uint32_t last_ = 0;
    Micros received_ = 0;
};

void qp_check(const Device& gpu, const std::filesystem::path& directory, unsigned seed);
void quality_encode(const std::filesystem::path& directory, std::wstring_view mode, unsigned bitrate,
                    unsigned frames, unsigned fps, unsigned height);

} // namespace flux
