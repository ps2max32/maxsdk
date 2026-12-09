/* A TCP stream read alone (<mx/net.h>): an HTTP GET, then mx_net_recv in a
   loop (mx_net_wait on MX_NET_AGAIN), with a watchdog thread at MX_PRIO_RT
   that prints, each second, how far it is and the SIF's state; for the
   hang of a recv call that never came back (PCSX2 with PCSX2_NET=sockets).

     p48_netrecv <a.b.c.d> <port> <path> [MiB, 8 [nodog]] */
#include <mx/mem.h>
#include <mx/mx.h>
#include <mx/net.h>
#include <mx/string.h>
#include <mx/thread.h>
#include <mx/timer.h>

extern u32 mx__sif_stuck_detail[8], mx__sif_rx_count;
static volatile u32 calls, bytes, in_recv, in_wait;

static void watchdog(void *arg) {
  (void)arg;
  for (u32 t = 1;; t++) {
    mx_sleep_us(1000000);
    const u32 *d = mx__sif_stuck_detail;
    mx_printf("p48: %us: %u calls, %u KiB, in recv %u, in wait %u; rx %u; stuck %08x server %08x fno %x pkt %u "
              "busy %x state %x tid %u deferred %x\n",
              t, calls, bytes >> 10, in_recv, in_wait, mx__sif_rx_count, d[0], d[1], d[2], d[3], d[4], d[5],
              d[6], d[7]);
  }
}

static u32 num(const char *s) {
  u32 v = 0;
  while (*s >= '0' && *s <= '9')
    v = v * 10 + (u32)(*s++ - '0');
  return v;
}

static u32 ip_of(const char *s) {
  u32 v = 0;
  for (int i = 0; i < 4; i++) {
    v |= num(s) << (8 * i);
    while (*s && *s != '.')
      s++;
    if (*s)
      s++;
  }
  return v;
}

int main(int argc, char **argv) {
  static u8 buf[4096] MX_ALIGNED(64);
  static char req[256];
  if (argc < 4) {
    mx_printf("p48: p48_netrecv <ip> <port> <path> [MiB]\n");
    MX_TEST_END(2);
    return 2;
  }
  u32 want = (argc > 4 ? num(argv[4]) : 8) << 20;
  if (!(argc > 5 && !strcmp(argv[5], "nodog")) && mx_thread_start(watchdog, 0, mx_dma_alloc(16384), 16384, MX_PRIO_RT) < 0)
    mx_printf("p48: no watchdog\n");
  /* an address first (DHCP) */
  for (int i = 0; i < 100; i++) {
    struct mx_net_status ns;
    if (mx_net_status(&ns) == 0 && ns.link && ns.ip && ns.dhcp == MX_NET_DHCP_BOUND)
      break;
    mx_sleep_us(100000);
  }
  int s = mx_net_socket(MX_NET_TCP), r;
  if (s < 0) {
    mx_printf("p48: no socket (%d)\n", s);
    MX_TEST_END(1);
    return 1;
  }
  while ((r = mx_net_connect(s, ip_of(argv[1]), num(argv[2]))) == MX_NET_AGAIN)
    mx_net_wait(0, 1u << s, 100000, 0, 0);
  if (r < 0) {
    mx_printf("p48: connect %d\n", r);
    MX_TEST_END(1);
    return 1;
  }
  int len = mx_snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", argv[3], argv[1]);
  for (int sent = 0; sent < len;) {
    r = mx_net_send(s, req + sent, (u32)(len - sent));
    if (r == MX_NET_AGAIN)
      mx_net_wait(0, 1u << s, 100000, 0, 0);
    else if (r < 0) {
      mx_printf("p48: send %d\n", r);
      MX_TEST_END(1);
      return 1;
    } else
      sent += r;
  }
  u32 t0 = mx_count();
  while (bytes < want) {
    in_recv = 1;
    r = mx_net_recv(s, buf, sizeof buf);
    in_recv = 0;
    calls++;
    if (r == MX_NET_AGAIN) {
      in_wait = 1;
      mx_net_wait(1u << s, 0, 30000000, 0, 0);
      in_wait = 0;
      continue;
    }
    if (r <= 0)
      break;
    bytes += (u32)r;
  }
  u32 ms = (mx_count() - t0) / (MX_EE_HZ / 1000);
  mx_printf("p48: %u KiB in %u ms, %u calls, the last %d\n", bytes >> 10, ms, calls, r);
  mx_net_close(s);
  MX_TEST_END(bytes >= want ? 0 : 1);
  return 0;
}
