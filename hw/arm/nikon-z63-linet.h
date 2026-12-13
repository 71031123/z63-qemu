/*
 * Nikon Z 6III -- Opt-in Virtual NIC + Unprivileged Host Port Forwarder
 * for the CPU3 Linux (li2010) subsystem (-machine li-net=on,li-hostfwd=...).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Why this exists:
 *   Factory li2010 (Linux 4.14.313-ts-aarch64) has CONFIG_TUN=y and
 *   CONFIG_DEVMEM=y built in, with no virtio-mmio/virtio-net/PCI drivers.
 *   This opt-in device exposes a 4 KiB control/doorbell page at 0x0c900000
 *   and a 256 KiB RAM packet ring at 0x0c910000 (64 TX + 64 RX x 2 KiB slots)
 *   carrying raw IPv4 packets to/from Linux's TUN eth0 (10.0.2.15/24, gateway
 *   10.0.2.2), backed by an unprivileged built-in IPv4/ICMP/TCP/UDP gateway
 *   and host port forwarder (tcp:127.0.0.1:<hp>-:<gp>, udp:127.0.0.1:<hp>-:<gp>).
 *   Outbound UDP from guest to 10.0.2.2:<port> is transparently forwarded to
 *   127.0.0.1:<port> so RFC 2435 RTSP/RTP unicast streams reach host clients
 *   (ffprobe/VLC/native RTSP) without requiring slirp, passt, or root TAP.
 */

#ifndef HW_ARM_NIKON_Z63_LINET_H
#define HW_ARM_NIKON_Z63_LINET_H

#include "qemu/main-loop.h"
#include "qemu/sockets.h"
#include "qemu/timer.h"
#include "system/memory.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <fcntl.h>
#include <sys/socket.h>

static void z63_linet_set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

#define Z63_LINET_CTRL_BASE     0x000C900000ULL
#define Z63_LINET_CTRL_SIZE     0x1000
#define Z63_LINET_RING_BASE     0x000C910000ULL
#define Z63_LINET_SLOTS         64
#define Z63_LINET_SLOT_SIZE     2048
#define Z63_LINET_SLOT_MAX_PKT  (Z63_LINET_SLOT_SIZE - 4)
#define Z63_LINET_RING_HALF     (Z63_LINET_SLOTS * Z63_LINET_SLOT_SIZE)
#define Z63_LINET_RING_SIZE     (2 * Z63_LINET_RING_HALF) /* 256 KiB */

#define Z63_LINET_MAGIC         0x5A364E54U /* "Z6NT" */
#define Z63_LINET_GUEST_IP      0x0A00020FU /* 10.0.2.15 */
#define Z63_LINET_GW_IP         0x0A000202U /* 10.0.2.2 */
#define Z63_LINET_MAX_FWDS      16
#define Z63_LINET_MAX_CONNS     32
#define Z63_LINET_TCP_MSS       1440
#define Z63_LINET_TX_BUF_SIZE   (64 * 1024)
#define Z63_LINET_HOST_OUT_MAX  (256 * 1024)

#define Z63_TCP_FIN  0x01
#define Z63_TCP_SYN  0x02
#define Z63_TCP_RST  0x04
#define Z63_TCP_PSH  0x08
#define Z63_TCP_ACK  0x10

typedef enum Z63TcpState {
    Z63_TCP_CLOSED = 0,
    Z63_TCP_SYN_SENT,
    Z63_TCP_ESTABLISHED,
    Z63_TCP_FIN_WAIT,
} Z63TcpState;

typedef struct Z63LiNet Z63LiNet;

typedef struct Z63LiNetFwd {
    Z63LiNet *net;
    bool is_udp;
    uint32_t host_ip;       /* host byte order */
    uint16_t host_port;     /* host byte order */
    uint16_t guest_port;    /* host byte order */
    int fd;                 /* listening TCP fd or bound UDP fd */
} Z63LiNetFwd;

typedef struct Z63LiNetTcpConn {
    Z63LiNet *net;
    Z63TcpState state;
    int fd;
    uint16_t gw_port;       /* 10.0.2.2 ephemeral port (host order) */
    uint16_t guest_port;    /* 10.0.2.15 service port (host order) */
    uint32_t my_seq;        /* next seq to send to guest */
    uint32_t my_acked;      /* highest ACK received from guest */
    uint32_t peer_seq;      /* next seq expected from guest */
    uint16_t peer_win;
    int64_t last_tx_ms;
    int retries;
    bool host_eof;
    bool guest_fin;
    /* Unacked host->guest send buffer: bytes [my_acked .. my_seq) */
    uint8_t tx_buf[Z63_LINET_TX_BUF_SIZE];
    uint32_t tx_buf_len;    /* bytes stored starting at my_acked */
    /* Guest->host buffered output to host fd */
    GByteArray *host_out;
} Z63LiNetTcpConn;

struct Z63LiNet {
    bool enabled;
    bool guest_up;
    bool l2_mode;
    uint8_t guest_mac[6];
    MemoryRegion ctrl_mr;
    MemoryRegion ring_mr;
    uint8_t *ring_ptr;

    uint32_t tx_head;       /* QEMU consumer index in TX ring */
    uint32_t tx_tail;       /* Guest producer index in TX ring */
    uint32_t rx_head;       /* Guest consumer index in RX ring */
    uint32_t rx_tail;       /* QEMU producer index in RX ring */

    uint64_t tx_pkts;
    uint64_t rx_pkts;
    uint64_t tcp_accepts;
    uint64_t udp_fwds;
    uint16_t next_ephemeral;
    uint16_t ip_ident;
    uint32_t last_peer_ip;

    int udp_tx_fd;
    QEMUTimer *tcp_timer;

