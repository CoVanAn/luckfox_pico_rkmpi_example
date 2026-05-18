/**
 * rtsp_client.cc  –  Minimal RTSP client (RTP/TCP interleaved)
 *
 * Kết nối tới IP camera qua RTSP, nhận H264 NAL units qua RTP over TCP.
 * Mỗi NAL unit nhận được sẽ gọi callback để gửi xuống VDEC decode.
 *
 * Hỗ trợ: DESCRIBE → SETUP (interleaved) → PLAY → receive loop
 * Không phụ thuộc FFmpeg hay live555.
 */

#include "rtsp_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <pthread.h>
#include <poll.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/*  Internal context                                                   */
/* ------------------------------------------------------------------ */

struct rtsp_client_ctx {
    int                sock;
    int                cseq;
    char               url[512];       /* full URL with creds */
    char               clean_url[512];  /* URL WITHOUT user:pass@ */
    char               orig_url[512];  /* original full URL */
    char               session_id[128];
    char               host[256];
    int                port;
    char               username[128];
    char               password[128];
    volatile int       running;
    rtsp_nal_callback  callback;
    void              *userdata;

    /* receive buffer */
    uint8_t            recv_buf[512 * 1024];  /* 512KB */
    int                recv_len;

    /* FU-A accumulation buffer */
    uint8_t           *fu_buf;
    int                fu_len;
    int                fu_capacity;

    time_t             last_heartbeat;
};

/* ------------------------------------------------------------------ */
/*  Base64 decoding                                                    */
/* ------------------------------------------------------------------ */

static int base64_char_to_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int base64_decode(const char *in, uint8_t *out) {
    int len = 0;
    int i = 0;
    while (in[i] && in[i] != '=' && in[i] != ',' && in[i] != ';' && in[i] != '\r' && in[i] != '\n') {
        int a = (i < (int)strlen(in)) ? base64_char_to_val(in[i++]) : 0;
        int b = (i < (int)strlen(in)) ? base64_char_to_val(in[i++]) : 0;
        int c = (i < (int)strlen(in)) ? base64_char_to_val(in[i++]) : -1;
        int d = (i < (int)strlen(in)) ? base64_char_to_val(in[i++]) : -1;
        
        if (a == -1 || b == -1) break;

        out[len++] = (a << 2) | (b >> 4);
        if (c != -1) {
            out[len++] = (b << 4) | (c >> 2);
            if (d != -1) {
                out[len++] = (c << 6) | d;
            }
        }
    }
    return len;
}

/* ------------------------------------------------------------------ */
/*  URL parsing + credential extraction                               */
/* ------------------------------------------------------------------ */

static int parse_url(const char *url, char *host, int host_sz,
                     int *port, char *path, int path_sz)
{
    /* rtsp://user:pass@host:port/path */
    const char *p = strstr(url, "://");
    if (!p) return -1;
    p += 3;

    /* skip user:pass@ if present */
    const char *at = strchr(p, '@');
    const char *slash = strchr(p, '/');
    if (at && (!slash || at < slash)) {
        p = at + 1;
    }

    /* host:port */
    const char *colon = strchr(p, ':');
    if (colon && (!slash || colon < slash)) {
        int hlen = colon - p;
        if (hlen >= host_sz) hlen = host_sz - 1;
        memcpy(host, p, hlen);
        host[hlen] = 0;
        *port = atoi(colon + 1);
    } else {
        int hlen = slash ? (int)(slash - p) : (int)strlen(p);
        if (hlen >= host_sz) hlen = host_sz - 1;
        memcpy(host, p, hlen);
        host[hlen] = 0;
        *port = 554;
    }

    /* path */
    if (slash) {
        strncpy(path, slash, path_sz - 1);
        path[path_sz - 1] = 0;
    } else {
        strcpy(path, "/");
    }
    return 0;
}

