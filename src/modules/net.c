/* socket and select: TCP/UDP networking (BSD sockets, Winsock on Windows), close to
 * Python's modules. Data received is a list of byte ints; sends take such a list or a str
 * (UTF-8). recv_until/recv_exact read through a buffer kept per socket, for line or
 * header based protocols such as HTTP. */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600   /* inet_ntop, WSAPoll */
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define BAD_SOCKET INVALID_SOCKET
#define closesock closesocket
#define sockerrno WSAGetLastError()
#define pollfd_t WSAPOLLFD
#define poll_fn WSAPoll
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCKET (-1)
#define closesock close
#define sockerrno errno
#define pollfd_t struct pollfd
#define poll_fn poll
#endif

#include "../builtins.h"
#include "../memory.h"
#include "../object.h"
#include "../platform.h"
#include "../vm.h"
#include "modules.h"

static ObjClass* socketClass;
static ObjClass* timeoutError;
static ObjClass* gaiError;
static ObjClass* refusedError;
static ObjClass* resetError;
static ObjClass* abortedError;
static ObjClass* brokenPipeError;

typedef struct {
    sock_t s;
    int family, type;
    double timeout;   /* seconds; < 0 blocks */
    bool open;
    unsigned char* buf;   /* bytes received but not handed out yet */
    size_t len, cap;
} Sock;

static void sockFree(void* p) {
    Sock* k = (Sock*)p;
    if (k->open) closesock(k->s);
    free(k->buf);
    free(k);
}

static const char* errText(int e, char* buf, size_t n) {
#ifdef _WIN32
    buf[0] = '\0';
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, (DWORD)e, 0, buf, (DWORD)n, NULL);
    size_t l = strlen(buf);
    while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r' || buf[l - 1] == '.')) buf[--l] = '\0';
    return buf;
#else
    snprintf(buf, n, "%s", strerror(e));
    return buf;
#endif
}

static bool raiseErr(int e, const char* what) {
    char text[256];
    errText(e, text, sizeof text);
    ObjClass* cls = vm.ioError;
#ifdef _WIN32
    if (e == WSAECONNREFUSED) cls = refusedError;
    else if (e == WSAECONNRESET) cls = resetError;
    else if (e == WSAECONNABORTED) cls = abortedError;
    else if (e == WSAETIMEDOUT) cls = timeoutError;
#else
    if (e == ECONNREFUSED) cls = refusedError;
    else if (e == ECONNRESET) cls = resetError;
    else if (e == ECONNABORTED) cls = abortedError;
    else if (e == EPIPE) cls = brokenPipeError;
    else if (e == ETIMEDOUT) cls = timeoutError;
#endif
    if (what) return vm_raise(cls, "[Errno %d] %s (%s)", e, text, what);
    return vm_raise(cls, "[Errno %d] %s", e, text);
}

static Sock* getSock(Value v, bool open) {
    if (!IS_INSTANCE(v) || AS_INSTANCE(v)->klass != socketClass || !AS_INSTANCE(v)->foreign) {
        vm_raise(vm.typeError, "expected a socket");
        return NULL;
    }
    Sock* k = (Sock*)AS_INSTANCE(v)->foreign;
    if (open && !k->open) {
        vm_raise(vm.ioError, "[Errno 9] Bad file descriptor (the socket is closed)");
        return NULL;
    }
    return k;
}

static Value wrapSock(sock_t s, int family, int type, double timeout) {
    Sock* k = (Sock*)calloc(1, sizeof(Sock));
    k->s = s;
    k->family = family;
    k->type = type;
    k->timeout = timeout;
    k->open = true;
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    ObjInstance* in = newInstance(socketClass);
    in->foreign = k;
    in->foreignFree = sockFree;
    return OBJ_VAL(in);
}

