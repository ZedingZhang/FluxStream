#pragma once

#include "flux_rtc.h"
#include "rtc_panel.h"

#include <deque>
#include <fstream>
#include <mutex>

namespace flux {

// The UI thread owns authorization, input and logs. The capture thread only
// reads a snapshot of Host's drawing state, never the window or the channel.
class RtcInput {
public:
    RtcInput(bool host, ViewerInput& viewer) : host_(host), viewer_(viewer) {}
    void open(const std::filesystem::path& directory);
    bool poll(const FrApi& api, FrPeer* peer, RtcStatus& status, unsigned command);
    void presented(RtcPanel::Presentation shown);
    CanvasInput snapshot();
    void close();

private:
    void record(const char* event, Micros time, unsigned seq = 0, Point point = {}, unsigned frame = 0);
    bool receive(const Input& event);

    const bool host_;
    ViewerInput& viewer_;
    std::ofstream log_;
    bool picture_ = false;
    unsigned epoch_ = 0, response_ = 0, latency_ = 0;
    std::deque<Input> pending_;
    std::mutex mutex_;
    HostInput canvas_;
};

} // namespace flux
