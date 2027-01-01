#include "startup.h"

#include <wrl/client.h>

#include <atomic>
#include <cstdio>
#include <format>
#include <fstream>
#include <mutex>
#include <set>

namespace flux::startup {
namespace {
std::mutex guard;
std::ofstream output;
bool enabled = false; // Written once, before any worker starts.
std::set<std::string, std::less<>> recorded;
std::string scenario;
std::atomic_bool armed = false;

// All callers hold guard. Flush single milestones even before the normal
// end-of-session JSON can be produced. Never write diagnostics per frame.
void emit(std::string_view event, std::string_view detail, Micros at)
{
    if (recorded.contains(event))
        return;
    recorded.emplace(event);
    output << event << ',' << at << ',' << detail << std::endl;
}
} // namespace

void open(const std::filesystem::path& directory, bool host, Micros entry)
{
    if (directory.empty())
        return;
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.open(directory / (host ? "host-startup.csv" : "viewer-startup.csv"));
    output << "event,time_us,detail\n";
    char value[48]{};
    const DWORD length = GetEnvironmentVariableA("FLUXSTREAM_RECOVERY_TEST", value, sizeof(value));
    if (length && length < sizeof(value))
        scenario.assign(value, length);
    enabled = true;
    mark("process_enter", {}, entry);
}

bool test(std::string_view name) noexcept { return enabled && scenario == name; }
void arm_device_fault() noexcept { armed = true; }
bool device_fault_ready() noexcept { return armed.load(); }

void mark(std::string_view event, std::string_view detail, Micros at) noexcept
{
    try {
        if (!enabled)
            return;
        if (!at)
            at = now_us();
        std::lock_guard lock(guard);
        emit(event, detail, at);
    } catch (...) {
        // A diagnostic I/O error must not unwind through a codec callback.
        std::fputs("RTC: startup_trace_write_failed\n", stderr);
    }
}

std::string luid(ID3D11Device* gpu)
{
    using Microsoft::WRL::ComPtr;
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc{};
    if (!gpu || FAILED(gpu->QueryInterface(IID_PPV_ARGS(&dxgi))) ||
        FAILED(dxgi->GetAdapter(&adapter)) || FAILED(adapter->GetDesc(&desc)))
        return "na";
    return std::format("0x{:08x}{:08x}", static_cast<DWORD>(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart);
}

void device(std::string_view event, ID3D11Device* gpu) noexcept
{
    try {
        if (enabled) {
            const auto at = now_us();
            mark(event, luid(gpu), at);
        }
    } catch (...) {
        std::fputs("RTC: startup_device_trace_failed\n", stderr);
    }
}

void failure(std::string_view stage, HRESULT hr, ID3D11Device* gpu) noexcept
{
    try {
        if (!enabled)
            return;
        const auto at = now_us();
        const auto removed = gpu ? std::format("0x{:08X}", static_cast<DWORD>(gpu->GetDeviceRemovedReason())) : "na";
        const auto detail = std::format("{}|0x{:08X}|{}", stage, static_cast<DWORD>(hr), removed);
        std::lock_guard lock(guard);
        // A second subsystem can fail concurrently, e.g. ROI setup and the canvas.
        const auto key = std::format("failure_{}", stage);
        if (recorded.contains("failure"))
            emit(key, detail, at);
        else {
            emit("failure", detail, at);
            recorded.emplace(key);
        }
    } catch (...) {
        std::fputs("RTC: startup_failure_trace_failed\n", stderr);
    }
}
} // namespace flux::startup