/* waits until the socket is readable (or writable); false with socket.timeout raised */
static bool waitFor(Sock* k, bool write, const char* what) {
    if (k->timeout < 0) return true;
    pollfd_t p;
    p.fd = k->s;
    p.events = write ? POLLOUT : POLLIN;
    p.revents = 0;
    int r;
    do {
        r = poll_fn(&p, 1, (int)(k->timeout * 1000));
    } while (r < 0 && sockerrno == EINTR);
    if (r == 0) return vm_raise(timeoutError, "timed out (%s)", what);
    if (r < 0) return raiseErr(sockerrno, what);
    return true;
}

#ifdef _WIN32
/* WSAPoll does not report a failed non-blocking connect on every Windows version: select
   reports it in the exception set */
static bool waitConnect(Sock* k) {
    fd_set w, x;
    FD_ZERO(&w);
    FD_ZERO(&x);
    FD_SET(k->s, &w);
    FD_SET(k->s, &x);
    struct timeval tv;
    tv.tv_sec = (long)k->timeout;
    tv.tv_usec = (long)((k->timeout - (double)tv.tv_sec) * 1e6);
    int r = select(0, NULL, &w, &x, &tv);
    if (r == 0) return vm_raise(timeoutError, "timed out (connect)");
    if (r < 0) return raiseErr(sockerrno, "connect");
    return true;   /* SO_ERROR tells success from failure */
}
#else
static bool waitConnect(Sock* k) { return waitFor(k, true, "connect"); }
#endif

/* (host, port) -> a resolved address */
static bool resolve(Value addr, int family, int type, bool passive, struct sockaddr_storage* out, socklen_t* outLen) {
    if (!IS_TUPLE(addr) || AS_TUPLE(addr)->items.count < 2 || !IS_INT(AS_TUPLE(addr)->items.values[1]))
        return vm_raise(vm.typeError, "an address is a (host, port) tuple");
    Value hv = AS_TUPLE(addr)->items.values[0];
    if (!IS_STRING(hv)) return vm_raise(vm.typeError, "the host must be a str");
    const char* host = AS_CSTRING(hv);
    char port[16];
    snprintf(port, sizeof port, "%lld", (long long)AS_INT(AS_TUPLE(addr)->items.values[1]));
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = family;
    hints.ai_socktype = type;
    if (passive) hints.ai_flags = AI_PASSIVE;
    if (*host == '\0' || strcmp(host, "0.0.0.0") == 0) host = passive ? NULL : "127.0.0.1";
    if (host && strcmp(host, "<broadcast>") == 0) host = "255.255.255.255";
    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0 || !res) {
        return vm_raise(gaiError, "[Errno %d] %s: '%s'", rc, rc ? gai_strerror(rc) : "no address",
                        host ? host : "");
    }
    memcpy(out, res->ai_addr, res->ai_addrlen);
    *outLen = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return true;
}

static Value addrTuple(struct sockaddr* sa) {
    char host[INET6_ADDRSTRLEN] = "?";
    int port = 0;
    if (sa->sa_family == AF_INET) {
        struct sockaddr_in* in = (struct sockaddr_in*)sa;
        inet_ntop(AF_INET, &in->sin_addr, host, sizeof host);
        port = ntohs(in->sin_port);
    } else if (sa->sa_family == AF_INET6) {
        struct sockaddr_in6* in6 = (struct sockaddr_in6*)sa;
        inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof host);
        port = ntohs(in6->sin6_port);
    }
    Value items[2] = {OBJ_VAL(cstr(host)), INT_VAL(port)};
    vm_pushRoot(items[0]);
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    return OBJ_VAL(t);
}

static Value bytesValue(const unsigned char* data, size_t n) {
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (size_t i = 0; i < n; i++) listAppend(l, INT_VAL(data[i]));
    vm_popRoot();
    return OBJ_VAL(l);
}

/* ---------------------------------------------------------------- the module */

/* socket(family=AF_INET, type=SOCK_STREAM) */
NATIVE(n_socket) {
    int family = argc > 0 && IS_INT(args[0]) ? (int)AS_INT(args[0]) : AF_INET;
    int type = argc > 1 && IS_INT(args[1]) ? (int)AS_INT(args[1]) : SOCK_STREAM;
    sock_t s = socket(family, type, 0);
    if (s == BAD_SOCKET) return raiseErr(sockerrno, "socket");
    RETURN(wrapSock(s, family, type, -1));
}

