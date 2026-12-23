/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
/* Linear clients are always supported. Optional Adreno UBWC is only offered
 * through modifier-aware feedback with a matching EGL and GBM device. */
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <linux-dmabuf-server-protocol.h>
#include <linux/dma-buf.h>
#include <linux/magic.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/vfs.h>
#include <unistd.h>
#ifdef AW_HAVE_GL
#include <drm_fourcc.h>
#include <gbm.h>
#endif

#define FORMAT_XRGB8888 0x34325258 /* as drm_fourcc.h has them */
#define FORMAT_ARGB8888 0x34325241
#define MAX_SIZE 16384

enum { LINEAR_FORMATS = 2 };
/* The layout is the protocol's. Modifier 0 is linear. */
static const struct {
  uint32_t format, pad;
  uint64_t modifier;
} table[] = {{FORMAT_XRGB8888, 0, 0}, {FORMAT_ARGB8888, 0, 0},
#ifdef AW_HAVE_GL
             {FORMAT_XRGB8888, 0, DRM_FORMAT_MOD_QCOM_COMPRESSED},
             {FORMAT_ARGB8888, 0, DRM_FORMAT_MOD_QCOM_COMPRESSED},
#endif
};
#define FORMATS (sizeof(table) / sizeof(table[0]))

struct params {
  struct gbm_device *gbm;
  int fd; /* -1 until a plane is added */
  uint32_t offset, stride;
  uint64_t modifier;
  bool used;
};

/* Buffers */

void dmabuf_unref(struct dmabuf *dmabuf) {
  if (!dmabuf || --dmabuf->refs > 0)
    return;
  if (dmabuf->map)
    munmap(dmabuf->map, dmabuf->size);
  close(dmabuf->fd);
  free(dmabuf);
}

/* DMA_BUF_IOCTL_SYNC only manages caches. Both the GLES import and any CPU
 * fallback must wait for the writer before reading this attach. */
static int writer_state(struct buffer *buffer) {
  if (buffer->ready)
    return 1;
  struct pollfd done = {.fd = buffer->fence >= 0 ? buffer->fence
                                                 : buffer->dmabuf->fd,
                        .events = POLLIN};
  int rc;
  do {
    rc = poll(&done, 1, 0);
  } while (rc < 0 && errno == EINTR);
  if (rc <= 0)
    return rc;
  if (done.revents != POLLIN)
    return -1;
  if (buffer->fence >= 0) {
    close(buffer->fence);
    buffer->fence = -1;
  }
  buffer->ready = true;
  return 1;
}

bool dmabuf_ready(struct buffer *buffer) {
  return writer_state(buffer) == 1;
}

void dmabuf_cancel_wait(struct server *server) {
  if (!server->writer_watch)
    return;
  wl_event_source_remove(server->writer_watch);
  server->writer_watch = NULL;
  server->writer->waiter = NULL;
  server->writer = NULL;
}

static int writer_changed(int fd, uint32_t mask, void *data) {
  (void)fd;
  (void)mask;
  struct server *server = data;
  dmabuf_cancel_wait(server);
  /* A different commit may already cover this layer. Re-evaluate visibility
   * and poll the dependency again before touching any destination pixels. */
  server->schedule(server->host);
  return 0;
}

/* Both renderers run on the Wayland thread. Check the visible writers before
 * starting either renderer so that an unfinished client never blocks input,
 * a newer attach, or the Android connection. No per-frame fd duplication on
 * the common ready path. Fractional clips include a physical border. */
int dmabuf_prepare_scene(struct server *server, struct rect damage) {
  if (server->writer_watch)
    return 0;
  const struct panel *panel = server->panel;
  int count;
  const struct placed *placed = scene(server, &count, NULL);
  const struct rect clip = picture_rect(panel, damage);
  int first = first_seen(placed, count, black_below(placed, count), panel, clip);
  for (int i = first ? first - 1 : 0; i < count; ++i) {
    const struct placed *p = &placed[i];
    struct buffer *b = p->surface->current.buffer;
    if (!b->dmabuf || b->ready)
      continue;
    if (rect_empty(rect_intersect(clip, surface_box(p, panel))))
      continue;
    int state = writer_state(b);
    if (state < 0)
      return -1;
    if (state == 1)
      continue;
    int fd = b->fence >= 0 ? b->fence : b->dmabuf->fd;
    server->writer_watch = wl_event_loop_add_fd(
        server->loop, fd, WL_EVENT_READABLE, writer_changed, server);
    if (!server->writer_watch)
      return -1;
    server->writer = b;
    b->waiter = server;
    return 0;
  }
  return 1;
}

