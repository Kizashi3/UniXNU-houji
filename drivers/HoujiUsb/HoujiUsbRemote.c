// SPDX-License-Identifier: BSD-2-Clause-Patent
// Xiaomi 14 (houji, SM8650) iOS 18.6.2 (22G100) Native USB Remote Screen & HID Control Server.
// Listens on loopback-only 127.0.0.1:19850 and [::1]:19850 (reachable from host PC via USB usbmuxd).
// Provides zero-sandbox real-time DPU framebuffer capture and 1:1 multi-touch / button injection.

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/kpi_socket.h>
#include <sys/uio.h>
#include <sys/errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/systm.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern void IOSleep(unsigned milliseconds);
extern kern_return_t thread_terminate(thread_t);
extern void *houji_remote_alloc(size_t bytes);
extern void houji_remote_free(void *ptr, size_t bytes);

extern int houji_display_capture(uint8_t *dst, uint32_t dstCap,
                                 uint32_t scaleDiv, uint32_t fmt,
                                 uint32_t lastSeq,
                                 uint32_t *outW, uint32_t *outH,
                                 uint32_t *outBytes, uint32_t *outSeq);
extern uint32_t houji_display_frame_seq(void);
extern int houji_panel_is_blank(void);
extern void houji_cpu_hotplug_wake_hint(void);

struct HoujiTouchContact {
    uint8_t identifier;
    uint16_t x;
    uint16_t y;
};
_Static_assert(sizeof(struct HoujiTouchContact) == 6, "HoujiTouchContact ABI");

extern int houji_native_touch_inject(const struct HoujiTouchContact *contacts, unsigned count);
extern int houji_native_touch_consumer_report(uint8_t mask);

extern volatile uint32_t native_usb_stats[54];
extern volatile int32_t houji_battery_stats[16];

#define HRMT_MAGIC      0x544d5248u  /* "HRMT" little-endian */
#define HRMT_PORT       19850u
#define HRMT_CMD_INFO   1u
#define HRMT_CMD_FRAME  2u
#define HRMT_CMD_TOUCH  3u
#define HRMT_CMD_BUTTON 4u
#define HRMT_CMD_TAP    5u
#define HRMT_CMD_SWIPE  6u

#define HRMT_MAX_BUF    (10u * 1024u * 1024u) /* 10 MiB covers full 1200x2670 RGB24 (9.61 MB) */

struct HrmtReq {
    uint32_t magic;
    uint16_t cmd;
    uint16_t flags;
    uint32_t arg0;
    uint32_t arg1;
};

struct HrmtResp {
    uint32_t magic;
    int32_t  status;
    uint32_t w;
    uint32_t h;
    uint32_t seq;
    uint32_t payload;
};

struct HrmtInfoPayload {
    uint32_t panel_blank;
    uint32_t usb_irqs;
    uint32_t usb_stage;
    int32_t  batt_raw;
};

struct HrmtTouchWire {
    uint8_t  id;
    uint8_t  pad;
    uint16_t x;
    uint16_t y;
};

struct HrmtSwipeWire {
    uint16_t x1;
    uint16_t y1;
    uint16_t x2;
    uint16_t y2;
    uint16_t dur_ms;
    uint16_t hold_end_ms;
};

static volatile uint32_t gRemoteStarted = 0;
static volatile uint32_t gActiveClients = 0;
#define HRMT_MAX_CLIENTS 4u

static int recvAll(socket_t so, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t left = len;
    while (left > 0) {
        struct iovec iov;
        iov.iov_base = p;
        iov.iov_len = left;
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        size_t got = 0;
        errno_t err = sock_receive(so, &msg, 0, &got);
        if (err != 0 || got == 0) {
            return -1;
        }
        p += got;
        left -= got;
    }
    return 0;
}

static int sendAll(socket_t so, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t left = len;
    while (left > 0) {
        size_t chunk = (left > 65536u) ? 65536u : left;
        struct iovec iov;
        iov.iov_base = (void *)(uintptr_t)p;
        iov.iov_len = chunk;
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        size_t sent = 0;
        errno_t err = sock_send(so, &msg, 0, &sent);
        if (err != 0 || sent == 0) {
            return -1;
        }
        p += sent;
        left -= sent;
    }
    return 0;
}