    unsigned num_fwds;
    Z63LiNetFwd fwds[Z63_LINET_MAX_FWDS];
    Z63LiNetTcpConn conns[Z63_LINET_MAX_CONNS];
};

static uint16_t z63_inet_cksum_add(uint32_t sum, const uint8_t *buf, size_t len)
{
    while (len >= 2) {
        sum += ((uint32_t)buf[0] << 8) | buf[1];
        buf += 2;
        len -= 2;
    }
    if (len == 1) {
        sum += (uint32_t)buf[0] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffffU) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xffffU);
}

static uint32_t z63_pseudo_sum(uint32_t src_ip, uint32_t dst_ip,
                               uint8_t proto, uint16_t l4_len)
{
    uint32_t sum = 0;
    sum += (src_ip >> 16) & 0xffffU;
    sum += src_ip & 0xffffU;
    sum += (dst_ip >> 16) & 0xffffU;
    sum += dst_ip & 0xffffU;
    sum += proto;
    sum += l4_len;
    return sum;
}

static bool z63_linet_rx_has_space(const Z63LiNet *s)
{
    return (uint32_t)(s->rx_tail - s->rx_head) < Z63_LINET_SLOTS;
}

static bool z63_linet_push_rx(Z63LiNet *s, const uint8_t *pkt, size_t len)
{
    if (!s->ring_ptr || len == 0 || len > Z63_LINET_SLOT_MAX_PKT) {
        return false;
    }
    if (!z63_linet_rx_has_space(s)) {
        return false;
    }
    uint32_t idx = s->rx_tail & (Z63_LINET_SLOTS - 1);
    uint8_t *slot = s->ring_ptr + Z63_LINET_RING_HALF +
                    idx * Z63_LINET_SLOT_SIZE;
    stl_le_p(slot, (uint32_t)len);
    memcpy(slot + 4, pkt, len);
    __sync_synchronize();
    s->rx_tail++;
    s->rx_pkts++;
    return true;
}

static const uint8_t Z63_LINET_GW_MAC[6] = {
    0x02, 0x4e, 0x4b, 0x00, 0x00, 0x02
};

static bool z63_linet_send_ipv4(Z63LiNet *s, uint32_t src_ip, uint32_t dst_ip,
                                uint8_t proto, const uint8_t *l4, size_t l4_len)
{
    uint8_t frame[Z63_LINET_SLOT_MAX_PKT];
    size_t eth_hdr = s->l2_mode ? 14 : 0;
    if (eth_hdr + 20 + l4_len > sizeof(frame)) {
        return false;
    }
    if (s->l2_mode) {
        memcpy(frame, s->guest_mac, 6);
        memcpy(frame + 6, Z63_LINET_GW_MAC, 6);
        stw_be_p(frame + 12, 0x0800);
    }
    uint8_t *pkt = frame + eth_hdr;
    memset(pkt, 0, 20);
    pkt[0] = 0x45;
    stw_be_p(pkt + 2, (uint16_t)(20 + l4_len));
    stw_be_p(pkt + 4, ++s->ip_ident);
    stw_be_p(pkt + 6, 0x4000); /* DF */
    pkt[8] = 64;
    pkt[9] = proto;
    stl_be_p(pkt + 12, src_ip);
    stl_be_p(pkt + 16, dst_ip);
    stw_be_p(pkt + 10, z63_inet_cksum_add(0, pkt, 20));
    memcpy(pkt + 20, l4, l4_len);
    return z63_linet_push_rx(s, frame, eth_hdr + 20 + l4_len);
}

static bool z63_linet_send_tcp_seg(Z63LiNet *s, uint16_t src_port,
                                   uint16_t dst_port, uint32_t seq,
                                   uint32_t ack, uint8_t flags, uint16_t win,
                                   const uint8_t *payload, size_t plen)
{
    uint8_t tcp[24 + Z63_LINET_TCP_MSS];
    size_t hlen = (flags & Z63_TCP_SYN) ? 24 : 20;
    if (plen > Z63_LINET_TCP_MSS) {
        plen = Z63_LINET_TCP_MSS;
    }
    memset(tcp, 0, hlen);
    stw_be_p(tcp + 0, src_port);
    stw_be_p(tcp + 2, dst_port);
    stl_be_p(tcp + 4, seq);
    stl_be_p(tcp + 8, ack);
    tcp[12] = (uint8_t)((hlen / 4) << 4);
    tcp[13] = flags;
    stw_be_p(tcp + 14, win);
    if (flags & Z63_TCP_SYN) {
        tcp[20] = 2; /* MSS option */
        tcp[21] = 4;
        stw_be_p(tcp + 22, Z63_LINET_TCP_MSS);
    }
    if (plen > 0) {
        memcpy(tcp + hlen, payload, plen);
    }
    uint32_t psum = z63_pseudo_sum(Z63_LINET_GW_IP, Z63_LINET_GUEST_IP,
                                   IPPROTO_TCP, (uint16_t)(hlen + plen));
    stw_be_p(tcp + 16, z63_inet_cksum_add(psum, tcp, hlen + plen));
    return z63_linet_send_ipv4(s, Z63_LINET_GW_IP, Z63_LINET_GUEST_IP,
                               IPPROTO_TCP, tcp, hlen + plen);
}

static void z63_linet_tcp_update_handlers(Z63LiNetTcpConn *c);

static void z63_linet_tcp_close(Z63LiNetTcpConn *c)
{
    if (c->fd >= 0) {
        qemu_set_fd_handler(c->fd, NULL, NULL, NULL);
        close(c->fd);
        c->fd = -1;
    }
    if (c->host_out) {
        g_byte_array_unref(c->host_out);
        c->host_out = NULL;
    }
    c->state = Z63_TCP_CLOSED;
    c->tx_buf_len = 0;
    c->host_eof = false;
    c->guest_fin = false;
}

