#include <cstdio>

#ifdef _WIN32
#include "session/pipe.h"
#include "rtc_session.h"
#include "session/timeline.h"
#include "session/wakeup.h"
#include "video/decoder.h"
#include "video/display.h"
#include "video/readback.h"

#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string_view>
#include <winrt/base.h>

namespace flux {
namespace {
using Path = std::filesystem::path;

bool redraw = false;
bool requestIdr = false;

LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM key, LPARAM data)
{
    switch (message) {
    case WM_CLOSE:
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:
        if (key == VK_ESCAPE)
            PostQuitMessage(0);
        if (key == 'R' && !(data & (1L << 30)))
            requestIdr = true;
        return 0;
    case WM_SIZE:
        redraw = true;
        return 0;
    case WM_DPICHANGED: {
        const auto bounds = reinterpret_cast<const RECT*>(data);
        SetWindowPos(window, nullptr, bounds->left, bounds->top,
                     bounds->right - bounds->left, bounds->bottom - bounds->top,
                     SWP_NOACTIVATE | SWP_NOZORDER);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(window, message, key, data);
}

bool pump()
{
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT)
            return false;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return true;
}

struct Window {
    HWND hwnd;
    Window()
    {
        WNDCLASSW wc{};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = procedure;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"FluxStreamViewer";
        winrt::check_bool(RegisterClassW(&wc));
        RECT area{};
        winrt::check_bool(SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0));
        RECT box{0, 0, 960, 540};
        winrt::check_bool(AdjustWindowRect(&box, WS_OVERLAPPEDWINDOW, FALSE));
        const LONG w = box.right - box.left, h = box.bottom - box.top;
        hwnd = CreateWindowExW(0, wc.lpszClassName, L"FluxStream | Viewer · Connecting",
                               WS_OVERLAPPEDWINDOW, std::max(area.left, area.right - w - 32),
                               std::max(area.top, area.bottom - h - 32), w, h,
                               nullptr, nullptr, wc.hInstance, nullptr);
        if (!hwnd)
            winrt::throw_last_error();
    }
    ~Window() { DestroyWindow(hwnd); }
};

class Viewer {
public:
    Viewer(const Device& gpu, std::wstring_view name, Path dir, unsigned index, bool snapshot, unsigned fps)
        : gpu_(gpu), pipe_(name, false), preview_(gpu, window_.hwnd, true), readback_(gpu),
          directory_(std::move(dir)), index_(index), fps_(fps), snapshot_(snapshot)
    {
        if (!directory_.empty()) {
            log_.exceptions(std::ios::badbit | std::ios::failbit);
            log_.open(directory_ / "viewer.csv", index ? std::ios::app : std::ios::trunc);
            if (!index)
                log_ << "viewer,pid,session,frame,content,epoch,idr,replay,width,height,source_us,capture_us,"
                        "media_us,received_us,decoded_us,converted_us,present_us,returned_us,age_us,"
                        "slice,array_size,pixel_frame,pixel_epoch,request_us\n";
        }
    }

