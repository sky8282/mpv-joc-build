/*
 * ad_joc.c — mpv audio decoder for E-AC-3 JOC, rendered by joc-native (am-hook joc-core).
 *
 * Opt in with --ad=joc.
 * Supports real-time binaural head tracking, room walk, focus, height, 16-channel
 * gains via localhost UDP (--ad-joc-ctrl-port) and 64-float 3D scene telemetry
 * (--ad-joc-scene-port).
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>

#include "config.h"

#include "mpv_talloc.h"
#include "osdep/timer.h"

#include "audio/aframe.h"
#include "audio/chmap.h"
#include "audio/format.h"
#include "common/codecs.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/packet.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "osdep/io.h"

#include "audio/decode/ad_joc.h"
#include "audio/decode/joc_eac3.h"
#include "audio/decode/joc_native.h"

#define OPT_BASE_STRUCT struct ad_joc_params

const struct m_sub_options ad_joc_conf = {
    .opts = (const m_option_t[]) {
        {"binaural", OPT_BOOL(binaural)},
        {"output", OPT_CHOICE(output_mode,
                              {"auto", 0}, {"speaker", 1},
                              {"binaural", 2}, {"objects16", 3})},
        {"hrtf", OPT_STRING(hrtf), .flags = M_OPT_FILE},
        {"layout", OPT_STRING(layout)},
        {"mode", OPT_CHOICE(binaural_mode,
                            {"near", 1}, {"far", 2}, {"mid", 3})},
        {"gain-db", OPT_DOUBLE(gain_db), M_RANGE(-60.0, 12.0)},
        {"int24", OPT_BOOL(int24)},
        {"ctrl-port", OPT_INT(ctrl_port), M_RANGE(0, 65535)},
        {"scene-port", OPT_INT(scene_port), M_RANGE(0, 65535)},
        {0}
    },
    .size = sizeof(struct ad_joc_params),
    .defaults = &(const struct ad_joc_params){
        .binaural = true,
        .output_mode = 0,
        .int24 = false,
        .hrtf = "",
        .layout = "2.0",
        .binaural_mode = 3,
        .gain_db = 0.0,
        .ctrl_port = 0,
        .scene_port = 0,
    },
};

#define JOC_FRAME_SAMPLES 1536
#define PULL_BLOCK 512

/* Binary UDP protocol (little-endian, naturally aligned, no padding) */
#define JOC_CTRL_MAGIC  0x43434F4Au /* "JOCC" */
#define JOC_SCENE_MAGIC 0x53434F4Au /* "JOCS" */
#define JOC_UDP_VERSION 1u

#define JOC_CTRL_FLAG_GAINS   (1u << 0)
#define JOC_CTRL_FLAG_GAIN_DB (1u << 1)
#define JOC_CTRL_FLAG_RESET   (1u << 2)

#define JOC_SCENE_FLAG_BINAURAL  (1u << 0)
#define JOC_SCENE_FLAG_CONFIRMED (1u << 1)

struct joc_ctrl_packet {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t seq;
    float yaw;
    float pitch;
    float roll;
    float x;
    float y;
    float z;
    float focus;
    float height;
    float gain_db;
    float gains[16];
};

struct joc_scene_packet {
    uint32_t magic;
    uint32_t version;
    uint32_t flags;
    uint32_t profile;
    double pts;
    float scene[JOC_SCENE_FLOATS];
};

_Static_assert(sizeof(struct joc_ctrl_packet) == 116, "joc_ctrl_packet size mismatch");
_Static_assert(sizeof(struct joc_scene_packet) == 280, "joc_scene_packet size mismatch");

#ifdef _WIN32
typedef SOCKET joc_sock_t;
#define JOC_INVALID_SOCK INVALID_SOCKET
#define JOC_UDP_MSG_FLAGS 0
#define joc_close_sock(s) closesocket(s)
typedef SRWLOCK joc_mutex_t;
#define JOC_MUTEX_INIT SRWLOCK_INIT
#define joc_mutex_lock(m) AcquireSRWLockExclusive(m)
#define joc_mutex_unlock(m) ReleaseSRWLockExclusive(m)
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
typedef int joc_sock_t;
#define JOC_INVALID_SOCK (-1)
#define JOC_UDP_MSG_FLAGS MSG_DONTWAIT
#define joc_close_sock(s) close(s)
typedef pthread_mutex_t joc_mutex_t;
#define JOC_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
#define joc_mutex_lock(m) pthread_mutex_lock(m)
#define joc_mutex_unlock(m) pthread_mutex_unlock(m)
#endif

struct joc_udp_hub {
    joc_mutex_t lock;
    joc_sock_t fd;
#ifdef _WIN32
    bool wsa_started;
#endif
    int bound_ctrl_port;
    bool initialized;
    uint64_t ctrl_gen;
    uint64_t gain_gen;
    double yaw;
    double pitch;
    double roll;
    double x;
    double y;
    double z;
    double focus;
    double height;
    double gain_db;
    float gains[16];
};

