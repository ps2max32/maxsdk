/* mxsock: sockets for the EE (common/include/mxsock.h). Before each call select
   says whether it can go on, so that nothing here waits. */
#include <irx.h>
#include <loadcore.h>
#include <ps2ip.h>
#include <sifcmd.h>
#include <sysclib.h>
#include <thbase.h>
#include <thsemap.h>
#include <mxsock.h>
#include <mxnet.h>
#include <sifman.h>
#include <intrman.h>
#include <sifrpc.h>

IRX_ID("mxsock", 1, 0);

static struct {
  int fd; /* lwIP's + 1, 0: free */
  int owner; /* its process (MXSOCK_SOCKET), 0: not known */
  int connecting;
  int ended; /* RECV_TO saw the end after data: the next receive says it (END_*) */
} sockets[MXSOCK_SOCKETS];

#define END_CLOSED 1 /* the other side is done: 0 */
#define END_ERROR 2  /* MXSOCK_CLOSED */

static u32 rpc_in[MXSOCK_ARGS + MXSOCK_SEND_MAX / 4] __attribute__((aligned(16)));
static s32 rpc_out[MXSOCK_ANSWER + MXSOCK_MAX / 4] __attribute__((aligned(16)));

static int ready(int fd, int want) {
  fd_set r, w;
  struct timeval now = {0, 0};
  FD_ZERO(&r);
  FD_ZERO(&w);
  if (want & MXSOCK_READ)
    FD_SET(fd, &r);
  if (want & MXSOCK_WRITE)
    FD_SET(fd, &w);
  if (lwip_select(fd + 1, want & MXSOCK_READ ? &r : 0, want & MXSOCK_WRITE ? &w : 0, 0, &now) <= 0)
    return 0;
  return (FD_ISSET(fd, &r) ? MXSOCK_READ : 0) | (FD_ISSET(fd, &w) ? MXSOCK_WRITE : 0);
}

static int add(int fd, int owner) {
  int on = 1;
  for (int s = 0; s < MXSOCK_SOCKETS; s++)
    if (!sockets[s].fd) {
      lwip_ioctl(fd, FIONBIO, &on);
      sockets[s].fd = fd + 1;
      sockets[s].owner = owner;
      sockets[s].connecting = 0;
      sockets[s].ended = 0;
      return s;
    }
  lwip_close(fd);
  return -24;
}

static void address(struct sockaddr_in *a, u32 ip, u32 port) {
  memset(a, 0, sizeof *a);
  a->sin_family = AF_INET;
  a->sin_port = htons(port);
  a->sin_addr.s_addr = ip;
}

static int do_connect(int s, int fd, u32 ip, u32 port) {
  if (!sockets[s].connecting) {
    struct sockaddr_in a;
    address(&a, ip, port);
    if (lwip_connect(fd, (struct sockaddr *)&a, sizeof a) == 0)
      return 0;
    sockets[s].connecting = 1;
    return MXSOCK_AGAIN;
  }
  if (!(ready(fd, MXSOCK_WRITE) & MXSOCK_WRITE))
    return MXSOCK_AGAIN;
  int err = 0, len = sizeof err;
  lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
  sockets[s].connecting = 0;
  return err ? MXSOCK_CLOSED : 0;
}

/* ---- names (MXSOCK_RESOLVE): lwIP's DNS waits, so a thread of its own asks ---- */

enum { L_FREE, L_ASKED, L_BUSY, L_DONE, L_FAILED };
static struct {
  char name[MXSOCK_NAME];
  volatile u8 state;
  volatile u8 orphan; /* the program went (MXSOCK_CLOSE_ALL): free it when done */
  u32 ip;
} look[MXSOCK_LOOKUPS];
static int resolve_sema = -1;

/* No DNS server (a fixed address without net.dns): the gateway, as a home
   router answers DNS */
static void server_or_gateway(void) {
  static struct mxnet_status now;
  if (ip4_addr_get_u32(ip_2_ip4(dns_getserver(0))))
    return;
  mxnet_status(&now);
  if (now.gw) {
    ip_addr_t g;
    memset(&g, 0, sizeof g);
    ip4_addr_set_u32(ip_2_ip4(&g), now.gw);
    dns_setserver(0, &g);
  }
}