static void handleClient(socket_t client)
{
    int one = 1;
    int sndbuf = 262144;
    (void)sock_setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)sock_setsockopt(client, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    uint8_t *frameBuf = NULL;
    uint32_t frameCap = 0;

    printf("HOUJI-REMOTE: client connected\n");

    for (;;) {
        struct HrmtReq req;
        if (recvAll(client, &req, sizeof(req)) != 0) {
            break;
        }
        if (req.magic != HRMT_MAGIC) {
            printf("HOUJI-REMOTE: bad magic 0x%x; closing\n", req.magic);
            break;
        }

        struct HrmtResp resp;
        memset(&resp, 0, sizeof(resp));
        resp.magic = HRMT_MAGIC;

        if (req.cmd == HRMT_CMD_INFO) {
            struct HrmtInfoPayload info;
            info.panel_blank = (uint32_t)(houji_panel_is_blank() != 0);
            info.usb_irqs = native_usb_stats[11];
            info.usb_stage = native_usb_stats[0];
            info.batt_raw = houji_battery_stats[1];
            resp.status = 0;
            resp.w = 1200u;
            resp.h = 2670u;
            resp.seq = houji_display_frame_seq();
            resp.payload = (uint32_t)sizeof(info);
            if (sendAll(client, &resp, sizeof(resp)) != 0 ||
                sendAll(client, &info, sizeof(info)) != 0) {
                break;
            }
        } else if (req.cmd == HRMT_CMD_FRAME) {
            uint32_t scaleDiv = req.flags & 0xffu;
            uint32_t fmt = (req.flags >> 8) & 0xffu;
            if (scaleDiv < 1u || scaleDiv > 4u) scaleDiv = 2u;
            if (fmt > 1u) fmt = 0u;
            uint32_t bpp = (fmt == 1u) ? 3u : 2u;
            uint32_t need = (1200u / scaleDiv + 1u) * (2670u / scaleDiv + 1u) * bpp;
            if (need > HRMT_MAX_BUF) need = HRMT_MAX_BUF;
            if (frameCap < need) {
                if (frameBuf) {
                    houji_remote_free(frameBuf, frameCap);
                    frameBuf = NULL;
                    frameCap = 0;
                }
                frameBuf = (uint8_t *)houji_remote_alloc(need);
                if (frameBuf) frameCap = need;
            }
            if (!frameBuf) {
                resp.status = -12;
                if (sendAll(client, &resp, sizeof(resp)) != 0) break;
                continue;
            }
            uint32_t ow = 0, oh = 0, obytes = 0, oseq = 0;
            int rc = houji_display_capture(frameBuf, frameCap, scaleDiv, fmt, req.arg0,
                                           &ow, &oh, &obytes, &oseq);
            resp.status = rc;
            resp.w = ow;
            resp.h = oh;
            resp.seq = oseq;
            resp.payload = (rc == 0) ? obytes : 0u;
            if (sendAll(client, &resp, sizeof(resp)) != 0) break;
            if (resp.payload > 0 && sendAll(client, frameBuf, resp.payload) != 0) break;
        } else if (req.cmd == HRMT_CMD_TOUCH) {
            unsigned count = req.flags;
            if (count > 10u) {
                resp.status = -22;
                if (sendAll(client, &resp, sizeof(resp)) != 0) break;
                break;
            }
            struct HoujiTouchContact contacts[10];
            if (count > 0) {
                struct HrmtTouchWire wire[10];
                if (recvAll(client, wire, count * sizeof(struct HrmtTouchWire)) != 0) break;
                for (unsigned i = 0; i < count; ++i) {
                    contacts[i].identifier = wire[i].id & 0x0fu;
                    contacts[i].x = wire[i].x;
                    contacts[i].y = wire[i].y;
                }
            }
            resp.status = houji_native_touch_inject(count ? contacts : NULL, count);
            if (sendAll(client, &resp, sizeof(resp)) != 0) break;
        } else if (req.cmd == HRMT_CMD_BUTTON) {
            uint8_t mask = (uint8_t)(req.arg0 & 0x07u);
            uint32_t holdMs = req.arg1;
            if ((mask & 1u) && houji_panel_is_blank()) {
                houji_cpu_hotplug_wake_hint();
            }
            if (holdMs == 0) {
                resp.status = houji_native_touch_consumer_report(mask);
            } else {
                if (holdMs > 5000u) holdMs = 5000u;
                resp.status = houji_native_touch_consumer_report(mask);
                IOSleep(holdMs);
                (void)houji_native_touch_consumer_report(0u);
            }
            if (sendAll(client, &resp, sizeof(resp)) != 0) break;
        } else if (req.cmd == HRMT_CMD_TAP) {
            uint32_t holdMs = req.flags ? (uint32_t)req.flags : 50u;
            if (holdMs > 5000u) holdMs = 5000u;
            struct HoujiTouchContact c;
            c.identifier = 0u;
            c.x = (uint16_t)(req.arg0 > 1199u ? 1199u : req.arg0);
            c.y = (uint16_t)(req.arg1 > 2669u ? 2669u : req.arg1);
            resp.status = houji_native_touch_inject(&c, 1u);
            IOSleep(holdMs);
            (void)houji_native_touch_inject(NULL, 0u);
            if (sendAll(client, &resp, sizeof(resp)) != 0) break;
        } else if (req.cmd == HRMT_CMD_SWIPE) {
            struct HrmtSwipeWire sw;
            if (recvAll(client, &sw, sizeof(sw)) != 0) break;
            uint32_t durMs = sw.dur_ms ? (uint32_t)sw.dur_ms : 200u;
            if (durMs < 16u) durMs = 16u;
            if (durMs > 5000u) durMs = 5000u;
            uint32_t holdEnd = sw.hold_end_ms > 3000u ? 3000u : (uint32_t)sw.hold_end_ms;
            /* 120 Hz (~8 ms/step) smooth kernel-timed gesture interpolation */
            uint32_t steps = durMs / 8u;
            if (steps < 2u) steps = 2u;
            if (steps > 400u) steps = 400u;
            int32_t x1 = sw.x1 > 1199u ? 1199 : (int32_t)sw.x1;
            int32_t y1 = sw.y1 > 2669u ? 2669 : (int32_t)sw.y1;
            int32_t x2 = sw.x2 > 1199u ? 1199 : (int32_t)sw.x2;
            int32_t y2 = sw.y2 > 2669u ? 2669 : (int32_t)sw.y2;
            struct HoujiTouchContact c;
            c.identifier = 0u;
            int rc = 0;
            for (uint32_t i = 0; i <= steps; ++i) {
                int32_t cx = x1 + ((x2 - x1) * (int32_t)i) / (int32_t)steps;
                int32_t cy = y1 + ((y2 - y1) * (int32_t)i) / (int32_t)steps;
                c.x = (uint16_t)cx;
                c.y = (uint16_t)cy;
                rc = houji_native_touch_inject(&c, 1u);
                if (i < steps) IOSleep(8u);
            }
            if (holdEnd > 0) {
                /* Emit gentle stationary keepalives while holding (e.g. App Switcher gesture) */
                for (uint32_t t = 0; t < holdEnd; t += 24u) {
                    IOSleep(24u);
                    (void)houji_native_touch_inject(&c, 1u);
                }
            }
            (void)houji_native_touch_inject(NULL, 0u);
            resp.status = rc;
            if (sendAll(client, &resp, sizeof(resp)) != 0) break;
        } else {
            resp.status = -22;
            if (sendAll(client, &resp, sizeof(resp)) != 0) break;
        }
    }

    if (frameBuf) {
        houji_remote_free(frameBuf, frameCap);
    }
    (void)sock_shutdown(client, SHUT_RDWR);
    sock_close(client);
    __atomic_sub_fetch(&gActiveClients, 1u, __ATOMIC_ACQ_REL);
    printf("HOUJI-REMOTE: client disconnected\n");
}

