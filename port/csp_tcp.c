// TCP, once, for every port that has a socket.
//
// It was inside port/csp_linux.c, where a host build was the only thing that
// needed it. port/csp_webots.c is the second: a pilot in Webots declares
//
//     #buffer Net:160 inout tcp 3333
//     #route Net Rp
//
// -- its shell, the same as on a drone with a stack -- and candid connects to
// a running pilot there. Nothing here is host-specific beyond BSD sockets: a
// port supplies nothing, it links this file. csp_udp.c is the same for UDP.

#include "csp.h"

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

// UDP's surface with a connection under it. What that costs is a state machine
// per port, and it is small because of two decisions:
//
//   ONE CONNECTION per listening port. Tony's shape is one master and one node
//   at a time, so a second caller waits in the backlog rather than being
//   multiplexed. Accepting it and dropping the first would be worse: the peer
//   that was working goes quiet with nothing said.
//
//   NOTHING BLOCKS, ever. Listen, accept, connect and read are all
//   non-blocking, so "the peer is not up yet" is the same nothing a quiet bus
//   gives -- 0 from recv, -1 from send -- and the program keeps cycling. A
//   connect that has not completed is retried, not waited on.
//
// EOF closes and goes back to listening. A peer that reconnects gets served
// again with no intervention, which is what makes a remote console survive
// restarting the other end.

typedef struct {
    uint16_t port;
    int      lfd;                  // listening, for an `in` buffer
    int      cfd;                  // the one connection, either direction
    uint32_t peer;                 // who is on it (host order), 0 = nobody
    uint8_t  outbound;             // 1 = we dialled, so a drop means redial
} tcp_sock_t;

static tcp_sock_t tcp_sock[CSP_TCP_MAXSOCK];
static int tcp_nsock = 0;

static tcp_sock_t* tcp_find(uint16_t port, int make)
{
    int i;

    for (i = 0; i < tcp_nsock; i++)
	if (tcp_sock[i].port == port)
	    return &tcp_sock[i];
    if (!make || (tcp_nsock >= CSP_TCP_MAXSOCK))
	return NULL;
    tcp_sock[tcp_nsock].port = port;
    tcp_sock[tcp_nsock].lfd = -1;
    tcp_sock[tcp_nsock].cfd = -1;
    tcp_sock[tcp_nsock].peer = 0;
    tcp_sock[tcp_nsock].outbound = 0;
    return &tcp_sock[tcp_nsock++];
}

static void tcp_drop(tcp_sock_t* s)
{
    if (s->cfd >= 0)
	close(s->cfd);
    s->cfd = -1;
    s->peer = 0;
}

// The listening side. SO_REUSEADDR belongs here and not on UDP: on TCP it means
// "reuse a port still in TIME_WAIT", which is the ordinary restart case, and it
// does NOT let a second process steal the traffic the way it does on UDP.
// A socket that does not block, and does not raise SIGPIPE when its peer has
// gone. SOCK_NONBLOCK and MSG_NOSIGNAL are Linux's; this is the portable way,
// and SO_NOSIGPIPE is the Mac's word for the second.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int nonblocking(int fd)
{
#if defined(SO_NOSIGPIPE)
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    return fd;
}