static uint16_t z63_linet_tcp_rx_win(const Z63LiNetTcpConn *c)
{
    uint32_t used = c->host_out ? c->host_out->len : 0;
    uint32_t avail = used < Z63_LINET_HOST_OUT_MAX
                     ? (Z63_LINET_HOST_OUT_MAX - used) : 0;
    return (uint16_t)MIN(avail, 65535u);
}

static void z63_linet_tcp_host_write(void *opaque)
{
    Z63LiNetTcpConn *c = opaque;
    if (c->fd < 0 || !c->host_out || c->host_out->len == 0) {
        z63_linet_tcp_update_handlers(c);
        return;
    }
    uint16_t old_win = z63_linet_tcp_rx_win(c);
    ssize_t n = send(c->fd, c->host_out->data, c->host_out->len, MSG_NOSIGNAL);
    if (n > 0) {
        g_byte_array_remove_range(c->host_out, 0, (guint)n);
        uint16_t new_win = z63_linet_tcp_rx_win(c);
        if (old_win == 0 && new_win > 0 && c->state == Z63_TCP_ESTABLISHED) {
            z63_linet_send_tcp_seg(c->net, c->gw_port, c->guest_port,
                                   c->my_seq, c->peer_seq, Z63_TCP_ACK,
                                   new_win, NULL, 0);
        }
    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
               errno != EINTR) {
        z63_linet_send_tcp_seg(c->net, c->gw_port, c->guest_port, c->my_seq,
                               c->peer_seq, Z63_TCP_RST | Z63_TCP_ACK, 0,
                               NULL, 0);
        z63_linet_tcp_close(c);
        return;
    }
    if (c->host_out->len == 0 && c->guest_fin) {
        shutdown(c->fd, SHUT_WR);
        if (c->host_eof) {
            z63_linet_tcp_close(c);
            return;
        }
    }
    z63_linet_tcp_update_handlers(c);
}

static void z63_linet_tcp_host_read(void *opaque)
{
    Z63LiNetTcpConn *c = opaque;
    Z63LiNet *s = c->net;
    if (c->fd < 0 || c->state != Z63_TCP_ESTABLISHED || c->host_eof) {
        return;
    }
    while (z63_linet_rx_has_space(s) &&
           c->tx_buf_len + Z63_LINET_TCP_MSS <= Z63_LINET_TX_BUF_SIZE) {
        uint8_t buf[Z63_LINET_TCP_MSS];
        ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
        if (n > 0) {
            uint32_t seg_seq = c->my_seq;
            memcpy(c->tx_buf + c->tx_buf_len, buf, (size_t)n);
            c->tx_buf_len += (uint32_t)n;
            c->my_seq += (uint32_t)n;
            c->last_tx_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
            c->retries = 0;
            z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port, seg_seq,
                                   c->peer_seq, Z63_TCP_PSH | Z63_TCP_ACK,
                                   z63_linet_tcp_rx_win(c), buf, (size_t)n);
        } else if (n == 0) {
            c->host_eof = true;
            uint32_t fin_seq = c->my_seq;
            c->my_seq++;
            c->state = Z63_TCP_FIN_WAIT;
            c->last_tx_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
            z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port, fin_seq,
                                   c->peer_seq, Z63_TCP_FIN | Z63_TCP_ACK,
                                   65535, NULL, 0);
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                break;
            }
            z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port, c->my_seq,
                                   c->peer_seq, Z63_TCP_RST | Z63_TCP_ACK, 0,
                                   NULL, 0);
            z63_linet_tcp_close(c);
            return;
        }
    }
    z63_linet_tcp_update_handlers(c);
}

static void z63_linet_tcp_update_handlers(Z63LiNetTcpConn *c)
{
    if (c->fd < 0) {
        return;
    }
    IOHandler *rd = NULL;
    IOHandler *wr = NULL;
    if (c->state == Z63_TCP_ESTABLISHED && !c->host_eof &&
        z63_linet_rx_has_space(c->net) &&
        c->tx_buf_len + Z63_LINET_TCP_MSS <= Z63_LINET_TX_BUF_SIZE) {
        rd = z63_linet_tcp_host_read;
    }
    if (c->host_out && c->host_out->len > 0) {
        wr = z63_linet_tcp_host_write;
    }
    qemu_set_fd_handler(c->fd, rd, wr, c);
}

static void z63_linet_tcp_timer_cb(void *opaque)
{
    Z63LiNet *s = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    bool any_active = false;

    for (unsigned i = 0; i < Z63_LINET_MAX_CONNS; i++) {
        Z63LiNetTcpConn *c = &s->conns[i];
        if (c->state == Z63_TCP_CLOSED) {
            continue;
        }
        any_active = true;
        z63_linet_tcp_update_handlers(c);

        if (now - c->last_tx_ms < 250) {
            continue;
        }
        if (c->state == Z63_TCP_SYN_SENT) {
            if (++c->retries > 20) {
                z63_linet_tcp_close(c);
                continue;
            }
            c->last_tx_ms = now;
            z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port, c->my_seq,
                                   0, Z63_TCP_SYN, 65535, NULL, 0);
        } else if (c->state == Z63_TCP_ESTABLISHED && c->tx_buf_len > 0) {
            if (++c->retries > 20) {
                z63_linet_tcp_close(c);
                continue;
            }
            c->last_tx_ms = now;
            size_t chunk = MIN(c->tx_buf_len, (uint32_t)Z63_LINET_TCP_MSS);
            z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port, c->my_acked,
                                   c->peer_seq, Z63_TCP_PSH | Z63_TCP_ACK,
                                   65535, c->tx_buf, chunk);
        } else if (c->state == Z63_TCP_FIN_WAIT) {
            if (++c->retries > 8) {
                z63_linet_tcp_close(c);
                continue;
            }
            c->last_tx_ms = now;
            z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port,
                                   c->my_seq - 1, c->peer_seq,
                                   Z63_TCP_FIN | Z63_TCP_ACK, 65535, NULL, 0);
        }
    }
    if (any_active) {
        timer_mod(s->tcp_timer, now + 50);
    }
}