bool dmabuf_sync_read(int fd, bool end) {
  const struct dma_buf_sync sync = {
      .flags =
          DMA_BUF_SYNC_READ | (end ? DMA_BUF_SYNC_END : DMA_BUF_SYNC_START)};
  int rc;
  do {
    rc = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
  return rc == 0;
}

#ifdef AW_HAVE_GL
static struct gbm_bo *import_ubwc(const struct dmabuf *d) {
  if (!d->gbm || d->modifier != DRM_FORMAT_MOD_QCOM_COMPRESSED)
    return NULL;
  struct gbm_import_fd_modifier_data info = {
      .width = d->width, .height = d->height,
      .format = d->opaque ? FORMAT_XRGB8888 : FORMAT_ARGB8888,
      .num_fds = 1, .fds = {d->fd}, .strides = {d->stride},
      .offsets = {(int)d->offset}, .modifier = d->modifier};
  struct gbm_bo *bo = gbm_bo_import(d->gbm, GBM_BO_IMPORT_FD_MODIFIER, &info, 0);
  if (bo && (gbm_bo_get_modifier(bo) != d->modifier ||
             gbm_bo_get_plane_count(bo) != 1)) {
    gbm_bo_destroy(bo);
    return NULL;
  }
  return bo;
}
#endif

/* gbm_bo_map makes the driver detile a compressed buffer for a CPU fallback.
 * Never interpret its storage or metadata as a linear row of pixels. */
bool dmabuf_begin_read(const struct dmabuf *d, struct dmabuf_view *view) {
  *view = (struct dmabuf_view){0};
  if (!d->modifier) {
    if (!d->map || !dmabuf_sync_read(d->fd, false))
      return false;
    view->pixels = (const uint8_t *)d->map + d->offset;
    view->stride = d->stride;
    return true;
  }
#ifdef AW_HAVE_GL
  view->bo = import_ubwc(d);
  if (!view->bo)
    return false;
  uint32_t stride = 0;
  view->pixels = gbm_bo_map(view->bo, 0, 0, d->width, d->height,
                            GBM_BO_TRANSFER_READ, &stride, &view->transfer);
  if (view->pixels && view->pixels != MAP_FAILED && stride >= (uint32_t)d->width * 4 &&
      stride <= INT32_MAX) {
    view->stride = (int)stride;
    return true;
  }
  if (view->pixels && view->pixels != MAP_FAILED)
    gbm_bo_unmap(view->bo, view->transfer);
  gbm_bo_destroy(view->bo);
#endif
  return false;
}

bool dmabuf_end_read(const struct dmabuf *d, struct dmabuf_view *view) {
#ifdef AW_HAVE_GL
  if (view->bo) {
    gbm_bo_unmap(view->bo, view->transfer);
    gbm_bo_destroy(view->bo);
    return true;
  }
#else
  (void)view;
#endif
  return dmabuf_sync_read(d->fd, true);
}

static const struct wl_buffer_interface buffer_impl = {
    .destroy = destroy_resource};

static void buffer_gone(struct wl_resource *resource) {
  dmabuf_unref(wl_resource_get_user_data(resource));
}

struct dmabuf *dmabuf_get(struct wl_resource *buffer) {
  return wl_resource_instance_of(buffer, &wl_buffer_interface, &buffer_impl)
             ? wl_resource_get_user_data(buffer)
             : NULL;
}

/* A file could be cut short while we read it, and that would end us. A dma-buf
 * cannot. They have a file system of their own since Linux 5.3. Before that
 * they were the anonymous files that answer to the sync: those cannot be cut.
 * Not by their mode: the Galaxy S10's 4.14 says they are character devices. */
static bool is_dmabuf(int fd) {
  struct statfs fs;
  if (fstatfs(fd, &fs) != 0)
    return false;
  return fs.f_type == DMA_BUF_MAGIC ||
         (fs.f_type == ANON_INODE_FS_MAGIC && dmabuf_sync_read(fd, false) &&
          dmabuf_sync_read(fd, true));
}

/* Takes the fd when it works out. */
static struct dmabuf *import(struct params *params, int width, int height,
                             uint32_t format, uint32_t flags, off_t end) {
  if (end <= 0 || end > INT32_MAX || !is_dmabuf(params->fd))
    return NULL;
  struct dmabuf *dmabuf = calloc(1, sizeof(*dmabuf));
  if (!dmabuf)
    return NULL;
  *dmabuf = (struct dmabuf){.refs = 1,
                            .fd = params->fd,
                            .gbm = params->gbm,
                            .modifier = params->modifier,
                            .offset = params->offset,
                            .size = (size_t)end,
                            .width = width,
                            .height = height,
                            .stride = (int)params->stride,
                            .opaque = format == FORMAT_XRGB8888,
                            .y_invert = flags != 0};
  if (params->modifier) {
#ifdef AW_HAVE_GL
    struct gbm_bo *bo = import_ubwc(dmabuf);
    if (!bo) {
      free(dmabuf);
      return NULL;
    }
    gbm_bo_destroy(bo);
#else
    free(dmabuf);
    return NULL;
#endif
  } else {
    dmabuf->map = mmap(NULL, dmabuf->size, PROT_READ, MAP_SHARED, params->fd, 0);
    if (dmabuf->map == MAP_FAILED) {
      free(dmabuf);
      return NULL;
    }
  }
  params->fd = -1;
  return dmabuf;
}

/* zwp_linux_buffer_params_v1 */

static void params_add(struct wl_client *client, struct wl_resource *resource,
                       int fd, uint32_t plane, uint32_t offset, uint32_t stride,
                       uint32_t modifier_hi, uint32_t modifier_lo) {
  (void)client;
  struct params *params = wl_resource_get_user_data(resource);
  if (params->used || plane != 0 || params->fd >= 0) {
    close(fd);
    wl_resource_post_error(
        resource,
        params->used ? ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED
        : plane != 0 ? ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX
                     : ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
        "these formats have one plane, once");
    return;
  }
  params->fd = fd;
  params->offset = offset;
  params->stride = stride;
  params->modifier = (uint64_t)modifier_hi << 32 | modifier_lo;
}

/* id is 0 when the client wants to hear how it went. */
static void create(struct wl_client *client, struct wl_resource *resource,
                   uint32_t id, int width, int height, uint32_t format,
                   uint32_t flags) {
  struct params *params = wl_resource_get_user_data(resource);
  if (params->used) {
    wl_resource_post_error(
        resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_ALREADY_USED, "used before");
    return;
  }
  params->used = true;
  if (params->fd < 0) {
    wl_resource_post_error(
        resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE, "no plane");
    return;
  }
  bool offered = false;
  for (size_t i = 0; i < (params->gbm ? FORMATS : LINEAR_FORMATS); i++)
    offered |= table[i].format == format && table[i].modifier == params->modifier;
  if (!offered) {
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                           "format %08x was not offered", format);
    return;
  }
  if (width < 1 || height < 1 || width > MAX_SIZE || height > MAX_SIZE) {
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                           "size %dx%d", width, height);
    return;
  }
  const off_t end = lseek(params->fd, 0, SEEK_END);
  const uint64_t needed = params->offset +
                          (uint64_t)params->stride * (uint64_t)(height - 1) +
                          (uint64_t)width * 4;
  if (params->stride < (uint32_t)width * 4 || params->stride > INT32_MAX ||
      params->stride % 4 || params->offset % 4 ||
      (end >= 0 && needed > (uint64_t)end)) {
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                           "%dx%d does not fit", width, height);
    return;
  }

  struct dmabuf *dmabuf =
      (flags & ~ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT)
          ? NULL
          : import(params, width, height, format, flags, end);
  struct wl_resource *buffer =
      dmabuf ? wl_resource_create(client, &wl_buffer_interface, 1, id) : NULL;
  if (buffer) {
    wl_resource_set_implementation(buffer, &buffer_impl, dmabuf, buffer_gone);
    if (id == 0)
      zwp_linux_buffer_params_v1_send_created(resource, buffer);
    return;
  }
  dmabuf_unref(dmabuf);
  if (id == 0)
    zwp_linux_buffer_params_v1_send_failed(resource);
  else
    wl_resource_post_error(resource,
                           ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER,
                           "cannot read this buffer");
}

