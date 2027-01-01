#pragma once

#include "flux_rtc.h"
#include "rtc_panel.h"
#include "session/startup.h"

#include <format>
#include <fstream>

namespace flux {

// Log the receive path at the point of presentation. The decoded marker
// joins the two QPC timelines even when the sender remaps RTP timestamps.
class ReceiverTrace {
public:
    void open(const std::filesystem::path& directory, bool host)
    {
        if (!host) {
            frames_.exceptions(std::ios::failbit | std::ios::badbit);
            frames_.open(directory / "viewer.csv");
            frames_ << "pixel_frame,pixel_epoch,rtp,received_us,decoded_us,converted_us,sink_us,pull_us,"
                       "draw_us,present_us,returned_us,slice,array_size,pixel_response\n";
        }
        stats_.exceptions(std::ios::failbit | std::ios::badbit);
        stats_.open(directory / (host ? "host-stats.csv" : "stats.csv"));
        stats_ << "time_us,jitter_buffer_delay_us,jitter_emitted,processing_delay_us,frames_dropped,"
                  "rtt_us,packets_lost,retransmitted_packets,bytes,header_bytes,retransmitted_bytes,nack_count,pli_count\n";
    }

    void stats(Micros now, const FrStatus& s)
    {
        if (!stats_.is_open() || now < next_ || s.connection != FR_CONNECTED)
            return;
        stats_ << std::format("{},{},{},{},{},{},{},{},{},{},{},{},{}\n", now, s.jitter_buffer_delay_us,
            s.jitter_emitted, s.processing_delay_us, s.frames_dropped, s.rtt_us, s.packets_lost,
            s.retransmitted_packets, s.bytes, s.header_bytes, s.retransmitted_bytes, s.nack_count, s.pli_count);
        next_ = now + 1'000'000;
    }

    void frame(const FrDecoded& frame, Micros pull, RtcPanel::Presentation shown)
    {
        if (!frames_.is_open())
            return;
        if (!firstReturned_) {
            // Commit both timestamps after success. Never flush a log between
            // the pre-Present timestamp used for latency and the DXGI call.
            firstReturned_ = shown.returned;
            startup::mark("present_call", {}, shown.present);
            startup::mark("present_return", {}, shown.returned);
        }
        frames_ << std::format("{},0,{},{},{},{},{},{},{},{},{},{},{},{}\n", shown.frame, frame.rtp,
            frame.received_us, frame.decoded_us, frame.converted_us, frame.sink_us, pull, shown.draw,
            shown.present, shown.returned, frame.slice, frame.array_size, shown.response);
    }

    Micros first_returned() const { return firstReturned_; }

private:
    std::ofstream frames_, stats_;
    Micros next_ = 0, firstReturned_ = 0;
};
} // namespace flux