static void z63_linet_tcp_accept(void *opaque)
{
    Z63LiNetFwd *f = opaque;
    Z63LiNet *s = f->net;
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    memset(&peer, 0, sizeof(peer));
    int cfd = accept(f->fd, (struct sockaddr *)&peer, &plen);
    if (cfd < 0) {
        return;
    }
    if (peer.sin_family == AF_INET && peer.sin_addr.s_addr != 0) {
        s->last_peer_ip = ntohl(peer.sin_addr.s_addr);
    }
    z63_linet_set_nonblock(cfd);
    int one = 1;
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    Z63LiNetTcpConn *slot = NULL;
    for (unsigned i = 0; i < Z63_LINET_MAX_CONNS; i++) {
        if (s->conns[i].state == Z63_TCP_CLOSED) {
            slot = &s->conns[i];
            break;
        }
    }
    if (!slot) {
        close(cfd);
        return;
    }
    memset(slot, 0, sizeof(*slot));
    slot->net = s;
    slot->fd = cfd;
    slot->state = Z63_TCP_SYN_SENT;
    slot->gw_port = (uint16_t)(40000 + (s->next_ephemeral++ % 20000));
    slot->guest_port = f->guest_port;
    slot->my_seq = 0x10000000U + (uint32_t)(s->tcp_accepts * 65537U);
    slot->my_acked = slot->my_seq;
    slot->host_out = g_byte_array_new();
    slot->last_tx_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    s->tcp_accepts++;

    z63_linet_send_tcp_seg(s, slot->gw_port, slot->guest_port, slot->my_seq,
                           0, Z63_TCP_SYN, 65535, NULL, 0);
    timer_mod(s->tcp_timer, slot->last_tx_ms + 50);
}

static void z63_linet_udp_host_read(void *opaque)
{
    Z63LiNetFwd *f = opaque;
    Z63LiNet *s = f->net;
    uint8_t buf[1600];
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    ssize_t n = recvfrom(f->fd, buf, sizeof(buf), 0,
                         (struct sockaddr *)&peer, &plen);
    if (n <= 0) {
        return;
    }
    uint8_t udp[8 + 1600];
    uint16_t src_port = ntohs(peer.sin_port);
    uint16_t ulen = (uint16_t)(8 + n);
    stw_be_p(udp + 0, src_port);
    stw_be_p(udp + 2, f->guest_port);
    stw_be_p(udp + 4, ulen);
    stw_be_p(udp + 6, 0);
    memcpy(udp + 8, buf, (size_t)n);
    uint32_t psum = z63_pseudo_sum(Z63_LINET_GW_IP, Z63_LINET_GUEST_IP,
                                   IPPROTO_UDP, ulen);
    uint16_t csum = z63_inet_cksum_add(psum, udp, ulen);
    stw_be_p(udp + 6, csum ? csum : 0xffffU);
    z63_linet_send_ipv4(s, Z63_LINET_GW_IP, Z63_LINET_GUEST_IP,
                        IPPROTO_UDP, udp, ulen);
}