static void params_create(struct wl_client *client,
                          struct wl_resource *resource, int width, int height,
                          uint32_t format, uint32_t flags) {
  create(client, resource, 0, width, height, format, flags);
}

static void params_create_immed(struct wl_client *client,
                                struct wl_resource *resource, uint32_t id,
                                int width, int height, uint32_t format,
                                uint32_t flags) {
  create(client, resource, id, width, height, format, flags);
}

static const struct zwp_linux_buffer_params_v1_interface params_impl = {
    .destroy = destroy_resource,
    .add = params_add,
    .create = params_create,
    .create_immed = params_create_immed};

static void params_gone(struct wl_resource *resource) {
  struct params *params = wl_resource_get_user_data(resource);
  if (params->fd >= 0)
    close(params->fd);
  free(params);
}

/* zwp_linux_dmabuf_v1 */

static void create_params(struct wl_client *client,
                          struct wl_resource *resource, uint32_t id) {
  struct params *params = calloc(1, sizeof(*params));
  struct wl_resource *created =
      params ? wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                  wl_resource_get_version(resource), id)
             : NULL;
  if (!created) {
    free(params);
    wl_resource_post_no_memory(resource);
    return;
  }
  params->fd = -1;
  const struct server *server = wl_resource_get_user_data(resource);
  if (wl_resource_get_version(resource) >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION)
    params->gbm = server->panel->ubwc;
  wl_resource_set_implementation(created, &params_impl, params, params_gone);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface feedback_impl = {
    .destroy = destroy_resource};

