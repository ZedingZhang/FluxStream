#pragma once

#include <string_view>

namespace flux {

// Only an explicit, validated stop acknowledges the remote user's intent.
// A verified picture does not turn a subsequent broken pipe into a clean exit.
constexpr std::string_view exit_kind(std::string_view reason)
{
    if (reason == "local_close" || reason == "peer_close" || reason == "device_lost")
        return reason;
    if (reason == "signaling_closed" || reason == "peer_disconnected" || reason == "ice_failed")
        return "unexpected_disconnect";
    if (reason.ends_with("_timeout") || reason == "video_stalled")
        return "timeout";
    return "error";
}

constexpr bool clean_exit(std::string_view reason, bool verified, bool interactive)
{
    return (reason == "local_close" && (verified || interactive)) ||
           (reason == "peer_close" && verified);
}

} // namespace flux
