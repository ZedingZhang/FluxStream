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

// encode returns 1 on success, 0 on codec failure or FR_REPORT_IO.
enum { FR_REPORT_IO = -1 };

// Context lives until destroy() returns. Callbacks run on WebRTC's codec
// queues. release may run on any thread. Exceptions must stay in the app.
typedef struct FrH264 {
    void* context;
    void (*release)(void*, uint32_t slot);
    int (*read)(void*, const FrTexture*, FrPlanes*);
    int (*encode)(void*, const FrTexture*, const FrEncode*, FrUnit*);
    int (*decode)(void*, const uint8_t*, uint32_t size, uint32_t rtp, FrPlanes*);
} FrH264;

typedef struct FrStatus {
    int connection, channel, control;
    int local_port, remote_port; // Only a selected, verified 127.0.0.1 UDP host pair.
    int vp8, dtls, h264, implementation_verified, paused;
    uint32_t to_i420, scaled, codec_frames, idrs, rate_calls, applied_bps;
    uint32_t frames, messages_sent, messages_received;
    uint64_t bytes;
    char error[64]; // Fixed diagnostic codes, never SDP or SDK error text.
} FrStatus;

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
} FrApi;

typedef const FrApi* (*FrEntry)(void);

#ifdef __cplusplus
}
#endif