NATIVE(n_gethostname) {
    UNUSED;
    char name[256] = "";
    gethostname(name, sizeof name);
    RETURN(OBJ_VAL(cstr(name)));
}

/* gethostbyname(name) -> an IPv4 address */
NATIVE(n_gethostbyname) {
    UNUSED;
    if (!IS_STRING(args[0])) return vm_raise(vm.typeError, "gethostbyname() needs a str");
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    int rc = getaddrinfo(AS_CSTRING(args[0]), NULL, &hints, &res);
    if (rc != 0 || !res) return vm_raise(gaiError, "[Errno %d] %s", rc, rc ? gai_strerror(rc) : "no address");
    char host[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &((struct sockaddr_in*)res->ai_addr)->sin_addr, host, sizeof host);
    freeaddrinfo(res);
    RETURN(OBJ_VAL(cstr(host)));
}

/* getaddrinfo(host, port, family=0, type=0) -> [(family, type, proto, "", (host, port))] */
NATIVE(n_getaddrinfo) {
    const char* host = argc > 0 && IS_STRING(args[0]) ? AS_CSTRING(args[0]) : NULL;
    char port[16] = "";
    if (argc > 1 && IS_INT(args[1])) snprintf(port, sizeof port, "%lld", (long long)AS_INT(args[1]));
    else if (argc > 1 && IS_STRING(args[1])) snprintf(port, sizeof port, "%s", AS_CSTRING(args[1]));
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = argc > 2 && IS_INT(args[2]) ? (int)AS_INT(args[2]) : AF_UNSPEC;
    hints.ai_socktype = argc > 3 && IS_INT(args[3]) ? (int)AS_INT(args[3]) : 0;
    int rc = getaddrinfo(host, port[0] ? port : NULL, &hints, &res);
    if (rc != 0) return vm_raise(gaiError, "[Errno %d] %s", rc, gai_strerror(rc));
    ObjList* l = newList();
    vm_pushRoot(OBJ_VAL(l));
    for (struct addrinfo* a = res; a; a = a->ai_next) {
        Value items[5] = {INT_VAL(a->ai_family), INT_VAL(a->ai_socktype), INT_VAL(a->ai_protocol), NIL_VAL, NIL_VAL};
        items[3] = OBJ_VAL(cstr(""));
        vm_pushRoot(items[3]);
        items[4] = addrTuple(a->ai_addr);
        vm_pushRoot(items[4]);
        listAppend(l, OBJ_VAL(newTuple(5, items)));
        vm_popRoot();
        vm_popRoot();
    }
    freeaddrinfo(res);
    vm_popRoot();
    RETURN(OBJ_VAL(l));
}

/* ---------------------------------------------------------------- socket methods */

NATIVE(s_bind) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    struct sockaddr_storage sa;
    socklen_t len;
    if (!resolve(args[1], k->family, k->type, true, &sa, &len)) return false;
    if (bind(k->s, (struct sockaddr*)&sa, len) != 0) return raiseErr(sockerrno, "bind");
    RETURN(NIL_VAL);
}

NATIVE(s_listen) {
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    int backlog = argc > 1 && IS_INT(args[1]) ? (int)AS_INT(args[1]) : 128;
    if (listen(k->s, backlog) != 0) return raiseErr(sockerrno, "listen");
    RETURN(NIL_VAL);
}

NATIVE(s_accept) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    if (!waitFor(k, false, "accept")) return false;
    struct sockaddr_storage sa;
    socklen_t len = sizeof sa;
    sock_t c;
    do {
        c = accept(k->s, (struct sockaddr*)&sa, &len);
    } while (c == BAD_SOCKET && sockerrno == EINTR);
    if (c == BAD_SOCKET) return raiseErr(sockerrno, "accept");
    Value items[2];
    items[0] = wrapSock(c, k->family, k->type, k->timeout);   /* inherits the timeout */
    vm_pushRoot(items[0]);
    items[1] = addrTuple((struct sockaddr*)&sa);
    vm_pushRoot(items[1]);
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(s_connect) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    struct sockaddr_storage sa;
    socklen_t len;
    if (!resolve(args[1], k->family, k->type, false, &sa, &len)) return false;
    if (k->timeout < 0) {
        if (connect(k->s, (struct sockaddr*)&sa, len) != 0) return raiseErr(sockerrno, "connect");
        RETURN(NIL_VAL);
    }
    /* with a timeout: non-blocking connect, then wait */
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(k->s, FIONBIO, &nb);
#else
    int flags = fcntl(k->s, F_GETFL);
    fcntl(k->s, F_SETFL, flags | O_NONBLOCK);
