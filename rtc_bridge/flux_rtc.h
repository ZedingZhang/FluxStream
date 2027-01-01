#pragma once
#include <stdint.h>

// Stop the single producer before destroy. VP8 uses tightly packed 720p
// BGRA, H.264 takes a leased NV12 texture and returns 1080p BGRA.
#ifdef __cplusplus
extern "C" {
#endif

typedef struct FrPeer FrPeer;
enum FrEvent { FR_NONE, FR_OFFER, FR_ANSWER, FR_ICE, FR_REMOTE_READY };
enum FrConnection { FR_CONNECTING, FR_CONNECTED, FR_DISCONNECTED, FR_FAILED };

typedef struct FrSignal {
    int kind, line;
    char mid[33];
    char text[65537];
} FrSignal;

enum { FR_WIDTH = 1920, FR_HEIGHT = 1080, FR_MAX_BPS = 8000000 };
typedef struct FrPlanes {
    uint8_t *y, *u, *v;
    int stride_y, stride_u, stride_v;
} FrPlanes;

// The owner keeps this texture alive until the last WebRTC frame reference
// calls release. Only the owner's callbacks dereference the D3D11 handle.
typedef struct FrTexture {
    void* texture;
    uint32_t slot, frame;
    int64_t source_us;
} FrTexture;

typedef struct FrEncode {
    uint32_t rtp, budget_bps, allocation_bps, target_bps;
    int request_key, force_idr;
} FrEncode;

typedef struct FrUnit {
    const uint8_t* data; // Borrowed until the next encode on this stream.
    uint32_t size;
    int idr, qp;
} FrUnit;

// On success decode_native transfers a slot to the WebRTC frame. The
// application fills the D3D11 texture, decoder timings (QPC microseconds)
// and surface indices. The bridge supplies rtp and sink_us.
typedef struct FrDecoded {
    void* texture;
    uint32_t slot, rtp;
    int64_t received_us, decoded_us, converted_us, sink_us;
    uint32_t slice, array_size;
} FrDecoded;

// encode returns 1 on success, 0 on codec failure or FR_REPORT_IO.
// decode_native may also consume a valid AU without transferring a slot
// when the presentation pool is full. No release is due in that case.
enum { FR_REPORT_IO = -1, FR_DECODE_NO_OUTPUT = 2 };

// Context lives until destroy() returns. Callbacks run on WebRTC's codec
// queues. release may run on any thread. Exceptions must stay in the app.
typedef struct FrH264 {
    void* context;
    void (*release)(void*, uint32_t slot);
    int (*read)(void*, const FrTexture*, FrPlanes*);
    int (*encode)(void*, const FrTexture*, const FrEncode*, FrUnit*);
    int (*decode)(void*, const uint8_t*, uint32_t size, uint32_t rtp, FrPlanes*);
    uint32_t fps; // 0 selects 30 for the software comparison path.
    int hardware;
    int (*decode_native)(void*, const uint8_t*, uint32_t size, uint32_t rtp, int idr, FrDecoded*);
    void (*release_native)(void*, uint32_t slot);
    void (*notify_frame)(void*); // Optional wakeup from the receive sink.
} FrH264;

typedef struct FrStatus {
    int connection, channel, control;
    int local_port, remote_port; // Only a selected, verified 127.0.0.1 UDP host pair.
    int vp8, dtls, h264, implementation_verified, paused;
    uint32_t to_i420, scaled, codec_frames, idrs, rate_calls, applied_bps;
    uint32_t frames, messages_sent, messages_received;
    uint64_t bytes;
    char error[64]; // Fixed diagnostic codes, never SDP or SDK error text.
    // Cumulative inbound video values from the latest RTCStatsReport.
    uint64_t jitter_buffer_delay_us, jitter_emitted, processing_delay_us, frames_dropped;
    // Latest ICE RTT, nonnegative loss and cumulative retransmits sent
    // (Host) or received (Viewer). Missing optional values default to zero.
    uint64_t rtt_us, packets_lost, retransmitted_packets;
    uint64_t header_bytes, retransmitted_bytes;
    uint32_t nack_count, pli_count;
    int motion; // Unordered zero-retransmit channel open (GPU sessions).
} FrStatus;

// Only bytes go over SCTP. motion selects the channel locally. The little-
// endian sequence at bytes 8..11 increases throughout the peer's lifetime.
typedef struct FrInput {
    uint8_t bytes[32];
    int motion;
} FrInput;

typedef struct FrApi {
    FrPeer* (*create)(int host, const FrH264* h264);
    void (*destroy)(FrPeer*);
    void (*input)(FrPeer*, const FrSignal*);
    void (*poll)(FrPeer*, FrSignal*, FrStatus*, int request_stats);
    int (*push_frame)(FrPeer*, const uint8_t* bgra, int64_t timestamp_us);
    void (*push_native)(FrPeer*, const FrTexture*);
    int (*set_budget)(FrPeer*, uint32_t bps);
    int (*request_key)(FrPeer*);
    int (*pull_frame)(FrPeer*, uint8_t* bgra, uint32_t* received);
    // Returns 1 for a new leased BGRA frame, 0 if empty or -1 on error.
    // The current lease is valid until the next pull_native or destroy.
    int (*pull_native)(FrPeer*, FrDecoded*, uint32_t* received);
    // 1 on acceptance, 0 on failure. poll flushes the newest pending move.
    int (*send_input)(FrPeer*, const FrInput*);
    // Returns 1 for one message (reliable first), 0 if none is available.
    int (*pull_input)(FrPeer*, FrInput*);
} FrApi;

typedef const FrApi* (*FrEntry)(void);

#ifdef __cplusplus
}
#endif