/* Extract username and password from rtsp://user:pass@host/... */
static void parse_credentials(const char *url,
                              char *username, int user_sz,
                              char *password, int pass_sz)
{
    username[0] = 0;
    password[0] = 0;
    const char *p = strstr(url, "://");
    if (!p) return;
    p += 3;
    const char *at = strchr(p, '@');
    const char *slash = strchr(p, '/');
    if (!at || (slash && at > slash)) return;

    const char *colon = (const char *)memchr(p, ':', at - p);
    if (colon) {
        int ulen = colon - p;
        if (ulen >= user_sz) ulen = user_sz - 1;
        memcpy(username, p, ulen);
        username[ulen] = 0;
        int plen = at - colon - 1;
        if (plen >= pass_sz) plen = pass_sz - 1;
        memcpy(password, colon + 1, plen);
        password[plen] = 0;
    } else {
        int ulen = at - p;
        if (ulen >= user_sz) ulen = user_sz - 1;
        memcpy(username, p, ulen);
        username[ulen] = 0;
    }
}

/* ------------------------------------------------------------------ */
/*  Digest Authentication helpers                                     */
/* ------------------------------------------------------------------ */

/* Minimal self-contained MD5 (RFC 1321) – no external dependency */
typedef struct { uint32_t s[4]; uint32_t n[2]; uint8_t buf[64]; } md5_ctx_t;
#define MD5_F(x,y,z) ((x&y)|((~x)&z))
#define MD5_G(x,y,z) ((x&z)|(y&(~z)))
#define MD5_H(x,y,z) (x^y^z)
#define MD5_I(x,y,z) (y^(x|(~z)))
#define MD5_ROT(x,n) ((x<<n)|(x>>(32-n)))
#define MD5_FF(a,b,c,d,x,s,t) a=b+MD5_ROT(a+MD5_F(b,c,d)+x+t,s)
#define MD5_GG(a,b,c,d,x,s,t) a=b+MD5_ROT(a+MD5_G(b,c,d)+x+t,s)
#define MD5_HH(a,b,c,d,x,s,t) a=b+MD5_ROT(a+MD5_H(b,c,d)+x+t,s)
#define MD5_II(a,b,c,d,x,s,t) a=b+MD5_ROT(a+MD5_I(b,c,d)+x+t,s)
static void md5_transform(uint32_t s[4], const uint8_t *blk) {
    uint32_t a=s[0],b=s[1],c=s[2],d=s[3],x[16];
    for(int i=0;i<16;i++) x[i]=(uint32_t)blk[i*4]|((uint32_t)blk[i*4+1]<<8)|((uint32_t)blk[i*4+2]<<16)|((uint32_t)blk[i*4+3]<<24);
    MD5_FF(a,b,c,d,x[0],7,0xd76aa478);MD5_FF(d,a,b,c,x[1],12,0xe8c7b756);MD5_FF(c,d,a,b,x[2],17,0x242070db);MD5_FF(b,c,d,a,x[3],22,0xc1bdceee);
    MD5_FF(a,b,c,d,x[4],7,0xf57c0faf);MD5_FF(d,a,b,c,x[5],12,0x4787c62a);MD5_FF(c,d,a,b,x[6],17,0xa8304613);MD5_FF(b,c,d,a,x[7],22,0xfd469501);
    MD5_FF(a,b,c,d,x[8],7,0x698098d8);MD5_FF(d,a,b,c,x[9],12,0x8b44f7af);MD5_FF(c,d,a,b,x[10],17,0xffff5bb1);MD5_FF(b,c,d,a,x[11],22,0x895cd7be);
    MD5_FF(a,b,c,d,x[12],7,0x6b901122);MD5_FF(d,a,b,c,x[13],12,0xfd987193);MD5_FF(c,d,a,b,x[14],17,0xa679438e);MD5_FF(b,c,d,a,x[15],22,0x49b40821);
    MD5_GG(a,b,c,d,x[1],5,0xf61e2562);MD5_GG(d,a,b,c,x[6],9,0xc040b340);MD5_GG(c,d,a,b,x[11],14,0x265e5a51);MD5_GG(b,c,d,a,x[0],20,0xe9b6c7aa);
    MD5_GG(a,b,c,d,x[5],5,0xd62f105d);MD5_GG(d,a,b,c,x[10],9,0x02441453);MD5_GG(c,d,a,b,x[15],14,0xd8a1e681);MD5_GG(b,c,d,a,x[4],20,0xe7d3fbc8);
    MD5_GG(a,b,c,d,x[9],5,0x21e1cde6);MD5_GG(d,a,b,c,x[14],9,0xc33707d6);MD5_GG(c,d,a,b,x[3],14,0xf4d50d87);MD5_GG(b,c,d,a,x[8],20,0x455a14ed);
    MD5_GG(a,b,c,d,x[13],5,0xa9e3e905);MD5_GG(d,a,b,c,x[2],9,0xfcefa3f8);MD5_GG(c,d,a,b,x[7],14,0x676f02d9);MD5_GG(b,c,d,a,x[12],20,0x8d2a4c8a);
    MD5_HH(a,b,c,d,x[5],4,0xfffa3942);MD5_HH(d,a,b,c,x[8],11,0x8771f681);MD5_HH(c,d,a,b,x[11],16,0x6d9d6122);MD5_HH(b,c,d,a,x[14],23,0xfde5380c);
    MD5_HH(a,b,c,d,x[1],4,0xa4beea44);MD5_HH(d,a,b,c,x[4],11,0x4bdecfa9);MD5_HH(c,d,a,b,x[7],16,0xf6bb4b60);MD5_HH(b,c,d,a,x[10],23,0xbebfbc70);
    MD5_HH(a,b,c,d,x[13],4,0x289b7ec6);MD5_HH(d,a,b,c,x[0],11,0xeaa127fa);MD5_HH(c,d,a,b,x[3],16,0xd4ef3085);MD5_HH(b,c,d,a,x[6],23,0x04881d05);
    MD5_HH(a,b,c,d,x[9],4,0xd9d4d039);MD5_HH(d,a,b,c,x[12],11,0xe6db99e5);MD5_HH(c,d,a,b,x[15],16,0x1fa27cf8);MD5_HH(b,c,d,a,x[2],23,0xc4ac5665);
    MD5_II(a,b,c,d,x[0],6,0xf4292244);MD5_II(d,a,b,c,x[7],10,0x432aff97);MD5_II(c,d,a,b,x[14],15,0xab9423a7);MD5_II(b,c,d,a,x[5],21,0xfc93a039);
    MD5_II(a,b,c,d,x[12],6,0x655b59c3);MD5_II(d,a,b,c,x[3],10,0x8f0ccc92);MD5_II(c,d,a,b,x[10],15,0xffeff47d);MD5_II(b,c,d,a,x[1],21,0x85845dd1);
    MD5_II(a,b,c,d,x[8],6,0x6fa87e4f);MD5_II(d,a,b,c,x[15],10,0xfe2ce6e0);MD5_II(c,d,a,b,x[6],15,0xa3014314);MD5_II(b,c,d,a,x[13],21,0x4e0811a1);
    MD5_II(a,b,c,d,x[4],6,0xf7537e82);MD5_II(d,a,b,c,x[11],10,0xbd3af235);MD5_II(c,d,a,b,x[2],15,0x2ad7d2bb);MD5_II(b,c,d,a,x[9],21,0xeb86d391);
    s[0]+=a; s[1]+=b; s[2]+=c; s[3]+=d;
}
static void md5_hex(const char *input, char *out_hex) {
    size_t len = strlen(input);
    md5_ctx_t ctx;
    ctx.s[0]=0x67452301; ctx.s[1]=0xefcdab89; ctx.s[2]=0x98badcfe; ctx.s[3]=0x10325476;
    ctx.n[0]=ctx.n[1]=0;
    const uint8_t *in = (const uint8_t *)input;
    while (len >= 64) { md5_transform(ctx.s, in); in += 64; len -= 64; ctx.n[0] += 512; }
    uint8_t pad[64]; size_t rem = len;
    memcpy(pad, in, rem);
    pad[rem] = 0x80;
    memset(pad+rem+1, 0, 63-rem);
    ctx.n[0] += (uint32_t)(rem * 8);
    if (rem >= 56) { md5_transform(ctx.s, pad); memset(pad, 0, 56); }
    uint32_t lo = (uint32_t)((strlen(input)) * 8);
    uint32_t hi = (uint32_t)((strlen(input)) >> 29);
    pad[56]=lo&0xff; pad[57]=(lo>>8)&0xff; pad[58]=(lo>>16)&0xff; pad[59]=(lo>>24)&0xff;
    pad[60]=hi&0xff; pad[61]=(hi>>8)&0xff; pad[62]=(hi>>16)&0xff; pad[63]=(hi>>24)&0xff;
    md5_transform(ctx.s, pad);
    uint8_t digest[16];
    for(int i=0;i<4;i++){digest[i*4]=(ctx.s[i])&0xff;digest[i*4+1]=(ctx.s[i]>>8)&0xff;digest[i*4+2]=(ctx.s[i]>>16)&0xff;digest[i*4+3]=(ctx.s[i]>>24)&0xff;}
    for(int i=0;i<16;i++) snprintf(out_hex+i*2,3,"%02x",digest[i]);
    out_hex[32]=0;
}