#endif
    int rc = connect(k->s, (struct sockaddr*)&sa, len);
    int e = rc == 0 ? 0 : sockerrno;
#ifdef _WIN32
    bool pending = e == WSAEWOULDBLOCK;
#else
    bool pending = e == EINPROGRESS;
#endif
    bool ok = true;
    if (rc != 0 && pending) {
        ok = waitConnect(k);
        if (ok) {
            int soerr = 0;
            socklen_t sl = sizeof soerr;
            getsockopt(k->s, SOL_SOCKET, SO_ERROR, (char*)&soerr, &sl);
            if (soerr) ok = raiseErr(soerr, "connect");
        }
    } else if (rc != 0) {
        ok = raiseErr(e, "connect");
    }
#ifdef _WIN32
    nb = 0;
    ioctlsocket(k->s, FIONBIO, &nb);
#else
    fcntl(k->s, F_SETFL, flags);
#endif
    if (!ok) return false;
    RETURN(NIL_VAL);
}

static bool sendAll(Sock* k, const unsigned char* data, int len, int* sent, struct sockaddr* to, socklen_t tolen) {
    int done = 0;
    while (done < len) {
        if (!waitFor(k, true, "send")) return false;
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        int n = to ? (int)sendto(k->s, (const char*)data + done, len - done, flags, to, tolen)
                   : (int)send(k->s, (const char*)data + done, len - done, flags);
        if (n < 0) {
            if (sockerrno == EINTR) continue;
            return raiseErr(sockerrno, "send");
        }
        done += n;
        if (to) break;   /* datagrams go whole */
    }
    *sent = done;
    return true;
}

/* send(data) -> bytes sent; sendall sends everything */
NATIVE(s_sendall) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    unsigned char* data;
    int len, sent;
    if (!toByteBuffer(args[1], "sendall()", &data, &len)) return false;
    bool ok = sendAll(k, data, len, &sent, NULL, 0);
    free(data);
    if (!ok) return false;
    RETURN(INT_VAL(sent));
}

NATIVE(s_sendto) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    struct sockaddr_storage sa;
    socklen_t salen;
    if (!resolve(args[2], k->family, k->type, false, &sa, &salen)) return false;
    unsigned char* data;
    int len, sent;
    if (!toByteBuffer(args[1], "sendto()", &data, &len)) return false;
    bool ok = sendAll(k, data, len, &sent, (struct sockaddr*)&sa, salen);
    free(data);
    if (!ok) return false;
    RETURN(INT_VAL(sent));
}

/* reads what is available (at least one byte unless the peer closed): appends to the buffer */
static bool fill(Sock* k, size_t want, bool* eof) {
    *eof = false;
    if (!waitFor(k, false, "recv")) return false;
    if (k->cap - k->len < want) {
        k->cap = k->len + want + 4096;
        k->buf = (unsigned char*)realloc(k->buf, k->cap);
    }
    int n;
    do {
        n = (int)recv(k->s, (char*)k->buf + k->len, (int)(k->cap - k->len), 0);
    } while (n < 0 && sockerrno == EINTR);
    if (n < 0) return raiseErr(sockerrno, "recv");
    if (n == 0) *eof = true;
    k->len += (size_t)n;
    return true;
}

static Value takeBuffered(Sock* k, size_t n) {
    Value v = bytesValue(k->buf, n);
    memmove(k->buf, k->buf + n, k->len - n);
    k->len -= n;
    return v;
}