static void z63_linet_handle_guest_tcp(Z63LiNet *s, const uint8_t *tcp,
                                       size_t len)
{
    if (len < 20) {
        return;
    }
    uint16_t src_port = lduw_be_p(tcp + 0);
    uint16_t dst_port = lduw_be_p(tcp + 2);
    uint32_t seq = ldl_be_p(tcp + 4);
    uint32_t ack = ldl_be_p(tcp + 8);
    size_t doff = ((size_t)(tcp[12] >> 4)) * 4;
    uint8_t flags = tcp[13];
    uint16_t win = lduw_be_p(tcp + 14);
    if (doff < 20 || doff > len) {
        return;
    }
    const uint8_t *payload = tcp + doff;
    size_t plen = len - doff;

    Z63LiNetTcpConn *c = NULL;
    for (unsigned i = 0; i < Z63_LINET_MAX_CONNS; i++) {
        if (s->conns[i].state != Z63_TCP_CLOSED &&
            s->conns[i].gw_port == dst_port &&
            s->conns[i].guest_port == src_port) {
            c = &s->conns[i];
            break;
        }
    }
    if (!c) {
        if (!(flags & Z63_TCP_RST)) {
            z63_linet_send_tcp_seg(s, dst_port, src_port, ack,
                                   seq + (uint32_t)plen +
                                   ((flags & (Z63_TCP_SYN | Z63_TCP_FIN)) ? 1 : 0),
                                   Z63_TCP_RST | Z63_TCP_ACK, 0, NULL, 0);
        }
        return;
    }
    c->peer_win = win;

    if (flags & Z63_TCP_RST) {
        z63_linet_tcp_close(c);
        return;
    }

    if (c->state == Z63_TCP_SYN_SENT) {
        if ((flags & (Z63_TCP_SYN | Z63_TCP_ACK)) == (Z63_TCP_SYN | Z63_TCP_ACK) &&
            ack == c->my_seq + 1) {
            c->my_seq++;
            c->my_acked = c->my_seq;
            c->peer_seq = seq + 1;
            c->state = Z63_TCP_ESTABLISHED;
            c->retries = 0;
            z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port, c->my_seq,
                                   c->peer_seq, Z63_TCP_ACK, 65535, NULL, 0);
            z63_linet_tcp_update_handlers(c);
        }
        return;
    }

    /* Advance acknowledged TX data */
    if (flags & Z63_TCP_ACK) {
        int32_t adv = (int32_t)(ack - c->my_acked);
        if (adv > 0) {
            uint32_t drop = MIN((uint32_t)adv, c->tx_buf_len);
            if (drop > 0) {
                memmove(c->tx_buf, c->tx_buf + drop, c->tx_buf_len - drop);
                c->tx_buf_len -= drop;
            }
            c->my_acked = ack;
            c->retries = 0;
        }
        if (c->state == Z63_TCP_FIN_WAIT && ack == c->my_seq && c->guest_fin &&
            (!c->host_out || c->host_out->len == 0)) {
            z63_linet_tcp_close(c);
            return;
        }
    }

    bool need_ack = false;
    if (plen > 0) {
        uint32_t used = c->host_out ? c->host_out->len : 0;
        uint32_t avail = used < Z63_LINET_HOST_OUT_MAX
                         ? (Z63_LINET_HOST_OUT_MAX - used) : 0;
        if (seq == c->peer_seq) {
            uint32_t accept = MIN((uint32_t)plen, avail);
            if (accept > 0) {
                g_byte_array_append(c->host_out, payload, (guint)accept);
                c->peer_seq += accept;
            }
            need_ack = true;
        } else if ((int32_t)(seq - c->peer_seq) < 0) {
            /* Duplicate or overlapping segment */
            uint32_t overlap = c->peer_seq - seq;
            if (overlap < plen) {
                uint32_t accept = MIN((uint32_t)(plen - overlap), avail);
                if (accept > 0) {
                    g_byte_array_append(c->host_out, payload + overlap,
                                        (guint)accept);
                    c->peer_seq += accept;
                }
            }
            need_ack = true;
        } else {
            need_ack = true;
        }
    }

    if ((flags & Z63_TCP_FIN) && seq + (uint32_t)plen == c->peer_seq) {
        c->peer_seq++;
        c->guest_fin = true;
        need_ack = true;
    }

    if (need_ack) {
        z63_linet_send_tcp_seg(s, c->gw_port, c->guest_port, c->my_seq,
                               c->peer_seq, Z63_TCP_ACK,
                               z63_linet_tcp_rx_win(c), NULL, 0);
    }

    if (c->host_out->len > 0) {
        z63_linet_tcp_host_write(c);
    } else if (c->guest_fin) {
        shutdown(c->fd, SHUT_WR);
        if (!c->host_eof) {
            /* Also send FIN back if host side already closed or let host close */
        } else {
            z63_linet_tcp_close(c);
            return;
        }
    }
    z63_linet_tcp_update_handlers(c);
}

static void z63_linet_handle_dhcp(Z63LiNet *s, const uint8_t *req, size_t len)
{
    /* Minimal RFC 2131 DHCPv4 responder (DISCOVER->OFFER, REQUEST->ACK)
     * so guest udhcpc / LaIfCtrl Wired-LAN DHCP auto-configures 10.0.2.15/24. */
    if (len < 244 || req[0] != 1) { /* BOOTREQUEST */
        return;
    }
    if (req[236] != 99 || req[237] != 130 || req[238] != 83 || req[239] != 99) {
        return;
    }
    uint8_t msg_type = 0;
    size_t pos = 240;
    while (pos < len) {
        uint8_t opt = req[pos++];
        if (opt == 0) {
            continue;
        }
        if (opt == 255) {
            break;
        }
        if (pos >= len) {
            break;
        }
        uint8_t olen = req[pos++];
        if (pos + olen > len) {
            break;
        }
        if (opt == 53 && olen >= 1) {
            msg_type = req[pos];
        }
        pos += olen;
    }
    uint8_t reply_type = 0;
    if (msg_type == 1) {        /* DHCPDISCOVER */
        reply_type = 2;         /* DHCPOFFER */
    } else if (msg_type == 3) { /* DHCPREQUEST */
        reply_type = 5;         /* DHCPACK */
    } else {
        return;
    }

    uint8_t bootp[300];
    memset(bootp, 0, sizeof(bootp));
    bootp[0] = 2;               /* BOOTREPLY */
    bootp[1] = req[1];          /* htype (Ethernet=1) */
    bootp[2] = req[2];          /* hlen (6) */
    memcpy(bootp + 4, req + 4, 4);   /* xid */
    memcpy(bootp + 10, req + 10, 2); /* flags */
    stl_be_p(bootp + 16, Z63_LINET_GUEST_IP); /* yiaddr = 10.0.2.15 */
    stl_be_p(bootp + 20, Z63_LINET_GW_IP);    /* siaddr = 10.0.2.2 */
    memcpy(bootp + 28, req + 28, 16);         /* chaddr */
    bootp[236] = 99; bootp[237] = 130; bootp[238] = 83; bootp[239] = 99;
    size_t o = 240;
    bootp[o++] = 53; bootp[o++] = 1; bootp[o++] = reply_type;
    bootp[o++] = 54; bootp[o++] = 4; stl_be_p(bootp + o, Z63_LINET_GW_IP); o += 4;
    bootp[o++] = 51; bootp[o++] = 4; stl_be_p(bootp + o, 86400U); o += 4;
    bootp[o++] = 1;  bootp[o++] = 4; stl_be_p(bootp + o, 0xFFFFFF00U); o += 4;
    bootp[o++] = 3;  bootp[o++] = 4; stl_be_p(bootp + o, Z63_LINET_GW_IP); o += 4;
    bootp[o++] = 6;  bootp[o++] = 4; stl_be_p(bootp + o, Z63_LINET_GW_IP); o += 4;
    bootp[o++] = 255;

    size_t ulen = 8 + o;
    uint8_t udp[8 + sizeof(bootp)];
    stw_be_p(udp + 0, 67);
    stw_be_p(udp + 2, 68);
    stw_be_p(udp + 4, (uint16_t)ulen);
    stw_be_p(udp + 6, 0);
    memcpy(udp + 8, bootp, o);
    uint32_t dst = 0xFFFFFFFFU;
    uint32_t psum = z63_pseudo_sum(Z63_LINET_GW_IP, dst, IPPROTO_UDP, ulen);
    uint16_t cksum = z63_inet_cksum_add(psum, udp, ulen);
    stw_be_p(udp + 6, cksum ? cksum : 0xFFFF);
    z63_linet_send_ipv4(s, Z63_LINET_GW_IP, dst, IPPROTO_UDP, udp, ulen);
    s->udp_fwds++;
}