static struct joc_udp_hub g_udp = {
    .lock = JOC_MUTEX_INIT,
    .fd = JOC_INVALID_SOCK,
    .bound_ctrl_port = -1,
    .height = 1.0,
    .gains = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
};

static void udp_reset_state_locked(void)
{
    g_udp.yaw = 0.0;
    g_udp.pitch = 0.0;
    g_udp.roll = 0.0;
    g_udp.x = 0.0;
    g_udp.y = 0.0;
    g_udp.z = 0.0;
    g_udp.focus = 0.0;
    g_udp.height = 1.0;
    for (int i = 0; i < 16; i++)
        g_udp.gains[i] = 1.0f;
}

static void udp_ensure_socket(struct mp_filter *log_f, int ctrl_port, int scene_port)
{
    if (ctrl_port <= 0 && scene_port <= 0)
        return;

    joc_mutex_lock(&g_udp.lock);
#ifdef _WIN32
    if (!g_udp.wsa_started) {
        WSADATA wsa;
        int wsa_err = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (wsa_err != 0) {
            MP_WARN(log_f, "joc udp WSAStartup() failed: %d\n", wsa_err);
            joc_mutex_unlock(&g_udp.lock);
            return;
        }
        g_udp.wsa_started = true;
    }
#endif
    bool need_reopen = (g_udp.fd == JOC_INVALID_SOCK) ||
                       (ctrl_port > 0 && g_udp.bound_ctrl_port != ctrl_port);
    if (need_reopen) {
        if (g_udp.fd != JOC_INVALID_SOCK) {
            joc_close_sock(g_udp.fd);
            g_udp.fd = JOC_INVALID_SOCK;
            g_udp.bound_ctrl_port = -1;
        }
        joc_sock_t sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock == JOC_INVALID_SOCK) {
#ifdef _WIN32
            MP_WARN(log_f, "joc udp socket() failed: %d\n", WSAGetLastError());
#else
            MP_WARN(log_f, "joc udp socket() failed: %s\n", strerror(errno));
#endif
            joc_mutex_unlock(&g_udp.lock);
            return;
        }
#ifdef _WIN32
        u_long nb = 1;
        ioctlsocket(sock, FIONBIO, &nb);
        BOOL connreset = FALSE;
        DWORD bytes_ret = 0;
        WSAIoctl(sock, SIO_UDP_CONNRESET, &connreset, sizeof(connreset),
                 NULL, 0, &bytes_ret, NULL, NULL);
#else
        int fl = fcntl(sock, F_GETFL, 0);
        if (fl >= 0)
            fcntl(sock, F_SETFL, fl | O_NONBLOCK);
#endif
        int reuse = 1;
        setsockopt(sock, SOL_SOCKET, SO_REUSEADDR,
                   (const char *)&reuse, sizeof(reuse));

        if (ctrl_port > 0) {
            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = htons((uint16_t)ctrl_port);
            if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
#ifdef _WIN32
                MP_WARN(log_f, "joc udp bind(127.0.0.1:%d) failed: %d\n",
                        ctrl_port, WSAGetLastError());
#else
                MP_WARN(log_f, "joc udp bind(127.0.0.1:%d) failed: %s\n",
                        ctrl_port, strerror(errno));
#endif
                joc_close_sock(sock);
                joc_mutex_unlock(&g_udp.lock);
                return;
            }
            g_udp.bound_ctrl_port = ctrl_port;
            MP_VERBOSE(log_f, "joc udp control listening on 127.0.0.1:%d\n", ctrl_port);
        } else {
            g_udp.bound_ctrl_port = 0;
        }
        g_udp.fd = sock;
        if (!g_udp.initialized) {
            udp_reset_state_locked();
            g_udp.initialized = true;
        }
    }
    joc_mutex_unlock(&g_udp.lock);
}