/* recv(bufsize=4096): what arrives (at most bufsize bytes); [] once the peer has closed */
NATIVE(s_recv) {
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    int64_t size = argc > 1 && IS_INT(args[1]) ? AS_INT(args[1]) : 4096;
    if (size <= 0) RETURN(bytesValue(NULL, 0));
    if (k->len == 0) {
        bool eof;
        if (!fill(k, (size_t)size, &eof)) return false;
    }
    RETURN(takeBuffered(k, k->len < (size_t)size ? k->len : (size_t)size));
}

/* recv_until(delimiter, max=1 MiB): bytes up to and including delimiter (a str or byte list);
   at end of stream, what is left */
NATIVE(s_recv_until) {
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    unsigned char* delim;
    int dlen;
    if (!toByteBuffer(args[1], "recv_until()", &delim, &dlen)) return false;
    int64_t max = argc > 2 && IS_INT(args[2]) ? AS_INT(args[2]) : (1 << 20);
    size_t scanned = 0;
    for (;;) {
        if (dlen > 0 && k->len >= (size_t)dlen) {
            for (size_t i = scanned; i + (size_t)dlen <= k->len; i++) {
                if (memcmp(k->buf + i, delim, (size_t)dlen) == 0) {
                    free(delim);
                    RETURN(takeBuffered(k, i + (size_t)dlen));
                }
            }
            scanned = k->len - (size_t)dlen + 1;
        }
        if ((int64_t)k->len >= max) {
            free(delim);
            return vm_raise(vm.valueError, "recv_until(): no delimiter within %lld bytes", (long long)max);
        }
        bool eof;
        if (!fill(k, 4096, &eof)) {
            free(delim);
            return false;
        }
        if (eof) {
            free(delim);
            RETURN(takeBuffered(k, k->len));
        }
    }
}

/* recv_exact(n): exactly n bytes, or ConnectionError when the stream ends first */
NATIVE(s_recv_exact) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    if (!IS_INT(args[1]) || AS_INT(args[1]) < 0) return vm_raise(vm.valueError, "recv_exact() needs a size");
    size_t n = (size_t)AS_INT(args[1]);
    while (k->len < n) {
        bool eof;
        if (!fill(k, n - k->len, &eof)) return false;
        if (eof) return vm_raise(abortedError, "the connection closed after %zu of %zu bytes", k->len, n);
    }
    RETURN(takeBuffered(k, n));
}

NATIVE(s_recvfrom) {
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    int64_t size = argc > 1 && IS_INT(args[1]) ? AS_INT(args[1]) : 65536;
    if (!waitFor(k, false, "recvfrom")) return false;
    unsigned char* buf = (unsigned char*)malloc((size_t)(size > 0 ? size : 1));
    struct sockaddr_storage sa;
    socklen_t len = sizeof sa;
    int n = (int)recvfrom(k->s, (char*)buf, (int)size, 0, (struct sockaddr*)&sa, &len);
    if (n < 0) {
        free(buf);
        return raiseErr(sockerrno, "recvfrom");
    }
    Value items[2];
    items[0] = bytesValue(buf, (size_t)n);
    free(buf);
    vm_pushRoot(items[0]);
    items[1] = addrTuple((struct sockaddr*)&sa);
    vm_pushRoot(items[1]);
    ObjTuple* t = newTuple(2, items);
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

NATIVE(s_settimeout) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (!k) return false;
    if (IS_NIL(args[1])) k->timeout = -1;
    else if (IS_INT(args[1])) k->timeout = (double)AS_INT(args[1]);
    else if (IS_FLOAT(args[1])) k->timeout = AS_FLOAT(args[1]);
    else return vm_raise(vm.typeError, "timeout must be a number or nil");
    if (k->timeout < 0 && !IS_NIL(args[1])) return vm_raise(vm.valueError, "timeout value out of range");
    RETURN(NIL_VAL);
}

NATIVE(s_gettimeout) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (!k) return false;
    RETURN(k->timeout < 0 ? NIL_VAL : FLOAT_VAL(k->timeout));
}

