#pragma once

#include "backend.h"
#include "load.h"

#include <windows.h>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <span>
#include <thread>

namespace flux::roi {

// Until publication the loader is the sole owner. A rejected model must
// release its registered textures and worker before the loader returns.
struct LoadedModel {
    LoadedModel() = default;
    LoadedModel(const LoadedModel&) = delete;
    LoadedModel& operator=(const LoadedModel&) = delete;
    ~LoadedModel() { reset(); }

    bool publish(LoadGate& gate, bool healthy, Micros finish);
    void reset() noexcept;

    HMODULE library = nullptr;
    Backend backend;
};

class Stream {
public:
    Stream() = default;
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    ~Stream();

    void configure(const std::filesystem::path& plan, const std::filesystem::path& directory, Mode mode);
    void prepare_loader(ID3D11Device* device, const std::filesystem::path& plan);
    // The producer can cancel only before handing its first texture to WebRTC.
    void cancel_before_video();
    void video_started();
    // Stop the producer and drain codec callbacks before inspecting or closing.
    void close();
    bool pending() const { return policy_.pending() || loading_.load(); }
    bool selected() const { return active_; }
    std::string_view failure() const { return failure_; }
    bool qp_map_enabled() const { return mapped_; }
    bool sampling() const { return monitor_ && gate_.ready() && !(revision_.load() & 1); }
    void unsupported();
    Status status() const { return status_.load(); }
    void toggle() { ++revision_; }
    void invalidate() { revision_ += 2; }

    // Called only by WebRTC's codec queue. Returned storage lasts until the
    // next call. NVENC copies it into its own per-picture slot on submit.
    std::span<const std::int8_t> select(ID3D11Texture2D* image, Frame frame);

private:
    void load(ID3D11Device* device, const std::filesystem::path& plan);

    std::thread loader_;
    LoadGate gate_;
    std::atomic_bool monitor_{false}, loading_{false};
    LoadedModel model_;
    // Written only by the loader, read by the codec after a failed publication.
    std::string_view loadFailure_ = "plugin";
    Policy policy_;
    Map completed_{}, ready_{};
    std::atomic<Status> status_{Status::absent};
    std::atomic_uint revision_{};
    std::string_view failure_;
    bool mapped_ = false, nonempty_ = false, active_ = false;
    Mode mode_ = Mode::apply;
    Micros first_ = 0;
    std::ofstream log_;
};

} // namespace flux::roi
