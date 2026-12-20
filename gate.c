// GL-RMQ1 V1.8.7 managed streamer only. Keep VIN and IVPS running.
// Defer channel zero's receive and link until a reader actually opens /stream.
#define _GNU_SOURCE
#include "ax_ivps_api.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
typedef AX_MOD_INFO_T Endpoint;
#include "ax_venc_api.h"
typedef AX_VENC_RECV_PIC_PARAM_T Receive;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int wanted, linked, started, ready, enabled;
static Endpoint from, to;
static Receive param;
static int64_t next;
static int64_t ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#define REAL(fn) ((__typeof__(&fn))dlsym(RTLD_NEXT, #fn))

static int managed(const Endpoint *a, const Endpoint *b) {
  return a && b && a->enModId == AX_ID_IVPS && b->enModId == AX_ID_VENC &&
         !a->s32GrpId && !a->s32ChnId && !b->s32GrpId && !b->s32ChnId;
}
int AX_SYS_Link(const Endpoint *a, const Endpoint *b) {
  if (!managed(a, b))
    return REAL(AX_SYS_Link)(a, b);
  pthread_mutex_lock(&lock);
  from = *a;
  to = *b;
  enabled = 1;
  pthread_mutex_unlock(&lock);
  return 0;
}
int AX_VENC_StartRecvFrame(int ch, const Receive *p) {
  if (ch || !p)
    return REAL(AX_VENC_StartRecvFrame)(ch, p);
  pthread_mutex_lock(&lock);
  param = *p;
  ready = 1;
  next = 0;
  pthread_mutex_unlock(&lock);
  return 0;
}
static int idle(void) {
  int ret = 0;
  if (linked) {
    ret = REAL(AX_SYS_UnLink)(&from, &to);
    if (!ret)
      linked = 0;
  }
  if (!ret && started) {
    ret = REAL(AX_VENC_StopRecvFrame)(0);
    if (!ret)
      started = 0;
  }
  return ret;
}
int AX_SYS_UnLink(const Endpoint *a, const Endpoint *b) {
  if (!managed(a, b))
    return REAL(AX_SYS_UnLink)(a, b);
  pthread_mutex_lock(&lock);
  enabled = 0;
  int r = idle();
  pthread_mutex_unlock(&lock);
  return r;
}
int AX_VENC_StopRecvFrame(int ch) {
  if (ch)
    return REAL(AX_VENC_StopRecvFrame)(ch);
  pthread_mutex_lock(&lock);
  ready = 0;
  int r = idle();
  pthread_mutex_unlock(&lock);
  return r;
}
// The vendor /state HTTP stream count tracks direct video readers.
// Its shared memory sinks include a permanent gl-pion reader even when idle.
static int clients(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  struct timeval tv = {0, 150000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  struct sockaddr_un a = {.sun_family = AF_UNIX,
                          .sun_path = "/run/kvmd/ustreamer.sock"};
  const char req[] = "GET /state HTTP/1.0\r\nHost: localhost\r\n\r\n";
  char buf[4096];
  int at = 0, yes = -1;
  if (!connect(fd, (void *)&a, sizeof a) &&
      send(fd, req, sizeof req - 1, MSG_NOSIGNAL) == sizeof req - 1) {
    while (at < sizeof buf - 1) {
      int n = read(fd, buf + at, sizeof buf - 1 - at);
      if (n <= 0)
        break;
      at += n;
      buf[at] = 0;
      char *p = strstr(buf, "\"stream\":");
      if (p && (p = strstr(p, "\"clients\":")) && strchr(p, ',')) {
        yes = atoi(p + 10) > 0;
        break;
      }
    }
  }
  close(fd);
  return yes;
}
int AX_VENC_GetStream(int ch, AX_VENC_STREAM_T *stream, int timeout) {
  if (ch)
    return REAL(AX_VENC_GetStream)(ch, stream, timeout);
  for (;;) {
    pthread_mutex_lock(&lock);
    if (!ready || !enabled) {
      pthread_mutex_unlock(&lock);
      usleep(10000);
      return -1;
    }
    if (ms() >= next) {
      wanted = clients();
      next = ms() + 100;
      if (wanted <= 0) {
        if (idle())
          wanted = -1;
      } else {
        if (!started)
          started = !REAL(AX_VENC_StartRecvFrame)(0, &param);
        if (started && !linked) {
          linked = !REAL(AX_SYS_Link)(&from, &to);
          if (!linked)
            idle();
        }
      }
    }
    int live = started && linked && wanted > 0;
    int offline = wanted < 0;
    pthread_mutex_unlock(&lock);
    if (offline) {
      usleep(50000);
      return -1;
    }
    if (live)
      return REAL(AX_VENC_GetStream)(
          ch, stream, timeout < 0 || timeout > 200 ? 200 : timeout);
    usleep(25000);
  }
}

// The SDK copies this configuration synchronously. One retained output frame
// lets the screenshot client acquire ownership atomically, even with VENC off.
int AX_IVPS_SetPipelineAttr(IVPS_GRP g, AX_IVPS_PIPELINE_ATTR_T *p) {
  if (g || !p || p->nOutChnNum != 1)
    return REAL(AX_IVPS_SetPipelineAttr)(g, p);
  unsigned char depth = p->nOutFifoDepth[0];
  p->nOutFifoDepth[0] = 1;
  int r = REAL(AX_IVPS_SetPipelineAttr)(g, p);
  p->nOutFifoDepth[0] = depth;
  return r;
}
