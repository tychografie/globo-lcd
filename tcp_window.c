/*
 * tcp_window.c: a TCP receive window that can carry a radio across an ocean
 *
 * TCP can never deliver faster than  window / round-trip time.  The lwIP that
 * ships precompiled with the Arduino core has a 5760-byte window (four
 * segments), so the ceiling is set by distance alone, however good the WiFi:
 *
 *     RTT  30 ms (Europe)      1.5 Mbit/s
 *     RTT 150 ms (US west)     307 kbit/s
 *     RTT 300 ms (Sydney)      154 kbit/s   <- a 128k stream barely fits
 *
 * That is why the long-haul stations lagged: with no headroom, the first lost
 * packet leaves a hole that never gets refilled. It also means the 4..16 s of
 * audio most servers burst at connect time arrives at a trickle.
 *
 * TCP_WND is a compile-time constant inside liblwip.a, but it is enforced in
 * exactly one place at runtime: tcp_recved() clamps the window back to it.
 * So we wrap three functions at link time and leave lwIP itself alone:
 *
 *   tcp_connect   opens the big window on OUTGOING connections (the streams).
 *                 The web server's accepted sockets keep the stock window.
 *                 It also retries a lost packet sooner, see SYN_RTO_TICKS.
 *   tcp_recved    same bookkeeping as the original, with our ceiling.
 *   sys_mbox_new  the socket's receive queue holds 6 packets by default; with
 *                 more than that in flight lwIP would drop the overflow.
 *
 * REQUIRES the --wrap flags in link_flags.txt (tools/ota.sh and the README
 * pass them).
 * Without them everything still builds and runs, just with the stock window.
 * /api/status reports which one is live as net.wnd (5760 = flags missing).
 *
 * Every function here runs under lwIP's core lock, like the ones it wraps.
 */
#include "lwip/opt.h"
#include "lwip/tcp.h"
#include "lwip/sys.h"
#include "lwip/priv/tcp_priv.h"
#include "esp_heap_caps.h"

// 16 segments = 22976 bytes: 612 kbit/s at 300 ms, enough for every station
// from anywhere. Packets wait in internal RAM (~1.6 KB each), so this is also
// the most memory a stalled reader can pin down: about 26 KB.
#define STREAM_WND        (16 * TCP_MSS)
#define STREAM_RECVMBOX   40
// Not worth it if RAM is already tight: fall back to the stock window.
#define STREAM_MIN_HEAP   (64 * 1024)

// lwIP waits 3 s before it repeats a connection request that got lost, and the
// core's connect() gives up after those same 3 s: one lost packet and a healthy
// station counts as dead. RFC 6298 says 1 s. In slow-timer ticks of 500 ms, so
// the first repeat goes out after 0.5..1 s and there's time for two more.
#define SYN_RTO_TICKS     2

// The window streams really get: read by /api/status.
volatile uint32_t g_tcpStreamWnd = TCP_WND;

// Weak: in a build without the --wrap flags these don't exist (and nothing
// calls the wrappers), but the link must still go through.
err_t __real_tcp_connect(struct tcp_pcb* pcb, const ip_addr_t* ip, u16_t port,
                         tcp_connected_fn connected) __attribute__((weak));
err_t __real_sys_mbox_new(sys_mbox_t* mbox, int size) __attribute__((weak));

err_t __wrap_tcp_connect(struct tcp_pcb* pcb, const ip_addr_t* ip, u16_t port,
                         tcp_connected_fn connected) {
  err_t err = __real_tcp_connect(pcb, ip, port, connected);
  if (err != ERR_OK) return err;
  pcb->rto = SYN_RTO_TICKS;
  if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= STREAM_MIN_HEAP) {
    // The SYN already went out advertising TCP_WND. The next packet, our half
    // of the handshake, tells the server the real number, so its opening burst
    // isn't cut to four segments.
    pcb->rcv_wnd = pcb->rcv_ann_wnd = STREAM_WND;
    g_tcpStreamWnd = STREAM_WND;
  } else {
    g_tcpStreamWnd = TCP_WND;
  }
  return err;
}

// lwIP's tcp_recved() with STREAM_WND as the ceiling. A connection that never
// got the big window can't grow past its own: it only gets back what it read.
void __wrap_tcp_recved(struct tcp_pcb* pcb, u16_t len) {
  if (pcb == NULL) return;
  u32_t wnd = (u32_t)pcb->rcv_wnd + len;
  pcb->rcv_wnd = (tcpwnd_size_t)LWIP_MIN(wnd, (u32_t)STREAM_WND);
  if (tcp_update_rcv_ann_wnd(pcb) >= TCP_WND_UPDATE_THRESHOLD) {
    tcp_ack_now(pcb);
    tcp_output(pcb);
  }
}

err_t __wrap_sys_mbox_new(sys_mbox_t* mbox, int size) {
  if (size == DEFAULT_TCP_RECVMBOX_SIZE) size = STREAM_RECVMBOX;
  return __real_sys_mbox_new(mbox, size);
}
