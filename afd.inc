/* \Device\Afd: Winsock sockets for the ReactOS msafd/ws2_32 stack, implemented over nonblocking host sockets.
   A socket handle is an H_OTHER handle with path "afd", fd = the host socket and base = struct afds.
   Requests that cannot finish at once are queued (struct afdp) and completed from afd_poll(), which pio_poll() runs in every wait loop:
   the event is signalled, the IO_STATUS_BLOCK filled and a packet posted to the handle's I/O completion port, as for pipes.
   Wire formats follow LiberNT's sdk/include/reactos/drivers/afd/shared.h. wow64.dll passes NtDeviceIoControlFile buffers through untouched (like afd.sys,
   which checks IoIs32bitProcess), so in a WoW64 process the structures with pointers/handles (WSABUF, RECV/SEND info, POLL_INFO, ACCEPT_DATA,
   EVENT_SELECT, ENUM_NETWORK_EVENTS, TDI handles) arrive in their i386 layout: AFD_W32 selects it. */
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define AFDST_OPEN 0
#define AFDST_BOUND 1
#define AFDST_CONNECTING 2
#define AFDST_CONNECTED 3
#define AFDST_LISTEN 4
enum { AFDE_RECV = 1, AFDE_OOB = 2, AFDE_SEND = 4, AFDE_DISC = 8, AFDE_ABORT = 16, AFDE_CLOSE = 32, AFDE_CONNECT = 64, AFDE_ACCEPT = 128, AFDE_CONNFAIL = 256 };

struct afdacc { int fd; struct sockaddr_storage ss; socklen_t sl; u32 seq; };
struct afds {
    int type, af, state; NTSTATUS connerr;
    u32 evmask, latched, reported; u64 evt;
    int shut_r, shut_w, eof;
    u8 *ctx; u32 ctxlen;
    u64 connevt;                         /* event of a pending nonblocking CONNECT whose msafd completion worker has not run yet (see afd_connsync) */
    i64 conndone;                        /* when that CONNECT's IOSB was completed */
    struct afdacc acc[16]; int nacc; u32 seq;
    int nonblock;                        /* AFD_INFO_BLOCKING_MODE: ioctlsocket(FIONBIO) / WSAEventSelect / WSAAsyncSelect */
    u32 pwant; i64 mute; int strikes;    /* poller bookkeeping (afd_pollfds / afd_after_poll) */
};
struct afdp {
    int used, op; struct handle *h; struct afds *s; int fd;
    u64 evt, ctx, iosb, out; u32 outlen;
    struct { u8 *p; u32 n; } b[32]; int nb; u32 tdi, afdflags;
    u8 *sdata; u32 slen, sdone; struct sockaddr_storage to; socklen_t tolen; int hasto;
    u64 raddr, raddrlen;                 /* RECV_DATAGRAM: guest sockaddr and length */
    u64 rctllen, rflags;                 /* RECV_DATAGRAM via WSARecvMsg (AFD_RECV_MSG_INFO): guest PULONG ControlLength / MsgFlags */
    i64 deadline; int infinite;          /* SELECT */
    int w32;                             /* i386 structure layout (WoW64 caller) */
    u64 acch; u32 rdl, lal, ral; int accfd;   /* SUPER_ACCEPT (AcceptEx): accept endpoint, data/local/remote lengths, accepted fd once taken (-1 before) */
};
#define AFD_W32 (wow64)                  /* every AFD ioctl in a WoW64 process comes from 32-bit msafd */
#define AFD_PH(w) ((w) ? 16 : 24)        /* AFD_POLL_INFO.Handles offset */
#define AFD_HS(w) ((w) ? 12 : 16)        /* sizeof(AFD_HANDLE) */
static u64 afd_ptr(const u8 *b, int w) { return w ? *(u32 *)b : *(u64 *)b; }
static void afd_putptr(u8 *b, int w, u64 v) { if (w) *(u32 *)b = (u32)v; else *(u64 *)b = v; }
static struct afdp afdps[256];
static int afd_nused;   /* afdps entries in use: the poller asks on every sleep and wake, and the 256 entries are rarely all free to scan for nothing */
static int afd_pending(void) { return afd_nused > 0; }
/* Sockets created here (handle index + state), so the poller can watch their fds without walking the 4096-entry handle table on every wake.
   afd_poll's full pass runs only when something may have changed (afd_dirty: a watched fd became ready), on a coarse tick, or when a SELECT times out;
   readiness is otherwise noticed by ntk_sleep's ppoll over afd_pollfds. Before this the poller woke every 2 ms and each wake walked the handle table
   twice and poll()ed every socket one by one: about a third of the parent's CPU with Firefox idle. */
#define AFD_MAXS 512
#define AFD_COARSE 200000                 /* 20 ms, 100 ns units */
static struct { int ix; struct afds *s; } afd_socks[AFD_MAXS]; static int afd_nsocks;
static int afd_dirty = 1; static unsigned afd_prog; static i64 afd_last, afd_lastscan;
static void afd_track(int ix)
{
    struct afds *s = (struct afds *)htab[ix].base;
    for (int k = 0; k < afd_nsocks; k++) if (afd_socks[k].ix == ix) { afd_socks[k].s = s; return; }
    if (afd_nsocks < AFD_MAXS) { afd_socks[afd_nsocks].ix = ix; afd_socks[afd_nsocks++].s = s; }
}
static int afd_trace(void) { static int t = -1; if (t < 0) t = getenv("NT_AFDLOG") != NULL; return t; }
/* NT_AFDLOG: the first bytes of each stream send/recv and the connect address */
static void afd_hex(const char *tag, int fd, const u8 *b, size_t n)
{
    if (!afd_trace()) return; fprintf(stderr, "[afd] %s fd=%d %zu bytes:", tag, fd, n);
    for (size_t i = 0; i < n && i < 64; i++) fprintf(stderr, " %02x", b[i]); fprintf(stderr, n > 64 ? " ...\n" : "\n");
}

static struct afds *afd_of(struct handle *h) { return h && h->type == H_OTHER && !strcmp(h->path, "afd") ? (struct afds *)h->base : NULL; }

static NTSTATUS afd_errst(int e)
{
    switch (e) {
    case ECONNREFUSED: return 0xC0000236;
    case ECONNRESET: return 0xC000020D;
    case ECONNABORTED: return 0xC0000241;
    case EPIPE: return 0xC000020D;   /* the peer reset/closed it: WSAECONNRESET (msafd has no mapping for CONNECTION_DISCONNECTED -> WSAENETDOWN) */
    case ENETUNREACH: return 0xC000023C;
    case EHOSTUNREACH: return 0xC000023D;
    case ETIMEDOUT: return 0xC00000B5;
    case EADDRINUSE: return 0xC000020A;
    case EADDRNOTAVAIL: return 0xC0000141;
    case EACCES: case EPERM: return 0xC0000022;
    case ENOTCONN: return 0xC000023A;
    case EISCONN: return 0xC000023B;
    case EAGAIN: return 0xC00000D8;
    case ENOMEM: case ENOBUFS: return 0xC0000017;
    case EAFNOSUPPORT: case EPROTONOSUPPORT: return 0xC00000BB;
    default: return 0xC000000D;
    }
}

