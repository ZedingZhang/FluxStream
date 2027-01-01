#include "canvas.h"
#include "capture/frame_id.h"
#include "session/input.h"
#include "session/render_recovery.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "session/startup.h"
#include "video/display.h"
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <stdexcept>
#include <string_view>

namespace flux {
namespace {

using Microsoft::WRL::ComPtr;
using D2D1::ColorF;
using D2D1::Point2F;
using D2D1::RectF;
using Color = std::uint32_t;
using Text = std::wstring_view;

constexpr Color paper = 0x102334, panel = 0x101B29, bar = 0x0C1521;
constexpr Color ink = 0xE4EFF8, muted = 0x94AFC2, divider = 0x273A4B;
constexpr Color mint = 0x5DE1C5, orange = 0xFFBC72, blue = 0x82CBFF;
constexpr Color contour = 0xAEDCF5, centerline = 0x4B809A;

constexpr std::array<Text, 8> code{
    L"#include <cmath>",
    L"",
    L"// 轴孔中心距公差检查",
    L"bool in_spec(double x, double y) {",
    L"    constexpr double pitch = 183.50;",
    L"    const auto d = std::hypot(x, y);",
    L"    return std::abs(d - pitch) <= 0.02;",
    L"}"
};
constexpr Text span = L"183.50 ±0.02", diameter = L"2× Ø32.00", drill = L"8× Ø8.00";
constexpr Text thickness = L"18.50", overall = L"267.50 ±0.05";
constexpr Text specimen = L"0O  1Il  5S  8B    -0.015   +0.002   [A7]   {x,y}";

struct Record {
    std::wstring id, pitch, delta;
    Text result;
};

struct Frame {
    std::wstring id, generation, seedText;
    std::array<Record, 7> rows;
    unsigned scroll;
    float angle;
};

// The row index is independent of render cadence, skipped frames and device resets.
Frame make_frame(std::uint32_t frame, std::uint8_t epoch, std::uint32_t seed, int scroll = 0)
{
    Frame data{};
    data.id = std::format(L"{:010}", frame);
    data.generation = std::format(L"{:03}", static_cast<unsigned>(epoch));
    data.seedText = std::format(L"{:08X}", seed);
    data.scroll = frame % 30;
    data.angle = static_cast<float>((frame % 360 + seed % 360) % 360) * 0.01745329252f;
    for (unsigned i = 0; i < data.rows.size(); ++i) {
        const unsigned index = static_cast<unsigned>(std::max(0, int(frame / 30) + scroll)) + i;
        unsigned sample = (seed + index + 1) * 0x9e3779b9u;
        sample ^= sample >> 16;
        const int delta = static_cast<int>(sample % 51) - 25;
        data.rows[i] = {std::format(L"A-{:05}", index % 100000),
                        std::format(L"183.{:03}", 500 + delta),
                        std::format(L"{}0.{:03}", delta < 0 ? L'-' : L'+', std::abs(delta)),
                        std::abs(delta) <= 20 ? L"合格" : L"超差"};
    }
    return data;
}

void check(HRESULT hr)
{
    if (FAILED(hr)) {
        startup::failure("canvas_init", hr);
        throw std::runtime_error(std::format("Canvas HRESULT 0x{:08X}", static_cast<unsigned>(hr)));
    }
}

RenderResult canvas_failure(std::string_view stage, HRESULT hr, IDXGISurface* surface)
{
    ComPtr<ID3D11Device> device;
    surface->GetDevice(IID_PPV_ARGS(&device));
    startup::failure(stage, hr, device.Get());
    return render_error(hr == D2DERR_RECREATE_TARGET, !device || display_device_lost(hr, device.Get()));
}

enum Font { brand, title, label, smallMono, mono, editor, counter, fontCount };
struct FontSpec {
    const wchar_t* family;
    float size;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
};
constexpr FontSpec fonts[fontCount]{
    {L"Segoe UI", 25, DWRITE_FONT_WEIGHT_SEMI_BOLD},
    {L"Microsoft YaHei", 17}, {L"Microsoft YaHei", 14},
    {L"Consolas", 14}, {L"Consolas", 16}, {L"Consolas", 18}, {L"Consolas", 24}
};

} // namespace

std::wstring canvas_source_text(std::uint32_t frameId, std::uint8_t epoch, std::uint32_t seed)
{
    const auto frame = make_frame(frameId, epoch, seed);
    std::wstring source = std::format(
        L"FluxStream\t测试画布\tSEED {}\tEPOCH {}\tFRAME {}\n"
        L"01\t传动连杆\tLINK-04\tmm\n{}\t{}\t{}\t{}\t{}\n02\tinspection.cpp\n",
        frame.seedText, frame.generation, frame.id, span, diameter, drill, thickness, overall);
    for (const auto line : code) {
        source.append(line).append(L"\n");
    }
    source += L"03\t检测记录\n编号\t中心距 / mm\t偏差 / mm\t判定\n";
    for (unsigned i = 0; i < (frame.scroll ? 7u : 6u); ++i) {
        const auto& row = frame.rows[i];
        source += std::format(L"{}\t{}\t{}\t{}\n", row.id, row.pitch, row.delta, row.result);
    }
    return source.append(L"SDR 8-BIT\t").append(specimen).append(L"\n");
}

struct Canvas::Impl {
    ComPtr<ID2D1Factory> factory;
    ComPtr<IDWriteFactory> writer;
    ComPtr<IDWriteTextFormat> formats[fontCount];
    ComPtr<IDXGISurface> bound;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    RenderRecovery recovery;
    bool injected = false;