static void clientThread(void *arg, wait_result_t wr)
{
    (void)wr;
    socket_t client = (socket_t)arg;
    handleClient(client);
    thread_terminate(current_thread());
}

static void dispatchClient(socket_t client)
{
    uint32_t cur = __atomic_add_fetch(&gActiveClients, 1u, __ATOMIC_ACQ_REL);
    if (cur > HRMT_MAX_CLIENTS) {
        __atomic_sub_fetch(&gActiveClients, 1u, __ATOMIC_ACQ_REL);
        (void)sock_shutdown(client, SHUT_RDWR);
        sock_close(client);
        return;
    }
    thread_t ct = NULL;
    if (kernel_thread_start(clientThread, (void *)client, &ct) == KERN_SUCCESS) {
        thread_deallocate(ct);
    } else {
        __atomic_sub_fetch(&gActiveClients, 1u, __ATOMIC_ACQ_REL);
        (void)sock_shutdown(client, SHUT_RDWR);
        sock_close(client);
    }
}

static void remoteListenV4(void *arg, wait_result_t wr)
{
    (void)arg;
    (void)wr;
    socket_t srv = NULL;

    for (unsigned attempt = 0; attempt < 180; ++attempt) {
        errno_t err = sock_socket(PF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &srv);
        if (err == 0 && srv != NULL) {
            int one = 1;
            (void)sock_setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof(sin));
            sin.sin_len = sizeof(sin);
            sin.sin_family = AF_INET;
            sin.sin_port = htons((uint16_t)HRMT_PORT);
            sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            err = sock_bind(srv, (const struct sockaddr *)&sin);
            if (err == 0) {
                err = sock_listen(srv, 4);
                if (err == 0) break;
            }
            sock_close(srv);
            srv = NULL;
        }
        IOSleep(1000u);
    }
    if (!srv) {
        printf("HOUJI-REMOTE: failed to bind 127.0.0.1:%u\n", HRMT_PORT);
        thread_terminate(current_thread());
        return;
    }
    printf("HOUJI-REMOTE: listening on 127.0.0.1:%u\n", HRMT_PORT);

    for (;;) {
        socket_t client = NULL;
        struct sockaddr_storage peer;
        memset(&peer, 0, sizeof(peer));
        errno_t err = sock_accept(srv, (struct sockaddr *)&peer, (int)sizeof(peer), 0, NULL, NULL, &client);
        if (err == 0 && client != NULL) {
            dispatchClient(client);
        } else {
            IOSleep(100u);
        }
    }
}

