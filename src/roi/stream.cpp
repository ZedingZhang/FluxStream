#include "stream.h"
#include "session/startup.h"

#include <algorithm>
#include <bit>
#include <format>
#include <string>

namespace flux::roi {
namespace {
constexpr Map plain{};

constexpr InitTrace initTrace{
    [](ID3D11Device* device, int ordinal) noexcept {
        try {
            startup::mark("cuda_mapping", std::format("{}|{}", ordinal, startup::luid(device)));
        } catch (...) {
            startup::mark("cuda_mapping", "na");
        }
    },
    [](const char* stage, HRESULT hr, ID3D11Device* device) noexcept {
        startup::failure(stage, hr, device);
    }
};

HMODULE load_plugin()
{
#if defined(FLUXSTREAM_TENSORRT)
    std::wstring exe(32768, L'\0');
    auto length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!length || length == exe.size())
        return nullptr;
    exe.resize(length);
    auto path = std::filesystem::path(exe).parent_path() / "ai" / "flux_ai.dll";
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
#else
    return nullptr;
#endif
}

Backend open_backend(HMODULE library, ID3D11Device* device, const wchar_t* plan)
{
    Backend result{};
    if (const auto init = std::bit_cast<OpenBackendV2>(GetProcAddress(library, "flux_ai_open_v2")))
        return init(device, plan, &result, &initTrace) ? result : Backend{};
    // Older plugins have no mapping diagnostics. Never retry a failed v2
    // initialization through v1.
    const auto legacy = std::bit_cast<OpenBackend>(GetProcAddress(library, "flux_ai_open_v1"));
    return legacy && legacy(device, plan, &result) ? result : Backend{};
}

// Only --ai-test changes metadata or delays a CUDA completion. The transport
// stays 1080p, so the Viewer can check continuity throughout each transition.
std::string_view inject(Frame& frame, Micros elapsed, unsigned& delay, std::string_view& bypass)
{
    if (elapsed < 1'500'000)
        return "normal";
    if (elapsed < 3'000'000) {
        delay = 250;
        return "delay";
    }
    if (elapsed < 3'600'000)
        return "recover";
    if (elapsed < 4'100'000)
        return bypass = "gpu_busy";
    if (elapsed < 4'600'000) {
        frame.w = 1280;
        frame.h = 720;
        return "resize";
    }
    if (elapsed < 5'100'000)
        return bypass = "reset";
    if (elapsed < 5'700'000) {
        ++frame.view.layout;
        return "layout";
    }
    if (elapsed < 6'300'000) {
        frame.view.luma.fill((frame.id & 1) ? 255 : 0);
        return "motion";
    }
    return "normal";
}
} // namespace

Stream::~Stream()
{
    if (loader_.joinable())
        loader_.join();
    if (backend_.context)
        backend_.close(backend_.context);
    if (library_)
        FreeLibrary(library_);
}

void Stream::open(ID3D11Device* device, const std::filesystem::path& plan,
                  const std::filesystem::path& directory, Mode mode)
{
    if (plan.empty())
        return;
    startup::mark("ai_load_start");
    mode_ = mode;
    if (!directory.empty()) {
        log_.exceptions(std::ios::failbit | std::ios::badbit);
        log_.open(directory / "ai.csv");
        log_ << "frame,capture_us,decision_us,phase,reason,source,age_us,blocks,start,completed,"
                "accepted,pending,slot,map_us,unmap_us,gpu_us,total_us,layout,revision,width,height,signature\n";
    }
    std::error_code error;
    if (!std::filesystem::is_regular_file(plan, error)) {
        failure_ = "missing";
    } else {
        try {
            loader_ = std::thread([this, device, plan] {
                try {
                    library_ = load_plugin();
                    if (library_)
                        backend_ = open_backend(library_, device, plan.c_str());
                } catch (...) {
                    // Failure to resolve the optional plugin leaves backend_ empty.
                }
                if (backend_.context)
                    startup::mark("ai_loaded");
                else {
                    startup::mark("ai_failed", library_ ? "load" : "plugin");
                    if (const auto hr = device->GetDeviceRemovedReason(); FAILED(hr))
                        startup::failure("ai_device_removed", hr, device);
                }
                loaded_ = true;
            });
        } catch (...) {
            failure_ = "plugin";
        }
    }
    if (!failure_.empty())
        startup::mark("ai_failed", failure_);
    mapped_ = failure_.empty() && mode != Mode::observe;
    monitor_ = failure_.empty();
    status_ = monitor_ ? Status::loading : Status::fallback;
}

void Stream::unsupported()
{
    failure_ = "qp_unsupported";
    startup::mark("ai_failed", failure_);
    mapped_ = false;
    monitor_ = false;
    status_ = Status::fallback;
}

std::span<const std::int8_t> Stream::select(ID3D11Texture2D* image, Frame frame)
{
    if (status_ == Status::absent)
        return {};
    std::string_view bypass;
    if (failure_.empty()) {
        if (!loaded_)
            bypass = "loading";
        else if (!backend_.context)
            failure_ = library_ ? "load" : "plugin";
    }
    Timing timing{};
    int done = policy_.pending() && failure_.empty() ? backend_.poll(backend_.context, completed_.data(), &timing) : 0;
    if (done < 0) {
        startup::mark("ai_failed", "poll");
        failure_ = "runtime";
    }
    const auto now = now_us();
    frame.revision = revision_.load();
    std::string_view phase = "live";
    unsigned delay = 0;
    if (!failure_.empty())
        bypass = failure_;
    else if (!bypass.empty())
        phase = "startup";
    else if (mode_ == Mode::test) {
        if (!first_)
            first_ = now;
        phase = inject(frame, now - first_, delay, bypass);
    }
    if (frame.revision & 1)
        bypass = "disabled";
    auto decision = policy_.step(frame, now, done > 0, bypass, mode_ == Mode::half_rate ? 2 * interval : interval);
    if (decision.accepted)
        ready_ = completed_;
    if (decision.start && !backend_.start(backend_.context, image, delay)) {
        startup::mark("ai_failed", "start");
        failure_ = "runtime";
        decision = {failure_};
    }
    if (!failure_.empty())
        monitor_ = false;
    if (mode_ == Mode::observe && decision.reason == "applied")
        decision.reason = "observed";
    const bool apply = decision.reason == "applied";
    status_ = decision.reason == "observed" ? Status::observing :
              apply ? Status::on : decision.reason == "disabled" ? Status::off :
              decision.reason == "loading" || decision.reason == "warming" ||
              decision.reason == "pending" ? Status::loading : Status::fallback;
    const Map& result = apply ? ready_ : plain;
    const auto selected = apply && (log_.is_open() || !nonempty_) ?
        std::count(result.begin(), result.end(), delta) : 0;
    if (!nonempty_ && selected) {
        nonempty_ = true;
        startup::mark("roi_nonempty", {}, now);
    }
    if (log_.is_open()) {
        log_ << std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n",
            frame.id, frame.sampled, now, phase, decision.reason, decision.source, decision.age,
            selected, int(decision.start), int(done > 0),
            int(decision.accepted), int(policy_.pending()), timing.slot, timing.map_us, timing.unmap_us,
            timing.gpu_us, timing.total_us, frame.view.layout, frame.revision, frame.w, frame.h, int(frame.view.valid));
        if (mode_ == Mode::test && (decision.accepted || !failure_.empty()))
            log_.flush();
    }
    return mapped_ ? std::span<const std::int8_t>(result) : std::span<const std::int8_t>{};
}

} // namespace flux::roi
