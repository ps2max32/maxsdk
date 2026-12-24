/* mxsock: sockets for the EE, on lwIP on the IOP.

   No call of MXSOCK_SID waits: one that cannot go on now answers MXSOCK_AGAIN, so
   the service cannot hang and a game can poll each frame. To wait, the EE asks one
   of the MXSOCK_WAITERS wait services (MXSOCK_WAIT_SID + i, each its own IOP
   thread): it answers when one of the sockets can go on, or after the timeout, at
   most MXSOCK_WAIT_MAX_US, so it never holds the EE's call for long. Meanwhile the
   EE's thread sleeps and the other calls go on. Addresses are IPv4 in network
   order, ports in host order.

   A call's arguments are MXSOCK_ARGS words, then its data; the answer is
   MXSOCK_ANSWER words, then its data. */
#ifndef MXSOCK_H
#define MXSOCK_H

#define MXSOCK_SID 0x4D58534B /* "MXSK" */
#define MXSOCK_ARGS 8
#define MXSOCK_ANSWER 4
#define MXSOCK_MAX 4096u /* bytes of data in one call, but for the two below */
#ifndef MXSOCK_SEND_MAX
#define MXSOCK_SEND_MAX 5840u /* in one MXSOCK_SEND: what mxnet's TCP_SND_BUF takes */
#endif
#ifndef MXSOCK_STREAM_MAX
#define MXSOCK_STREAM_MAX 32768u /* in one MXSOCK_RECV_TO */
#endif
#define MXSOCK_SOCKETS 32
#define MXSOCK_LIVE 16 /* processes in MXSOCK_CLOSE_ALL */

#define MXSOCK_AGAIN (-11)
#define MXSOCK_CLOSED (-104) /* by the other side, or an error on the connection */
#define MXSOCK_BADF (-9)

/* The wait services: in, MXSOCK_WAIT_WORDS words: the sockets to read (bit s for
   socket s), those to write, the timeout in microseconds; answer, the same size:
   how many are ready (or < 0), those that can read, those that can write. */
#define MXSOCK_WAIT_SID 0x4D585357 /* "MXSW", + 0 .. MXSOCK_WAITERS - 1 */
#define MXSOCK_WAITERS 4
#define MXSOCK_WAIT_WORDS 4
#define MXSOCK_WAIT_MAX_US 100000u

#define MXSOCK_TCP 1
#define MXSOCK_UDP 2

/* for MXSOCK_POLL */
#define MXSOCK_READ 1
#define MXSOCK_WRITE 2

enum {
  MXSOCK_SOCKET,  /* type, its process (1-255, 0: not known; kernel version 51);
                     answer: socket */
  MXSOCK_BIND,    /* socket, port */
  MXSOCK_LISTEN,  /* socket, backlog */
  MXSOCK_ACCEPT,  /* socket; answer: socket (of the listening one's process), ip,
                     port */
  MXSOCK_CONNECT, /* socket, ip, port: AGAIN until it is up, then 0 */
  MXSOCK_SEND,    /* socket, size, data; answer: bytes taken */
  MXSOCK_RECV,    /* socket, size; answer: bytes, data; 0 at the end */
  MXSOCK_SENDTO,  /* socket, size, ip, port, data; answer: bytes */
  MXSOCK_RECVFROM, /* socket, size; answer: bytes, ip, port, data */
  MXSOCK_CLOSE,   /* socket */
  MXSOCK_POLL,    /* socket, MXSOCK_READ | MXSOCK_WRITE; answer: those ready */
  MXSOCK_CLOSE_ALL, /* what a program left open: 0, every socket; or (kernel
                       version 51) 1, then up to MXSOCK_LIVE processes (bytes, 0
                       ends the list): every socket but those of these processes */
  /* kernel version 30 (common/include/mxnet.h): the EE address of a struct
     mxnet_status (64-byte aligned), written now and at each change from
     then on; answer: MXNET_STATUS_VERSION */
  MXSOCK_NET_WATCH,
  MXSOCK_NET_CONFIG, /* a struct mxnet_config */
  /* a host's name to its address, by lwIP's DNS (the server: mxnet_config's dns,
     or DHCP's): data, the name (at most MXSOCK_NAME bytes with its 0); answer 0
     and the address, AGAIN while it is asked (the same name again later),
     MXSOCK_NOTFOUND. The IOP's resolver thread holds MXSOCK_LOOKUPS names and asks
     them one after the other; lwIP keeps what it found a while (DNS_TABLE_SIZE). */
  MXSOCK_RESOLVE,
  /* a stream's data straight to EE memory: socket, size (at most
     MXSOCK_STREAM_MAX), the EE's physical address (64-byte aligned, one piece);
     answer: bytes, 0 at the end. The data goes by SIF DMA, MXSOCK_MAX at a time
     while the next is taken from the stack, and is there before the answer; up
     to 15 bytes after it may be written too. */
  MXSOCK_RECV_TO
};

#define MXSOCK_NAME 256
#define MXSOCK_LOOKUPS 4
#define MXSOCK_NOTFOUND (-2)

#endif
