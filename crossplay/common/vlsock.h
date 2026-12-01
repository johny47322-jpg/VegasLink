/*
 * vlsock.h - small portability layer (sockets, mutexes, threads, time) so the
 * tunnel engine builds both as part of the Windows DLL and on Linux for tests.
 */
#ifndef VLSOCK_H
#define VLSOCK_H

#include "vltypes.h"

#ifdef _WIN32
#  ifndef FD_SETSIZE
#    define FD_SETSIZE 256
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <stdlib.h>

typedef SOCKET vl_socket_t;
typedef int vl_socklen_t;
typedef CRITICAL_SECTION vl_mutex_t;

#  define VL_INVALID_SOCKET INVALID_SOCKET
#  define VL_EWOULDBLOCK    WSAEWOULDBLOCK
#  define VL_ECONNRESET     WSAECONNRESET
#  define vl_closesocket    closesocket
#  define vl_sockerr()      WSAGetLastError()

#  ifndef SIO_UDP_CONNRESET
#    define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#  endif

static __inline void vl_mutex_init(vl_mutex_t *m)    { InitializeCriticalSection(m); }
static __inline void vl_mutex_lock(vl_mutex_t *m)    { EnterCriticalSection(m); }
static __inline void vl_mutex_unlock(vl_mutex_t *m)  { LeaveCriticalSection(m); }
static __inline void vl_mutex_destroy(vl_mutex_t *m) { DeleteCriticalSection(m); }

static __inline uint32_t vl_now_ms(void) { return (uint32_t)GetTickCount(); }
static __inline void vl_sleep_ms(unsigned ms) { Sleep(ms); }

static __inline int vl_set_nonblocking(vl_socket_t s)
{
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on);
}

/* Stops Windows from reporting ICMP "port unreachable" as WSAECONNRESET on
 * later recvfrom() calls, which would otherwise break the receive loop. */
static __inline void vl_disable_udp_connreset(vl_socket_t s)
{
    BOOL off = FALSE;
    DWORD ret = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), NULL, 0, &ret, NULL, NULL);
}

typedef void (*vl_thread_fn)(void *arg);
typedef struct vl_thread_boot { vl_thread_fn fn; void *arg; } vl_thread_boot;

static DWORD WINAPI vl_thread_trampoline(LPVOID p)
{
    vl_thread_boot b = *(vl_thread_boot *)p;
    free(p);
    b.fn(b.arg);
    return 0;
}

static __inline int vl_thread_start(vl_thread_fn fn, void *arg)
{
    HANDLE h;
    vl_thread_boot *b = (vl_thread_boot *)malloc(sizeof(*b));
    if (!b) {
        return -1;
    }
    b->fn = fn;
    b->arg = arg;
    h = CreateThread(NULL, 0, vl_thread_trampoline, b, 0, NULL);
    if (!h) {
        free(b);
        return -1;
    }
    CloseHandle(h);
    return 0;
}

#else /* POSIX */

#  include <sys/types.h>
#  include <sys/socket.h>
#  include <sys/select.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
#  include <pthread.h>
#  include <time.h>
#  include <stdlib.h>

typedef int vl_socket_t;
typedef socklen_t vl_socklen_t;
typedef pthread_mutex_t vl_mutex_t;

#  define VL_INVALID_SOCKET (-1)
#  define VL_EWOULDBLOCK    EWOULDBLOCK
#  define VL_ECONNRESET     ECONNRESET
#  define vl_closesocket    close
#  define vl_sockerr()      errno

static inline void vl_mutex_init(vl_mutex_t *m)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}
static inline void vl_mutex_lock(vl_mutex_t *m)    { pthread_mutex_lock(m); }
static inline void vl_mutex_unlock(vl_mutex_t *m)  { pthread_mutex_unlock(m); }
static inline void vl_mutex_destroy(vl_mutex_t *m) { pthread_mutex_destroy(m); }

static inline uint32_t vl_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}
static inline void vl_sleep_ms(unsigned ms) { usleep(ms * 1000u); }

static inline int vl_set_nonblocking(vl_socket_t s)
{
    int fl = fcntl(s, F_GETFL, 0);
    return fcntl(s, F_SETFL, fl | O_NONBLOCK);
}
static inline void vl_disable_udp_connreset(vl_socket_t s) { (void)s; }

typedef void (*vl_thread_fn)(void *arg);
typedef struct vl_thread_boot { vl_thread_fn fn; void *arg; } vl_thread_boot;

static void *vl_thread_trampoline(void *p)
{
    vl_thread_boot b = *(vl_thread_boot *)p;
    free(p);
    b.fn(b.arg);
    return NULL;
}

static inline int vl_thread_start(vl_thread_fn fn, void *arg)
{
    pthread_t t;
    vl_thread_boot *b = (vl_thread_boot *)malloc(sizeof(*b));
    if (!b) {
        return -1;
    }
    b->fn = fn;
    b->arg = arg;
    if (pthread_create(&t, NULL, vl_thread_trampoline, b) != 0) {
        free(b);
        return -1;
    }
    pthread_detach(t);
    return 0;
}

#endif

/* Elapsed milliseconds between two vl_now_ms() readings; wrap-safe. */
#define VL_ELAPSED(now, then) ((uint32_t)((uint32_t)(now) - (uint32_t)(then)))

#endif /* VLSOCK_H */