static void z63_linet_handle_guest_udp(Z63LiNet *s, uint32_t dst_ip,
                                       const uint8_t *udp, size_t len)
{
    if (len < 8 || s->udp_tx_fd < 0) {
        return;
    }
    uint16_t dst_port = lduw_be_p(udp + 2);
    uint16_t ulen = lduw_be_p(udp + 4);
    if (ulen < 8 || ulen > len) {
        return;
    }
    const uint8_t *payload = udp + 8;
    size_t plen = ulen - 8;

    /* Built-in DHCPv4 server (UDP 67 -> 68) for guest udhcpc / LaIfCtrl */
    if (dst_port == 67) {
        z63_linet_handle_dhcp(s, payload, plen);
        return;
    }

    /* Unicast UDP to gateway 10.0.2.2:<port> -> host 127.0.0.1:<port>
     * (handles RTSP RTP/RTCP unicast directly to host ffprobe/VLC!) */
    if (dst_ip == Z63_LINET_GW_IP) {
        struct sockaddr_in sin;
        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(s->last_peer_ip ? s->last_peer_ip : INADDR_LOOPBACK);
        sin.sin_port = htons(dst_port);
        if (sendto(s->udp_tx_fd, payload, plen, 0,
                   (struct sockaddr *)&sin, sizeof(sin)) >= 0) {
            s->udp_fwds++;
        }
        return;
    }

    /* Multicast UDP (e.g. 239.32.16.8:5004) -> matching udp hostfwd rule */
    if ((dst_ip & 0xF0000000U) == 0xE0000000U) {
        for (unsigned i = 0; i < s->num_fwds; i++) {
            Z63LiNetFwd *f = &s->fwds[i];
            if (f->is_udp && f->guest_port == dst_port) {
                struct sockaddr_in sin;
                memset(&sin, 0, sizeof(sin));
                sin.sin_family = AF_INET;
                sin.sin_addr.s_addr = htonl(f->host_ip ? f->host_ip
                                                       : INADDR_LOOPBACK);
                sin.sin_port = htons(f->host_port);
                if (sendto(s->udp_tx_fd, payload, plen, 0,
                           (struct sockaddr *)&sin, sizeof(sin)) >= 0) {
                    s->udp_fwds++;
                }
            }
        }
    }
}

static void z63_linet_handle_arp(Z63LiNet *s, const uint8_t *arp, size_t len)
{
    if (len < 28) {
        return;
    }
    uint16_t htype = lduw_be_p(arp + 0);
    uint16_t ptype = lduw_be_p(arp + 2);
    uint16_t oper  = lduw_be_p(arp + 6);
    if (htype != 1 || ptype != 0x0800 || arp[4] != 6 || arp[5] != 4 ||
        oper != 1) {
        return;
    }
    uint32_t spa = ldl_be_p(arp + 14);
    uint32_t tpa = ldl_be_p(arp + 24);
    if (tpa != Z63_LINET_GW_IP) {
        return;
    }
    uint8_t reply[42];
    memcpy(reply + 0, arp + 8, 6);
    memcpy(reply + 6, Z63_LINET_GW_MAC, 6);
    stw_be_p(reply + 12, 0x0806);
    uint8_t *r = reply + 14;
    stw_be_p(r + 0, 1);
    stw_be_p(r + 2, 0x0800);
    r[4] = 6;
    r[5] = 4;
    stw_be_p(r + 6, 2); /* ARP Reply */
    memcpy(r + 8, Z63_LINET_GW_MAC, 6);
    stl_be_p(r + 14, Z63_LINET_GW_IP);
    memcpy(r + 18, arp + 8, 6);
    stl_be_p(r + 24, spa);
    z63_linet_push_rx(s, reply, sizeof(reply));
}

static void z63_linet_handle_guest_pkt(Z63LiNet *s, const uint8_t *pkt,
                                       size_t len)
{
    if (s->l2_mode) {
        if (len < 14) {
            return;
        }
        if ((pkt[6] & 1) == 0) {
            memcpy(s->guest_mac, pkt + 6, 6);
        }
        uint16_t ethertype = lduw_be_p(pkt + 12);
        pkt += 14;
        len -= 14;
        if (ethertype == 0x0806) {
            z63_linet_handle_arp(s, pkt, len);
            return;
        }
        if (ethertype != 0x0800) {
            return;
        }
    }
    if (len < 20 || (pkt[0] >> 4) != 4) {
        return;
    }
    size_t ihl = (size_t)(pkt[0] & 0x0f) * 4;
    uint16_t tot_len = lduw_be_p(pkt + 2);
    if (ihl < 20 || tot_len < ihl || tot_len > len) {
        return;
    }
    uint8_t proto = pkt[9];
    uint32_t src_ip = ldl_be_p(pkt + 12);
    uint32_t dst_ip = ldl_be_p(pkt + 16);
    const uint8_t *l4 = pkt + ihl;
    size_t l4_len = tot_len - ihl;

    if (proto == IPPROTO_ICMP && dst_ip == Z63_LINET_GW_IP && l4_len >= 8 &&
        l4[0] == 8) {
        uint8_t reply[Z63_LINET_SLOT_MAX_PKT];
        if (l4_len <= sizeof(reply)) {
            memcpy(reply, l4, l4_len);
            reply[0] = 0; /* Echo Reply */
            reply[2] = 0;
            reply[3] = 0;
            stw_be_p(reply + 2, z63_inet_cksum_add(0, reply, l4_len));
            z63_linet_send_ipv4(s, Z63_LINET_GW_IP, src_ip, IPPROTO_ICMP,
                                reply, l4_len);
        }
        return;
    }
    if (proto == IPPROTO_TCP && dst_ip == Z63_LINET_GW_IP) {
        z63_linet_handle_guest_tcp(s, l4, l4_len);
        return;
    }
    if (proto == IPPROTO_UDP) {
        z63_linet_handle_guest_udp(s, dst_ip, l4, l4_len);
        return;
    }
}