static void udp_drain_controls_locked(void)
{
    if (g_udp.fd == JOC_INVALID_SOCK || g_udp.bound_ctrl_port <= 0)
        return;

    struct joc_ctrl_packet pkt;
    for (;;) {
        int n = (int)recvfrom(g_udp.fd, (char *)&pkt, (int)sizeof(pkt),
                              JOC_UDP_MSG_FLAGS, NULL, NULL);
        if (n < 0) {
#ifdef _WIN32
            int err = WSAGetLastError();
            if (err == WSAEINTR || err == WSAECONNRESET)
                continue;
#else
            if (errno == EINTR)
                continue;
#endif
            break;
        }
        if ((size_t)n < sizeof(pkt))
            continue;
        if (pkt.magic != JOC_CTRL_MAGIC || pkt.version != JOC_UDP_VERSION)
            continue;

        if (pkt.flags & JOC_CTRL_FLAG_RESET) {
            udp_reset_state_locked();
        } else {
            g_udp.yaw = (double)pkt.yaw;
            g_udp.pitch = (double)pkt.pitch;
            g_udp.roll = (double)pkt.roll;
            g_udp.x = (double)pkt.x;
            g_udp.y = (double)pkt.y;
            g_udp.z = (double)pkt.z;
            g_udp.focus = (double)pkt.focus;
            g_udp.height = (double)pkt.height;
            if (pkt.flags & JOC_CTRL_FLAG_GAINS) {
                memcpy(g_udp.gains, pkt.gains, sizeof(g_udp.gains));
            }
        }
        g_udp.ctrl_gen++;

        if (pkt.flags & JOC_CTRL_FLAG_GAIN_DB) {
            double gdb = (double)pkt.gain_db;
            if (isfinite(gdb)) {
                if (gdb < -60.0) gdb = -60.0;
                if (gdb > 12.0) gdb = 12.0;
                g_udp.gain_db = gdb;
                g_udp.gain_gen++;
            }
        }
    }
}

struct priv {
    struct mp_decoder public;
    AVCodecContext *avctx;
    AVFrame *avframe;
    AVPacket *avpkt;
    JocStream *stream;
    int out_channels;
    uint32_t profile;        /* 0=near, 1=mid, 2=far */
    struct mp_aframe *fmt;
    struct mp_aframe_pool *pool;
    uint8_t *carry;
    int carry_len;
    int carry_cap;
    float *bed;
    size_t bed_cap;          /* floats */
    int bed_channels;
    bool unsupported_bed;
    uint64_t frames_in;      /* audio frames pushed to the renderer */
    uint64_t samples_out;    /* samples handed to mpv */
    uint64_t last_report;    /* heartbeat bookkeeping */
    double last_stall_log;   /* rate limits the "no output" warning */
    double next_pts;
    bool have_pts;
    bool eof;
    bool binaural;
    uint32_t out_mode;
    bool int24;
    int ctrl_port;
    int scene_port;
    uint64_t applied_ctrl_gen;
    uint64_t applied_gain_gen;
    enum { PATH_UNDECIDED, PATH_JOC, PATH_NATIVE } path;
    struct mp_decoder *native;
    struct mp_codec_params *codec;
    struct mp_frame *probe_packets;
    int num_probe_packets;
    int probe_packet_pos;
    struct mp_frame eof_frame;
    bool eof_pending;
};

static uint32_t map_binaural_profile(int mpv_mode)
{
    /* ad_joc_conf: near=1, far=2, mid=3 -> joc_native: 0=near, 1=mid, 2=far */
    switch (mpv_mode) {
    case 1:  return 0;
    case 2:  return 2;
    default: return 1;
    }
}

static void poll_and_apply_controls(struct priv *p)
{
    if (!p->stream || p->ctrl_port <= 0)
        return;

    bool do_ctrl = false;
    bool do_gain = false;
    double yaw = 0.0, pitch = 0.0, roll = 0.0;
    double x = 0.0, y = 0.0, z = 0.0;
    double focus = 0.0, height = 1.0, gain_db = 0.0;
    float gains[16];

    joc_mutex_lock(&g_udp.lock);
    udp_drain_controls_locked();
    if (g_udp.ctrl_gen != p->applied_ctrl_gen) {
        p->applied_ctrl_gen = g_udp.ctrl_gen;
        yaw = g_udp.yaw;
        pitch = g_udp.pitch;
        roll = g_udp.roll;
        x = g_udp.x;
        y = g_udp.y;
        z = g_udp.z;
        focus = g_udp.focus;
        height = g_udp.height;
        memcpy(gains, g_udp.gains, sizeof(gains));
        do_ctrl = true;
    }
    if (g_udp.gain_gen != p->applied_gain_gen) {
        p->applied_gain_gen = g_udp.gain_gen;
        gain_db = g_udp.gain_db;
        do_gain = true;
    }
    joc_mutex_unlock(&g_udp.lock);

    if (do_ctrl && p->out_mode != JOC_MODE_OBJECTS16) {
        joc_set_controls(p->stream, yaw, pitch, roll, x, y, z, focus, height, gains);
    }
    if (do_gain) {
        joc_set_gain(p->stream, gain_db);
    }
}

