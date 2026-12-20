// One J request -> network-order "KJ01", length, PTS (us), sequence, JPEG.
// A zero length carries an error in the PTS field. No frame survives a request.
#define _GNU_SOURCE
#include "ax_ivps_api.h"
#include "ax_venc_api.h"
#include <arpa/inet.h>
#include <dlfcn.h>
#include <endian.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>
#define API(n) static __typeof__(&n) p##n
#define GET(n)                                                                 \
  if (!(p##n = dlsym(RTLD_DEFAULT, #n)))                                       \
  return 2
API(AX_SYS_Init);
API(AX_SYS_Deinit);
API(AX_SYS_GetCurPTS);
API(AX_SYS_MemAlloc);
API(AX_SYS_MemAllocCached);
API(AX_SYS_MemFree);
API(AX_SYS_MmapCache);
API(AX_SYS_Munmap);
API(AX_SYS_MinvalidateCache);
API(AX_SYS_MflushCache);
API(AX_IVPS_Init);
API(AX_IVPS_Deinit);
API(AX_IVPS_GetChnFrame);
API(AX_IVPS_ReleaseChnFrame);
API(AX_VENC_Init);
API(AX_VENC_Deinit);
API(AX_VENC_JpegEncodeOneFrame);
enum { NOSIGNAL = 1, BUSY = 2, INVALID = 3, FAIL = 4, MAX = 3145728 };
static int sendall(int fd, const void *buf, int n) {
  const uint8_t *p = buf;
  while (n) {
    int i = write(fd, p, n);
    if (i <= 0)
      return 1;
    p += i;
    n -= i;
  }
  return 0;
}
static int header(int fd, uint32_t n, uint64_t pts, uint64_t seq) {
  uint32_t data[] = {htonl(0x4b4a3031), htonl(n),         htonl(pts >> 32),
                     htonl(pts),        htonl(seq >> 32), htonl(seq)};
  return sendall(fd, data, sizeof data);
}
#define RX "/sys/bus/i2c/devices/0-0058/"
static int mode(unsigned *w, unsigned *h) {
  FILE *f = fopen(RX "mipi_streaming_state", "r");
  char s[64];
  if (!f)
    return 0;
  int up = fgets(s, sizeof s, f) && !strcmp(s, "connected\n");
  fclose(f);
  if (!up || !(f = fopen(RX "resolution", "r")))
    return 0;
  int valid = fscanf(f, "%ux%u@", w, h) == 2;
  fclose(f);
  return valid;
}
static void expand(unsigned char *dst, const unsigned char *src, int pixels) {
  // Range conversion on private memory. Never write the shared source.
  for (int i = 0; i < pixels; i++) {
    int v = ((src[i] - 16) * 255 + 109) / 219;
    dst[i] = v < 0 ? 0 : v > 255 ? 255 : v;
  }
  for (int i = pixels; i < pixels * 3 / 2; i++) {
    int v = ((src[i] - 16) * 255 + 112) / 224;
    dst[i] = v < 0 ? 0 : v > 255 ? 255 : v;
  }
}
#define TRY(x)                                                                 \
  do {                                                                         \
    if ((x) != 0)                                                              \
      goto done;                                                               \
  } while (0)
static int capture(int fd, int lock) {
  unsigned w, h, x, y;
  AX_U64 since = 0, pts = 0, seq = 0, private = 0, dst = 0;
  void *out = NULL, *copy = NULL, *src = NULL;
  int err = FAIL, held = 0, locked = 0, len = 0;
  union {
    AX_VIDEO_FRAME_T frame;
    uint8_t spare[2048];
  } storage = {0};
  AX_VIDEO_FRAME_T *f = &storage.frame;
  union {
    AX_JPEG_ENCODE_ONCE_PARAMS_T jpeg;
    uint8_t spare[4096];
  } buf = {0};
  AX_JPEG_ENCODE_ONCE_PARAMS_T *j = &buf.jpeg;
  // Limit support to the resolution tested on this firmware.
  if (!mode(&w, &h))
    return header(fd, 0, NOSIGNAL, 0);
  if (w != 1920 || h != 1080)
    return header(fd, 0, INVALID, 0);
  int size = w * h * 3 / 2;
  for (int i = 0; flock(lock, LOCK_EX | LOCK_NB); i++) {
    if (i >= 30)
      return header(fd, 0, BUSY, 0);
    usleep(10000);
  }
  locked = 1;
  TRY(pAX_SYS_GetCurPTS(&since));
  TRY(pAX_SYS_MemAllocCached(&private, &copy, size, 0, (AX_S8 *)"snap_nv12"));
  TRY(pAX_SYS_MemAlloc(&dst, &out, MAX, 0, (AX_S8 *)"snap_jpeg"));
  for (int i = 0; i < 5; i++) {
    TRY(pAX_IVPS_GetChnFrame(0, 0, f, 180));
    held = 1;
    if (f->u64PTS > since)
      break;
    held = 0;
    TRY(pAX_IVPS_ReleaseChnFrame(0, 0, f));
  }
  if (!held)
    goto done;
  AX_U64 current;
  TRY(pAX_SYS_GetCurPTS(&current));
  pts = f->u64PTS;
  seq = f->u64SeqNum;
  if (pts <= since || pts > current || current - pts > 200000 ||
      f->u32Width != w || f->u32Height != h ||
      f->enImgFormat != AX_FORMAT_YUV420_SEMIPLANAR ||
      f->stCompressInfo.enCompressMode != AX_COMPRESS_MODE_NONE ||
      f->u32PicStride[0] != w || f->u32PicStride[1] != w || !f->u64PhyAddr[0] ||
      f->u64PhyAddr[1] != f->u64PhyAddr[0] + w * h || f->u32FrameSize != size) {
    fprintf(stderr, "unexpected frame %u %u %u %u %u %llu %llu %llu\n",
            f->u32Width, f->u32Height, f->u32PicStride[0], f->u32FrameSize,
            f->enImgFormat, since, pts, current);
    err = INVALID;
    goto done;
  }
  src = pAX_SYS_MmapCache(f->u64PhyAddr[0], size);
  if (src == (void *)-1 || !src) {
    src = NULL;
    goto done;
  }
  TRY(pAX_SYS_MinvalidateCache(f->u64PhyAddr[0], src, size));
  expand(copy, src, w * h);
  int unmap = pAX_SYS_Munmap(src, size);
  src = NULL;
  TRY(unmap);
  held = 0;
  TRY(pAX_IVPS_ReleaseChnFrame(0, 0, f));
  TRY(pAX_SYS_MflushCache(private, copy, size));
  j->u32Width = w;
  j->u32Height = h;
  j->enImgFormat = AX_FORMAT_YUV420_SEMIPLANAR;
  j->u32PicStride[0] = j->u32PicStride[1] = w;
  j->u64PhyAddr[0] = private;
  j->u64PhyAddr[1] = private + w * h;
  j->ulPhyAddr = dst;
  j->pu8Addr = out;
  j->u32OutBufSize = MAX;
  j->stJpegParam.u32Qfactor = 88;
  TRY(pAX_VENC_JpegEncodeOneFrame(j));
  len = j->u32Len;
  if (len < 10 || len > MAX || memcmp(out, "\xff\xd8", 2) ||
      memcmp((char *)out + len - 2, "\xff\xd9", 2))
    goto done;
  if (!mode(&x, &y) || x != w || y != h) {
    err = NOSIGNAL;
    goto done;
  }
  err = 0;
done:
  if (src)
    pAX_SYS_Munmap(src, size);
  if (held)
    pAX_IVPS_ReleaseChnFrame(0, 0, f);
  if (copy)
    pAX_SYS_MemFree(private, copy);
  // Copy out of the constrained hardware pool before any network write.
  unsigned char *bytes = NULL;
  if (!err) {
    bytes = malloc(len);
    if (bytes)
      memcpy(bytes, out, len);
    else
      err = FAIL;
  }
  if (out)
    pAX_SYS_MemFree(dst, out);
  if (locked)
    flock(lock, LOCK_UN);
  int ret = err ? header(fd, 0, err, 0)
                : header(fd, len, pts, seq) || sendall(fd, bytes, len);
  free(bytes);
  return ret;
}
int main(void) {
  int fd = dup(1);
  if (fd < 0 || dup2(2, 1) < 0)
    return 1;
  signal(SIGPIPE, SIG_IGN);
  int lock =
      open("/run/kvmd/snap.lock", O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
  if (lock < 0)
    return 1;
  char *libs[] = {"sys", "ivps", "venc", NULL};
  for (int i = 0; libs[i]; i++) {
    char path[100];
    snprintf(path, sizeof path, "/opt/lib/libax_%s.so", libs[i]);
    if (!dlopen(path, RTLD_GLOBAL | RTLD_LAZY))
      return 2;
  }
  GET(AX_SYS_Init);
  GET(AX_SYS_Deinit);
  GET(AX_SYS_GetCurPTS);
  GET(AX_SYS_MemAlloc);
  GET(AX_SYS_MemAllocCached);
  GET(AX_SYS_MemFree);
  GET(AX_SYS_MmapCache);
  GET(AX_SYS_Munmap);
  GET(AX_SYS_MinvalidateCache);
  GET(AX_SYS_MflushCache);
  GET(AX_IVPS_Init);
  GET(AX_IVPS_Deinit);
  GET(AX_IVPS_GetChnFrame);
  GET(AX_IVPS_ReleaseChnFrame);
  GET(AX_VENC_Init);
  GET(AX_VENC_Deinit);
  GET(AX_VENC_JpegEncodeOneFrame);
  int sys = 0, ivps = 0, enc = 0, rc = 1;
  TRY(pAX_SYS_Init());
  sys = 1;
  TRY(pAX_IVPS_Init());
  ivps = 1;
  union {
    AX_VENC_MOD_ATTR_T attr;
    unsigned char spare[1024];
  } mod = {0};
  mod.attr.enVencType = AX_VENC_JPEG_ENCODER;
  mod.attr.stModThdAttr.u32TotalThreadNum = 1;
  TRY(pAX_VENC_Init(&mod.attr));
  enc = 1;
  char c;
  while (read(0, &c, 1) == 1)
    if (c != 'J' || capture(fd, lock))
      goto done;
  rc = 0;
done:
  if (enc)
    pAX_VENC_Deinit();
  if (ivps)
    pAX_IVPS_Deinit();
  if (sys)
    pAX_SYS_Deinit();
  return rc;
}