NATIVE(s_setblocking) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (!k) return false;
    k->timeout = isFalsey(args[1]) ? 0.0 : -1;
    RETURN(NIL_VAL);
}

/* setsockopt(level, option, value) with an int value */
NATIVE(s_setsockopt) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    if (!IS_INT(args[1]) || !IS_INT(args[2])) return vm_raise(vm.typeError, "setsockopt(level, option, value)");
    int v = IS_INT(args[3]) ? (int)AS_INT(args[3]) : (isFalsey(args[3]) ? 0 : 1);
    if (setsockopt(k->s, (int)AS_INT(args[1]), (int)AS_INT(args[2]), (const char*)&v, sizeof v) != 0)
        return raiseErr(sockerrno, "setsockopt");
    RETURN(NIL_VAL);
}

NATIVE(s_getsockname) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    struct sockaddr_storage sa;
    socklen_t len = sizeof sa;
    if (getsockname(k->s, (struct sockaddr*)&sa, &len) != 0) return raiseErr(sockerrno, "getsockname");
    RETURN(addrTuple((struct sockaddr*)&sa));
}

NATIVE(s_getpeername) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    struct sockaddr_storage sa;
    socklen_t len = sizeof sa;
    if (getpeername(k->s, (struct sockaddr*)&sa, &len) != 0) return raiseErr(sockerrno, "getpeername");
    RETURN(addrTuple((struct sockaddr*)&sa));
}

NATIVE(s_shutdown) {
    UNUSED;
    Sock* k = getSock(args[0], true);
    if (!k) return false;
    shutdown(k->s, IS_INT(args[1]) ? (int)AS_INT(args[1]) : 2);
    RETURN(NIL_VAL);
}

NATIVE(s_close) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (!k) return false;
    if (k->open) {
        closesock(k->s);
        k->open = false;
    }
    RETURN(NIL_VAL);
}

NATIVE(s_fileno) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (!k) return false;
    RETURN(INT_VAL(k->open ? (int64_t)k->s : -1));
}

/* how many received bytes wait in the socket's own buffer (select() cannot see those) */
NATIVE(s_buffered) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (!k) return false;
    RETURN(INT_VAL((int64_t)k->len));
}

NATIVE(s_enter) { UNUSED; RETURN(args[0]); }
NATIVE(s_exit) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (k && k->open) {
        closesock(k->s);
        k->open = false;
    }
    RETURN(BOOL_VAL(false));
}

NATIVE(s_repr) {
    UNUSED;
    Sock* k = getSock(args[0], false);
    if (!k) return false;
    char buf[96];
    snprintf(buf, sizeof buf, "<socket fd=%lld %s%s>", k->open ? (long long)k->s : -1LL,
             k->type == SOCK_DGRAM ? "udp" : "tcp", k->open ? "" : " closed");
    RETURN(OBJ_VAL(cstr(buf)));
}

/* ---------------------------------------------------------------- select */

static bool fdOf(Value v, int64_t* out) {
    if (IS_INT(v)) { *out = AS_INT(v); return true; }
    if (IS_INSTANCE(v) && AS_INSTANCE(v)->klass == socketClass && AS_INSTANCE(v)->foreign) {
        Sock* k = (Sock*)AS_INSTANCE(v)->foreign;
        if (!k->open) return vm_raise(vm.valueError, "select() got a closed socket");
        *out = (int64_t)k->s;
        return true;
    }
    Value f;
    if (vm_getAttr(v, cstr("fileno"), &f)) {
        Value r;
        if (vm_call(f, 0, NULL, &r) && IS_INT(r)) { *out = AS_INT(r); return true; }
    }
    return vm_raise(vm.typeError, "select() needs sockets or file descriptors");
}

static bool hasBuffered(Value v) {
    return IS_INSTANCE(v) && AS_INSTANCE(v)->klass == socketClass && AS_INSTANCE(v)->foreign &&
           ((Sock*)AS_INSTANCE(v)->foreign)->len > 0;
}