static void resolve_thread(void *arg) {
  static char buf[512];
  (void)arg;
  for (;;) {
    WaitSema(resolve_sema);
    server_or_gateway();
    for (int i = 0; i < MXSOCK_LOOKUPS; i++) {
      if (look[i].state != L_ASKED)
        continue;
      look[i].state = L_BUSY;
      struct hostent h, *got = 0;
      int err = 0;
      int n = lwip_gethostbyname_r(look[i].name, &h, buf, sizeof buf, &got, &err);
      if (n == 0 && got && got->h_addr_list[0]) {
        memcpy(&look[i].ip, got->h_addr_list[0], 4);
        look[i].state = L_DONE;
      } else
        look[i].state = L_FAILED;
      if (look[i].orphan)
        look[i].orphan = 0, look[i].state = L_FREE;
    }
  }
}

static int resolve(char *name, s32 *ip) {
  name[MXSOCK_NAME - 1] = 0;
  if (!name[0])
    return MXSOCK_NOTFOUND;
  if (resolve_sema < 0) {
    iop_sema_t sm = {0, 0, 0, MXSOCK_LOOKUPS};
    iop_thread_t t = {TH_C, 0, resolve_thread, 0x1000, 0x58};
    int sema = CreateSema(&sm), id;
    if (sema < 0 || (id = CreateThread(&t)) <= 0 || StartThread(id, 0) < 0)
      return -12;
    resolve_sema = sema;
  }
  int free = -1, old = -1;
  for (int i = 0; i < MXSOCK_LOOKUPS; i++) {
    int st = look[i].state;
    if (st == L_FREE || look[i].orphan) {
      if (st == L_FREE && free < 0)
        free = i;
      continue;
    }
    if (strcmp(look[i].name, name)) {
      if (st == L_DONE || st == L_FAILED)
        old = i; /* nobody came back for it: may be taken */
      continue;
    }
    if (st == L_DONE || st == L_FAILED) {
      look[i].state = L_FREE;
      if (st == L_FAILED)
        return MXSOCK_NOTFOUND;
      *ip = (s32)look[i].ip;
      return 0;
    }
    return MXSOCK_AGAIN;
  }
  if (free < 0)
    free = old;
  if (free < 0)
    return MXSOCK_AGAIN; /* all are being asked: later */
  strcpy(look[free].name, name);
  look[free].state = L_ASKED;
  SignalSema(resolve_sema);
  return MXSOCK_AGAIN;
}

static void resolve_forget(void) {
  for (int i = 0; i < MXSOCK_LOOKUPS; i++) {
    if (look[i].state == L_BUSY)
      look[i].orphan = 1;
    else
      look[i].state = L_FREE;
  }
}

/* ---- the network's state for the kernel (MXSOCK_NET_WATCH) ---- */

static u32 watch_ee; /* where it goes, 0: nobody asked */
static int watch_now; /* write it at the next look, changed or not */
static struct mxnet_status seen __attribute__((aligned(64)));
static struct mxnet_status sent __attribute__((aligned(64)));

/* changed: but the lease, which counts down by itself */
static int differs(const struct mxnet_status *a, const struct mxnet_status *b) {
  return a->link != b->link || a->ip != b->ip || a->mask != b->mask || a->gw != b->gw ||
         a->dns != b->dns || a->dhcp != b->dhcp || memcmp(a->mac, b->mac, 6);
}

/* starts a SIF DMA; its id */
static int to_ee(void *from, u32 ee, u32 size) {
  SifDmaTransfer_t d;
  int st, id;
  d.src = from, d.dest = (void *)ee, d.size = (int)size, d.attr = 0;
  do {
    CpuSuspendIntr(&st);
    id = (int)sceSifSetDma(&d, 1);
    CpuResumeIntr(st);
    if (!id)
      DelayThread(100);
  } while (!id);
  return id;
}