static void emit_scene_udp(struct priv *p)
{
    if (!p->stream || p->out_mode == JOC_MODE_OBJECTS16 || p->scene_port <= 0 || p->path != PATH_JOC)
        return;

    struct joc_scene_packet pkt;
    memset(&pkt, 0, sizeof(pkt));
    if (joc_scene(p->stream, pkt.scene) != 1)
        return;

    pkt.magic = JOC_SCENE_MAGIC;
    pkt.version = JOC_UDP_VERSION;
    pkt.flags = (p->binaural ? JOC_SCENE_FLAG_BINAURAL : 0u) | JOC_SCENE_FLAG_CONFIRMED;
    pkt.profile = p->profile;

    if (p->have_pts) {
        int32_t buffered = joc_buffered(p->stream);
        double lead = (buffered > JOC_FRAME_SAMPLES)
                          ? (double)(buffered - JOC_FRAME_SAMPLES)
                          : 0.0;
        pkt.pts = p->next_pts + lead / 48000.0;
    } else {
        pkt.pts = 0.0;
    }

    joc_sock_t fd = JOC_INVALID_SOCK;
    joc_mutex_lock(&g_udp.lock);
    fd = g_udp.fd;
    joc_mutex_unlock(&g_udp.lock);
    if (fd == JOC_INVALID_SOCK)
        return;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons((uint16_t)p->scene_port);
    (void)sendto(fd, (const char *)&pkt, (int)sizeof(pkt), JOC_UDP_MSG_FLAGS,
                 (const struct sockaddr *)&dst, (int)sizeof(dst));
}

static int append(struct priv *p, const uint8_t *data, int len)
{
    if (len <= 0)
        return 0;
    if (p->carry_len + len > p->carry_cap) {
        int cap = p->carry_cap ? p->carry_cap : 65536;
        while (cap < p->carry_len + len)
            cap *= 2;
        p->carry = talloc_realloc(p, p->carry, uint8_t, cap);
        p->carry_cap = cap;
    }
    memcpy(p->carry + p->carry_len, data, len);
    p->carry_len += len;
    return len;
}

static void push_bed(struct priv *p, const uint8_t *data, int bytes)
{
    av_packet_unref(p->avpkt);
    if (av_new_packet(p->avpkt, bytes) < 0)
        return;
    memcpy(p->avpkt->data, data, bytes);

    if (avcodec_send_packet(p->avctx, p->avpkt) < 0)
        return;
    while (avcodec_receive_frame(p->avctx, p->avframe) == 0) {
        int channels = p->avframe->ch_layout.nb_channels;
        int samples = p->avframe->nb_samples;
        if (channels <= 0 || samples <= 0) {
            av_frame_unref(p->avframe);
            continue;
        }
        if (channels != 6 && channels != 8) {
            p->unsupported_bed = true;
            av_frame_unref(p->avframe);
            continue;
        }
        if (p->bed_channels && p->bed_channels != channels) {
            av_frame_unref(p->avframe);
            continue;
        }
        if (!p->bed_channels) {
            p->bed_channels = channels;
            MP_VERBOSE(p->public.f, "bed: %d channel(s), %d samples/frame\n",
                       channels, samples);
        }
        size_t need = (size_t)samples * (size_t)channels;
        if (need > p->bed_cap) {
            p->bed = talloc_realloc(p, p->bed, float, need);
            p->bed_cap = need;
        }
        for (int s = 0; s < samples; ++s) {
            for (int c = 0; c < channels; ++c) {
                const float *plane = (const float *)p->avframe->extended_data[c];
                p->bed[(size_t)s * (size_t)channels + (size_t)c] = plane[s];
            }
        }
        poll_and_apply_controls(p);
        if (joc_push_pcm(p->stream, p->bed, (size_t)samples, (size_t)channels) != 0) {
            MP_ERR(p->public.f, "renderer refused bed PCM (%d ch, %d samples): %s\n",
                   channels, samples, joc_last_error_cstr());
        } else {
            emit_scene_udp(p);
        }
        av_frame_unref(p->avframe);
    }
}

static void feed(struct priv *p, int end_of_stream)
{
    if (!p->stream)
        return;
    for (;;) {
        size_t bytes = joc_eac3_audio_frame_bytes(p->carry, (size_t)p->carry_len, 0,
                                                  end_of_stream);
        if (bytes == 0 || (int)bytes > p->carry_len)
            break;
        poll_and_apply_controls(p);
        if (joc_push_eac3(p->stream, p->carry, bytes) != 0) {
            MP_ERR(p->public.f, "renderer refused an E-AC-3 frame (%zu bytes): %s\n",
                   bytes, joc_last_error_cstr());
            break;
        }
        if (joc_flush_pending(p->stream) != 0) {
            MP_ERR(p->public.f, "renderer flush_pending failed: %s\n",
                   joc_last_error_cstr());
            break;
        }
        p->frames_in++;
        push_bed(p, p->carry, (int)bytes);
        int left = p->carry_len - (int)bytes;
        if (left > 0)
            memmove(p->carry, p->carry + bytes, (size_t)left);
        p->carry_len = left;
    }
}

static float quantize_int24(float v);