/* Parse a quoted header value:  key="value"  or  key=value */
static void parse_digest_field(const char *resp, const char *key,
                               char *out, int out_sz)
{
    out[0] = 0;
    const char *p = strstr(resp, key);
    if (!p) return;
    p += strlen(key);
    while (*p == ' ' || *p == '=') p++;
    if (*p == '"') {
        p++;
        int i = 0;
        while (*p && *p != '"' && i < out_sz - 1) out[i++] = *p++;
        out[i] = 0;
    } else {
        int i = 0;
        while (*p && *p != ',' && *p != '\r' && *p != '\n' && i < out_sz - 1)
            out[i++] = *p++;
        out[i] = 0;
    }
}

/* Build Authorization: Digest header line */
static void build_digest_auth(const char *method, const char *uri,
                              const char *username, const char *password,
                              const char *realm, const char *nonce,
                              char *out, int out_sz)
{
    char ha1_input[512], ha2_input[512], resp_input[512];
    char ha1[33], ha2[33], resp[33];

    snprintf(ha1_input, sizeof(ha1_input), "%s:%s:%s", username, realm, password);
    snprintf(ha2_input, sizeof(ha2_input), "%s:%s", method, uri);

    md5_hex(ha1_input, ha1);
    md5_hex(ha2_input, ha2);

    snprintf(resp_input, sizeof(resp_input), "%s:%s:%s", ha1, nonce, ha2);
    md5_hex(resp_input, resp);

    snprintf(out, out_sz,
        "Authorization: Digest username=\"%s\", realm=\"%s\", "
        "nonce=\"%s\", uri=\"%s\", response=\"%s\"\r\n",
        username, realm, nonce, uri, resp);
}