static void z63_linet_drain_tx(Z63LiNet *s)
{
    if (!s->ring_ptr) {
        return;
    }
    uint32_t pending = s->tx_tail - s->tx_head;
    if (pending > Z63_LINET_SLOTS) {
        error_report("Z63_LINET: invalid tx_tail delta=%u (> %u), resyncing tx_head",
                     pending, Z63_LINET_SLOTS);
        s->tx_head = s->tx_tail;
        return;
    }
    uint32_t steps = 0;
    while (s->tx_head != s->tx_tail && steps < Z63_LINET_SLOTS) {
        steps++;
        uint32_t idx = s->tx_head & (Z63_LINET_SLOTS - 1);
        uint8_t *slot = s->ring_ptr + idx * Z63_LINET_SLOT_SIZE;
        uint32_t len = ldl_le_p(slot);
        s->tx_head++;
        s->tx_pkts++;
        if (len > 0 && len <= Z63_LINET_SLOT_MAX_PKT) {
            z63_linet_handle_guest_pkt(s, slot + 4, len);
        }
    }
}

static uint64_t z63_linet_ctrl_read(void *opaque, hwaddr addr, unsigned size)
{
    Z63LiNet *s = opaque;
    switch (addr) {
    case 0x00:
        return Z63_LINET_MAGIC;
    case 0x04:
        return (s->enabled ? 1U : 0U) |
               ((s->rx_head != s->rx_tail) ? 2U : 0U);
    case 0x08:
        return s->guest_up ? 1U : 0U;
    case 0x10:
        return s->tx_head;
    case 0x14:
        return s->tx_tail;
    case 0x18:
        return s->rx_head;
    case 0x1C:
        return s->rx_tail;
    case 0x20:
        return Z63_LINET_GUEST_IP;
    case 0x24:
        return Z63_LINET_GW_IP;
    case 0x28:
        return (uint32_t)s->tx_pkts;
    case 0x2C:
        return (uint32_t)s->rx_pkts;
    case 0x30:
        return (uint32_t)s->tcp_accepts;
    case 0x34:
        return (uint32_t)s->udp_fwds;
    default:
        return 0;
    }
}

static void z63_linet_ctrl_write(void *opaque, hwaddr addr, uint64_t value,
                                 unsigned size)
{
    Z63LiNet *s = opaque;
    switch (addr) {
    case 0x08:
        s->guest_up = (value != 0);
        s->l2_mode = ((value & 2U) != 0);
        if (s->guest_up) {
            error_report("Z63_LINET: guest eth0 is UP (%s, 10.0.2.15/24 gw 10.0.2.2)",
                         s->l2_mode ? "L2 TAP" : "L3 TUN");
        }
        break;
    case 0x14:
        s->tx_tail = (uint32_t)value;
        z63_linet_drain_tx(s);
        break;
    case 0x18: {
        uint32_t next_head = (uint32_t)value;
        if ((uint32_t)(s->rx_tail - next_head) > Z63_LINET_SLOTS) {
            error_report("Z63_LINET: invalid rx_head=%u (rx_tail=%u), clamping",
                         next_head, s->rx_tail);
            next_head = s->rx_tail;
        }
        s->rx_head = next_head;
        for (unsigned i = 0; i < Z63_LINET_MAX_CONNS; i++) {
            if (s->conns[i].state == Z63_TCP_ESTABLISHED) {
                z63_linet_tcp_update_handlers(&s->conns[i]);
            }
        }
        break;
    }
    default:
        break;
    }
}