/* select(rlist, wlist, xlist, timeout=nil) -> (readable, writable, errored) */
NATIVE(n_select) {
    ObjList* lists[3];
    for (int i = 0; i < 3; i++) {
        if (!IS_SEQ(args[i])) return vm_raise(vm.typeError, "select() takes three lists");
        lists[i] = AS_LIST(args[i]);
    }
    double timeout = -1;
    if (argc > 3 && !IS_NIL(args[3])) {
        if (IS_INT(args[3])) timeout = (double)AS_INT(args[3]);
        else if (IS_FLOAT(args[3])) timeout = AS_FLOAT(args[3]);
        else return vm_raise(vm.typeError, "select() timeout must be a number or nil");
    }
    int total = lists[0]->items.count + lists[1]->items.count + lists[2]->items.count;
    pollfd_t* fds = (pollfd_t*)calloc((size_t)(total > 0 ? total : 1), sizeof(pollfd_t));
    int n = 0;
    bool ready = false;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < lists[i]->items.count; j++) {
            int64_t fd;
            if (!fdOf(lists[i]->items.values[j], &fd)) {
                free(fds);
                return false;
            }
            fds[n].fd = (sock_t)fd;
            fds[n].events = i == 0 ? POLLIN : i == 1 ? POLLOUT : 0;
            if (i == 0 && hasBuffered(lists[i]->items.values[j])) ready = true;
            n++;
        }
    }
    int r = 0;
    if (n > 0) {
        do {
            r = poll_fn(fds, (unsigned long)n, ready ? 0 : (timeout < 0 ? -1 : (int)(timeout * 1000)));
        } while (r < 0 && sockerrno == EINTR);
    } else if (timeout > 0) {
        platform_sleep(timeout);
    }
    if (r < 0) {
        free(fds);
        return raiseErr(sockerrno, "select");
    }
    ObjList* out[3];
    for (int i = 0; i < 3; i++) {
        out[i] = newList();
        vm_pushRoot(OBJ_VAL(out[i]));
    }
    int k = 0;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < lists[i]->items.count; j++, k++) {
            short re = fds[k].revents;
            bool hit = i == 0 ? ((re & (POLLIN | POLLHUP | POLLERR)) || hasBuffered(lists[i]->items.values[j]))
                     : i == 1 ? (re & (POLLOUT | POLLERR)) != 0
                              : (re & (POLLERR | POLLPRI)) != 0;
            if (hit) listAppend(out[i], lists[i]->items.values[j]);
        }
    }
    free(fds);
    Value items[3] = {OBJ_VAL(out[0]), OBJ_VAL(out[1]), OBJ_VAL(out[2])};
    ObjTuple* t = newTuple(3, items);
    vm_popRoot();
    vm_popRoot();
    vm_popRoot();
    RETURN(OBJ_VAL(t));
}

/* ---------------------------------------------------------------- registration */

static ObjModule* makeModule(const char* name) {
    ObjString* n = cstr(name);
    vm_push(OBJ_VAL(n));
    ObjModule* m = newModule(n, n);
    vm_pop();
    return m;
}

static bool netStarted = false;
static void netStartup(void) {
    if (netStarted) return;
    netStarted = true;
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    signal(SIGPIPE, SIG_IGN);   /* a closed peer gives EPIPE, not a fatal signal */
#endif
}

