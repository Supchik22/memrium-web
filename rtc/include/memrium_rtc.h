/* memrium-web-rtc (../src/ffi.rs): one MemriumRtc is one RTCPeerConnection.
 * The callback runs on the peer's own thread: copy what it gives and post it to the main loop; do not call back into
 * the library from it (except memrium_rtc_send). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MemriumRtc MemriumRtc;

enum {
    MEMRIUM_RTC_CONNECTED,
    MEMRIUM_RTC_DISCONNECTED,
    MEMRIUM_RTC_CHANNEL_OPEN,   /* data: the label */
    MEMRIUM_RTC_DATA,
    MEMRIUM_RTC_CHANNEL_CLOSED,
    MEMRIUM_RTC_FAILED,         /* data: why */
    MEMRIUM_RTC_CANDIDATE,      /* data: one of our addresses, as SDP says it */
};

typedef void (*MemriumRtcCallback)(void *user, int kind, uint32_t channel, int binary, const uint8_t *data, size_t len);

/* null if the computer has no address to connect from */
MemriumRtc *memrium_rtc_new(int loopback, MemriumRtcCallback callback, void *user);
void memrium_rtc_free(MemriumRtc *peer);

/* SDP strings, null on failure; free with memrium_rtc_string_free */
char *memrium_rtc_offer(const MemriumRtc *peer);
char *memrium_rtc_accept(const MemriumRtc *peer, const char *offer);
void memrium_rtc_string_free(char *s);

/* 1 on success */
int memrium_rtc_answer(const MemriumRtc *peer, const char *answer);
int memrium_rtc_candidate(const MemriumRtc *peer, const char *candidate);

/* the channel's number, or -1 */
/* (max_life in ms, max_retransmits, id: -1 when not given) */
int memrium_rtc_channel(const MemriumRtc *peer, const char *label, const char *protocol, int ordered, int max_life,
                        int max_retransmits, int id);
void memrium_rtc_channel_close(const MemriumRtc *peer, uint32_t channel);
void memrium_rtc_send(const MemriumRtc *peer, uint32_t channel, int binary, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