    Impl()
    {
        check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf()));
        check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  reinterpret_cast<IUnknown**>(writer.GetAddressOf())));
        for (unsigned i = 0; i < fontCount; ++i) {
            const auto& f = fonts[i];
            check(writer->CreateTextFormat(f.family, nullptr, f.weight, DWRITE_FONT_STYLE_NORMAL,
                                           DWRITE_FONT_STRETCH_NORMAL, f.size, L"zh-CN",
                                           formats[i].GetAddressOf()));
            check(formats[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP));
            check(formats[i]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER));
        }
    }

    RenderResult bind(IDXGISurface* surface)
    {
        if (!surface) throw std::invalid_argument("Canvas requires a DXGI surface");
        if (surface == bound.Get()) return RenderResult::drawn;
        brush.Reset();
        target.Reset();
        bound.Reset();
        const auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96, 96);
        if (auto hr = factory->CreateDxgiSurfaceRenderTarget(surface, &props, &target); FAILED(hr))
            return canvas_failure("canvas_target", hr, surface);
        if (auto hr = target->CreateSolidColorBrush(ColorF(ink), &brush); FAILED(hr))
            return canvas_failure("canvas_brush", hr, surface);
        target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        bound = surface;
        return RenderResult::drawn;
    }

    RenderResult after_draw(IDXGISurface* surface, HRESULT hr)
    {
        if (FAILED(hr))
            return canvas_failure("canvas_end_draw", hr, surface);
        const bool deviceFault = startup::test("device_removed") && startup::device_fault_ready();
        if (!deviceFault && !startup::test("canvas_repeat") && (injected || !startup::test("canvas_target")))
            return RenderResult::drawn;

        // Simulate only the decision after a successful draw on a healthy
        // device. A real error always takes precedence and keeps its HRESULT.
        ComPtr<ID3D11Device> device;
        if (auto result = surface->GetDevice(IID_PPV_ARGS(&device)); FAILED(result))
            return canvas_failure("canvas_device", result, surface);
        if (auto removed = device->GetDeviceRemovedReason(); FAILED(removed))
            return canvas_failure("canvas_device", removed, surface);
        startup::mark(deviceFault ? "test_device_removed" : injected ? "test_canvas_repeat" : "test_canvas_target");
        injected = true;
        return render_error(true, deviceFault);
    }

    ID2D1Brush* paint(Color color)
    {
        brush->SetColor(ColorF(color));
        return brush.Get();
    }

    void box(float x, float y, float w, float h, Color color)
    {
        target->FillRectangle(RectF(x, y, x + w, y + h), paint(color));
    }

    void line(float x, float y, float x2, float y2, Color color, float width = 1)
    {
        target->DrawLine(Point2F(x, y), Point2F(x2, y2), paint(color), width);
    }

    void text(float x, float y, Text value, Font font, Color color)
    {
        target->DrawText(value.data(), static_cast<UINT32>(value.size()), formats[font].Get(),
                         RectF(x, y - 18, x + 600, y + 18), paint(color));
    }

    void dimension(float left, float right, float y, float from, Text value)
    {
        const float offset = (y > from) ? 8.0f : -8.0f;
        for (float x : {left, right}) {
            line(x, from, x, y + offset, centerline);
            const float end = x + (x == left ? 8 : -8);
            line(x, y, end, y - 3, orange);
            line(x, y, end, y + 3, orange);
        }
        line(left, y, right, y, orange);
        text((left + right) / 2 - 5 * static_cast<float>(value.size()), y - 16, value, editor, orange);
    }

    void drawing(float angle)
    {
        box(0, 72, 712, 588, paper);
        for (int col = 0; col < 36; ++col) {
            box(16 + col * 20.0f, 126, 1, 534, col % 5 ? 0x142A3B : 0x1A3347);
        }
        for (int row = 0; row < 27; ++row) {
            box(0, 132 + row * 20.0f, 712, 1, row % 5 ? 0x142A3B : 0x1A3347);
        }
        text(28, 99, L"01", mono, mint);
        text(65, 98, L"传动连杆", title, ink);
        text(156, 99, L"LINK-04", mono, muted);
        text(660, 99, L"mm", mono, muted);
        box(0, 125, 712, 1, divider);

        constexpr float a = 172, b = 539, cy = 312;
        constexpr Color metal = 0x1C4159;
        box(a, 260, b - a, 104, metal);
        line(a, 260, b, 260, contour, 2);
        line(a, 364, b, 364, contour, 2);
        const auto slot = D2D1::RoundedRect(RectF(286, 291, 425, 333), 21, 21);
        target->FillRoundedRectangle(slot, paint(paper));
        target->DrawRoundedRectangle(slot, paint(contour), 2);
        for (float x : {a, b}) {
            const auto ring = D2D1::Ellipse(Point2F(x, cy), 84, 84);
            target->FillEllipse(ring, paint(metal));
            target->DrawEllipse(ring, paint(contour), 2);
            target->DrawEllipse(D2D1::Ellipse(Point2F(x, cy), 69, 69), paint(centerline));
            target->DrawEllipse(D2D1::Ellipse(Point2F(x, cy), 42, 42), paint(blue), 1.5f);
            const auto bore = D2D1::Ellipse(Point2F(x, cy), 32, 32);
            target->FillEllipse(bore, paint(paper));
            target->DrawEllipse(bore, paint(contour), 2);
            for (float dx : {-39.0f, 39.0f}) {
                for (float dy : {-39.0f, 39.0f}) {
                    const auto hole = D2D1::Ellipse(Point2F(x + dx, cy + dy), 8, 8);
                    target->FillEllipse(hole, paint(paper));
                    target->DrawEllipse(hole, paint(contour), 1.5f);
                }
            }
            for (int j = -10; j <= 10; ++j) {
                line(x, cy + j * 10.0f - 3, x, cy + j * 10.0f + 3, centerline);
            }
        }
        for (float x = 59; x < 648; x += 10) line(x, cy, x + 6, cy, centerline);
        dimension(a, b, 179, 222, span);
        line(194, 289, 256, 227, orange);
        line(256, 227, 335, 227, orange);
        text(262, 213, diameter, mono, orange);
        line(500, 351, 424, 427, orange);
        line(424, 427, 344, 427, orange);
        text(348, 413, drill, mono, orange);

        // The indicator sweeps the outer ring without occluding small dimensions.
        const float dx = std::cos(angle), dy = std::sin(angle);
        line(b + 70 * dx, cy + 70 * dy, b + 84 * dx, cy + 84 * dy, mint, 5);
        target->FillEllipse(D2D1::Ellipse(Point2F(b + 84 * dx, cy + 84 * dy), 5, 5), paint(mint));

        const auto section = RectF(88, 510, 623, 547);
        target->FillRectangle(section, paint(metal));
        target->DrawRectangle(section, paint(contour), 2);
        for (float x : {a, b}) {
            const auto shoulder = RectF(x - 84, 495, x + 84, 562);
            target->FillRectangle(shoulder, paint(metal));
            target->DrawRectangle(shoulder, paint(contour), 2);
            box(x - 32, 496, 64, 65, paper);
            for (float d : {-32.0f, 32.0f}) line(x + d, 495, x + d, 562, contour);
            line(x, 479, x, 578, centerline);
        }
        line(339, 510, 339, 547, orange);
        for (float y : {510.0f, 547.0f}) {
            line(335, y - 4, 343, y + 4, orange);
        }
        text(350, 529, thickness, mono, orange);
        dimension(88, 623, 616, 571, overall);
    }

    void inspect(const Frame& data)
    {
        box(712, 72, 568, 588, panel);
        box(712, 72, 1, 588, divider);
        text(740, 99, L"02", mono, mint);
        text(777, 99, L"inspection.cpp", editor, ink);
        box(713, 125, 567, 1, divider);
        box(713, 293, 567, 25, 0x193040);
        box(713, 293, 3, 25, mint);
        constexpr Color lineColors[]{blue, muted, mint, blue, ink, ink, orange, ink};
        for (unsigned i = 0; i < code.size(); ++i) {
            const float y = 150 + 26.0f * i;
            const wchar_t n = static_cast<wchar_t>(L'1' + i);
            text(743, y, Text(&n, 1), smallMono, muted);
            if (!code[i].empty()) text(785, y, code[i], i == 2 ? title : editor, lineColors[i]);
        }

        box(713, 360, 567, 1, divider);
        text(740, 387, L"03", mono, mint);
        text(777, 386, L"检测记录", title, ink);
        box(713, 414, 567, 38, 0x1A2B3C);
        text(741, 432, L"编号", label, muted);
        text(876, 432, L"中心距 / mm", label, muted);
        text(1028, 432, L"偏差 / mm", label, muted);
        text(1188, 432, L"判定", label, muted);
        target->PushAxisAlignedClip(RectF(713, 452, 1280, 632), D2D1_ANTIALIAS_MODE_ALIASED);
        for (unsigned i = 0; i < data.rows.size(); ++i) {
            const auto& row = data.rows[i];
            const float y = 467 + 30.0f * i - data.scroll;
            const Color status = row.result == L"合格" ? mint : orange;
            text(741, y, row.id, mono, muted);
            text(876, y, row.pitch, mono, ink);
            text(1028, y, row.delta, mono, status);
            target->FillEllipse(D2D1::Ellipse(Point2F(1175, y), 3, 3), paint(status));
            text(1188, y - 1, row.result, label, status);
            box(740, y + 14, 508, 1, divider);
        }
        target->PopAxisAlignedClip();
    }

    void interaction(const CanvasInput& view)
    {
        const auto color = view.clicks % 2 ? orange : mint;
        const auto point = [](Point p) { return Point2F(p.x / 1.5f, p.y / 1.5f); };
        if (view.clicks) {
            const auto from = point(view.anchor), to = point(view.end);
            target->DrawLine(from, to, paint(color), 3);
            target->FillEllipse(D2D1::Ellipse(from, 6, 6), paint(color));
            target->DrawEllipse(D2D1::Ellipse(to, 12, 12), paint(color), 3);
        }
        const auto cursor = point(view.cursor);
        target->DrawEllipse(D2D1::Ellipse(cursor, 9, 9), paint(bar), 5);
        target->DrawEllipse(D2D1::Ellipse(cursor, 9, 9), paint(view.dragging ? orange : mint), 2);
        target->FillEllipse(D2D1::Ellipse(cursor, 2, 2), paint(ink));

        box(370, 18, 310, 40, panel);
        box(370, 18, 9, 40, color);
        text(396, 38, L"画布响应", title, color);
        text(490, 39, std::format(L"#{:06}", view.response), counter, ink);
        box(0, 661, 1280, 59, bar);
        text(28, 690, std::format(L"X {:04}   Y {:04}", view.cursor.x, view.cursor.y), editor, mint);
        text(242, 690, view.dragging ? L"拖动中" : L"点击 / 拖动 / 滚轮", title, muted);
        box(442, 670, 1, 40, divider);
        text(466, 690, L"键入", title, muted);
        text(530, 690, view.text.empty() ? L"在 Viewer 输入文字" : Text(view.text),
             view.text.empty() ? title : counter, view.text.empty() ? muted : ink);
    }

    void labels(const Frame& frame)
    {
        box(0, 0, 1280, 72, bar);
        box(0, 71, 1280, 1, divider);
        for (int i = 0; i < 4; ++i) {
            const float h = (i == 1 || i == 2) ? 22.0f : 12.0f;
            const float x = 30 + i * 8.0f;
            const float y = i % 2 ? 38.0f : 42.0f;
            line(x, y - h / 2, x, y + h / 2, mint, 4);
        }
        text(75, 37, L"FluxStream", brand, ink);
        box(227, 25, 1, 26, divider);
        text(250, 37, L"测试画布", title, muted);
        text(712, 39, L"SEED", smallMono, muted);
        text(760, 39, frame.seedText, mono, ink);
        text(890, 39, L"EPOCH", smallMono, muted);
        text(947, 39, frame.generation, mono, ink);
        text(1050, 39, L"FRAME", smallMono, mint);
        text(1110, 39, frame.id, counter, ink);

        box(0, 660, 1280, 60, bar);
        box(0, 660, 1280, 1, divider);
        text(28, 691, L"SDR 8-BIT", smallMono, muted);
        constexpr Color swatches[]{
            0xFFFFFF, 0xFFFF00, 0x00FFFF, 0x00FF00, 0xFF00FF, 0xFF0000, 0x0000FF, 0x000000,
            0x101010, 0x303030, 0x505050, 0x707070, 0x909090, 0xB0B0B0, 0xD0D0D0, 0xEBEBEB
        };
        float x = 126;
        for (auto color : swatches) {
            box(x, 681, 30, 20, color);
            x += 30;
        }
        text(740, 691, specimen, editor, ink);
    }

    HRESULT draw(const Frame& frame, std::uint32_t frameId, std::uint8_t epoch,
                 bool drawMarker, const CanvasInput* input);
};