/* TRANSPORT_ADDRESS {LONG count; TA_ADDRESS {USHORT len, type; UCHAR data[len]}} <-> host sockaddr.  The data bytes are a sockaddr minus its family. */
static int afd_ta2sa(const u8 *ta, struct sockaddr_storage *ss, socklen_t *sl)
{
    u16 len = *(u16 *)(ta + 4), type = *(u16 *)(ta + 6); if (len > 26) return -1;
    memset(ss, 0, sizeof *ss); ((struct sockaddr *)ss)->sa_family = type == 23 ? AF_INET6 : AF_INET;
    memcpy((u8 *)ss + 2, ta + 8, len); *sl = type == 23 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in); return 0;
}
static u32 afd_sa2ta(u8 *ta, const struct sockaddr_storage *ss, socklen_t sl)
{
    int v6 = ((struct sockaddr *)ss)->sa_family == AF_INET6; u16 len = v6 ? 26 : 14;
    *(i32 *)ta = 1; *(u16 *)(ta + 4) = len; *(u16 *)(ta + 6) = v6 ? 23 : 2; memcpy(ta + 8, (u8 *)ss + 2, len); return 8 + len;
}
/* guest (Windows numbering) sockaddr <-> host */
static void afd_sa2win(u8 *dst, const struct sockaddr_storage *ss, socklen_t sl) { memcpy(dst, ss, sl); *(u16 *)dst = ((struct sockaddr *)ss)->sa_family == AF_INET6 ? 23 : 2; }

static void afd_sigev(u64 evt) { struct handle *e = evt ? h_get(evt) : NULL; if (e && e->type == H_EVENT) { *ev_sig(e) = 1; ntk_kick(ev_sig(e)); } }
/* A request that completes synchronously still posts its completion packet when the endpoint is bound to an IOCP and the caller passed an
   ApcContext (overlapped WSARecv/WSASend/ConnectEx/AcceptEx ...), unless it failed (NT_ERROR: nothing completes) or the handle asked for
   FILE_SKIP_COMPLETION_PORT_ON_SUCCESS. boost.asio counts on that packet: Battle.net's zero-byte "wait readable" WSARecv that found data
   already queued returned 0 and the async_wait never fired, stalling the GeoIp TLS handshake after the server Finished. */
static NTSTATUS afd_done(struct handle *h, u64 evt, u64 ctx, u64 iosb, NTSTATUS st, u64 info)
{
    put_iosb(iosb, st, info); afd_sigev(evt);
    if (ctx && st != 0x103 && ((u32)st >> 30) != 3 && !h->skipcp && !(evt & 1)) pio_complete(h, 0, ctx, st, info);
    return st;
}

/* make the host socket match the address family a bind/connect asks for (the endpoint is created before its family is known) */
static int afd_setaf(struct handle *h, struct afds *s, int af)
{
    if (s->af == af) return 0;
    if (s->state != AFDST_OPEN) return -1;
    int nf = socket(af, s->type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0); if (nf < 0) return -1;
    if (h->fd >= 0) close(h->fd); h->fd = nf; s->af = af; return 0;
}

/* A TCP connect to a host that never answers gives up after 21 s on Windows (2 SYN retransmissions, 3+6+12 s); Linux retries 6 times, 127 s.
   Code that relies on that bound waits 6x longer here: LiberNT wininet (Wine 11.14 sync) connects in blocking mode, so its connect timeout
   never applies, and Wow.exe's exit waited ~130 s for a failing HTTP request. TCP_USER_TIMEOUT caps the SYN phase to the Windows value and is
   cleared once the connect is up, so it does not change data retransmission. NT_CONNTIMEOUT=<ms> overrides; 0 = the host's own timeout. */
static int afd_conntmo(void) { static int t = -1; if (t < 0) { const char *e = getenv("NT_CONNTIMEOUT"); t = e ? atoi(e) : 21000; if (t < 0) t = 0; } return t; }
static void afd_connbound(int fd, int on) { unsigned v = on ? (unsigned)afd_conntmo() : 0; if (afd_conntmo()) setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &v, sizeof v); }
/* current level of the AFD_EVENT_* conditions; also settles a pending connect */
static u32 afd_level(struct handle *h, struct afds *s)
{
    if (h->fd < 0) return AFDE_CLOSE;
    struct pollfd pf = { h->fd, POLLIN | POLLOUT | POLLPRI | POLLRDHUP, 0 }; poll(&pf, 1, 0);
    u32 l = 0;
    if (s->state == AFDST_CONNECTING) {
        if (pf.revents & (POLLOUT | POLLERR | POLLHUP)) {
            int er = 0; socklen_t el = sizeof er; getsockopt(h->fd, SOL_SOCKET, SO_ERROR, &er, &el);
            if (er) { s->connerr = afd_errst(er); s->state = AFDST_BOUND; } else { s->state = AFDST_CONNECTED; s->connerr = 0; if (s->type == SOCK_STREAM) afd_connbound(h->fd, 0); }
        } else return 0;
    }
    /* Linux poll() reports POLLOUT|POLLHUP on a stream socket that was never connected (or whose connect failed); afd.sys has no event for it
       until a connect completes. Reading it as DISCONNECT|RECEIVE handed WSAEventSelect users (Wow.exe) an FD_CLOSE|FD_READ before FD_CONNECT. */
    if (s->type == SOCK_STREAM && (s->state == AFDST_OPEN || s->state == AFDST_BOUND)) return s->connerr ? AFDE_CONNFAIL : 0;
    if (s->state == AFDST_LISTEN) { if ((pf.revents & POLLIN) || s->nacc) l |= AFDE_ACCEPT; return l; }
    if (s->connerr && s->state != AFDST_CONNECTED) l |= AFDE_CONNFAIL;
    if (s->state == AFDST_CONNECTED) l |= AFDE_CONNECT;
    if (pf.revents & POLLIN) l |= AFDE_RECV;
    if (pf.revents & POLLPRI) l |= AFDE_OOB;
    if (pf.revents & POLLRDHUP) l |= AFDE_DISC | AFDE_RECV;
    if (pf.revents & POLLHUP) l |= AFDE_DISC | AFDE_RECV;
    if (pf.revents & POLLERR) l |= AFDE_ABORT;
    if (s->shut_r) l |= AFDE_RECV;
    if ((pf.revents & POLLOUT) && (s->state == AFDST_CONNECTED || s->type == SOCK_DGRAM) && !s->shut_w) l |= AFDE_SEND;
    return l;
}

