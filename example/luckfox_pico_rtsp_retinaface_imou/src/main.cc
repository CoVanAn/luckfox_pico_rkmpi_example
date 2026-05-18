/**
 * main.cc  –  RetinaFace trên NPU + RTSP từ camera IMOU
 *
 * Luồng xử lý:
 *   Camera IMOU (RTSP/H264)  →  RTSP Client  →  VDEC (HW decode)
 *   → OpenCV resize → NPU RetinaFace → Screen WAKE/SLEEP
 *
 * Không cần camera module (VI), không cần rkaiq/ISP.
 * Chạy hoàn toàn độc lập trên Luckfox, không cần máy tính.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "sample_comm.h"
#include "rk_mpi_vdec.h"
#include "rk_mpi_mmz.h"
#include "rtsp_client.h"
#include "retinaface.h"

#include "opencv2/core/core.hpp"
#include "opencv2/imgproc/imgproc.hpp"

/* ------------------------------------------------------------------ */
/*  Configuration                                                      */
/* ------------------------------------------------------------------ */

#define FRAME_WIDTH     640
#define FRAME_HEIGHT    480
#define MODEL_WIDTH     640
#define MODEL_HEIGHT    640

/* Thời gian (giây) không thấy mặt trước khi tắt màn hình */
#define NO_FACE_SLEEP_DELAY  5.0

/* Default RTSP URL - có thể override bằng command line argument */
#define DEFAULT_RTSP_URL "rtsp://admin:SAFETY_CODE@10.15.128.6:554/cam/realmonitor?channel=1&subtype=1"

/* ------------------------------------------------------------------ */
/*  Global state                                                       */
/* ------------------------------------------------------------------ */

static volatile int g_running = 1;

/* VDEC channel for decoding H264 */
#define VDEC_CHN_ID  0

/* H264 NAL buffer - accumulate NALs into complete frames */
typedef struct {
    uint8_t   *data;
    int        len;
    int        capacity;
    pthread_mutex_t lock;
    int        has_frame;  /* flag: new decoded frame available */
} nal_buffer_t;

static nal_buffer_t g_nal_buf;

/* Decoded frame (YUV420SP) */
static uint8_t *g_decoded_frame = NULL;
static int       g_decoded_width = 0;
static int       g_decoded_height = 0;
static pthread_mutex_t g_frame_lock = PTHREAD_MUTEX_INITIALIZER;
static int       g_frame_ready = 0;

/* Screen state */
typedef enum {
    SCREEN_AUTO,
    SCREEN_WAKE,
    SCREEN_SLEEP
} screen_state_t;

static screen_state_t g_screen_state = SCREEN_AUTO;

/* ------------------------------------------------------------------ */
/*  Signal handler                                                     */
/* ------------------------------------------------------------------ */

static void sig_handler(int sig)
{
    (void)sig;
    g_running = 0;
}

/* ------------------------------------------------------------------ */
/*  Screen control via HTTP (to localhost web admin service)            */
/* ------------------------------------------------------------------ */

static int send_screen_command(const char *state)
{
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    /* Connect with timeout */
    struct timeval tv = {1, 500000}; /* 1.5s */
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        printf("[-] Cannot connect to web admin on localhost:80\n");
        return -1;
    }

    char body[64];
    int body_len = snprintf(body, sizeof(body), "{\"state\":\"%s\"}", state);

    char req[512];
    int req_len = snprintf(req, sizeof(req),
        "POST /api/screen HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n"
        "%s",
        body_len, body);

    write(sock, req, req_len);

    /* Read response (just check status) */
    char resp[256];
    int r = read(sock, resp, sizeof(resp) - 1);
    close(sock);

    if (r > 0) {
        resp[r] = 0;
        if (strstr(resp, "200")) {
            printf("[+] Screen command: %s → OK\n", state);
            return 0;
        }
    }

    printf("[-] Screen command: %s → FAILED\n", state);
    return -1;
}