static bool emit(struct mp_filter *f)
{
    struct priv *p = f->priv;
    if (!p->stream || !mp_pin_in_needs_data(f->ppins[1]))
        return false;

    poll_and_apply_controls(p);

    struct mp_aframe *frame = mp_aframe_new_ref(p->fmt);
    if (!frame)
        return false;
    if (mp_aframe_pool_allocate(p->pool, frame, PULL_BLOCK) < 0) {
        talloc_free(frame);
        return false;
    }
    uint8_t **data = mp_aframe_get_data_rw(frame);
    if (!data) {
        talloc_free(frame);
        return false;
    }

    int32_t rc = joc_pull(p->stream, (float *)data[0], PULL_BLOCK);
    if (rc < 0) {
        MP_ERR(f, "renderer pull failed: %s\n", joc_last_error_cstr());
        talloc_free(frame);
        return false;
    }
    uint32_t produced = (uint32_t)rc;
    if (produced == 0) {
        const double now = mp_time_sec();
        JocStatus st;
        memset(&st, 0, sizeof(st));
        joc_status(p->stream, &st);
        if (p->carry_len == 0 && st.buffered_frames == 0 &&
            now - p->last_stall_log > 1.0) {
            p->last_stall_log = now;
            MP_WARN(f, "no output: frames_in=%llu frames_out=%llu samples_out=%llu "
                       "buffered=%u carry=%d eof=%d state=%d\n",
                    (unsigned long long)st.frames_in,
                    (unsigned long long)st.frames_out,
                    (unsigned long long)p->samples_out,
                    st.buffered_frames,
                    p->carry_len, p->eof, (int)p->path);
        }
        talloc_free(frame);
        return false;
    }

    /* Stop at the sample the last input frame ends on (trim room tail at EOF). */
    uint64_t total = p->frames_in * JOC_FRAME_SAMPLES;
    uint64_t left = (p->samples_out < total) ? total - p->samples_out : 0;
    if ((uint64_t)produced > left)
        produced = (uint32_t)left;
    if (produced == 0) {
        talloc_free(frame);
        return false;
    }
    if (p->int24) {
        float *s = (float *)data[0];
        for (size_t i = 0; i < (size_t)produced * (size_t)p->out_channels; i++)
            s[i] = quantize_int24(s[i]);
    }
    mp_aframe_set_size(frame, (int)produced);
    mp_aframe_set_pts(frame, p->next_pts);
    p->next_pts += (double)produced / 48000.0;
    p->samples_out += produced;
    if (p->frames_in != p->last_report && p->frames_in % 128 == 0) {
        p->last_report = p->frames_in;
        JocStatus st;
        memset(&st, 0, sizeof(st));
        joc_status(p->stream, &st);
        MP_VERBOSE(f, "frames_in=%llu samples_out=%llu buffered=%u oamd=%u\n",
                   (unsigned long long)p->frames_in,
                   (unsigned long long)p->samples_out,
                   st.buffered_frames,
                   st.oamd_payloads);
    }
    mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_AUDIO, frame));
    return true;
}

static void clear_probe_packets(struct priv *p)
{
    for (int i = p->probe_packet_pos; i < p->num_probe_packets; i++)
        mp_frame_unref(&p->probe_packets[i]);
    p->num_probe_packets = 0;
    p->probe_packet_pos = 0;
}

static bool switch_to_native(struct mp_filter *f, struct priv *p)
{
    if (p->native)
        return true;

    struct mp_decoder_list *all = talloc_zero(NULL, struct mp_decoder_list);
    ad_lavc.add_decoders(all);
    struct mp_decoder_list *sel =
        mp_select_decoders(f->log, all, p->codec->codec, NULL);
    talloc_free(all);
    for (int i = 0; i < sel->num_entries && !p->native; i++)
        p->native = ad_lavc.create(f, p->codec, sel->entries[i].decoder);
    talloc_free(sel);
    if (!p->native) {
        MP_ERR(f, "no native E-AC-3 decoder to fall back to\n");
        return false;
    }

    MP_WARN(f, "this E-AC-3 stream carries no JOC metadata; decoding it with "
               "the default decoder instead\n");
    if (p->stream) {
        joc_close(p->stream);
        p->stream = NULL;
    }
    p->path = PATH_NATIVE;
    return true;
}

