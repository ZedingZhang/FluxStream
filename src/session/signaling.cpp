#include "signaling.h"

#include <algorithm>
#include <charconv>
#include <cctype>

namespace flux {
namespace {

// Little-endian payload length, version, kind, MID length, m-line, session.
// The payload is the MID followed by SDP or a trickled candidate.
using Header = std::array<std::uint8_t, 16>;
constexpr std::uint8_t version = 1;
constexpr std::size_t maxCandidates = 64;

void check_fields(const Signal& s, std::size_t textSize, std::size_t midSize)
{
    if (!s.session)
        throw ProtocolError("Missing signaling session");
    switch (s.kind) {
    case SignalKind::candidate:
        if (!textSize || textSize > 2048 || !midSize || midSize > 32 || s.line < 0 || s.line > 255)
            throw ProtocolError("Invalid ICE fields");
        break;
    case SignalKind::offer:
    case SignalKind::answer:
        if (!textSize || textSize > 64 * 1024 || midSize || s.line)
            throw ProtocolError("Invalid SDP fields");
        break;
    case SignalKind::stop:
        if (textSize || midSize || s.line)
            throw ProtocolError("Invalid signaling stop");
        break;
    default:
        throw ProtocolError("Unknown signal type");
    }
}

std::string_view take(std::string_view& text, char separator = ' ')
{
    const auto end = text.find(separator);
    const auto token = text.substr(0, end);
    text.remove_prefix(token.size() + (end != text.npos));
    return token;
}

bool identifier(std::string_view token)
{
    return !token.empty() && token.find_first_not_of(
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/-_") == token.npos;
}

bool number(std::string_view token, unsigned low = 0, unsigned high = UINT32_MAX)
{
    if (token.empty())
        return false;
    unsigned value{};
    const auto last = token.data() + token.size();
    const auto [end, error] = std::from_chars(token.data(), last, value);
    return error == std::errc{} && end == last && value >= low && value <= high;
}

// The loopback adapter emits a single IPv4 address. Never resolve hostnames or
// pass through related addresses, TCP, relay or reflexive candidates.
void check_candidate(std::string_view fields)
{
    const auto foundation = take(fields);
    const auto component = take(fields);
    const auto protocol = take(fields);
    if (!identifier(foundation) || (component != "1" && component != "2") ||
        (protocol != "udp" && protocol != "UDP") || !number(take(fields), 1) ||
        take(fields) != "127.0.0.1" || !number(take(fields), 1, 65535) ||
        take(fields) != "typ" || take(fields) != "host")
        throw ProtocolError("Expected loopback host UDP candidate");

    while (!fields.empty()) {
        const auto key = take(fields);
        const auto value = take(fields);
        if (key == "ufrag" && identifier(value))
            continue;
        if ((key == "generation" || key == "network-id" || key == "network-cost") && number(value))
            continue;
        throw ProtocolError("Invalid ICE extension");
    }
}

void check_address(std::string_view address)
{
    // Before gathering, libwebrtc uses the unspecified address as a placeholder.
    if (address != "IN IP4 127.0.0.1" && address != "IN IP4 0.0.0.0")
        throw ProtocolError("Unexpected SDP address");
}

// libwebrtc parses SDP grammar and codecs. Inspect address-bearing fields here
// first, including candidates already gathered when the description was made.
void check_sdp(std::string_view text)
{
    bool first = true;
    while (!text.empty()) {
        auto line = take(text, '\n');
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        if ((first && line != "v=0") || line.size() < 3 || line[0] < 'a' || line[0] > 'z' ||
            line[1] != '=' || line[2] == ' ' ||
            std::ranges::any_of(line, [](char c) { return c < ' ' || c > '~'; }))
            throw ProtocolError("Invalid SDP line");
        first = false;
        const auto type = line[0];
        line.remove_prefix(2);
        if (type == 'o') {
            take(line); // username
            take(line); // session id
            take(line); // session version
            check_address(line);
        } else if (type == 'c') {
            check_address(line);
        } else if (type == 'a') {
            std::string key(take(line, ':'));
            if (key.empty() || key.find(' ') != key.npos)
                throw ProtocolError("Invalid SDP attribute");
            for (auto& c : key)
                c = static_cast<char>(std::tolower(c));
            if (key == "candidate") {
                check_candidate(line);
            } else if (key == "rtcp") {
                if (!number(take(line), 0, 65535))
                    throw ProtocolError("Invalid RTCP port");
                if (!line.empty())
                    check_address(line);
            } else if (key == "remote-candidates" || key == "source-filter") {
                throw ProtocolError("Unsupported SDP address attribute");
            }
        }
    }
}

} // namespace

void validate_signal(const Signal& s)
{
    check_fields(s, s.text.size(), s.mid.size());
    if (s.kind == SignalKind::candidate) {
        constexpr std::string_view prefix = "candidate:";
        if (!identifier(s.mid) || !s.text.starts_with(prefix))
            throw ProtocolError("Invalid ICE candidate or MID");
        check_candidate(std::string_view(s.text).substr(prefix.size()));
    } else if (s.kind != SignalKind::stop) {
        check_sdp(s.text);
    }
}

void SignalPipe::send(const Signal& s)
{
    try {
        validate_signal(s);
    } catch (const ProtocolError&) {
        disconnect();
        throw;
    }
    std::vector<std::uint8_t> payload(s.mid.begin(), s.mid.end());
    payload.insert(payload.end(), s.text.begin(), s.text.end());
    Header h{};
    for (unsigned i = 0; i < 4; ++i)
        h[i] = static_cast<std::uint8_t>(payload.size() >> (8 * i));
    h[4] = version;
    h[5] = static_cast<std::uint8_t>(s.kind);
    h[6] = static_cast<std::uint8_t>(s.mid.size());
    h[7] = static_cast<std::uint8_t>(s.line);
    for (unsigned i = 0; i < 8; ++i)
        h[8 + i] = static_cast<std::uint8_t>(s.session >> (8 * i));
    write_message(h, payload);
}

Signal SignalPipe::receive()
{
    Header h{};
    try {
        const auto deadline = read_header(h);
        std::size_t length{};
        for (unsigned i = 0; i < 4; ++i)
            length |= std::size_t(h[i]) << (8 * i);
        if (h[4] != version || h[6] > length)
            throw ProtocolError("Invalid signaling header");
        Signal s{};
        s.kind = static_cast<SignalKind>(h[5]);
        s.line = h[7];
        for (unsigned i = 0; i < 8; ++i)
            s.session |= std::uint64_t(h[8 + i]) << (8 * i);
        check_fields(s, length - h[6], h[6]);
        std::vector<std::uint8_t> payload(length);
        read_payload(payload, deadline);
        s.mid.assign(payload.begin(), payload.begin() + h[6]);
        s.text.assign(payload.begin() + h[6], payload.end());
        validate_signal(s);
        return s;
    } catch (const PipeTimeout&) {
        throw;
    } catch (const PipeClosed&) {
        throw ProtocolError("Truncated signaling message");
    } catch (const ProtocolError&) {
        disconnect();
        throw;
    }
}

SignalState::SignalState(bool host, std::uint64_t session)
    : expected_(host ? SignalKind::answer : SignalKind::offer), session_(session)
{
    if (host != (session != 0))
        throw std::invalid_argument("Only the host selects a nonzero signaling session");
}

std::vector<Signal> SignalState::accept(Signal s)
{
    validate_signal(s);
    if (phase_ == Phase::stopped || (session_ && session_ != s.session))
        throw ProtocolError("Closed or stale signaling session");
    if (s.kind == SignalKind::stop) {
        if (!session_)
            throw ProtocolError("No signaling session to stop");
        phase_ = Phase::stopped;
        candidates_.clear();
    } else if (s.kind == SignalKind::candidate) {
        // Retain this bounded list after delivery to reject replayed trickle ICE.
        if (candidates_.size() >= maxCandidates || std::ranges::find(candidates_, s) != candidates_.end())
            throw ProtocolError("Excess or duplicate ICE candidate");
        candidates_.push_back(s);
    } else {
        if (s.kind != expected_ || phase_ != Phase::waiting)
            throw ProtocolError("Unexpected signaling description");
        phase_ = Phase::applying;
    }
    session_ = s.session;
    if (s.kind == SignalKind::candidate && phase_ != Phase::ready)
        return {};
    return {std::move(s)};
}

std::vector<Signal> SignalState::remote_ready()
{
    if (phase_ != Phase::applying)
        throw ProtocolError("No pending remote description");
    phase_ = Phase::ready;
    return candidates_;
}

} // namespace flux
