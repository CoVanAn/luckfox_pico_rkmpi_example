#ifndef __RTSP_CLIENT_H__
#define __RTSP_CLIENT_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Simple RTSP client - pulls H264 stream from IP camera
 * Uses RTP over TCP (interleaved) for firewall-friendly operation.
 */

typedef struct rtsp_client_ctx *rtsp_client_handle;

/**
 * Callback invoked for each H264 NAL unit received.
 * @param nal_data  pointer to NAL unit (including 00 00 00 01 start code)
 * @param nal_len   length in bytes
 * @param pts       presentation timestamp in microseconds
 * @param userdata  opaque pointer passed to rtsp_client_open
 */
typedef void (*rtsp_nal_callback)(const uint8_t *nal_data, int nal_len,
                                  uint64_t pts, void *userdata);

/**
 * Open an RTSP stream.
 * @param url       full RTSP URL, e.g. "rtsp://admin:PASS@10.15.128.6:554/..."
 * @param callback  function called for each received NAL unit
 * @param userdata  opaque pointer forwarded to callback
 * @return handle on success, NULL on failure
 */
rtsp_client_handle rtsp_client_open(const char *url,
                                    rtsp_nal_callback callback,
                                    void *userdata);

/**
 * Start receiving loop (blocking). Call from a dedicated thread.
 * Returns when stream ends or rtsp_client_stop() is called.
 */
int rtsp_client_run(rtsp_client_handle h);

/**
 * Signal the receive loop to stop (thread-safe).
 */
void rtsp_client_stop(rtsp_client_handle h);

/**
 * Close and free all resources.
 */
void rtsp_client_close(rtsp_client_handle h);

#ifdef __cplusplus
}
#endif

#endif /* __RTSP_CLIENT_H__ */