static void watch_send(void) {
  u32 gen = sent.gen + 1;
  sent = seen;
  sent.gen = gen;
  int id = to_ee(&sent, watch_ee, sizeof sent);
  while (sceSifDmaStat(id) >= 0)
    DelayThread(50);
}

/* twice a second: what the stack says now, to the EE when it changed */
static void watch_thread(void *arg) {
  (void)arg;
  for (;;) {
    mxnet_status(&seen);
    if (watch_ee && (watch_now || differs(&seen, &sent))) {
      watch_now = 0;
      watch_send();
    }
    DelayThread(500000);
  }
}

/* is owner one of the processes in p (MXSOCK_CLOSE_ALL) */
static int live(const u8 *p, int owner) {
  for (int i = 0; owner && i < MXSOCK_LIVE && p[i]; i++)
    if (p[i] == owner)
      return 1;
  return 0;
}

/* A stream's data to the EE (MXSOCK_RECV_TO), through two buffers in turn: one
   goes by SIF DMA while the stack fills the other. */
static int recv_to(int s, int fd, u32 ee, u32 len) {
  static u8 second[MXSOCK_MAX] __attribute__((aligned(16)));
  u8 *buf[2] = {(u8 *)(rpc_out + MXSOCK_ANSWER), second};
  int id[2] = {0, 0}, i = 0;
  u32 done = 0;
  if (!len)
    return 0;
  while (done < len) {
    u32 want = len - done > MXSOCK_MAX ? MXSOCK_MAX : len - done;
    if (!(ready(fd, MXSOCK_READ) & MXSOCK_READ))
      break;
    while (id[i] && sceSifDmaStat(id[i]) >= 0)
      DelayThread(50); /* rare: a piece's DMA is far shorter than its copy */
    int n = lwip_recv(fd, buf[i], (int)want, MSG_DONTWAIT);
    if (n <= 0) {
      if (!done)
        return n < 0 ? MXSOCK_CLOSED : 0;
      sockets[s].ended = n < 0 ? END_ERROR : END_CLOSED;
      break;
    }
    id[i] = to_ee(buf[i], ee + done, ((u32)n + 15) & ~15u);
    done += (u32)n;
    if ((u32)n < want)
      break;
    i ^= 1;
  }
  return done ? (int)done : MXSOCK_AGAIN;
}