static void process_host(struct mp_filter *f, struct priv *p)
{
    if (!switch_to_native(f, p)) {
        mp_filter_internal_mark_failed(f);
        return;
    }

    struct mp_pin *child_in = p->native->f->pins[0];
    struct mp_pin *child_out = p->native->f->pins[1];

    if (mp_pin_can_transfer_data(f->ppins[1], child_out)) {
        struct mp_frame frame = mp_pin_out_read(child_out);
        mp_pin_in_write(f->ppins[1], frame);
    }
    if (p->probe_packet_pos < p->num_probe_packets &&
        mp_pin_in_needs_data(child_in)) {
        struct mp_frame frame = p->probe_packets[p->probe_packet_pos];
        p->probe_packets[p->probe_packet_pos++] = MP_NO_FRAME;
        mp_pin_in_write(child_in, frame);
        if (p->probe_packet_pos == p->num_probe_packets) {
            p->num_probe_packets = 0;
            p->probe_packet_pos = 0;
        }
    } else if (mp_pin_can_transfer_data(child_in, f->ppins[0])) {
        struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
        mp_pin_in_write(child_in, frame);
    }
}

/* True when the renderer saw actual JOC/OAMD payloads rather than plain E-AC-3. */
static bool classify_has_joc(struct priv *p)
{
    if (p->unsupported_bed || !p->stream)
        return false;
    JocStatus st;
    memset(&st, 0, sizeof(st));
    if (joc_status(p->stream, &st) != 0)
        return false;
    return st.frames_out > 0 && st.oamd_payloads > 0 &&
           st.frames_in > (uint64_t)st.missing_joc_frames;
}

static void ad_joc_process(struct mp_filter *f)
{
    struct priv *p = f->priv;

    if (p->path == PATH_NATIVE) {
        process_host(f, p);
        return;
    }
    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

    if (p->eof_pending) {
        if (emit(f))
            return;
        struct mp_frame eof = p->eof_frame;
        p->eof_pending = false;
        p->eof_frame = MP_NO_FRAME;
        mp_pin_in_write(f->ppins[1], eof);
        return;
    }

    /* Drain any already-rendered 512-sample blocks before pulling new packets. */
    if (p->stream && p->path == PATH_JOC && joc_buffered(p->stream) > 0) {
        if (emit(f))
            return;
    }

    struct mp_frame in = mp_pin_out_read(f->ppins[0]);
    if (in.type == MP_FRAME_EOF) {
        if (p->path == PATH_UNDECIDED && p->frames_in > 0) {
            if (classify_has_joc(p)) {
                p->path = PATH_JOC;
                clear_probe_packets(p);
                emit_scene_udp(p);
            } else if (switch_to_native(f, p)) {
                struct mp_pin *child_in = p->native->f->pins[0];
                for (int i = 0; i < p->num_probe_packets; i++) {
                    if (!mp_pin_in_needs_data(child_in))
                        break;
                    struct mp_frame pf = p->probe_packets[i];
                    p->probe_packets[i] = MP_NO_FRAME;
                    mp_pin_in_write(child_in, pf);
                }
                clear_probe_packets(p);
                if (mp_pin_in_needs_data(child_in))
                    mp_pin_in_write(child_in, in);
                else
                    mp_frame_unref(&in);
                process_host(f, p);
                mp_filter_internal_mark_progress(f);
                return;
            }
        }
        if (!p->eof && p->stream) {
            p->eof = true;
            if (p->carry_len > 0) {
                feed(p, 1);
                p->carry_len = 0;
            }
            joc_flush(p->stream);
        }
        p->eof_frame = in;
        p->eof_pending = true;
        if (emit(f))
            return;
        struct mp_frame eof = p->eof_frame;
        p->eof_pending = false;
        p->eof_frame = MP_NO_FRAME;
        mp_pin_in_write(f->ppins[1], eof);
        return;
    }
    if (in.type != MP_FRAME_PACKET) {
        if (in.type)
            MP_ERR(f, "unexpected frame type\n");
        return;
    }

    struct demux_packet *pkt = in.data;
    if (!p->have_pts && pkt->pts != MP_NOPTS_VALUE) {
        p->next_pts = pkt->pts;
        p->have_pts = true;
    }
    bool retained = false;
    if (p->path == PATH_UNDECIDED && p->num_probe_packets < 16) {
        MP_TARRAY_APPEND(p, p->probe_packets, p->num_probe_packets, in);
        retained = true;
    }
    append(p, pkt->buffer, pkt->len);
    feed(p, 0);
    if (!retained)
        talloc_free(pkt);

    if (p->path == PATH_UNDECIDED && (p->unsupported_bed || p->frames_in >= 8)) {
        if (classify_has_joc(p)) {
            p->path = PATH_JOC;
            clear_probe_packets(p);
            emit_scene_udp(p);
        } else {
            process_host(f, p);
            return;
        }
    }

    if (p->path == PATH_JOC && emit(f))
        return;
    mp_filter_internal_mark_progress(f);
}