static int afd_event_update(struct handle *h, struct afds *s)
{
    u32 lvl = afd_level(h, s), nw = lvl & s->evmask & ~s->reported;
    s->reported = (s->reported | nw) & lvl;
    if (nw) { s->latched |= nw; afd_sigev(s->evt); afd_prog++; }
    return nw != 0;
}

/* ---- receive / send ---- */
static int afd_iov(struct afdp *p, struct iovec *iov) { for (int i = 0; i < p->nb; i++) { iov[i].iov_base = p->b[i].p; iov[i].iov_len = p->b[i].n; } return p->nb; }

/* SELECT must not report a socket whose nonblocking CONNECT msafd has not yet seen complete (the queued CONNECT is still open, or its completion
   worker has not closed the event yet; bounded to 1 s in case the handle value got reused) - see afd_connsync */
static int afd_connwait(struct handle *h, struct afds *s);
/* returns 1 when finished (status/info set), 0 when it would block */
static int afd_try(struct afdp *p, NTSTATUS *st, u64 *info)
{
    struct afds *s = p->s; int fd = p->fd;
    switch (p->op) {
    case 5: case 6: {
        if (s->shut_r) { *st = 0; *info = 0; return 1; }
        /* zero-byte receive (a readability wait): completes, with 0 bytes, once data, EOF or an error is there; Linux recvmsg would say EAGAIN or 0 */
        { u32 tot = 0; for (int i = 0; i < p->nb; i++) tot += p->b[i].n;
          if (!tot && p->op == 5) { struct pollfd pf = { fd, POLLIN | POLLRDHUP, 0 }; if (poll(&pf, 1, 0) <= 0) return 0;
            if (pf.revents & POLLERR) { int er = 0; socklen_t el = sizeof er; getsockopt(fd, SOL_SOCKET, SO_ERROR, &er, &el); if (er) { *st = afd_errst(er); *info = 0; return 1; } }
            *st = 0; *info = 0; return 1; } }
        struct iovec iov[32]; struct msghdr m = {0}; struct sockaddr_storage from; m.msg_iov = iov; m.msg_iovlen = afd_iov(p, iov);
        if (p->op == 6 && p->raddr) { m.msg_name = &from; m.msg_namelen = sizeof from; }
        int fl = MSG_DONTWAIT | ((p->tdi & 0x80) ? MSG_PEEK : 0) | ((p->tdi & 0x40) ? MSG_OOB : 0);
        ssize_t n = recvmsg(fd, &m, fl);
        if (n < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; *st = afd_errst(errno); *info = 0; return 1; }
        if (p->op == 6 && p->raddr) { afd_sa2win((u8 *)p->raddr, &from, m.msg_namelen); if (p->raddrlen) *(i32 *)p->raddrlen = (i32)m.msg_namelen; }
        /* WSARecvMsg: no ancillary data is delivered, so say so. Leaving Control.len at the caller's capacity made quinn-udp (Firefox HTTP/3 socket thread)
           walk a zero-filled control buffer with WSA_CMSG_NXTHDR, whose cmsg_len == 0 never advances: a 100% CPU spin in guest code. */
        if (p->op == 6 && p->rctllen) *(u32 *)p->rctllen = 0;
        if (p->op == 6 && p->rflags) *(u32 *)p->rflags = (m.msg_flags & MSG_TRUNC) ? 0x0100 : 0;
        if (n > 0) afd_hex("recv", fd, iov[0].iov_base, (size_t)n < iov[0].iov_len ? (size_t)n : iov[0].iov_len);
        s->reported &= ~AFDE_RECV; *info = n; *st = (m.msg_flags & MSG_TRUNC) ? 0x80000005 : 0; return 1; }
    case 7: case 8: {
        while (p->sdone < p->slen || p->slen == 0) {
            struct msghdr m = {0}; struct iovec iv = { p->sdata + p->sdone, p->slen - p->sdone }; m.msg_iov = &iv; m.msg_iovlen = 1;
            if (p->hasto) { m.msg_name = &p->to; m.msg_namelen = p->tolen; }
            ssize_t n = sendmsg(fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (n < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) { s->reported &= ~AFDE_SEND; return 0; } *st = afd_errst(errno); *info = p->sdone; return 1; }   /* like Windows, a blocked send re-enables FD_WRITE */
            afd_hex("send", fd, p->sdata + p->sdone, n);
            p->sdone += n; if (p->slen == 0) break;
        }
        *st = 0; *info = p->sdone; return 1; }
    case 1: {
        u32 l = afd_level(p->h, s); (void)l;
        if (s->state == AFDST_CONNECTING) return 0;
        *st = s->state == AFDST_CONNECTED ? 0 : (s->connerr ? s->connerr : 0xC0000236); *info = 0; return 1; }
    case 3: {
        if (s->nacc >= 16) return 0;
        struct afdacc *a = &s->acc[s->nacc]; a->sl = sizeof a->ss; int c = accept4(fd, (struct sockaddr *)&a->ss, &a->sl, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (c < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; *st = afd_errst(errno); *info = 0; return 1; }
        a->fd = c; a->seq = ++s->seq; s->nacc++;
        u8 *o = (u8 *)p->out; *(u32 *)o = a->seq; afd_sa2ta(o + 4, &a->ss, a->sl); *st = 0; *info = 4 + 8 + 14; return 1; }
    case 32: {   /* SUPER_ACCEPT: take a connection, hand its fd to the accept endpoint, write [INT len, sockaddr] local then remote after the
                    ReceiveDataLength bytes of the output buffer, then (if ReceiveDataLength) complete with the first data received, as afd.sys does */
        if (p->accfd < 0) {
            struct sockaddr_storage rs, ls; socklen_t rl = sizeof rs, ll = sizeof ls; int c;
            if (s->nacc) { c = s->acc[0].fd; rs = s->acc[0].ss; rl = s->acc[0].sl; s->acc[0] = s->acc[--s->nacc]; }
            else { c = accept4(fd, (struct sockaddr *)&rs, &rl, SOCK_NONBLOCK | SOCK_CLOEXEC);
                   if (c < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; *st = afd_errst(errno); *info = 0; return 1; } }
            s->reported &= ~AFDE_ACCEPT;
            struct handle *nh = h_get(p->acch); struct afds *ns = afd_of(nh);
            if (!ns) { close(c); *st = 0xC0000008; *info = 0; return 1; }
            if (getsockname(c, (struct sockaddr *)&ls, &ll) < 0) ll = 0;
            if (p->lal < 4 + ll || p->ral < 4 + rl) { close(c); *st = 0xC0000023; *info = 0; return 1; }
            if (nh->fd >= 0) close(nh->fd);
            nh->fd = c; ns->af = rs.ss_family; ns->type = SOCK_STREAM; ns->state = AFDST_CONNECTED; ns->shut_r = ns->shut_w = ns->eof = 0; ns->connerr = 0;
            afd_track((int)(nh - htab)); afd_dirty = 1;
            u8 *a = p->b[0].p + p->rdl; *(i32 *)a = (i32)ll; afd_sa2win(a + 4, &ls, ll);
            a += p->lal; *(i32 *)a = (i32)rl; afd_sa2win(a + 4, &rs, rl);
            p->accfd = c;
            if (afd_trace()) fprintf(stderr, "[afd] super-accept fd=%d -> handle %#llx fd %d\n", fd, (unsigned long long)p->acch, c);
            if (!p->rdl) { *st = 0; *info = 0; return 1; }
        }
        ssize_t n = recv(p->accfd, p->b[0].p, p->rdl, MSG_DONTWAIT);
        if (n < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; *st = afd_errst(errno); *info = 0; return 1; }
        *st = 0; *info = n; return 1; }
    case 9: {
        int w = p->w32, hs = AFD_HS(w), ho = w ? 4 : 8; u8 *pi = (u8 *)p->out; u32 hc = *(u32 *)(pi + 8); u32 ready = 0; u8 *H = pi + AFD_PH(w);
        struct { u64 h; u32 ev; i32 st; } tmp[64]; if (hc > 64) hc = 64;
        for (u32 i = 0; i < hc; i++) {
            u64 hv = afd_ptr(H + i * hs, w); u32 want = *(u32 *)(H + i * hs + ho); struct handle *sh = h_get(hv); struct afds *ss = afd_of(sh);
            if (ss && afd_connwait(sh, ss)) continue;
            u32 got = 0; if (ss) { got = afd_level(sh, ss) & want; if (ss->connerr && (want & AFDE_CONNFAIL)) got |= AFDE_CONNFAIL; if ((want & AFDE_ACCEPT) == 0) got &= ~AFDE_ACCEPT; }
            else got = AFDE_CLOSE & want;
            if (got) { tmp[ready].h = hv; tmp[ready].ev = got; tmp[ready].st = (got & AFDE_CONNFAIL) ? (i32)ss->connerr : 0; ready++; }
        }
        if (!ready) { if (p->infinite || ntk_now100() < p->deadline) return 0; }
        for (u32 i = 0; i < ready; i++) { afd_putptr(H + i * hs, w, tmp[i].h); *(u32 *)(H + i * hs + ho) = tmp[i].ev; *(i32 *)(H + i * hs + ho + 4) = tmp[i].st; }
        *(u32 *)(pi + 8) = ready; *st = 0; *info = AFD_PH(w) + ready * hs; return 1; }
    }
    *st = 0xC0000010; *info = 0; return 1;
}
static void afd_free(struct afdp *p) { free(p->sdata); p->sdata = NULL; if (p->used) afd_nused--; p->used = 0; }
static int afd_nev;   /* some socket has an event mask (WSAEventSelect); refreshed by afd_poll */
static int afd_sockok(int k) { struct handle *h = &htab[afd_socks[k].ix]; return afd_of(h) && (struct afds *)h->base == afd_socks[k].s; }
static int afd_seldue(i64 now) { if (!afd_nused) return 0; for (int i = 0; i < 256; i++) if (afdps[i].used && afdps[i].op == 9 && !afdps[i].infinite && now >= afdps[i].deadline) return 1; return 0; }
static void afd_poll(void)
{
    i64 now = ntk_now100();
    if (ntk_nthreads < 2) { if (now - afd_last < 1000) return; }   /* no poller watches the fds: poll at most every 100 us */
    else if (!afd_dirty && now - afd_last < AFD_COARSE && !afd_seldue(now)) return;
    afd_dirty = 0; afd_last = now;
    /* once a second pick up socket handles not created by afd_create (duplicates); drop stale entries */
    if (now - afd_lastscan >= 10000000) { afd_lastscan = now; H_EACH(i, 1) if (htab[i].type == H_OTHER && htab[i].base && htab[i].path[0] == 'a' && afd_of(&htab[i])) afd_track(i); }
    { int m = 0; for (int k = 0; k < afd_nsocks; k++) if (afd_sockok(k)) afd_socks[m++] = afd_socks[k]; afd_nsocks = m; }
    int any = 0; for (int i = 0; i < 256; i++) if (afdps[i].used) { any = 1; break; }
    int nev = 0; for (int k = 0; k < afd_nsocks; k++) if (afd_socks[k].s->evmask) { nev = 1; break; }
    afd_nev = nev;
    if (!any && !nev) return;
    for (int i = 0; i < 256; i++) if (afdps[i].used) {
        struct afdp *p = &afdps[i];
        if (p->h->type != H_OTHER || p->h->base != (u8 *)p->s || p->h->fd != p->fd) { afd_free(p); continue; }
        NTSTATUS st; u64 info; if (!afd_try(p, &st, &info)) continue;
        if (p->op == 1) p->s->conndone = ntk_now100();
        afd_prog++;
        if (afd_trace()) fprintf(stderr, "[afd] complete op %d st=%#x info=%llu\n", p->op, st, (unsigned long long)info); put_iosb(p->iosb, st, info); pio_complete(p->h, p->evt, p->ctx, st, info); afd_free(p);
    }
    for (int k = 0; k < afd_nsocks; k++) { struct afds *s = afd_socks[k].s; if (s->evmask) afd_event_update(&htab[afd_socks[k].ix], s); }
}
/* poll(2) events whose arrival can raise one of the wanted AFD_EVENT_* bits (POLLERR/POLLHUP are always reported) */
static short afd_interest(struct afds *s, u32 want)
{
    if (!want) return 0;
    if (s->state == AFDST_CONNECTING) return POLLOUT;
    if (s->state == AFDST_LISTEN) return (want & AFDE_ACCEPT) && !s->nacc ? POLLIN : 0;
    short e = 0;
    if ((want & (AFDE_RECV | AFDE_DISC)) && !s->shut_r) e |= POLLIN | POLLRDHUP;
    if (want & AFDE_OOB) e |= POLLPRI;
    if ((want & AFDE_SEND) && (s->state == AFDST_CONNECTED || s->type == SOCK_DGRAM) && !s->shut_w) e |= POLLOUT;
    return e;
}
static int afd_connwait(struct handle *h, struct afds *s);
/* the socket fds ntk_sleep's poller should watch, with own[i] = their struct afds */
static int afd_pollfds(struct pollfd *pf, void **own, int max)
{
    if (ntk_nthreads < 2 || (!afd_nev && !afd_pending())) return 0;
    i64 now = ntk_now100(); int n = 0;
    for (int k = 0; k < afd_nsocks; k++) afd_socks[k].s->pwant = 0;
    for (int i = 0; i < 256; i++) if (afdps[i].used) {
        struct afdp *p = &afdps[i];
        switch (p->op) {
        case 5: case 6: p->s->pwant |= AFDE_RECV; break;
        case 3: p->s->pwant |= AFDE_ACCEPT; break;
        case 32: if (p->accfd < 0) p->s->pwant |= AFDE_ACCEPT; else if (max > n) { pf[n] = (struct pollfd){ p->accfd, POLLIN, 0 }; own[n++] = p->s; } break;
        case 7: case 1: if (max > n) { pf[n] = (struct pollfd){ p->fd, POLLOUT, 0 }; own[n++] = p->s; } break;
        case 9: { int w = p->w32; u8 *pi = (u8 *)p->out, *H = pi + AFD_PH(w); u32 hc = *(u32 *)(pi + 8); if (hc > 64) hc = 64;
            for (u32 j = 0; j < hc; j++) { struct handle *sh = h_get(afd_ptr(H + j * AFD_HS(w), w)); struct afds *ss = afd_of(sh);
                if (ss && !afd_connwait(sh, ss)) ss->pwant |= *(u32 *)(H + j * AFD_HS(w) + (w ? 4 : 8)); } } break;
        }
    }
    for (int k = 0; k < afd_nsocks && n < max; k++) {
        if (!afd_sockok(k)) continue;
        struct afds *s = afd_socks[k].s; if (s->mute > now) continue;
        short e = afd_interest(s, s->pwant | (s->evmask & ~s->reported));
        if (e) { pf[n] = (struct pollfd){ htab[afd_socks[k].ix].fd, e, 0 }; own[n++] = s; }
    }
    return n;
}
/* after the poller's wake: a socket whose readiness twice led nowhere (an always-on condition nobody wants, e.g. POLLHUP) sits out a coarse tick
   instead of making ppoll return at once forever */
static void afd_after_poll(struct pollfd *pf, void **own, int n, unsigned prog0)
{
    int prog = afd_prog != prog0; i64 now = ntk_now100();
    for (int i = 0; i < n; i++) if (pf[i].revents) { struct afds *s = own[i];
        if (prog) s->strikes = 0; else if (++s->strikes >= 2) { s->strikes = 0; s->mute = now + AFD_COARSE; } }
}
/* msafd completes a nonblocking connect on a thread-pool worker (MsafdConnectWorker waits on the IOCTL event, then MsafdCompleteConnect sets
   SharedData->State = SocketConnected and NtClose()s the event). Until it runs, getpeername/recv/send in the app fail with WSAENOTCONN. On Windows that
   worker runs as soon as the event fires; under the baton the app thread keeps running after select reports the socket writable. So before acting on a
   socket with such a connect: finish the queued CONNECT if the host connect is done, then hand the baton over until the worker has closed the event. */
static void afd_connsync(struct handle *h, struct afds *s)
{
    if (!s || !s->connevt) return;
    for (int i = 0; i < 256; i++) if (afdps[i].used && afdps[i].h == h && afdps[i].op == 1) {
        struct afdp *p = &afdps[i]; NTSTATUS st; u64 info; if (!afd_try(p, &st, &info)) return;   /* still connecting */
        if (afd_trace()) fprintf(stderr, "[afd] complete op 1 st=%#x (sync)\n", st);
        s->conndone = ntk_now100(); put_iosb(p->iosb, st, info); pio_complete(p->h, p->evt, p->ctx, st, info); afd_free(p);
    }
    u64 e = s->connevt; s->connevt = 0; int n = 0;
    for (; n < 500 && ut_multi(); n++) { struct handle *eh = h_get(e); if (!eh || eh->type != H_EVENT) break; ut_yield(); }
    if (afd_trace()) fprintf(stderr, "[afd] connect sync: %d yields\n", n);
}
static int afd_connwait(struct handle *h, struct afds *s)
{
    if (!s->connevt) return 0;
    for (int i = 0; i < 256; i++) if (afdps[i].used && afdps[i].h == h && afdps[i].op == 1) return 1;
    struct handle *eh = h_get(s->connevt);
    if (eh && eh->type == H_EVENT && ntk_now100() - s->conndone < 10000000) return 1;
    s->connevt = 0; return 0;
}
static NTSTATUS afd_queue(struct afdp *src, u64 iosb)
{
    iosb = iosb_async(iosb); for (int i = 0; i < 256; i++) if (!afdps[i].used) { afdps[i] = *src; afdps[i].iosb = iosb; afdps[i].used = 1; afd_nused++; struct handle *e = src->evt ? h_get(src->evt) : NULL; if (e && e->type == H_EVENT) *ev_sig(e) = 0; put_iosb(iosb, 0x103, 0); return 0x103; }
    free(src->sdata); return ST_NO_MEMORY;
}

/* ---- creation (NtCreateFile on \Device\Afd\Endpoint with an AfdOpenPacketXX EA) ---- */
static NTSTATUS afd_create(u64 *ph, const u8 *ea, u32 ealen, u64 iosb)
{
    if (!ea || ealen < 8 + 16) return 0xC000000D;
    u8 nl = ea[5]; u16 vl = *(u16 *)(ea + 6); const u8 *v = ea + 8 + nl + 1; if (vl < 12) return 0xC000000D;
    u32 flags = *(u32 *)v, tl = *(u32 *)(v + 8); char tn[64] = {0};
    for (u32 i = 0; i < tl / 2 && i < 63; i++) tn[i] = (char)((u16 *)(v + 12))[i];
    int type = SOCK_STREAM, af = AF_INET;
    if (!strcasecmp(tn, "\\Device\\Udp") || !strcasecmp(tn, "\\Device\\Udp6") || (flags & 1)) type = SOCK_DGRAM;
    if (!strcasecmp(tn, "\\Device\\Tcp6") || !strcasecmp(tn, "\\Device\\Udp6")) af = AF_INET6;
    if (!strcasecmp(tn, "\\Device\\RawIp") || !strcasecmp(tn, "\\Device\\RawIp6")) return 0xC00000BB;
    int fd = socket(af, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0); if (fd < 0) return afd_errst(errno);
    int i = h_alloc(H_OTHER); if (!i) { close(fd); return ST_NO_MEMORY; }
    struct afds *s = calloc(1, sizeof *s); s->type = type; s->af = af;
    snprintf(htab[i].path, sizeof htab[i].path, "afd"); htab[i].fd = fd; htab[i].base = (u8 *)s; htab[i].async = 1;
    if (type == SOCK_STREAM) { int one = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); }
    if (afd_trace()) fprintf(stderr, "[afd] create %s flags=%#x -> handle %#x fd %d\n", tn, flags, (unsigned)I2H(i), fd);
    afd_track(i); *ph = I2H(i); if (iosb) { ((u64 *)iosb)[0] = 0; ((u64 *)iosb)[1] = 1; } return ST_OK;
}