static void *rpc(int fno, void *data, int size) {
  u32 *a = data;
  u8 *in = (u8 *)(a + MXSOCK_ARGS), *out = (u8 *)(rpc_out + MXSOCK_ANSWER);
  s32 *r = rpc_out;
  (void)size;
  if (fno == MXSOCK_SOCKET) {
    int fd = lwip_socket(AF_INET, a[0] == MXSOCK_UDP ? SOCK_DGRAM : SOCK_STREAM, 0);
    r[0] = fd < 0 ? -24 : add(fd, (int)(a[1] & 0xFF));
    return r;
  }
  if (fno == MXSOCK_CLOSE_ALL) {
    /* a[0] 1: but the sockets of the processes that go on (the bytes from
       a[1]): a parent's stay open when its child ends */
    for (int s = 0; s < MXSOCK_SOCKETS; s++)
      if (sockets[s].fd && !(a[0] == 1 && live((const u8 *)(a + 1), sockets[s].owner))) {
        lwip_close(sockets[s].fd - 1);
        sockets[s].fd = 0;
      }
    resolve_forget();
    r[0] = 0;
    return r;
  }
  if (fno == MXSOCK_RESOLVE) {
    r[0] = resolve((char *)in, &r[1]);
    return r;
  }
  if (fno == MXSOCK_NET_WATCH) {
    static int started;
    watch_ee = a[0] & 0x1FFFFFC0u;
    watch_now = 1;
    if (!started) {
      iop_thread_t t = {TH_C, 0, watch_thread, 0x800, 0x60};
      int id = CreateThread(&t);
      if (id > 0 && StartThread(id, 0) >= 0)
        started = 1;
    }
    r[0] = started ? MXNET_STATUS_VERSION : -12;
    return r;
  }
  if (fno == MXSOCK_NET_CONFIG) {
    struct mxnet_config c;
    memcpy(&c, a, sizeof c);
    r[0] = mxnet_config(&c);
    watch_now = 1;
    return r;
  }
  int s = (int)a[0];
  if (s < 0 || s >= MXSOCK_SOCKETS || !sockets[s].fd) {
    r[0] = MXSOCK_BADF;
    return r;
  }
  int fd = sockets[s].fd - 1, n;
  u32 most = fno == MXSOCK_SEND ? MXSOCK_SEND_MAX : fno == MXSOCK_RECV_TO ? MXSOCK_STREAM_MAX : MXSOCK_MAX;
  u32 len = a[1] > most ? most : a[1];
  if (sockets[s].ended && (fno == MXSOCK_RECV || fno == MXSOCK_RECV_TO)) {
    r[0] = sockets[s].ended == END_ERROR ? MXSOCK_CLOSED : 0;
    return r;
  }
  struct sockaddr_in addr;
  int alen = sizeof addr;
  switch (fno) {
  case MXSOCK_BIND: {
    int on = 1;
    lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    address(&addr, 0, a[1]);
    r[0] = lwip_bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0 ? MXSOCK_CLOSED : 0;
    break;
  }
  case MXSOCK_LISTEN:
    r[0] = lwip_listen(fd, (int)a[1]) < 0 ? MXSOCK_CLOSED : 0;
    break;
  case MXSOCK_ACCEPT:
    if (!(ready(fd, MXSOCK_READ) & MXSOCK_READ)) {
      r[0] = MXSOCK_AGAIN;
      break;
    }
    n = lwip_accept(fd, (struct sockaddr *)&addr, &alen);
    if (n < 0) {
      r[0] = MXSOCK_AGAIN;
      break;
    }
    r[0] = add(n, sockets[s].owner);
    r[1] = (s32)addr.sin_addr.s_addr, r[2] = ntohs(addr.sin_port);
    break;
  case MXSOCK_CONNECT:
    r[0] = do_connect(s, fd, a[1], a[2]);
    break;
  case MXSOCK_SEND:
    if (!(ready(fd, MXSOCK_WRITE) & MXSOCK_WRITE)) {
      r[0] = MXSOCK_AGAIN;
      break;
    }
    n = lwip_send(fd, in, (int)len, MSG_DONTWAIT);
    r[0] = n < 0 ? MXSOCK_CLOSED : n;
    break;
  case MXSOCK_RECV:
    if (!(ready(fd, MXSOCK_READ) & MXSOCK_READ)) {
      r[0] = MXSOCK_AGAIN;
      break;
    }
    n = lwip_recv(fd, out, (int)len, MSG_DONTWAIT);
    r[0] = n < 0 ? MXSOCK_CLOSED : n;
    break;
  case MXSOCK_RECV_TO:
    r[0] = recv_to(s, fd, a[2] & 0x1FFFFFC0u, len);
    break;
  case MXSOCK_SENDTO:
    address(&addr, a[2], a[3]);
    n = lwip_sendto(fd, in, (int)len, 0, (struct sockaddr *)&addr, sizeof addr);
    r[0] = n < 0 ? MXSOCK_AGAIN : n;
    break;
  case MXSOCK_RECVFROM:
    if (!(ready(fd, MXSOCK_READ) & MXSOCK_READ)) {
      r[0] = MXSOCK_AGAIN;
      break;
    }
    n = lwip_recvfrom(fd, out, (int)len, MSG_DONTWAIT, (struct sockaddr *)&addr, &alen);
    r[0] = n < 0 ? MXSOCK_AGAIN : n;
    r[1] = (s32)addr.sin_addr.s_addr, r[2] = ntohs(addr.sin_port);
    break;
  case MXSOCK_CLOSE:
    r[0] = lwip_close(fd) < 0 ? MXSOCK_CLOSED : 0;
    sockets[s].fd = 0;
    break;
  case MXSOCK_POLL:
    r[0] = ready(fd, (int)a[1]);
    if (sockets[s].ended)
      r[0] |= (int)a[1] & MXSOCK_READ;
    break;
  default:
    r[0] = -22;
  }
  return r;
}