/* ------------------------------------------------------------------ */
/*  TCP helpers                                                        */
/* ------------------------------------------------------------------ */

static int tcp_connect(const char *host, int port)
{
    struct addrinfo hints, *res, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        printf("[rtsp_client] getaddrinfo failed for %s:%d\n", host, port);
        return -1;
    }

    int fd = -1;
    for (rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        printf("[rtsp_client] connect to %s:%d failed\n", host, port);
        return -1;
    }

    /* Set 15s timeout */
    struct timeval tv;
    tv.tv_sec = 15;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));

    return fd;
}

/* Read exactly n bytes */
static int tcp_read_exact(int fd, uint8_t *buf, int len)
{
    int total = 0;
    while (total < len) {
        int r = read(fd, buf + total, len - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1; /* Connection closed */
        total += r;
    }
    return total;
}

/* Send a string */
static int tcp_send(int fd, const char *data, int len)
{
    int total = 0;
    while (total < len) {
        int w = write(fd, data + total, len - total);
        if (w <= 0) return -1;
        total += w;
    }
    return total;
}

/* ------------------------------------------------------------------ */
/*  RTSP message exchange                                              */
/* ------------------------------------------------------------------ */

static int rtsp_send_request(struct rtsp_client_ctx *ctx,
                             const char *method, const char *extra_headers)
{
    char req[2048];
    int len = snprintf(req, sizeof(req),
        "%s %s RTSP/1.0\r\n"
        "CSeq: %d\r\n"
        "User-Agent: LuckfoxRTSP/1.0\r\n"
        "%s"
        "\r\n",
        method, ctx->clean_url, ++ctx->cseq,
        extra_headers ? extra_headers : "");

    return tcp_send(ctx->sock, req, len);
}

/* Read full RTSP response, skip interleaved RTP data if encountered */
static int rtsp_read_response(struct rtsp_client_ctx *ctx,
                              char *resp, int resp_sz)
{
    int total = 0;
    while (total < resp_sz - 1) {
        uint8_t c;
        int r = read(ctx->sock, &c, 1);
        if (r <= 0) return -1;

        if (c == '$') {
            uint8_t hdr[3];
            if (tcp_read_exact(ctx->sock, hdr, 3) < 0) return -1;
            uint16_t pkt_len = ((uint16_t)hdr[1] << 8) | hdr[2];
            uint8_t dummy[4096];
            int to_skip = pkt_len;
            while (to_skip > 0) {
                int chunk = to_skip > (int)sizeof(dummy) ? (int)sizeof(dummy) : to_skip;
                if (tcp_read_exact(ctx->sock, dummy, chunk) < 0) return -1;
                to_skip -= chunk;
            }
            continue;
        }

        resp[total++] = c;
        resp[total] = 0;
        if (total >= 4 && memcmp(resp + total - 4, "\r\n\r\n", 4) == 0)
            break;
    }

    char *cl = strstr(resp, "Content-Length:");
    if (!cl) cl = strstr(resp, "content-length:");
    if (cl) {
        int body_len = atoi(cl + 15);
        if (body_len > 0 && total + body_len < resp_sz) {
            if (tcp_read_exact(ctx->sock, (uint8_t*)resp + total, body_len) < 0)
                return -1;
            total += body_len;
            resp[total] = 0;
        }
    }
    return total;
}

/* Extract Session ID from RTSP response */
static void extract_session(const char *resp, char *session_id, int sz)
{
    const char *s = strstr(resp, "Session:");
    if (!s) s = strstr(resp, "session:");
    if (!s) return;
    s += 8;
    while (*s == ' ') s++;
    int i = 0;
    while (*s && *s != ';' && *s != '\r' && *s != '\n' && i < sz - 1) {
        session_id[i++] = *s++;
    }
    session_id[i] = 0;
}

/* ------------------------------------------------------------------ */
/*  RTP interleaved receiver                                           */
/* ------------------------------------------------------------------ */

static int process_rtp_packet(struct rtsp_client_ctx *ctx,
                              const uint8_t *rtp, int rtp_len)
{
    if (rtp_len < 12) return 0;

    uint8_t cc = rtp[0] & 0x0F;
    uint32_t ts = ((uint32_t)rtp[4] << 24) | ((uint32_t)rtp[5] << 16) |
                  ((uint32_t)rtp[6] << 8)  | rtp[7];

    int hdr_len = 12 + cc * 4;
    if (hdr_len >= rtp_len) return 0;

    const uint8_t *payload = rtp + hdr_len;
    int payload_len = rtp_len - hdr_len;
    if (payload_len <= 0) return 0;

    uint8_t nal_type = payload[0] & 0x1F;
    uint64_t pts_us = (uint64_t)ts * 1000000 / 90000;

    if (nal_type >= 1 && nal_type <= 23) {
        uint8_t start_code[4] = {0x00, 0x00, 0x00, 0x01};
        int total = 4 + payload_len;
        uint8_t *buf = (uint8_t *)malloc(total);
        if (buf) {
            memcpy(buf, start_code, 4);
            memcpy(buf + 4, payload, payload_len);
            ctx->callback(buf, total, pts_us, ctx->userdata);
            free(buf);
        }
    } else if (nal_type == 28) {
        if (payload_len < 2) return 0;
        uint8_t fu_indicator = payload[0];
        uint8_t fu_header = payload[1];
        uint8_t start_bit = (fu_header >> 7) & 0x01;
        uint8_t end_bit   = (fu_header >> 6) & 0x01;
        uint8_t frag_nal_type = fu_header & 0x1F;

        if (start_bit) {
            ctx->fu_len = 0;
            uint8_t nal_hdr = (fu_indicator & 0xE0) | frag_nal_type;
            uint8_t sc[4] = {0,0,0,1};
            memcpy(ctx->fu_buf, sc, 4);
            ctx->fu_buf[4] = nal_hdr;
            ctx->fu_len = 5;
            memcpy(ctx->fu_buf + 5, payload + 2, payload_len - 2);
            ctx->fu_len += (payload_len - 2);
        } else if (ctx->fu_len > 0) {
            if (ctx->fu_len + payload_len - 2 < ctx->fu_capacity) {
                memcpy(ctx->fu_buf + ctx->fu_len, payload + 2, payload_len - 2);
                ctx->fu_len += (payload_len - 2);
                if (end_bit) {
                    ctx->callback(ctx->fu_buf, ctx->fu_len, pts_us, ctx->userdata);
                    ctx->fu_len = 0;
                }
            } else {
                ctx->fu_len = 0; /* Overflow */
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Public API                                                         */
/* ------------------------------------------------------------------ */

rtsp_client_handle rtsp_client_open(const char *url,
                                    rtsp_nal_callback callback,
                                    void *userdata)
{
    struct rtsp_client_ctx *ctx = (struct rtsp_client_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    strncpy(ctx->url,      url, sizeof(ctx->url) - 1);
    strncpy(ctx->orig_url, url, sizeof(ctx->orig_url) - 1);
    
    {
        char h[128], p[256]; int port;
        parse_url(url, h, sizeof(h), &port, p, sizeof(p));
        snprintf(ctx->clean_url, sizeof(ctx->clean_url), "rtsp://%s:%d%s", h, port, p);
    }

    ctx->callback = callback;
    ctx->userdata = userdata;
    ctx->cseq = 0;
    ctx->last_heartbeat = time(NULL);

    parse_credentials(url, ctx->username, sizeof(ctx->username),
                           ctx->password, sizeof(ctx->password));

    char path[256];
    if (parse_url(url, ctx->host, sizeof(ctx->host),
                  &ctx->port, path, sizeof(path)) < 0) {
        free(ctx);
        return NULL;
    }

    ctx->sock = tcp_connect(ctx->host, ctx->port);
    if (ctx->sock < 0) {
        free(ctx);
        return NULL;
    }
 
    ctx->fu_capacity = 1024 * 512;
    ctx->fu_buf = (uint8_t *)malloc(ctx->fu_capacity);
    ctx->fu_len = 0;

    char resp[4096];
    char track_url[1024];
    char saved_url[1024];
    char saved_clean_url[1024];
    char play_extra[1024];
    char auth_hdr[1024];
    char realm[256];
    char nonce[512];
    char *track = NULL;
    char *spps = NULL;

    auth_hdr[0] = 0;
    realm[0] = 0;
    nonce[0] = 0;

    if (rtsp_send_request(ctx, "DESCRIBE",
            "Accept: application/sdp\r\n") < 0) goto fail;
    if (rtsp_read_response(ctx, resp, sizeof(resp)) < 0) goto fail;

    if (strstr(resp, "401")) {
        parse_digest_field(resp, "realm", realm, sizeof(realm));
        parse_digest_field(resp, "nonce", nonce, sizeof(nonce));
        build_digest_auth("DESCRIBE", ctx->clean_url,
                          ctx->username, ctx->password,
                          realm, nonce, auth_hdr, sizeof(auth_hdr));
        char describe_extra[600];
        snprintf(describe_extra, sizeof(describe_extra),
                 "Accept: application/sdp\r\n%s", auth_hdr);
        if (rtsp_send_request(ctx, "DESCRIBE", describe_extra) < 0) goto fail;
        if (rtsp_read_response(ctx, resp, sizeof(resp)) < 0) goto fail;
    }
    printf("[rtsp_client] DESCRIBE ok\n");

    /* Parse SPS/PPS from SDP immediately */
    spps = strstr(resp, "sprop-parameter-sets=");
    if (spps) {
        spps += 21;
        char *comma = strchr(spps, ',');
        if (comma) {
            uint8_t sps[128], pps[64];
            int sps_len = base64_decode(spps, sps);
            int pps_len = base64_decode(comma + 1, pps);
            uint8_t sc[4] = {0,0,0,1};
            uint8_t out[256];
            memcpy(out, sc, 4); memcpy(out+4, sps, sps_len);
            ctx->callback(out, 4+sps_len, 0, ctx->userdata);
            memcpy(out, sc, 4); memcpy(out+4, pps, pps_len);
            ctx->callback(out, 4+pps_len, 0, ctx->userdata);
            printf("[rtsp_client] Sent SPS/PPS from SDP to decoder\n");
        }
    }

    track = strstr(resp, "a=control:track");
    if (!track) track = strstr(resp, "a=control:stream");
    if (track) {
        char *start = strstr(track, "a=control:") + 10;
        char *end = strpbrk(start, "\r\n");
        int tlen = end ? (int)(end - start) : (int)strlen(start);
        if (start[0] == 'r') snprintf(track_url, sizeof(track_url), "%.*s", tlen, start);
        else snprintf(track_url, sizeof(track_url), "%s/%.*s", ctx->clean_url, tlen, start);
    } else {
        snprintf(track_url, sizeof(track_url), "%s", ctx->url);
    }

    strncpy(saved_url, ctx->url, sizeof(saved_url));
    strncpy(saved_clean_url, ctx->clean_url, sizeof(saved_clean_url));
    strncpy(ctx->clean_url, track_url, sizeof(ctx->clean_url));

    {
        char setup_extra[1024];
        char setup_auth[512];
        setup_auth[0] = 0;
        if (auth_hdr[0]) {
            build_digest_auth("SETUP", ctx->clean_url,
                              ctx->username, ctx->password,
                              realm, nonce, setup_auth, sizeof(setup_auth));
        }
        snprintf(setup_extra, sizeof(setup_extra),
                 "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n%s", setup_auth);
        if (rtsp_send_request(ctx, "SETUP", setup_extra) < 0) goto fail;
    }
    if (rtsp_read_response(ctx, resp, sizeof(resp)) < 0) goto fail;
    extract_session(resp, ctx->session_id, sizeof(ctx->session_id));

    strncpy(ctx->url, saved_url, sizeof(saved_url));
    strncpy(ctx->clean_url, saved_clean_url, sizeof(saved_clean_url));

    for (int retry = 0; retry < 2; retry++) {
        if (auth_hdr[0]) {
            char play_auth[512];
            build_digest_auth("PLAY", ctx->clean_url,
                              ctx->username, ctx->password,
                              realm, nonce, play_auth, sizeof(play_auth));
            snprintf(play_extra, sizeof(play_extra),
                "Session: %s\r\nRange: npt=0.000-\r\n%s",
                ctx->session_id, play_auth);
        } else {
            snprintf(play_extra, sizeof(play_extra),
                "Session: %s\r\nRange: npt=0.000-\r\n", ctx->session_id);
        }

        if (rtsp_send_request(ctx, "PLAY", play_extra) < 0) goto fail;
        if (rtsp_read_response(ctx, resp, sizeof(resp)) < 0) goto fail;

        if (strstr(resp, "401")) {
            printf("[rtsp_client] PLAY got 401, retrying with new auth...\n");
            parse_digest_field(resp, "realm", realm, sizeof(realm));
            parse_digest_field(resp, "nonce", nonce, sizeof(nonce));
            build_digest_auth("PLAY", ctx->clean_url,
                              ctx->username, ctx->password,
                              realm, nonce, auth_hdr, sizeof(auth_hdr));
            continue;
        }
        break;
    }

    if (!strstr(resp, "200")) {
        printf("[rtsp_client] PLAY failed:\n%s\n", resp);
        goto fail;
    }
    printf("[rtsp_client] PLAY ok, streaming...\n");

    ctx->running = 1;
    return ctx;

fail:
    close(ctx->sock);
    free(ctx);
    return NULL;
}

int rtsp_client_run(rtsp_client_handle h)
{
    struct rtsp_client_ctx *ctx = (struct rtsp_client_ctx *)h;
    if (!ctx) return -1;

    ctx->running = 1;
    int pkt_count = 0;
    ctx->last_heartbeat = time(NULL);

    while (ctx->running) {
        /* Heartbeat every 30s */
        time_t now = time(NULL);
        if (now - ctx->last_heartbeat >= 30) {
            rtsp_send_request(ctx, "OPTIONS", NULL);
            ctx->last_heartbeat = now;
        }

        uint8_t c;
        struct pollfd pfd = {ctx->sock, POLLIN, 0};
        int pr = poll(&pfd, 1, 1000); /* Wait up to 1s */
        if (pr < 0) break;
        if (pr == 0) continue; /* No data yet */

        if (read(ctx->sock, &c, 1) <= 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            printf("[rtsp_client] read error/eof: %s\n", strerror(errno));
            break;
        }
        if (c != '$') continue;

        uint8_t hdr[3];
        if (tcp_read_exact(ctx->sock, hdr, 3) < 0) {
            printf("[rtsp_client] rtp hdr read error\n");
            break;
        }
        
        uint8_t  channel = hdr[0];
        uint16_t pkt_len = ((uint16_t)hdr[1] << 8) | hdr[2];

        if (++pkt_count % 100 == 0) {
            printf("[rtsp_client] received %d packets...\n", pkt_count);
        }

        if (pkt_len > sizeof(ctx->recv_buf)) {
            printf("[rtsp_client] packet too large: %d bytes\n", pkt_len);
            break;
        }

        /* Read the full RTP packet */
        if (tcp_read_exact(ctx->sock, ctx->recv_buf, pkt_len) < 0) break;

        /* Channel 0 is usually RTP video */
        if (channel == 0) {
            process_rtp_packet(ctx, ctx->recv_buf, pkt_len);
        }
    }

    return 0;
}

void rtsp_client_stop(rtsp_client_handle h)
{
    struct rtsp_client_ctx *ctx = (struct rtsp_client_ctx *)h;
    if (ctx) ctx->running = 0;
}

void rtsp_client_close(rtsp_client_handle h)
{
    struct rtsp_client_ctx *ctx = (struct rtsp_client_ctx *)h;
    if (!ctx) return;

    ctx->running = 0;

    /* Send TEARDOWN */
    char extra[256];
    snprintf(extra, sizeof(extra), "Session: %s\r\n", ctx->session_id);
    rtsp_send_request(ctx, "TEARDOWN", extra);

    if (ctx->fu_buf) free(ctx->fu_buf);
    close(ctx->sock);
    free(ctx);
}
