/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A real linear GBM pool replaces the integration panel's memfds. Use
 * linux-dmabuf for the desktop and keep the small ARGB overlay in wl_shm. */
#include "gbm_panel.h"
#include "linux-dmabuf-client-protocol.h"
#include "test.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int node;
static struct gbm_device *device;
static struct zwp_linux_dmabuf_v1 *manager;
static struct zwp_linux_dmabuf_feedback_v1 *feedback;
static bool received, linear_xrgb;
static bool native_fences;
static atomic_bool saw_fence;
static const uint32_t usage = GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING;

/* GBM allocation alone also works on hosts whose EGL cannot import it. */
static bool supports_import(void) {
  EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, device, NULL);
  if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL))
    return false;
  const char *extensions = eglQueryString(dpy, EGL_EXTENSIONS);
  bool available =
      extensions && strstr(extensions, "EGL_EXT_image_dma_buf_import");
  native_fences =
      extensions && strstr(extensions, "EGL_ANDROID_native_fence_sync");
  eglTerminate(dpy);
  return available;
}

bool gpu_panel_open(void) {
  node = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
  if (node < 0)
    return false;
  device = gbm_create_device(node);
  if (device && supports_import() &&
      gbm_device_is_format_supported(device, GBM_FORMAT_XRGB8888, usage) &&
      gbm_device_is_format_supported(device, GBM_FORMAT_ABGR8888, usage))
    return true;
  if (device)
    gbm_device_destroy(device);
  close(node);
  return false;
}

void gpu_panel_close(void) {
  CHECK(!native_fences || atomic_load(&saw_fence));
  zwp_linux_dmabuf_feedback_v1_destroy(feedback);
  zwp_linux_dmabuf_v1_destroy(manager);
  gbm_device_destroy(device);
  close(node);
}

static int allocate(int width, int height, uint32_t format, int *stride) {
  struct gbm_bo *bo = gbm_bo_create(device, width, height, format, usage);
  CHECK(bo && gbm_bo_get_plane_count(bo) == 1 && !gbm_bo_get_offset(bo, 0));
  int fd = gbm_bo_get_fd(bo);
  *stride = (int)gbm_bo_get_stride(bo);
  CHECK(fd >= 0 && *stride >= width * 4);
  gbm_bo_destroy(bo);
  return fd;
}

int gpu_panel_slot(int width, int height, int *stride) {
  return allocate(width, height, GBM_FORMAT_ABGR8888, stride);
}

int gpu_window_slot(int width, int height, int *stride) {
  return allocate(width, height, GBM_FORMAT_XRGB8888, stride);
}

static void cpu_access(int fd, uint64_t flags) {
  struct dma_buf_sync sync = {.flags = flags};
  int rc;
  do {
    rc = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
  CHECK(!rc);
}

void gpu_panel_begin(int fd, int fence) {
  if (fence >= 0) {
    struct pollfd done = {.fd = fence, .events = POLLIN};
    CHECK(poll(&done, 1, 2000) == 1 && done.revents == POLLIN);
    atomic_store(&saw_fence, true);
    close(fence);
  }
  cpu_access(fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
}

void gpu_panel_end(int fd) {
  cpu_access(fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
}

void gpu_window_access(int fd, bool end) {
  cpu_access(fd, (end ? DMA_BUF_SYNC_END : DMA_BUF_SYNC_START) |
                     DMA_BUF_SYNC_WRITE);
}

static int observe_feedback(const void *data, void *obj, uint32_t opcode,
                            const struct wl_message *msg,
                            union wl_argument *args) {
  (void)data;
  (void)obj;
  (void)opcode;
  if (!strcmp(msg->name, "format_table")) {
    struct entry {
      uint32_t format, pad;
      uint64_t modifier;
    };
    int fd = args[0].h;
    size_t size = args[1].u;
    const struct entry *table = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(table != MAP_FAILED && size % sizeof(*table) == 0);
    for (size_t i = 0; i < size / sizeof(*table); ++i)
      if (table[i].format == DRM_FORMAT_XRGB8888 &&
          table[i].modifier == DRM_FORMAT_MOD_LINEAR)
        linear_xrgb = true;
    munmap((void *)table, size);
    close(fd);
  } else if (!strcmp(msg->name, "main_device")) {
    struct stat st;
    CHECK(!fstat(node, &st) && args[0].a->size == sizeof(st.st_rdev));
    CHECK(!memcmp(args[0].a->data, &st.st_rdev, sizeof(st.st_rdev)));
  } else if (!strcmp(msg->name, "done")) {
    received = true;
  }
  return 0;
}

void gpu_panel_bind(struct wl_registry *registry, uint32_t id,
                    uint32_t version) {
  CHECK(version >= 4);
  manager = wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, 4);
  feedback = zwp_linux_dmabuf_v1_get_default_feedback(manager);
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)feedback, observe_feedback,
                                 NULL, NULL));
}

struct wl_buffer *gpu_window_import(int fd, int width, int height, int stride) {
  CHECK(manager);
  WAIT(received);
  CHECK(linear_xrgb);
  struct zwp_linux_buffer_params_v1 *params =
      zwp_linux_dmabuf_v1_create_params(manager);
  zwp_linux_buffer_params_v1_add(params, fd, 0, 0, stride, 0, 0);
  struct wl_buffer *buffer = zwp_linux_buffer_params_v1_create_immed(
      params, width, height, DRM_FORMAT_XRGB8888, 0);
  zwp_linux_buffer_params_v1_destroy(params);
  return buffer;
}

struct wl_buffer *gpu_panel_buffer(const uint32_t *pixels, int width,
                                   int height) {
  int stride;
  int fd = gpu_window_slot(width, height, &stride);
  size_t size = (size_t)stride * height;
  uint8_t *map = mmap(NULL, size, PROT_WRITE, MAP_SHARED, fd, 0);
  CHECK(map != MAP_FAILED);
  gpu_window_access(fd, false);
  for (int y = 0; y < height; ++y)
    memcpy(map + y * stride, pixels + y * width, width * 4);
  gpu_window_access(fd, true);
  munmap(map, size);
  struct wl_buffer *buffer = gpu_window_import(fd, width, height, stride);
  close(fd);
  return buffer;
}