    int run()
    {
        const auto start = now_us();
        while (!pipe_.connected()) {
            if (!pump())
                return 2;
            if (now_us() - start > 8'000'000)
                throw std::runtime_error("No local Host on this session name");
            MsgWaitForMultipleObjectsEx(0, nullptr, 20, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        request();
        while (pump()) {
            if (requestIdr) {
                requestIdr = false;
                request();
            }
            if (waitingSince_ && now_us() - waitingSince_ > 5'000'000)
                throw std::runtime_error("No IDR received within five seconds");
            // Decode reference pictures in order, present only the latest ready one.
            for (int n = 0; n < 8 && (presented_ || !pending_) && pipe_.readable(); ++n) {
                auto m = pipe_.receive();
                if (m.kind == Kind::stop) {
                    // The final video and stop can be readable in the same poll.
                    // Allow the final image to reach the swap chain before ACK.
                    try_present(100);
                    pipe_.send(m);
                    return finish();
                }
                accept(std::move(m));
            }
            try_present(0);
            wake_.wait(received_ && now_us() - received_ > 200'000 ? 8'000 : 1'000);
        }
        return finish();
    }

private:
    void request()
    {
        Message message{};
        message.kind = Kind::keyframe;
        waitingSince_ = now_us();
        pipe_.send(message);
        ++requests_;
    }

    void accept(Message m)
    {
        const auto arrival = now_us();
        validate_timeline(m, arrival);
        if (session_ && (session_ != m.session || m.media_us <= current_.media_us ||
            m.frame <= current_.frame || m.epoch != current_.epoch || m.width != current_.width ||
            m.height != current_.height || m.content < current_.content))
            throw ProtocolError("Unexpected session, dimensions or frame order");
        if (!m.idr && (waitingSince_ || m.frame != current_.frame + 1)) {
            if (!waitingSince_)
                request();
            return;
        }

        if (!decoder_) {
            decoder_.emplace(gpu_, m.width, m.height, fps_);
            const auto title = std::format(L"FluxStream | Viewer   ·   {} × {}   ·   {} fps   ·   D3D11VA   ·   R: IDR   Esc: Exit",
                                           m.width, m.height, fps_);
            SetWindowTextW(window_.hwnd, title.c_str());
        }
        image_ = decoder_->decode(m.payload, m.media_us, m.idr);
        converted_ = now_us();
        ++decoded_;
        requested_ = waitingSince_;
        waitingSince_ = 0;
        if (pending_)
            ++replaced_;
        session_ = m.session;
        received_ = arrival;
        current_ = std::move(m);
        pending_ = true;
    }

    void try_present(DWORD timeout)
    {
        if ((!pending_ && !redraw) || !image_ || IsIconic(window_.hwnd))
            return;
        const auto state = WaitForSingleObject(preview_.ready(), timeout);
        if (state == WAIT_FAILED)
            winrt::throw_last_error();
        if (state != WAIT_OBJECT_0)
            return;
        const auto& m = current_;
        std::optional<Marker> pixel;
        if (pending_ && log_.is_open()) {
            pixel = readback_.marker(image_).value;
            if (!pixel || pixel->frame != m.content || pixel->epoch != m.epoch)
                throw std::runtime_error(std::format("Decoded marker mismatch at frame {} (expected {}, got {})",
                    m.frame, m.content, pixel ? pixel->frame : 0));
        }
        preview_.draw(image_);
        if (snapshot_ && pending_ && presented_ == 9)
            readback_.save_preview(preview_.surface(), directory_ / "viewer.png");
        const auto before = now_us();
        preview_.present();
        const auto after = now_us();
        if (!presented_)
            ShowWindow(window_.hwnd, SW_SHOWNOACTIVATE);
        redraw = false;
        if (!pending_)
            return;
        pending_ = false;
        ++presented_;
        if (log_.is_open()) {
            log_ << std::format("{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n",
                index_, GetCurrentProcessId(), session_, m.frame, m.content, m.epoch, int(m.idr),
                int(m.replay), m.width, m.height, m.source_us, m.capture_us, m.media_us,
                received_, decoder_->decoded_us(), converted_, before, after, before - m.source_us,
                decoder_->slice(), decoder_->array_size(), pixel->frame, unsigned(pixel->epoch), requested_);
            if (presented_ == 1) {
                log_.flush();
                std::ofstream signal;
                signal.exceptions(std::ios::badbit | std::ios::failbit);
                signal.open(directory_ / std::format("viewer-{}.ready", index_));
                signal << m.content;
                signal.close();
            }
        }
    }

    int finish()
    {
        if (!presented_)
            return 2;
        if (log_.is_open()) {
            log_.close();
            const auto& reads = *gpu_.reads;
            std::ofstream summary;
            summary.exceptions(std::ios::badbit | std::ios::failbit);
            summary.open(directory_ / std::format("viewer-{}.json", index_));
            summary << std::format(
                "{{\"pid\":{},\"session\":{},\"decoded\":{},\"presented\":{},\"replaced\":{},"
                "\"pending\":{},\"requests\":{},\"decoder\":\"d3d11va\",\"format\":\"AV_PIX_FMT_D3D11\","
                "\"processor_fps\":{},\"cpu_frame_readbacks\":{},\"cpu_frame_bytes\":{},\"markers\":{},\"marker_bytes\":{}}}\n",
                GetCurrentProcessId(), session_, decoded_, presented_, replaced_, int(pending_), requests_,
                fps_, reads.frames, reads.frameBytes, reads.markers, reads.markerBytes);
            summary.close();
        }
        return 0;
    }

    Device gpu_;
    Wakeup wake_;
    Pipe pipe_;
    Window window_;
    Preview preview_;
    Readback readback_;
    std::optional<HardwareDecoder> decoder_;
    ID3D11Texture2D* image_ = nullptr;
    Path directory_;
    unsigned index_, fps_;
    bool snapshot_, pending_ = false;
    std::ofstream log_;
    Message current_{};
    std::uint64_t session_ = 0;
    Micros received_ = 0, converted_ = 0, waitingSince_ = 0, requested_ = 0;
    unsigned decoded_ = 0, presented_ = 0, replaced_ = 0, requests_ = 0;
};

} // namespace
} // namespace flux

int wmain(int argc, wchar_t** argv)
{
    const std::wstring_view cmd = argc > 1 ? argv[1] : L"";
    if (cmd == L"--rtc" || cmd == L"--rtc-h264" || cmd == L"--rtc-gpu")
        return flux::run_rtc(argc, argv, flux::make_rtc_receiver);
    if (argc == 2 && cmd == L"--version") {
        std::puts("FluxStream Viewer " FLUXSTREAM_VERSION);
        return 0;
    }
    const std::wstring_view option = argc == 6 ? argv[5] : L"30";
    if (cmd != L"--local-video" || (argc != 3 && argc != 5 && argc != 6) ||
        (option != L"--snapshot" && option != L"30" && option != L"60")) {
        std::puts("Viewer --local-video NAME [DIRECTORY INDEX [30|60|--snapshot]] | --rtc[-h264] NAME [DIRECTORY [--snapshot]] | "
                  "--rtc-gpu NAME 30|60 [DIRECTORY [--snapshot]]");
        return cmd == L"--help" ? 0 : 2;
    }
    try {
        unsigned index = 0;
        if (argc >= 5) {
            const std::wstring_view value = argv[4];
            if (value.size() != 1 || value[0] < L'0' || value[0] > L'9')
                throw std::invalid_argument("Expected a viewer index from 0 to 9");
            index = value[0] - L'0';
        }
        winrt::check_bool(SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        const auto gpu = flux::create_device();
        flux::Viewer viewer(gpu, argv[2], argc >= 5 ? argv[3] : L"", index,
                            option == L"--snapshot", option == L"60" ? 60u : 30u);
        return viewer.run();
    } catch (const winrt::hresult_error& error) {
        std::fprintf(stderr, "Viewer HRESULT 0x%08X: %s\n", static_cast<unsigned>(error.code()),
                     winrt::to_string(error.message()).c_str());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Viewer: %s\n", error.what());
    }
    return 1;
}
#else
int main()
{
    std::puts("FluxStream Viewer " FLUXSTREAM_VERSION " (requires Windows)");
}
#endif