/* ------------------------------------------------------------------ */
/*  RTSP NAL callback                                                  */
/* ------------------------------------------------------------------ */

static void on_nal_received(const uint8_t *nal_data, int nal_len,
                             uint64_t pts, void *userdata)
{
    (void)userdata;
    static int nal_count = 0;
    if (++nal_count % 100 == 0) {
        printf("[main] Received 100 NALs (last len: %d)\n", nal_len);
    }

    /* Allocate a DMA memory block for VDEC */
    MB_BLK blk = RK_NULL;
    RK_S32 ret = RK_MPI_MMZ_Alloc(&blk, nal_len, RK_MMZ_ALLOC_CACHEABLE);
    if (ret != RK_SUCCESS || blk == RK_NULL) {
        return;
    }

    void *vir_addr = RK_MPI_MMZ_Handle2VirAddr(blk);
    memcpy(vir_addr, nal_data, nal_len);
    RK_MPI_MMZ_FlushCacheStart(blk, 0, nal_len, RK_MMZ_SYNC_RW);
    RK_MPI_MMZ_FlushCacheEnd(blk, 0, nal_len, RK_MMZ_SYNC_RW);

    VDEC_STREAM_S stream;
    memset(&stream, 0, sizeof(stream));
    stream.pMbBlk = blk;
    stream.u32Len = nal_len;
    stream.u64PTS = pts;
    stream.bEndOfStream = RK_FALSE;
    stream.bEndOfFrame = RK_FALSE;
    stream.bBypassMbBlk = RK_FALSE;

    ret = RK_MPI_VDEC_SendStream(VDEC_CHN_ID, &stream, 100);
    if (ret != RK_SUCCESS) {
        /* VDEC buffer may be full temporarily, silently drop */
    }

    RK_MPI_MMZ_Free(blk);
}

/* ------------------------------------------------------------------ */
/*  VDEC decode thread - gets decoded frames                           */
/* ------------------------------------------------------------------ */

static void *vdec_thread(void *arg)
{
    (void)arg;
    VIDEO_FRAME_INFO_S frame_info;

    while (g_running) {
        RK_S32 ret = RK_MPI_VDEC_GetFrame(VDEC_CHN_ID, &frame_info, 200);
        if (ret != RK_SUCCESS) {
            usleep(10000); /* 10ms */
            continue;
        }

        int w = frame_info.stVFrame.u32Width;
        int h = frame_info.stVFrame.u32Height;
        void *data = RK_MPI_MB_Handle2VirAddr(frame_info.stVFrame.pMbBlk);

        if (data && w > 0 && h > 0) {
            pthread_mutex_lock(&g_frame_lock);

            int yuv_size = w * h * 3 / 2;
            if (!g_decoded_frame || g_decoded_width != w || g_decoded_height != h) {
                if (g_decoded_frame) free(g_decoded_frame);
                g_decoded_frame = (uint8_t *)malloc(yuv_size);
                g_decoded_width = w;
                g_decoded_height = h;
            }

            if (g_decoded_frame) {
                memcpy(g_decoded_frame, data, yuv_size);
                g_frame_ready = 1;
            }

            pthread_mutex_unlock(&g_frame_lock);
        }

        RK_MPI_VDEC_ReleaseFrame(VDEC_CHN_ID, &frame_info);
    }

    printf("[vdec] decode thread exiting\n");
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  RTSP receive thread                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    const char         *url;
    rtsp_client_handle  handle;
} rtsp_thread_ctx_t;

static void *rtsp_thread(void *arg)
{
    rtsp_thread_ctx_t *tctx = (rtsp_thread_ctx_t *)arg;

    printf("[rtsp] opening stream: %s\n", tctx->url);
    tctx->handle = rtsp_client_open(tctx->url, on_nal_received, NULL);
    if (!tctx->handle) {
        printf("[rtsp] ERROR: cannot open RTSP stream!\n");
        g_running = 0;
        return NULL;
    }

    /* Blocking receive loop */
    rtsp_client_run(tctx->handle);

    printf("[rtsp] stream ended\n");
    g_running = 0;
    return NULL;
}

