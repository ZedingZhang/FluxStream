#pragma once

#include "backend.h"

#include <windows.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <span>
#include <thread>

namespace flux::roi {

class Stream {
public:
    Stream() = default;
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    ~Stream();

    void open(ID3D11Device* device, const std::filesystem::path& plan,
              const std::filesystem::path& directory, Mode mode);
    bool qp_map_enabled() const { return mapped_; }
    bool sampling() const { return monitor_ && !(revision_.load() & 1); }
    void unsupported();
    Status status() const { return status_.load(); }
    void toggle() { ++revision_; }
    void invalidate() { revision_ += 2; }

    // Called only by WebRTC's codec queue. Returned storage lasts until the
    // next call. NVENC copies it into its own per-picture slot on submit.
    std::span<const std::int8_t> select(ID3D11Texture2D* image, Frame frame);

private:
    // The session can send plain frames while the local DLL and engine warm up.
    std::thread loader_;
    std::atomic_bool loaded_{false}, monitor_{false};
    HMODULE library_ = nullptr;
    Backend backend_;
    Policy policy_;
    Map completed_{}, ready_{};
    std::atomic<Status> status_{Status::absent};
    std::atomic_uint revision_{};
    std::string_view failure_;
    bool mapped_ = false, nonempty_ = false;
    Mode mode_ = Mode::apply;
    Micros first_ = 0;
    std::ofstream log_;
};

} // namespace flux::roi