static void afd_wsabufs(struct afdp *p, const u8 *info, int w)
{
    u8 *arr = (u8 *)afd_ptr(info, w); u32 n = *(u32 *)(info + (w ? 4 : 8)); if (n > 32) n = 32; p->nb = n;
    for (u32 i = 0; i < n; i++) { p->b[i].n = *(u32 *)(arr + i * (w ? 8 : 16)); p->b[i].p = (u8 *)afd_ptr(arr + i * (w ? 8 : 16) + (w ? 4 : 8), w); }
}

static int afd_isafd(struct handle *h) { return afd_of(h) != NULL; }
/* complete every queued request on h with STATUS_CANCELLED (NtCancelIoFile / NtClose) */
static void afd_cancel(struct handle *h)
{
    for (int i = 0; i < 256; i++) if (afdps[i].used && afdps[i].h == h) {
        struct afdp *p = &afdps[i]; if (afd_trace()) fprintf(stderr, "[afd] cancel op %d\n", p->op);
        put_iosb(p->iosb, 0xC0000120, 0); pio_complete(p->h, p->evt, p->ctx, 0xC0000120, 0); afd_free(p);
    }
    ntk_kick_poller();
}
static NTSTATUS afd_ioctl2(struct handle *h, u64 evt, u64 apc, u64 ctx, u64 iosb, u32 code, u8 *in, u32 il, u8 *out, u32 ol)
{
    struct afds *s = afd_of(h); u32 op = (code >> 2) & 0x3ff; int fd = h->fd;
    if (afd_trace()) fprintf(stderr, "[afd t%u] h=%#llx fd=%d op=%u code=%#x il=%u ol=%u\n", ut_cur_tid(), (unsigned long long)I2H(h - htab), fd, op, code, il, ol);
    if ((code >> 12) != 0x12) return 0xC0000010;
    if (apc) fprintf(stderr, "[afd] warning: APC completion routine ignored (op %u)\n", op);
    if (s && op != 1 && op != 49) afd_connsync(h, s);
    int w = AFD_W32;
    if (op == 9 && il >= (u32)AFD_PH(w)) { u32 hc = *(u32 *)(in + 8); for (u32 i = 0; i < hc && AFD_PH(w) + (i + 1) * AFD_HS(w) <= il; i++) { struct handle *sh = h_get(afd_ptr(in + AFD_PH(w) + i * AFD_HS(w), w)); if (afd_of(sh)) afd_connsync(sh, afd_of(sh)); } }
    struct afdp p = { .op = op, .h = h, .s = s, .fd = fd, .evt = evt, .ctx = ctx, .iosb = iosb, .out = (u64)out, .outlen = ol, .w32 = w };
    switch (op) {
    case 0: {   /* BIND: AFD_BIND_DATA { ULONG ShareType; TRANSPORT_ADDRESS } */
        struct sockaddr_storage ss; socklen_t sl; if (il < 12 || afd_ta2sa(in + 4, &ss, &sl)) return 0xC000000D;
        if (afd_setaf(h, s, ss.ss_family)) { if (afd_trace()) fprintf(stderr, "[afd] bind: family %d -> %d refused in state %d\n", s->af, ss.ss_family, s->state); return 0xC0000141; } fd = h->fd;
        if (*(u32 *)in == 1 && s->type == SOCK_DGRAM) { int one = 1; setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one); }
        { int br = bind(fd, (struct sockaddr *)&ss, sl), be = errno;
          if (afd_trace()) { char hs[64] = "?"; u16 port = ss.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ss)->sin6_port : ((struct sockaddr_in *)&ss)->sin_port;
              inet_ntop(ss.ss_family, ss.ss_family == AF_INET6 ? (void *)&((struct sockaddr_in6 *)&ss)->sin6_addr : (void *)&((struct sockaddr_in *)&ss)->sin_addr, hs, sizeof hs);
              fprintf(stderr, "[afd] bind fd=%d %s:%u share=%u -> %d errno %d\n", fd, hs, ntohs(port), *(u32 *)in, br, br ? be : 0); }
          if (br < 0) return afd_errst(be); }
        s->state = s->state == AFDST_OPEN ? AFDST_BOUND : s->state;
        if (out && ol >= 12 + 14) { sl = sizeof ss; getsockname(fd, (struct sockaddr *)&ss, &sl); *(u32 *)out = *(u32 *)in; afd_sa2ta(out + 4, &ss, sl); }
        /* msafd stores IOSB.Information as Socket->TdiAddressHandle and NtClose()s it in closesocket: report no handle (0), never a byte count */
        return afd_done(h, evt, ctx, iosb, 0, 0); }
    case 1: case 49: {   /* CONNECT / SUPER_CONNECT: [BOOLEAN, (ULONG Root, ULONG Unknown)] TRANSPORT_ADDRESS */
        struct sockaddr_storage ss; socklen_t sl; u8 *ta = in + (op == 1 ? 12 : 4);
        if (afd_ta2sa(ta, &ss, &sl)) return 0xC000000D;
        if (afd_setaf(h, s, ss.ss_family)) return 0xC0000141; fd = h->fd; p.fd = fd;
        if (s->state == AFDST_CONNECTED) return 0xC000023B;
        if (s->state == AFDST_CONNECTING) return 0xC000023B;
        s->connerr = 0;
        if (s->type == SOCK_STREAM) afd_connbound(fd, 1);
        int r = connect(fd, (struct sockaddr *)&ss, sl);
        if (afd_trace()) { char hs[64] = "?"; u16 port = ss.ss_family == AF_INET6 ? ((struct sockaddr_in6 *)&ss)->sin6_port : ((struct sockaddr_in *)&ss)->sin_port;
            inet_ntop(ss.ss_family, ss.ss_family == AF_INET6 ? (void *)&((struct sockaddr_in6 *)&ss)->sin6_addr : (void *)&((struct sockaddr_in *)&ss)->sin_addr, hs, sizeof hs);
            int ce = errno; fprintf(stderr, "[afd] connect fd=%d %s:%u -> %d errno %d\n", fd, hs, ntohs(port), r, r ? ce : 0); errno = ce; }
        if (r == 0) { s->state = AFDST_CONNECTED; if (s->type == SOCK_STREAM) afd_connbound(fd, 0); return afd_done(h, evt, ctx, iosb, 0, 0); }
        if (errno != EINPROGRESS) { s->connerr = afd_errst(errno); return afd_done(h, evt, ctx, iosb, s->connerr, 0); }
        s->state = AFDST_CONNECTING; p.op = 1; NTSTATUS qr = afd_queue(&p, iosb); if (qr == 0x103) s->connevt = evt; return qr; }
    case 2: {   /* START_LISTEN: { BOOLEAN UseSAN; ULONG Backlog; ... } */
        if (listen(fd, il >= 8 ? *(i32 *)(in + 4) : 16) < 0) return afd_errst(errno);
        s->state = AFDST_LISTEN; return afd_done(h, evt, ctx, iosb, 0, 0); }
    case 3: {   /* WAIT_FOR_LISTEN: out AFD_RECEIVED_ACCEPT_DATA { ULONG Seq; TRANSPORT_ADDRESS } */
        NTSTATUS st; u64 info; if (afd_try(&p, &st, &info)) return afd_done(h, evt, ctx, iosb, st, info);
        /* non-blocking listener with nothing pending: STATUS_CANT_WAIT (WSAEWOULDBLOCK), as afd.sys answers. msafd's own check before this
           (a zero-timeout select, then ReadSet.fd_array[0] after FD_ZERO, which still holds the socket) always passes, so accept() blocked
           forever; Chromium's TCP servers (WebView2's DevTools) accept that way. */
        if (s->nonblock) { put_iosb(iosb, 0xC00000D8, 0); return 0xC00000D8; }
        return afd_queue(&p, iosb); }
    case 4: {   /* ACCEPT, issued on the LISTENING endpoint: AFD_ACCEPT_DATA { ULONG UseSAN; ULONG Seq; HANDLE ListenHandle = the new accept endpoint } */
        if (il < (w ? 12u : 16u)) return 0xC000000D;
        struct handle *nh = h_get(afd_ptr(in + 8, w)); struct afds *ns = afd_of(nh), *ls = s; u32 seq = *(u32 *)(in + 4); if (!ns) return 0xC0000008;
        for (int i = 0; i < ls->nacc; i++) if (ls->acc[i].seq == seq) {
            if (nh->fd >= 0) close(nh->fd); nh->fd = ls->acc[i].fd; ns->af = ls->acc[i].ss.ss_family; ns->type = SOCK_STREAM; ns->state = AFDST_CONNECTED;
            ls->acc[i] = ls->acc[--ls->nacc]; ls->reported &= ~AFDE_ACCEPT; return afd_done(h, evt, ctx, iosb, 0, 0); }
        return 0xC000000D; }
    case 32: {  /* SUPER_ACCEPT (AcceptEx): in = the caller's output buffer (ReceiveDataLength + LocalAddressLength + RemoteAddressLength),
                   out = AFD_SUPER_ACCEPT_INFO { HANDLE AcceptHandle; ULONG ReceiveDataLength, LocalAddressLength, RemoteAddressLength } */
        if (ol < (w ? 16u : 24u) || s->state != AFDST_LISTEN) return 0xC000000D;
        u32 po = w ? 4 : 8; p.acch = afd_ptr(out, w); p.rdl = *(u32 *)(out + po); p.lal = *(u32 *)(out + po + 4); p.ral = *(u32 *)(out + po + 8); p.accfd = -1;
        if ((u64)p.rdl + p.lal + p.ral > il || !afd_of(h_get(p.acch)) || h_get(p.acch) == h) return 0xC000000D;
        p.b[0].p = in; p.b[0].n = il; p.nb = 1;
        NTSTATUS st; u64 info; if (afd_try(&p, &st, &info)) return afd_done(h, evt, ctx, iosb, st, info);
        return afd_queue(&p, iosb); }
    case 5: case 6: case 7: case 8: {   /* RECV / RECV_DATAGRAM / SEND / SEND_DATAGRAM: AFD_*_INFO { PAFD_WSABUF; ULONG count, AfdFlags, TdiFlags; ... } */
        if (il < (w ? 16u : 24u)) return 0xC000000D;
        afd_wsabufs(&p, in, w); p.afdflags = *(u32 *)(in + (w ? 8 : 12)); p.tdi = *(u32 *)(in + (w ? 12 : 16));
        if (op == 6 && w) { p.raddr = *(u32 *)(in + 16); p.raddrlen = il >= 24 ? *(u32 *)(in + 20) : 0; if (il >= 36) { p.rctllen = *(u32 *)(in + 28); p.rflags = *(u32 *)(in + 32); } }
        else if (op == 6) { p.raddr = *(u64 *)(in + 24); p.raddrlen = il >= 40 ? *(u64 *)(in + 32) : 0; if (il >= 64) { p.rctllen = *(u64 *)(in + 48); p.rflags = *(u64 *)(in + 56); } }
        if (op == 7 || op == 8) {
            for (int i = 0; i < p.nb; i++) p.slen += p.b[i].n;
            p.sdata = malloc(p.slen + 1); u32 o = 0; for (int i = 0; i < p.nb; i++) { memcpy(p.sdata + o, p.b[i].p, p.b[i].n); o += p.b[i].n; }
            p.op = 7;
            if (op == 8) { u8 *ra = w ? (u8 *)(u64)*(u32 *)(in + 12 + 20 + 20) : *(u8 **)(in + 16 + 40 + 40);   /* TdiConnection.RemoteAddress */ if (ra && !afd_ta2sa(ra, &p.to, &p.tolen)) { p.hasto = 1; if (afd_setaf(h, s, p.to.ss_family) == 0) { fd = h->fd; p.fd = fd; } } }
            if (s->shut_w) { free(p.sdata); return afd_done(h, evt, ctx, iosb, 0xC0000011, 0); }   /* END_OF_FILE: msafd -> WSAESHUTDOWN */
        }
        NTSTATUS st; u64 info; if (afd_try(&p, &st, &info)) { free(p.sdata); return afd_done(h, evt, ctx, iosb, st, info); }
        /* AFD_IMMEDIATE (nonblocking socket) fails a request that cannot finish now, unless it is also AFD_OVERLAPPED: afd.sys (read.c, write.c)
           pends an overlapped request even on a nonblocking socket, as Windows does. Failing it made boost.asio's zero-byte WSARecv (async_wait
           for readability, Battle.net's curl driver) complete at once with WSAEWOULDBLOCK, so the TLS handshake to account.battle.net/geoip
           stalled after the client Finished until curl timed out ("Failed GeoIp: select/poll returned error"). */
        if ((p.afdflags & 4) && !(p.afdflags & 2)) { free(p.sdata); return 0xC00000D8; }
        return afd_queue(&p, iosb); }
    case 9: {   /* SELECT: AFD_POLL_INFO { LARGE_INTEGER Timeout; ULONG HandleCount; ULONG_PTR Exclusive; AFD_HANDLE Handles[] } */
        i64 t = *(i64 *)in; p.out = (u64)in; if (in != out && out) { memcpy(out, in, il < ol ? il : ol); p.out = (u64)out; }
        if (t < 0) p.deadline = ntk_now100() + (-t); else if (t == 0) p.deadline = 0; else p.infinite = 1;
        p.infinite = t > 0; p.op = 9; NTSTATUS st; u64 info;
        if (afd_try(&p, &st, &info)) return afd_done(h, evt, ctx, iosb, st, info);
        return afd_queue(&p, iosb); }
    case 10: {  /* DISCONNECT: AFD_DISCONNECT_INFO { ULONG Type; LARGE_INTEGER Timeout } */
        u32 ty = il >= 4 ? *(u32 *)in : 1; int how = (ty & 3) == 3 ? SHUT_RDWR : (ty & 2) ? SHUT_RD : SHUT_WR; if (ty & 4) how = SHUT_RDWR;
        if (how != SHUT_RD) s->shut_w = 1; if (how != SHUT_WR) s->shut_r = 1;
        if (shutdown(fd, how) < 0 && errno != ENOTCONN) return afd_errst(errno);
        return afd_done(h, evt, ctx, iosb, 0, 0); }
    case 11: case 12: {  /* GET_SOCK_NAME / GET_PEER_NAME -> TRANSPORT_ADDRESS */
        struct sockaddr_storage ss; socklen_t sl = sizeof ss; int r = op == 11 ? getsockname(fd, (struct sockaddr *)&ss, &sl) : getpeername(fd, (struct sockaddr *)&ss, &sl);
        if (r < 0) return afd_errst(errno);
        /* GET_SOCK_NAME -> TDI_ADDRESS_INFO { ULONG ActivityCount; TRANSPORT_ADDRESS }; GET_PEER_NAME -> bare TRANSPORT_ADDRESS (afd.sys copies FCB->RemoteAddress) */
        u32 pre = op == 11 ? 4 : 0;
        if (ol < pre + 8 + (ss.ss_family == AF_INET6 ? 26 : 14)) return 0xC0000023;
        if (pre) *(u32 *)out = 0;
        return afd_done(h, evt, ctx, iosb, 0, pre + afd_sa2ta(out + pre, &ss, sl)); }
    case 13: {  /* GET_TDI_HANDLES: the endpoint stands in for both TDI objects (the TDI ioctls on it below are no-ops) */
        u64 me = I2H(h - htab); if (w && ol >= 8) { ((u32 *)out)[0] = (u32)me; ((u32 *)out)[1] = (u32)me; } else if (ol >= 16) { ((u64 *)out)[0] = me; ((u64 *)out)[1] = me; }
        return afd_done(h, evt, ctx, iosb, 0, ol); }
    case 14: case 30: {  /* SET_INFO / GET_INFO: AFD_INFO { ULONG Class; union (8 bytes at +8); ULONG Padding } */
        u32 cls = *(u32 *)in;
        if (op == 14) { if (cls == 0x02 && il >= 9) s->nonblock = in[8] != 0; return afd_done(h, evt, ctx, iosb, 0, 0); }
        if (ol < 24) return 0xC0000023;
        memcpy(out, in, il < ol ? il : ol); u8 *o = out + 8; memset(o, 0, 8);
        switch (cls) { case 0x06: *(u32 *)o = 65536; break; case 0x07: *(u32 *)o = 65536; break;
            case 0x11: { int n = 0; ioctl(fd, FIONREAD, &n); *(u32 *)o = n; } break; default: break; }
        return afd_done(h, evt, ctx, iosb, 0, 24); }
    case 15: if (ol >= 4) *(u32 *)out = s->ctxlen; return afd_done(h, evt, ctx, iosb, 0, 4);   /* GET_CONTEXT_SIZE */
    case 16: { u32 n = s->ctxlen < ol ? s->ctxlen : ol; if (n) memcpy(out, s->ctx, n);
        /* the context starts with SOCK_SHARED_INFO, whose State afd.sys keeps current: msafd's SO_UPDATE_ACCEPT_CONTEXT / ConnectEx path reads it back */
        if (n >= 4 && s->state == AFDST_CONNECTED && *(u32 *)out < 3) *(u32 *)out = 3;   /* SocketConnected */
        return afd_done(h, evt, ctx, iosb, s->ctxlen > ol ? 0x80000005 : 0, n); }   /* GET_CONTEXT */
    case 17: free(s->ctx); s->ctx = malloc(il + 1); memcpy(s->ctx, in, il); s->ctxlen = il; return afd_done(h, evt, ctx, iosb, 0, 0);   /* SET_CONTEXT */
    case 33: {  /* EVENT_SELECT: { HANDLE Event; ULONG Events } */
        s->evt = afd_ptr(in, w); s->evmask = *(u32 *)(in + (w ? 4 : 8)); s->latched = 0; s->reported = 0; if (s->evmask) { afd_event_update(h, s); afd_nev = 1; }
        return afd_done(h, evt, ctx, iosb, 0, 0); }
    case 34: {  /* ENUM_NETWORK_EVENTS: { HANDLE Event; ULONG PollEvents; NTSTATUS EventStatus[10] }. METHOD_NEITHER: msafd passes only the input
                   buffer (output NULL/0) and afd.sys AfdEnumEvents writes PollEvents/EventStatus back into it; EventStatus is indexed by FD_*_BIT. */
        u32 sz = w ? 48 : 52, po = w ? 4 : 8; u8 *o = il >= sz ? in : ol >= sz ? out : NULL; if (!o) return 0xC0000023;
        afd_event_update(h, s); u64 ev = afd_ptr(in, w); u32 got = s->latched; s->latched = 0;
        memset(o + po, 0, sz - po); *(u32 *)(o + po) = got;
        if (got & AFDE_CONNFAIL) *(i32 *)(o + po + 4 + 4 * 4) = (i32)s->connerr;   /* EventStatus[FD_CONNECT_BIT] */
        struct handle *e = ev ? h_get(ev) : NULL; if (e && e->type == H_EVENT) *ev_sig(e) = 0;
        return afd_done(h, evt, ctx, iosb, 0, 0); }
    case 45: if (il >= 4 && (*(u32 *)in & 0x4)) { put_iosb(iosb, 0xC00000D8, 0); return 0xC00000D8; }   /* AFD_IMMEDIATE (non-blocking socket): STATUS_CANT_WAIT -> WSAEWOULDBLOCK */
             put_iosb(iosb, 0x103, 0); return 0x103;   /* ADDRESS_LIST_CHANGE: never fires */
    case 18: case 19: case 20: case 21: case 26: case 27: case 28: case 29: case 35: case 42:   /* connect/disconnect data & options, defer accept, validate group */
        return afd_done(h, evt, ctx, iosb, 0, 0);
    case 22: case 23: case 24: case 25: case 41: return afd_done(h, evt, ctx, iosb, 0, 0);
    }
    if (afd_trace() || getenv("NT_UNIMPL")) fprintf(stderr, "[unimpl] afd ioctl op %u code %#x\n", op, code);
    return 0xC0000010;
}

static NTSTATUS afd_ioctl(struct handle *h, u64 evt, u64 apc, u64 ctx, u64 iosb, u32 code, u8 *in, u32 il, u8 *out, u32 ol)
{
    NTSTATUS r = afd_ioctl2(h, evt, apc, ctx, iosb, code, in, il, out, ol); if (afd_trace()) fprintf(stderr, "[afd]   -> %#x\n", (unsigned)r);
    ntk_kick_poller();   /* queued requests, event masks and re-enabled events change what the poller must watch: have it rebuild its fd set */
    return r;
}
/* the longest ntk_sleep's poller may sleep for AFD's sake (100 ns units): the coarse tick or the nearest SELECT timeout */
static i64 afd_bound(i64 now)
{
    if (!afd_nev && !afd_pending()) return 1 << 30;
    if (ntk_nthreads < 2) return 1000;
    i64 b = AFD_COARSE - (now - afd_last);
    for (int i = 0; i < 256; i++) if (afdps[i].used && afdps[i].op == 9 && !afdps[i].infinite && afdps[i].deadline - now < b) b = afdps[i].deadline - now;
    return b;
}
