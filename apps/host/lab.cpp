#include "lab.h"
#include "canvas.h"

#include <cstdio>
#include <format>
#include <winrt/base.h>

namespace flux {

Lab::Lab(Readback& reader, const std::filesystem::path& path, unsigned seconds,
         std::uint32_t seed, unsigned resizeCount)
    : duration(seconds * 1'000'000LL), seed(seed), targetResizes(resizeCount), directory(path), readback(reader)
{
    std::filesystem::create_directories(directory);
    frames.exceptions(std::ios::badbit | std::ios::failbit);
    frames.open(directory / "frames.csv");
    frames << "frame,epoch,width,height,source_us,wgc_us,received_us,present_us\n";
}

void Lab::exercise(HWND source, HWND preview, Micros elapsed)
{
    // Two sizes with different aspect ratios. Give each epoch an interval of its own.
    if (resizes < targetResizes && elapsed * 12 * targetResizes >= duration * 10 * (resizes + 1)) {
        const bool narrow = (++resizes % 2) != 0;
        winrt::check_bool(SetWindowPos(source, nullptr, 0, 0, narrow ? 960 : 1280, 720,
                                     SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
        if (resizes == 4 || resizes == 6) {
            // Exercise the same bounds handler without changing the user's display settings.
            const UINT target = resizes == 4 ? 144 : 96;
            RECT bounds{}, client{};
            winrt::check_bool(GetWindowRect(preview, &bounds));
            winrt::check_bool(GetClientRect(preview, &client));
            bounds.right += MulDiv(800, target, 96) - client.right;
            bounds.bottom += MulDiv(450, target, 96) - client.bottom;
            SendMessageW(preview, WM_DPICHANGED, MAKEWPARAM(target, target), reinterpret_cast<LPARAM>(&bounds));
        }
    }
    if (!overlapping && elapsed >= duration / 6) {
        RECT rect{};
        winrt::check_bool(GetWindowRect(source, &rect));
        winrt::check_bool(SetWindowPos(preview, HWND_TOP, rect.left + 40, rect.top + 48, 0, 0,
                                     SWP_NOSIZE | SWP_NOACTIVATE));
        overlapping = true;
    }
    if (!minimized && !restoredAfter && elapsed >= duration * 11 / 12) {
        ShowWindow(source, SW_SHOWMINNOACTIVE);
        minimized = IsIconic(source);
        if (!minimized)
            throw std::runtime_error("Source did not minimize");
    }
    if (minimized && elapsed >= duration * 11 / 12 + 450'000) {
        ShowWindow(source, SW_SHOWNOACTIVATE);
        if (!IsIconic(source)) {
            minimized = false;
            restoredAfter = now_us();
            SetWindowPos(preview, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
    dpi = GetDpiForWindow(source);
}

void Lab::mark_drawn(std::uint32_t frame)
{
    stamps[frame % stamps.size()] = {frame, now_us()};
}

bool Lab::accept(ID3D11Texture2D* image, const std::optional<Marker>& result,
                 std::uint8_t epoch, std::uint32_t lastDrawn)
{
    if (!result) {
        ++crcErrors;
        std::fprintf(stderr, "Invalid marker after frame %u, latest draw %u, epoch %u\n",
                     current.frame, lastDrawn, static_cast<unsigned>(epoch));
        if (crcErrors == 1) {
            Microsoft::WRL::ComPtr<IDXGISurface> badFrame;
            winrt::check_hresult(image->QueryInterface(IID_PPV_ARGS(&badFrame)));
            readback.save_preview(badFrame.Get(), directory / "invalid-marker.png");
        }
        return false;
    }
    if (result->epoch != epoch || result->frame > lastDrawn) {
        ++mismatches;
        return false;
    }
    if (result->frame <= current.frame)
        return false;
    const auto& stamp = stamps[result->frame % stamps.size()];
    if (stamp.frame != result->frame)
        throw std::runtime_error("Captured frame has no matching source timestamp");
    if (stamp.submitted < restoredAfter) {
        ++mismatches;
        return false;
    }
    current = *result;
    return true;
}

void Lab::snapshot(IDXGISurface* preview)
{
    // Use the actual preview back buffer, before Present, never a desktop screenshot.
    if (count == 5 || (overlapping && !overlapFrames)) {
        const bool first = count == 5;
        readback.save_preview(preview, directory / (first ? L"preview.png" : L"overlap.png"));
        std::ofstream text;
        text.exceptions(std::ios::badbit | std::ios::failbit);
        text.open(directory / (first ? "source.txt" : "overlap.txt"));
        text << winrt::to_string(canvas_source_text(current.frame, current.epoch, seed));
    }
    if (current.epoch != capturedLayout && current.epoch >= 4 && current.epoch <= 7) {
        const auto name = std::format("layout-{}-{}.png", current.epoch < 6 ? 144 : 96,
                                      current.epoch % 2 ? "narrow" : "wide");
        readback.save_preview(preview, directory / name);
        capturedLayout = current.epoch;
    }
}

void Lab::record(UINT width, UINT height, std::uint8_t epoch, Micros wgc, Micros received, Micros submitted)
{
    // SystemRelativeTime can be ahead of delivery. Pair the two actual Presents by pixel ID.
    const auto& stamp = stamps[current.frame % stamps.size()];
    if (current.epoch != epoch || stamp.submitted < restoredAfter)
        ++stale;
    if (overlapping)
        ++overlapFrames;
    if (!restores && restoredAfter && stamp.submitted >= restoredAfter)
        ++restores;
    frames << std::format("{},{},{},{},{},{},{},{}\n", current.frame, static_cast<unsigned>(current.epoch),
                          width, height, stamp.submitted, wgc, received, submitted);
    ++count;
}

bool Lab::finish(Micros elapsed)
{
    frames.close();
    std::ofstream summary;
    summary.exceptions(std::ios::badbit | std::ios::failbit);
    summary.open(directory / "summary.json");
    summary << std::format(
        "{{\"frames\":{},\"resizes\":{},\"restores\":{},\"stale_presented\":{},"
        "\"crc_errors\":{},\"elapsed_ms\":{},\"overlap_frames\":{},\"seed\":{},"
        "\"rejected_layout_frames\":{},\"dpi\":{},\"transition_blanks\":{},\"restored_us\":{}}}\n",
        count, resizes, restores, stale, crcErrors, elapsed / 1000, overlapFrames, seed, mismatches, dpi,
        transitionBlanks, restoredAfter);
    summary.close();
    return count > 0 && resizes == targetResizes && restores == 1 && stale == 0 && crcErrors == 0 && overlapFrames > 0;
}

} // namespace flux