/* ------------------------------------------------------------------ */
/*  VDEC init                                                          */
/* ------------------------------------------------------------------ */

static int vdec_init(int width, int height)
{
    VDEC_CHN_ATTR_S attr;
    memset(&attr, 0, sizeof(attr));

    attr.enMode = VIDEO_MODE_STREAM;
    attr.enType = RK_VIDEO_ID_AVC;  /* H264 */
    attr.u32PicWidth = width;
    attr.u32PicHeight = height;
    attr.u32PicVirWidth = width;
    attr.u32PicVirHeight = height;
    attr.u32StreamBufSize = width * height;
    attr.u32FrameBufSize = width * height * 3 / 2;
    attr.u32FrameBufCnt = 3;
    attr.u32StreamBufCnt = 3;

    RK_S32 ret = RK_MPI_VDEC_CreateChn(VDEC_CHN_ID, &attr);
    if (ret != RK_SUCCESS) {
        printf("[vdec] CreateChn failed: 0x%x\n", ret);
        return -1;
    }

    ret = RK_MPI_VDEC_StartRecvStream(VDEC_CHN_ID);
    if (ret != RK_SUCCESS) {
        printf("[vdec] StartRecvStream failed: 0x%x\n", ret);
        return -1;
    }

    printf("[vdec] init ok (%dx%d, H264)\n", width, height);
    return 0;
}

/* ------------------------------------------------------------------ */
/*  get current time in seconds (monotonic)                            */
/* ------------------------------------------------------------------ */

static double get_time_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ------------------------------------------------------------------ */
/*  Main                                                               */
/* ------------------------------------------------------------------ */