/* Which GPU to draw with, and what to draw into. It never changes. */
static void default_feedback(struct wl_client *client,
                             struct wl_resource *resource, uint32_t id) {
  const struct server *server = wl_resource_get_user_data(resource);
  struct wl_resource *feedback =
      wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                         wl_resource_get_version(resource), id);
  if (!feedback) {
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(feedback, &feedback_impl, NULL, NULL);
  uint64_t gpu = server->panel->gpu;
  const size_t count = server->panel->ubwc ? FORMATS : LINEAR_FORMATS;
  uint16_t all[FORMATS];
  for (size_t i = 0; i < count; i++)
    all[i] = (uint16_t)i;
  struct wl_array device = {.size = sizeof(gpu), .data = &gpu},
                  formats = {.size = count * sizeof(*all), .data = all};
  zwp_linux_dmabuf_feedback_v1_send_format_table(feedback, server->format_table,
                                                 count * sizeof(*table));
  zwp_linux_dmabuf_feedback_v1_send_main_device(feedback, &device);
  zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(feedback, &device);
  zwp_linux_dmabuf_feedback_v1_send_tranche_flags(feedback, 0);
  zwp_linux_dmabuf_feedback_v1_send_tranche_formats(feedback, &formats);
  zwp_linux_dmabuf_feedback_v1_send_tranche_done(feedback);
  zwp_linux_dmabuf_feedback_v1_send_done(feedback);
}

static void surface_feedback(struct wl_client *client,
                             struct wl_resource *resource, uint32_t id,
                             struct wl_resource *surface) {
  (void)surface;
  default_feedback(client, resource, id);
}

static const struct zwp_linux_dmabuf_v1_interface dmabuf_impl = {
    .destroy = destroy_resource,
    .create_params = create_params,
    .get_default_feedback = default_feedback,
    .get_surface_feedback = surface_feedback};

static void dmabuf_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  struct wl_resource *resource = wl_resource_create(
      client, &zwp_linux_dmabuf_v1_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &dmabuf_impl, data, NULL);
  if (version >= ZWP_LINUX_DMABUF_V1_GET_DEFAULT_FEEDBACK_SINCE_VERSION)
    return; /* it asks for the feedback */
  for (size_t i = 0; i < LINEAR_FORMATS; i++) {
    if (version >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION)
      zwp_linux_dmabuf_v1_send_modifier(resource, table[i].format, 0, 0);
    else
      zwp_linux_dmabuf_v1_send_format(resource, table[i].format);
  }
}

void dmabuf_init(struct server *server) {
  server->format_table = -1;
  if (!server->panel->gpu)
    return;
  const int fd = memfd_create("formats", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  /* Every client gets this file, so none of them may change it. */
  size_t bytes = (server->panel->ubwc ? FORMATS : LINEAR_FORMATS) * sizeof(*table);
  if (fd < 0 || write(fd, table, bytes) != (ssize_t)bytes ||
      fcntl(fd, F_ADD_SEALS,
            F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) < 0) {
    if (fd >= 0)
      close(fd);
    return; /* the guest draws with its CPU then */
  }
  server->format_table = fd;
  wl_global_create(server->display, &zwp_linux_dmabuf_v1_interface, 4, server,
                   dmabuf_bind);
}

void dmabuf_finish(struct server *server) {
  if (server->format_table >= 0)
    close(server->format_table);
}