static const MemoryRegionOps z63_linet_ctrl_ops = {
    .read = z63_linet_ctrl_read,
    .write = z63_linet_ctrl_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static bool z63_linet_add_fwd(Z63LiNet *s, const char *spec, Error **errp)
{
    /* Format: [tcp|udp]:[host_ip]:host_port-[guest_ip]:guest_port */
    if (s->num_fwds >= Z63_LINET_MAX_FWDS) {
        error_setg(errp, "li-hostfwd: too many forwarding rules (max %u)",
                   Z63_LINET_MAX_FWDS);
        return false;
    }
    bool is_udp = false;
    const char *p = spec;
    if (g_str_has_prefix(p, "tcp:")) {
        p += 4;
    } else if (g_str_has_prefix(p, "udp:")) {
        is_udp = true;
        p += 4;
    } else {
        error_setg(errp, "li-hostfwd: rule '%s' must start with tcp: or udp:",
                   spec);
        return false;
    }

    const char *dash = strchr(p, '-');
    if (!dash) {
        error_setg(errp, "li-hostfwd: missing '-' in '%s'", spec);
        return false;
    }
    g_autofree char *host_part = g_strndup(p, (gsize)(dash - p));
    const char *guest_part = dash + 1;

    const char *hcolon = strchr(host_part, ':');
    uint32_t host_ip = INADDR_LOOPBACK;
    int host_port = 0;
    if (hcolon) {
        g_autofree char *ip_str = g_strndup(host_part, (gsize)(hcolon - host_part));
        if (*ip_str) {
            struct in_addr ina;
            if (inet_pton(AF_INET, ip_str, &ina) != 1) {
                error_setg(errp, "li-hostfwd: bad host IP '%s'", ip_str);
                return false;
            }
            host_ip = ntohl(ina.s_addr);
        }
        host_port = atoi(hcolon + 1);
    } else {
        host_port = atoi(host_part);
    }

    const char *gcolon = strchr(guest_part, ':');
    int guest_port = gcolon ? atoi(gcolon + 1) : atoi(guest_part);
    if (host_port <= 0 || host_port > 65535 ||
        guest_port <= 0 || guest_port > 65535) {
        error_setg(errp, "li-hostfwd: invalid ports in '%s'", spec);
        return false;
    }

    int fd = socket(AF_INET, is_udp ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (fd < 0) {
        error_setg_errno(errp, errno, "li-hostfwd: socket() failed");
        return false;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    z63_linet_set_nonblock(fd);

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(host_ip);
    sin.sin_port = htons((uint16_t)host_port);
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) < 0) {
        int e = errno;
        close(fd);
        error_setg_errno(errp, e, "li-hostfwd: bind(%s) failed", spec);
        return false;
    }
    if (!is_udp && listen(fd, 16) < 0) {
        int e = errno;
        close(fd);
        error_setg_errno(errp, e, "li-hostfwd: listen(%s) failed", spec);
        return false;
    }

    Z63LiNetFwd *f = &s->fwds[s->num_fwds++];
    f->net = s;
    f->is_udp = is_udp;
    f->host_ip = host_ip;
    f->host_port = (uint16_t)host_port;
    f->guest_port = (uint16_t)guest_port;
    f->fd = fd;

    qemu_set_fd_handler(fd,
                        is_udp ? z63_linet_udp_host_read : z63_linet_tcp_accept,
                        NULL, f);
    error_report("Z63_LINET: forwarding %s %u.%u.%u.%u:%u -> 10.0.2.15:%u",
                 is_udp ? "UDP" : "TCP",
                 (host_ip >> 24) & 0xff, (host_ip >> 16) & 0xff,
                 (host_ip >> 8) & 0xff, host_ip & 0xff,
                 f->host_port, f->guest_port);
    return true;
}

static void z63_linet_reset(Z63LiNet *s)
{
    if (!s->enabled) {
        return;
    }
    for (unsigned i = 0; i < Z63_LINET_MAX_CONNS; i++) {
        if (s->conns[i].state != Z63_TCP_CLOSED) {
            z63_linet_tcp_close(&s->conns[i]);
        }
    }
    s->guest_up = false;
    s->l2_mode = false;
    s->guest_mac[0] = 0x02; s->guest_mac[1] = 0x4e; s->guest_mac[2] = 0x4b;
    s->guest_mac[3] = 0x5a; s->guest_mac[4] = 0x36; s->guest_mac[5] = 0x33;
    s->tx_head = 0;
    s->tx_tail = 0;
    s->rx_head = 0;
    s->rx_tail = 0;
    if (s->ring_ptr) {
        memset(s->ring_ptr, 0, Z63_LINET_RING_SIZE);
    }
}

static void z63_linet_init(Object *owner, MemoryRegion *sysmem, Z63LiNet *s,
                           const char *hostfwd, Error **errp)
{
    memset(s, 0, sizeof(*s));
    s->udp_tx_fd = -1;
    for (unsigned i = 0; i < Z63_LINET_MAX_CONNS; i++) {
        s->conns[i].fd = -1;
    }
    s->enabled = true;

    memory_region_init_io(&s->ctrl_mr, owner, &z63_linet_ctrl_ops, s,
                          "z63-linet-ctrl", Z63_LINET_CTRL_SIZE);
    memory_region_add_subregion(sysmem, Z63_LINET_CTRL_BASE, &s->ctrl_mr);

    memory_region_init_ram(&s->ring_mr, NULL, "z63-linet-ring",
                           Z63_LINET_RING_SIZE, errp);
    if (*errp) {
        return;
    }
    s->ring_ptr = memory_region_get_ram_ptr(&s->ring_mr);
    memset(s->ring_ptr, 0, Z63_LINET_RING_SIZE);
    memory_region_add_subregion(sysmem, Z63_LINET_RING_BASE, &s->ring_mr);

    s->udp_tx_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (s->udp_tx_fd >= 0) {
        z63_linet_set_nonblock(s->udp_tx_fd);
    }
    s->tcp_timer = timer_new_ms(QEMU_CLOCK_REALTIME, z63_linet_tcp_timer_cb, s);

    if (hostfwd && *hostfwd) {
        g_auto(GStrv) rules = g_strsplit_set(hostfwd, ";/", -1);
        for (size_t i = 0; rules[i] != NULL; i++) {
            g_strstrip(rules[i]);
            if (!*rules[i]) {
                continue;
            }
            if (!z63_linet_add_fwd(s, rules[i], errp)) {
                return;
            }
        }
    }
    error_report("Z63_LINET: virtual NIC enabled (ctrl=0x%" PRIx64
                 ", ring=0x%" PRIx64 ", 256 KiB, guest=10.0.2.15, gw=10.0.2.2)",
                 (uint64_t)Z63_LINET_CTRL_BASE, (uint64_t)Z63_LINET_RING_BASE);
}

#endif /* HW_ARM_NIKON_Z63_LINET_H */