static void ad_joc_reset(struct mp_filter *f)
{
    struct priv *p = f->priv;
    if (p->path == PATH_UNDECIDED)
        clear_probe_packets(p);
    if (p->stream) {
        if (joc_reset(p->stream) != 0) {
            MP_ERR(f, "cannot reset the renderer after a seek: %s\n",
                   joc_last_error_cstr());
        }
        p->applied_ctrl_gen = 0;
        poll_and_apply_controls(p);
    }
    p->frames_in = 0;
    p->samples_out = 0;
    if (p->avctx)
        avcodec_flush_buffers(p->avctx);
    if (p->path == PATH_NATIVE)
        return;
    p->carry_len = 0;
    p->have_pts = false;
    p->eof = false;
    p->eof_pending = false;
    mp_frame_unref(&p->eof_frame);
    p->bed_channels = 0;
    p->unsupported_bed = false;
}

static void ad_joc_destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;
    clear_probe_packets(p);
    mp_frame_unref(&p->eof_frame);
    if (p->stream) {
        joc_close(p->stream);
        p->stream = NULL;
    }
    if (p->avctx)
        avcodec_free_context(&p->avctx);
    av_frame_free(&p->avframe);
    av_packet_free(&p->avpkt);
}

static const struct mp_filter_info ad_joc_filter = {
    .name = "ad_joc",
    .priv_size = sizeof(struct priv),
    .process = ad_joc_process,
    .reset = ad_joc_reset,
    .destroy = ad_joc_destroy,
};

static float quantize_int24(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (v > 1.0f)
        v = 1.0f;
    else if (v < -1.0f)
        v = -1.0f;
    int32_t scaled = (int32_t)(v * 8388607.0f);
    int32_t written = scaled & 0xFFFFFF;
    if (written & 0x800000)
        written -= 0x1000000;
    return (float)written / 8388608.0f;
}

static bool file_exists(const char *path)
{
    if (!path || !path[0])
        return false;
    FILE *fp = fopen(path, "rb");
    if (!fp)
        return false;
    fclose(fp);
    return true;
}

static bool ends_with_ci(const char *s, const char *suffix)
{
    size_t a = strlen(s), b = strlen(suffix);
    if (a < b)
        return false;
    for (size_t i = 0; i < b; i++) {
        char x = s[a - b + i], y = suffix[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y)
            return false;
    }
    return true;
}

static bool str_eq_ci(const char *a, const char *b)
{
    if (!a || !b)
        return false;
    while (*a && *b) {
        char x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y)
            return false;
    }
    return *a == '\0' && *b == '\0';
}

static char *exe_dir(void *ta)
{
#ifdef _WIN32
    wchar_t wpath[MP_PATH_MAX];
    DWORD len = GetModuleFileNameW(NULL, wpath, MP_PATH_MAX);
    while (len > 0 && wpath[len - 1] != L'\\' && wpath[len - 1] != L'/')
        len--;
    if (len > 0)
        wpath[len - 1] = 0;
    return mp_to_utf8(ta, wpath);
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(NULL, &size);
    if (size == 0)
        return NULL;
    char *buf = talloc_size(ta, size + 1);
    if (_NSGetExecutablePath(buf, &size) != 0) {
        talloc_free(buf);
        return NULL;
    }
    buf[size] = '\0';
    char *slash = strrchr(buf, '/');
    if (slash)
        *slash = '\0';
    return buf;
#else
    (void)ta;
    return NULL;
#endif
}

static char *find_jochrtf(struct mp_filter *da, struct ad_joc_params *opts)
{
    struct priv *p = da->priv;
    if (opts->hrtf && opts->hrtf[0]) {
        char *path = mp_get_user_path(p, da->global, opts->hrtf);
        if (file_exists(path) && ends_with_ci(path, ".jochrtf"))
            return path;
        return opts->hrtf;
    }

    static const char *const names[] = {
        "HRTF/binaural.jochrtf",
        "HRTF/D2.jochrtf",
        "joc-hrtf/binaural.jochrtf",
        "joc-hrtf/D2.jochrtf",
    };
    char *dir = exe_dir(p);
    for (int i = 0; i < MP_ARRAY_SIZE(names); i++) {
        char *cand = dir ? mp_path_join(p, dir, names[i]) : NULL;
        if (file_exists(cand))
            return cand;
        cand = mp_find_config_file(p, da->global, names[i]);
        if (file_exists(cand))
            return cand;
    }
    return NULL;
}