/* A wait service: lwIP's select over the sockets asked for, with the timeout. */
static int wait_set(u32 bits, fd_set *set) {
  int top = 0;
  FD_ZERO(set);
  for (int s = 0; s < MXSOCK_SOCKETS; s++)
    if (bits >> s & 1 && sockets[s].fd) {
      FD_SET(sockets[s].fd - 1, set);
      if (sockets[s].fd > top)
        top = sockets[s].fd;
    }
  return top;
}

static u32 wait_ready(u32 bits, fd_set *set) {
  u32 ready = 0;
  for (int s = 0; s < MXSOCK_SOCKETS; s++)
    if (bits >> s & 1 && sockets[s].fd && FD_ISSET(sockets[s].fd - 1, set))
      ready |= 1u << s;
  return ready;
}

static u32 wait_in[MXSOCK_WAITERS][MXSOCK_WAIT_WORDS] __attribute__((aligned(16)));
static s32 wait_out[MXSOCK_WAITERS][MXSOCK_WAIT_WORDS] __attribute__((aligned(16)));

static void *wait_rpc(int fno, void *data, int size) {
  u32 *a = data;
  int i = (int)(a - wait_in[0]) / MXSOCK_WAIT_WORDS;
  s32 *r = wait_out[i];
  fd_set rd, wr;
  (void)fno, (void)size;
  int top = wait_set(a[0], &rd), w = wait_set(a[1], &wr);
  if (w > top)
    top = w;
  u32 us = a[2] > MXSOCK_WAIT_MAX_US ? MXSOCK_WAIT_MAX_US : a[2];
  u32 ends = 0; /* an end RECV_TO keeps can be read at once; select knows nothing of it */
  for (int s = 0; s < MXSOCK_SOCKETS; s++)
    if (a[0] >> s & 1 && sockets[s].fd && sockets[s].ended)
      ends |= 1u << s;
  if (ends)
    us = 0;
  struct timeval t = {0, (long)us};
  int n = top ? lwip_select(top, a[0] ? &rd : 0, a[1] ? &wr : 0, 0, &t) : 0;
  if (!top && us)
    DelayThread(us); /* nothing to wait for: the timeout, as select would */
  u32 rr = n > 0 ? wait_ready(a[0], &rd) : 0;
  for (u32 more = ends & ~rr; n >= 0 && more; more &= more - 1)
    n++;
  r[0] = n < 0 ? MXSOCK_BADF : n;
  r[1] = n > 0 ? (s32)(rr | ends) : 0;
  r[2] = n > 0 ? (s32)wait_ready(a[1], &wr) : 0;
  r[3] = 0;
  return r;
}

static void wait_thread(void *arg) {
  static SifRpcDataQueue_t queue[MXSOCK_WAITERS];
  static SifRpcServerData_t server[MXSOCK_WAITERS];
  int i = (int)arg;
  sceSifSetRpcQueue(&queue[i], GetThreadId());
  sceSifRegisterRpc(&server[i], MXSOCK_WAIT_SID + i, wait_rpc, wait_in[i], 0, 0, &queue[i]);
  sceSifRpcLoop(&queue[i]);
}

static void thread(void *arg) {
  static SifRpcDataQueue_t queue;
  static SifRpcServerData_t server;
  (void)arg;
  sceSifSetRpcQueue(&queue, GetThreadId());
  sceSifRegisterRpc(&server, MXSOCK_SID, rpc, rpc_in, 0, 0, &queue);
  sceSifRpcLoop(&queue);
}

int _start(int argc, char **argv) {
  (void)argc, (void)argv;
  iop_thread_t t = {TH_C, 0, thread, 0x1000, 0x50};
  sceSifInitRpc(0);
  int id = CreateThread(&t);
  if (id <= 0)
    return MODULE_NO_RESIDENT_END;
  StartThread(id, 0);
  for (int i = 0; i < MXSOCK_WAITERS; i++) {
    iop_thread_t w = {TH_C, 0, wait_thread, 0x800, 0x50};
    if ((id = CreateThread(&w)) > 0)
      StartThread(id, (void *)i);
  }
  return MODULE_RESIDENT_END;
}
