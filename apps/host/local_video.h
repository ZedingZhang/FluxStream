#pragma once

#include "session/pipe.h"
#include "video/color.h"
#include "video/nvenc.h"
#include <filesystem>
#include <fstream>

namespace flux {

class LocalVideo {
public:
    LocalVideo(const Device& gpu, std::wstring_view name, unsigned height,
               std::filesystem::path directory, unsigned seed, unsigned fps);
    void capture(ID3D11Texture2D* texture, std::uint32_t content, Micros source, Micros wgc, Micros received);
    void poll();
    Micros poll_interval() const { return pending_.frame ? 1000 : 10'000; }
    bool pause_source(bool interactivePause);
    void finish();

    const unsigned width, height, seed, fps;

private:
    void send(AccessUnit unit);
    void detach();

    const Device gpu_;
    const std::filesystem::path directory_;
    Pipe pipe_;
    ColorConverter color_;
    NvEncoder encoder_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> retained_;
    Message latest_{}, pending_{};
    Micros latestWgc_ = 0, pendingWgc_ = 0;
    std::uint64_t session_ = 0, sequence_ = 0;
    std::uint32_t lastSent_ = 0;
    bool ready_ = false, dirty_ = false, forceIdr_ = false, frozen_ = false;
    unsigned sent_ = 0, connections_ = 0, overwritten_ = 0;
    std::ofstream log_;
};

} // namespace flux