static ObjModule* initSocket(void) {
    netStartup();
    ObjModule* m = makeModule("socket");
    vm_push(OBJ_VAL(m));
    Table* g = &m->globals;
    socketClass = defineNativeClass(g, "SocketType", NULL);
    vm_addObjRoot((Obj**)&socketClass);
    gaiError = defineNativeClass(g, "gaierror", vm.ioError);
    vm_addObjRoot((Obj**)&gaiError);
    Value v;
    if (tableGetStr(&vm.builtins, cstr("TimeoutError"), &v) && IS_CLASS(v)) timeoutError = AS_CLASS(v);
    if (tableGetStr(&vm.builtins, cstr("ConnectionRefusedError"), &v) && IS_CLASS(v)) refusedError = AS_CLASS(v);
    if (tableGetStr(&vm.builtins, cstr("ConnectionResetError"), &v) && IS_CLASS(v)) resetError = AS_CLASS(v);
    if (tableGetStr(&vm.builtins, cstr("ConnectionAbortedError"), &v) && IS_CLASS(v)) abortedError = AS_CLASS(v);
    if (tableGetStr(&vm.builtins, cstr("BrokenPipeError"), &v) && IS_CLASS(v)) brokenPipeError = AS_CLASS(v);
    defineValue(g, "timeout", OBJ_VAL(timeoutError));
    defineValue(g, "error", OBJ_VAL(vm.ioError));
    Table* sm = &socketClass->methods;
    defineNative(sm, "bind", s_bind, 2, 2);
    defineNative(sm, "listen", s_listen, 1, 2);
    defineNative(sm, "accept", s_accept, 1, 1);
    defineNative(sm, "connect", s_connect, 2, 2);
    defineNative(sm, "send", s_sendall, 2, 2);
    defineNative(sm, "sendall", s_sendall, 2, 2);
    defineNative(sm, "sendto", s_sendto, 3, 3);
    defineNative(sm, "recv", s_recv, 1, 2);
    defineNative(sm, "recv_until", s_recv_until, 2, 3);
    defineNative(sm, "recv_exact", s_recv_exact, 2, 2);
    defineNative(sm, "recvfrom", s_recvfrom, 1, 2);
    defineNative(sm, "settimeout", s_settimeout, 2, 2);
    defineNative(sm, "gettimeout", s_gettimeout, 1, 1);
    defineNative(sm, "setblocking", s_setblocking, 2, 2);
    defineNative(sm, "setsockopt", s_setsockopt, 4, 4);
    defineNative(sm, "getsockname", s_getsockname, 1, 1);
    defineNative(sm, "getpeername", s_getpeername, 1, 1);
    defineNative(sm, "shutdown", s_shutdown, 2, 2);
    defineNative(sm, "close", s_close, 1, 1);
    defineNative(sm, "fileno", s_fileno, 1, 1);
    defineNative(sm, "buffered", s_buffered, 1, 1);
    defineNative(sm, "__enter__", s_enter, 1, 1);
    defineNative(sm, "__exit__", s_exit, 1, 4);
    defineNative(sm, "__repr__", s_repr, 1, 1);
    defineNative(g, "socket", n_socket, 0, 3);
    defineNative(g, "gethostname", n_gethostname, 0, 0);
    defineNative(g, "gethostbyname", n_gethostbyname, 1, 1);
    defineNative(g, "getaddrinfo", n_getaddrinfo, 1, 4);
    static const struct { const char* name; int64_t value; } consts[] = {
        {"AF_INET", AF_INET}, {"AF_INET6", AF_INET6}, {"AF_UNSPEC", AF_UNSPEC}, {"SOCK_STREAM", SOCK_STREAM},
        {"SOCK_DGRAM", SOCK_DGRAM}, {"SOL_SOCKET", SOL_SOCKET}, {"SO_REUSEADDR", SO_REUSEADDR},
        {"SO_BROADCAST", SO_BROADCAST}, {"SO_KEEPALIVE", SO_KEEPALIVE}, {"SO_RCVBUF", SO_RCVBUF},
        {"SO_SNDBUF", SO_SNDBUF}, {"IPPROTO_TCP", IPPROTO_TCP}, {"IPPROTO_UDP", IPPROTO_UDP},
        {"TCP_NODELAY", TCP_NODELAY}, {"SHUT_RD", 0}, {"SHUT_WR", 1}, {"SHUT_RDWR", 2}, {NULL, 0}};
    for (int i = 0; consts[i].name; i++) defineValue(g, consts[i].name, INT_VAL(consts[i].value));
    vm_pop();
    return m;
}

static ObjModule* initSelect(void) {
    netStartup();
    ObjModule* m = makeModule("select");
    vm_push(OBJ_VAL(m));
    defineNative(&m->globals, "select", n_select, 3, 4);
    vm_pop();
    return m;
}

void registerNet(void) {
    registerNativeModule("socket", initSocket);
    registerNativeModule("select", initSelect);
}