HRESULT Canvas::Impl::draw(const Frame& frame, std::uint32_t frameId, std::uint8_t epoch,
                           bool drawMarker, const CanvasInput* input)
{
    const auto size = target->GetPixelSize();
    const float scale = (std::min)(size.width / 1280.0f, size.height / 720.0f);
    const float x = (size.width - scale * 1280) * 0.5f;
    const float y = (size.height - scale * 720) * 0.5f;
    target->BeginDraw();
    target->Clear(ColorF(0, 0, 0));
    target->SetTransform(D2D1::Matrix3x2F(scale, 0, 0, scale, x, y));
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    drawing(frame.angle);
    inspect(frame);
    labels(frame);
    if (input && input->epoch)
        interaction(*input);

    // The capture reader samples this strip in physical pixels, even with letterboxing.
    target->SetTransform(D2D1::Matrix3x2F::Identity());
    target->SetAntialiasMode(D2D1_ANTIALIAS_MODE_ALIASED);
    const std::uint64_t marker = encode_marker(frameId, epoch);
    for (unsigned bit = 0; drawMarker && bit < marker_bits; ++bit) {
        box(static_cast<float>(bit * cell_width), 0, cell_width, strip_height,
            ((marker >> bit) & 1u) ? 0xFFFFFF : 0x000000);
    }
    if (drawMarker && input && input->epoch) {
        const auto response = encode_marker(input->response, static_cast<std::uint8_t>(input->epoch));
        for (unsigned bit = 0; bit < marker_bits; ++bit)
            box(static_cast<float>(strip_width + bit * cell_width), 0, cell_width, strip_height,
                ((response >> bit) & 1u) ? 0xFFFFFF : 0x000000);
    }
    return target->EndDraw();
}

Canvas::Canvas() : impl_(std::make_unique<Impl>()) {}
Canvas::~Canvas() = default;

void Canvas::reset()
{
    impl_->brush.Reset();
    impl_->target.Reset();
    impl_->bound.Reset();
}

void Canvas::render(IDXGISurface* surface, std::uint32_t frameId, std::uint8_t epoch,
                    std::uint32_t seed, bool drawMarker, const CanvasInput* input)
{
    const auto frame = make_frame(frameId, epoch, seed, input ? input->scroll : 0);
    const auto attempt = [&](bool) {
        auto result = impl_->bind(surface);
        if (result == RenderResult::drawn)
            result = impl_->after_draw(surface, impl_->draw(frame, frameId, epoch, drawMarker, input));
        if (result != RenderResult::drawn)
            reset();
        return result;
    };
    if (impl_->recovery.render(attempt))
        startup::mark("canvas_recovered");
}

} // namespace flux