int main(int argc, char *argv[])
{
    const char *rtsp_url = DEFAULT_RTSP_URL;
    if (argc >= 2) {
        rtsp_url = argv[1];
    }

    printf("=== RetinaFace IMOU (NPU) ===\n");
    printf("RTSP URL: %s\n", rtsp_url);
    printf("Sử dụng: %s [rtsp_url]\n\n", argv[0]);

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    /* ---- RKNN model init ---- */
    rknn_app_context_t rknn_ctx;
    object_detect_result_list od_results;
    const char *model_path = "./model/retinaface.rknn";
    memset(&rknn_ctx, 0, sizeof(rknn_ctx));

    if (init_retinaface_model(model_path, &rknn_ctx) != RK_SUCCESS) {
        printf("ERROR: RKNN model init failed!\n");
        return -1;
    }
    printf("[rknn] model loaded ok\n");

    /* ---- RKMPI sys init (for VDEC, no VI/ISP needed) ---- */
    if (RK_MPI_SYS_Init() != RK_SUCCESS) {
        printf("ERROR: RK_MPI_SYS_Init failed!\n");
        return -1;
    }

    /* ---- VDEC init ---- */
    if (vdec_init(FRAME_WIDTH, FRAME_HEIGHT) < 0) {
        printf("ERROR: VDEC init failed!\n");
        return -1;
    }

    /* ---- Start VDEC decode thread ---- */
    pthread_t vdec_tid;
    pthread_create(&vdec_tid, NULL, vdec_thread, NULL);

    /* ---- Start RTSP receive thread ---- */
    rtsp_thread_ctx_t rtsp_ctx;
    rtsp_ctx.url = rtsp_url;
    rtsp_ctx.handle = NULL;

    pthread_t rtsp_tid;
    pthread_create(&rtsp_tid, NULL, rtsp_thread, &rtsp_ctx);

    /* ---- Main AI loop ---- */
    double last_face_time = get_time_sec();
    int frame_count = 0;
    double fps_start = get_time_sec();

    printf("[main] AI loop started, waiting for frames...\n");

    while (g_running) {
        /* Wait for a decoded frame */
        pthread_mutex_lock(&g_frame_lock);
        int ready = g_frame_ready;
        int w = g_decoded_width;
        int h = g_decoded_height;

        if (!ready || !g_decoded_frame || w <= 0 || h <= 0) {
            pthread_mutex_unlock(&g_frame_lock);
            usleep(30000); /* 30ms */
            continue;
        }

        /* Copy YUV data */
        int yuv_size = w * h * 3 / 2;
        uint8_t *yuv_copy = (uint8_t *)malloc(yuv_size);
        memcpy(yuv_copy, g_decoded_frame, yuv_size);
        g_frame_ready = 0;
        pthread_mutex_unlock(&g_frame_lock);

        /* Convert YUV420SP → RGB (RetinaFace expects RGB) */
        cv::Mat yuv420sp(h + h / 2, w, CV_8UC1, yuv_copy);
        cv::Mat rgb(h, w, CV_8UC3);
        cv::cvtColor(yuv420sp, rgb, cv::COLOR_YUV420sp2RGB);

        /* Resize to model input */
        cv::Mat model_rgb(MODEL_HEIGHT, MODEL_WIDTH, CV_8UC3);
        cv::resize(rgb, model_rgb, cv::Size(MODEL_WIDTH, MODEL_HEIGHT),
                   0, 0, cv::INTER_LINEAR);

        /* Run RetinaFace on NPU */
        memcpy(rknn_ctx.input_mems[0]->virt_addr, model_rgb.data,
               MODEL_WIDTH * MODEL_HEIGHT * 3);
        inference_retinaface_model(&rknn_ctx, &od_results);

        if (od_results.count > 0) {
            printf("[main] DETECTED %d faces!\n", od_results.count);
        }

        /* Process results */
        double now = get_time_sec();
        int face_detected = (od_results.count > 0);

        if (face_detected) {
            last_face_time = now;
            if (g_screen_state != SCREEN_WAKE) {
                printf("--> Phát hiện %d khuôn mặt! Bật màn hình...\n",
                       od_results.count);
                send_screen_command("WAKE");
                g_screen_state = SCREEN_WAKE;
            }
        } else {
            if (now - last_face_time > NO_FACE_SLEEP_DELAY) {
                if (g_screen_state != SCREEN_SLEEP) {
                    printf("--> Không thấy mặt sau %.1fs. Tắt màn hình...\n",
                           NO_FACE_SLEEP_DELAY);
                    send_screen_command("SLEEP");
                    g_screen_state = SCREEN_SLEEP;
                }
            }
        }

        /* FPS counter */
        frame_count++;
        if (now - fps_start >= 5.0) {
            printf("[stats] FPS: %.1f | faces: %d | screen: %s\n",
                   frame_count / (now - fps_start),
                   od_results.count,
                   g_screen_state == SCREEN_WAKE ? "WAKE" :
                   g_screen_state == SCREEN_SLEEP ? "SLEEP" : "AUTO");
            frame_count = 0;
            fps_start = now;
        }

        free(yuv_copy);
    }

    /* ---- Cleanup ---- */
    printf("\n[main] shutting down...\n");

    /* Send AUTO to restore default behavior */
    send_screen_command("AUTO");

    /* Stop RTSP */
    if (rtsp_ctx.handle) {
        rtsp_client_stop(rtsp_ctx.handle);
    }
    pthread_join(rtsp_tid, NULL);
    if (rtsp_ctx.handle) {
        rtsp_client_close(rtsp_ctx.handle);
    }

    /* Stop VDEC */
    pthread_join(vdec_tid, NULL);
    RK_MPI_VDEC_StopRecvStream(VDEC_CHN_ID);
    RK_MPI_VDEC_DestroyChn(VDEC_CHN_ID);

    /* Cleanup */
    if (g_decoded_frame) free(g_decoded_frame);
    release_retinaface_model(&rknn_ctx);
    RK_MPI_SYS_Exit();

    printf("[main] done.\n");
    return 0;
}