static struct mp_decoder *create(struct mp_filter *parent,
                                 struct mp_codec_params *codec,
                                 const char *decoder)
{
    if (!codec->codec || strcmp(codec->codec, "eac3") != 0)
        return NULL;

    struct mp_filter *da = mp_filter_create(parent, &ad_joc_filter);
    if (!da)
        return NULL;
    mp_filter_add_pin(da, MP_PIN_IN, "in");
    mp_filter_add_pin(da, MP_PIN_OUT, "out");
    da->log = mp_log_new(da, parent->log, NULL);

    (void)decoder;
    struct priv *p = da->priv;
    struct ad_joc_params *opts = mp_get_config_group(p, da->global, &ad_joc_conf);
    const char *layout = (opts->layout && opts->layout[0]) ? opts->layout : "2.0";
    uint32_t mode = JOC_MODE_BINAURAL;
    if (opts->output_mode == 1) {
        mode = JOC_MODE_SPEAKER;
    } else if (opts->output_mode == 2) {
        mode = JOC_MODE_BINAURAL;
    } else if (opts->output_mode == 3) {
        mode = JOC_MODE_OBJECTS16;
    } else if (!opts->binaural) {
        mode = str_eq_ci(layout, "objects16") ? JOC_MODE_OBJECTS16 : JOC_MODE_SPEAKER;
    }
    bool binaural = (mode == JOC_MODE_BINAURAL);
    char *hrtf_path = NULL;
    if (binaural) {
        hrtf_path = find_jochrtf(da, opts);
    }

    const AVCodec *lavc = avcodec_find_decoder(AV_CODEC_ID_EAC3);
    if (!lavc) {
        MP_ERR(da, "libavcodec has no E-AC-3 decoder for the bed\n");
        talloc_free(da);
        return NULL;
    }
    p->avctx = avcodec_alloc_context3(lavc);
    p->avframe = av_frame_alloc();
    p->avpkt = av_packet_alloc();
    if (!p->avctx || !p->avframe || !p->avpkt) {
        talloc_free(da);
        return NULL;
    }
    p->avctx->pkt_timebase = (AVRational){1, 48000};
    av_opt_set_double(p->avctx->priv_data, "drc_scale", 0.0, 0);
    if (avcodec_open2(p->avctx, lavc, NULL) < 0) {
        MP_ERR(da, "cannot open the E-AC-3 bed decoder\n");
        talloc_free(da);
        return NULL;
    }

    p->profile = map_binaural_profile(opts->binaural_mode);
    p->stream = joc_open_file_ex(mode,
                                 opts->gain_db,
                                 p->profile,
                                 1473u,
                                 5.0,
                                 binaural ? hrtf_path : NULL,
                                 layout);
    if (!p->stream) {
        MP_ERR(da, "cannot create joc_native stream: %s\n", joc_last_error_cstr());
        talloc_free(da);
        return NULL;
    }

    uint32_t out_ch = joc_output_channels(p->stream);
    if (out_ch == 0)
        out_ch = 2;
    const char *chmap_str = joc_chmap_cstr(p->stream);
    struct mp_chmap chmap = {0};
    if (!chmap_str || !chmap_str[0] || !mp_chmap_from_str(&chmap, bstr0(chmap_str)) ||
        chmap.num != (int)out_ch) {
        if (out_ch <= 8) {
            mp_chmap_from_channels(&chmap, (int)out_ch);
        } else {
            mp_chmap_set_unknown(&chmap, (int)out_ch);
        }
    }
    p->out_channels = (int)out_ch;

    p->fmt = mp_aframe_create();
    mp_aframe_set_format(p->fmt, AF_FORMAT_FLOAT);
    mp_aframe_set_chmap(p->fmt, &chmap);
    mp_aframe_set_rate(p->fmt, 48000);
    p->pool = mp_aframe_pool_create(p);

    p->public.f = da;
    p->binaural = binaural;
    p->out_mode = mode;
    p->codec = codec;
    p->path = PATH_UNDECIDED;
    p->int24 = opts->int24;
    p->ctrl_port = opts->ctrl_port;
    p->scene_port = opts->scene_port;
    p->applied_ctrl_gen = 0;
    p->applied_gain_gen = 0;

    udp_ensure_socket(da, p->ctrl_port, p->scene_port);
    poll_and_apply_controls(p);

    const char *mode_desc = binaural ? "binaural" :
                            (mode == JOC_MODE_OBJECTS16 ? "objects16" : layout);
    codec->codec_desc = "E-AC-3 JOC (joc_native renderer)";
    MP_VERBOSE(da, "renderer: %s (joc_native v%u), %dch%s%s, ctrl_port=%d, scene_port=%d\n",
               mode_desc,
               joc_version(),
               p->out_channels,
               binaural ? ", hrtf: " : "",
               binaural ? (hrtf_path ? hrtf_path : "embedded:D2.jochrtf") : "",
               p->ctrl_port,
               p->scene_port);
    if (p->int24)
        MP_INFO(da, "int24: quantising the output to the renderer's 24-bit rule\n");
    return &p->public;
}

static void add_decoders(struct mp_decoder_list *list)
{
    mp_add_decoder(list, "eac3", "joc",
                   "E-AC-3 JOC object renderer (joc_native)");
}

const struct mp_decoder_fns ad_joc = {
    .create = create,
    .add_decoders = add_decoders,
};