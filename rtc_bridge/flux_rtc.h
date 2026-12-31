#pragma once
#include <stdint.h>

// One owner thread, plus a single optional push_frame producer that must
// stop before destroy. No caller pointers are retained. Media buffers are
// tightly packed 1280 x 720 top-down BGRA. The SDK owns the peer.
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

typedef struct FrStatus {
    int connection, channel, control;
    int local_port, remote_port; // Only a selected, verified 127.0.0.1 UDP host pair.
    int vp8, dtls;
    uint32_t frames, messages_sent, messages_received;
    uint64_t bytes;
    char error[64]; // Fixed diagnostic codes, never SDP or SDK error text.
} FrStatus;

typedef struct FrApi {
    FrPeer* (*create)(int host);
    void (*destroy)(FrPeer*);
    void (*input)(FrPeer*, const FrSignal*);
    void (*poll)(FrPeer*, FrSignal*, FrStatus*, int request_stats);
    int (*push_frame)(FrPeer*, const uint8_t* bgra, int64_t timestamp_us);
    int (*pull_frame)(FrPeer*, uint8_t* bgra, uint32_t* received);
} FrApi;

typedef const FrApi* (*FrEntry)(void);

#ifdef __cplusplus
}
#endif