static int tcp_listen(tcp_sock_t* s)
{
    struct sockaddr_in a;
    int on = 1;

    if (s->lfd >= 0)
	return 0;
    if ((s->lfd = socket(AF_INET, SOCK_STREAM, 0)) < 0)
	return -1;
    nonblocking(s->lfd);
    setsockopt(s->lfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(s->port);
    if ((bind(s->lfd, (struct sockaddr*)&a, sizeof(a)) < 0) ||
	(listen(s->lfd, 1) < 0)) {
	// Said once, like the UDP bind, and on stderr for the same reason: this
	// is polled every cycle and the program's own stream may not exist yet.
	fprintf(stderr, "tcp: cannot listen on port %u -- %s\n",
		(unsigned)s->port, strerror(errno));
	close(s->lfd);
	s->lfd = -1;
	return -1;
    }
    return 0;
}

// accept_ip, not `accept`: the parameter would shadow the socket call two
// lines down, and the compiler's word for that is not obvious.
int csp_tcp_recv(csp_rt_t* st, uint16_t port, uint32_t accept_ip,
		 uint8_t* data, uint16_t* len)
{
    tcp_sock_t* s = tcp_find(port, 1);
    ssize_t n;
    (void)st;

    if (s == NULL)
	return -1;
    if ((s->cfd < 0) && !s->outbound) {
	struct sockaddr_in a;
	socklen_t alen = sizeof(a);
	int fd;
	if (tcp_listen(s) < 0)
	    return -1;
	memset(&a, 0, sizeof(a));
	// accept, not accept4: accept4 wants _GNU_SOURCE, and this file defines
	// no feature-test macros -- one fcntl is cheaper than that dependency.
	if ((fd = accept(s->lfd, (struct sockaddr*)&a, &alen)) < 0)
	    return 0;                  // nobody calling yet
	nonblocking(fd);
	// THE SAME FILTER UDP HAS, and the same reason it is here rather than in
	// the core: a peer we will not talk to must not get a connection at all,
	// let alone have its bytes read into the buffer's shadow.
	if ((accept_ip != 0) && (ntohl(a.sin_addr.s_addr) != accept_ip)) {
	    close(fd);
	    return 0;
	}
	s->cfd = fd;
	s->peer = ntohl(a.sin_addr.s_addr);
    }
    if (s->cfd < 0)
	return 0;
    if ((n = recv(s->cfd, data, *len, 0)) > 0) {
	*len = (uint16_t)n;
	return 1;
    }
    // 0 is EOF -- the peer hung up. Anything else that is not EAGAIN is the
    // connection failing. Both mean the same here: drop it and go back to
    // listening, so a peer that restarts is served again with no help.
    if ((n == 0) || ((n < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK)))
	tcp_drop(s);
    return 0;
}

int csp_tcp_send(csp_rt_t* st, uint32_t addr, uint16_t port,
		 const uint8_t* data, uint16_t len)
{
    tcp_sock_t* s = tcp_find(port, 1);
    ssize_t n;
    (void)st;

    if (s == NULL)
	return -1;
    if (s->cfd < 0) {
	struct sockaddr_in a;
	int fd;
	// No address and nobody called in: an answer with no one to hear it.
	// Gone, not kept -- the next caller wants its own replies, not these.
	if (addr == 0)
	    return 0;
	s->outbound = 1;
	if ((fd = socket(AF_INET, SOCK_STREAM, 0)) < 0)
	    return -1;
	nonblocking(fd);
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(addr);
	a.sin_port = htons(port);
	// A non-blocking connect answers EINPROGRESS and finishes later. Rather
	// than track that as a third state, the socket is kept and the WRITE
	// below is what discovers whether it landed: a write on a half-open
	// socket fails, we drop it, and the next cycle dials again. One retry
	// per cycle is fast enough for a console and costs no state.
	if ((connect(fd, (struct sockaddr*)&a, sizeof(a)) < 0) &&
	    (errno != EINPROGRESS)) {
	    close(fd);
	    return -1;
	}
	s->cfd = fd;
	s->peer = addr;
	return -1;                     // nothing written yet; try next cycle
    }
    if (len == 0)
	return 0;                      // a dial check, not a write
    if ((n = send(s->cfd, data, len, MSG_NOSIGNAL)) == (ssize_t)len)
	return 0;
    if ((n < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK)))
	return -1;                     // the window is full: the rest waits
    tcp_drop(s);
    return -1;
}

// The connections, for the loop to wait on -- csp_udp_pollfd's counterpart.
// Both ends are here: a listening socket becomes readable when someone calls,
// and a connection when bytes arrive.
void csp_tcp_close(csp_rt_t* st, uint16_t port)
{
    tcp_sock_t* s = tcp_find(port, 0);
    (void)st;

    if (s != NULL)
	tcp_drop(s);
}

int csp_tcp_pollfd(int slot)
{
    int i, k = 0;

    for (i = 0; i < tcp_nsock; i++) {
	if (tcp_sock[i].lfd >= 0) {
	    if (k++ == slot) return tcp_sock[i].lfd;
	}
	if (tcp_sock[i].cfd >= 0) {
	    if (k++ == slot) return tcp_sock[i].cfd;
	}
    }
    return -1;
}

uint32_t csp_have_tcp(void) { return 1; }