static void remoteListenV6(void *arg, wait_result_t wr)
{
    (void)arg;
    (void)wr;
    socket_t srv = NULL;

    for (unsigned attempt = 0; attempt < 180; ++attempt) {
        errno_t err = sock_socket(PF_INET6, SOCK_STREAM, IPPROTO_TCP, NULL, NULL, &srv);
        if (err == 0 && srv != NULL) {
            int one = 1;
            (void)sock_setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
            (void)sock_setsockopt(srv, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
            struct sockaddr_in6 sin6;
            memset(&sin6, 0, sizeof(sin6));
            sin6.sin6_len = sizeof(sin6);
            sin6.sin6_family = AF_INET6;
            sin6.sin6_port = htons((uint16_t)HRMT_PORT);
            sin6.sin6_addr.s6_addr[15] = 1; /* ::1 loopback */
            err = sock_bind(srv, (const struct sockaddr *)&sin6);
            if (err == 0) {
                err = sock_listen(srv, 4);
                if (err == 0) break;
            }
            sock_close(srv);
            srv = NULL;
        }
        IOSleep(1000u);
    }
    if (!srv) {
        printf("HOUJI-REMOTE: failed to bind [::1]:%u\n", HRMT_PORT);
        thread_terminate(current_thread());
        return;
    }
    printf("HOUJI-REMOTE: listening on [::1]:%u\n", HRMT_PORT);

    for (;;) {
        socket_t client = NULL;
        struct sockaddr_storage peer;
        memset(&peer, 0, sizeof(peer));
        errno_t err = sock_accept(srv, (struct sockaddr *)&peer, (int)sizeof(peer), 0, NULL, NULL, &client);
        if (err == 0 && client != NULL) {
            dispatchClient(client);
        } else {
            IOSleep(100u);
        }
    }
}

void houji_usb_remote_start(void)
{
    uint32_t enabled = 1u;
    if (PE_parse_boot_argn("houji-remote", &enabled, sizeof(enabled)) && enabled == 0u) {
        printf("HOUJI-REMOTE: disabled by boot-arg houji-remote=0\n");
        return;
    }
    if (__atomic_exchange_n(&gRemoteStarted, 1u, __ATOMIC_ACQ_REL)) {
        return;
    }
    thread_t t4 = NULL, t6 = NULL;
    if (kernel_thread_start(remoteListenV4, NULL, &t4) == KERN_SUCCESS) {
        thread_deallocate(t4);
    }
    if (kernel_thread_start(remoteListenV6, NULL, &t6) == KERN_SUCCESS) {
        thread_deallocate(t6);
    }
}
