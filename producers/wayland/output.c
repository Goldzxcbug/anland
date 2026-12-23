/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gl_renderer.h"
#include "host.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

/* Legacy consumers time out a selected primary buffer after five seconds. */
#define IDLE_NS UINT64_C(2000000000)
#define SECOND_NS UINT64_C(1000000000)

static struct rect screen(const struct host *host) {
  return (struct rect){0, 0, host->panel.width, host->panel.height};
}

static bool valid_slot(struct slot *slot, const anland_device_output_t *out) {
  const anland_device_fb_t *fb = &slot->fb;
  if (fb->width != out->width || fb->height != out->height ||
      (fb->format != 1 && fb->format != 2 && fb->format != 5) ||
      fb->stride < fb->width * 4 || fb->stride > INT_MAX ||
      (fb->stride | fb->offset) % 4 ||
      (fb->modifier != 0 && fb->modifier != UINT64_C(0x00ffffffffffffff)))
    return false;
  uint64_t end =
      fb->offset + (uint64_t)(fb->height - 1) * fb->stride + fb->width * 4;
  struct stat st;
  if (end > SIZE_MAX || fstat(fb->fd, &st) < 0 || st.st_size < 0 ||
      (uint64_t)st.st_size < end)
    return false;
  slot->bytes = (size_t)end;
  return true;
}

/* The acquire dependency must have completed before calling paint_cpu.
 * DMA_BUF_IOCTL_SYNC brackets CPU cache access, not GPU rendering.
 * Ordinary files (including the integration panel's memfd) have no DMA cache.
 */
static bool sync_cpu(int fd, uint64_t when) {
  struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_RW | when};
  int rc;
  do {
    rc = ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
  } while (rc < 0 && (errno == EINTR || errno == EAGAIN));
  return rc == 0 || errno == ENOTTY;
}

static bool paint_cpu(struct host *host, struct slot *slot,
                      struct rect damage) {
  const anland_device_fb_t *fb = &slot->fb;
  if (!slot->map) {
    void *base =
        mmap(NULL, slot->bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fb->fd, 0);
    if (base == MAP_FAILED)
      return false;
    slot->map = base;
  }
  if (!sync_cpu(fb->fd, DMA_BUF_SYNC_START))
    return false;
  uint32_t *pixels = (uint32_t *)((uint8_t *)slot->map + fb->offset);
  const int stride = (int)(fb->stride / 4);
  bool ok = render(host->server, pixels, stride, damage);
  if (ok && fb->format == 5) {
    struct rect box = picture_rect(&host->panel, damage);
    for (int y = box.y1; y < box.y2; ++y) {
      uint32_t *row = pixels + (size_t)y * stride;
      for (int x = box.x1; x < box.x2; ++x) {
        const uint32_t p = row[x];
        row[x] = (p & 0xff00ff00u) | ((p & 255) << 16) | ((p >> 16) & 255);
      }
    }
  }
  return sync_cpu(fb->fd, DMA_BUF_SYNC_END) && ok;
}

/* POLLIN alone also reports a failed sync_file. Pollable test panels can
 * use an eventfd, for which the ioctl is unavailable. */
static int fence_state(int fd) {
  struct pollfd p = {.fd = fd, .events = POLLIN};
  int rc;
  do {
    rc = poll(&p, 1, 0);
  } while (rc < 0 && errno == EINTR);
  if (rc <= 0)
    return rc;
  if (p.revents != POLLIN)
    return -1;
  struct sync_file_info info = {0};
  do {
    rc = ioctl(fd, SYNC_IOC_FILE_INFO, &info);
  } while (rc < 0 && errno == EINTR);
  return rc == 0 ? (info.status > 0 ? 1 : -1) : (errno == ENOTTY ? 1 : -1);
}

static void clear_acquire(struct host *host) {
  remove_source(&host->acquire_watch);
  if (host->acquire_fd >= 0)
    close(host->acquire_fd);
  host->acquire_fd = -1;
  host->acquire_deadline = 0;
}

static int on_acquire(int fd, uint32_t mask, void *data) {
  struct host *host = data;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP) || fence_state(fd) != 1) {
    aw_transport_lost(host);
    return 0;
  }
  clear_acquire(host);
  aw_output_schedule(host);
  return 0;
}

/* Return 0 while waiting in the Wayland loop. In particular, never block
 * input or a reconnect on an unsignaled Android acquire fence. */
static int prepare_write(struct host *host, bool allow_gpu) {
  if (host->acquire_fd < 0)
    return 1;
  int state = fence_state(host->acquire_fd);
  if (state) {
    clear_acquire(host);
    return state;
  }
#ifdef AW_HAVE_GL
  if (allow_gpu && aw_gl_wait_acquire(host->gl, host->acquire_fd)) {
    host->acquire_gpu++;
    return 1;
  }
#else
  (void)allow_gpu;
#endif
  host->acquire_watch = wl_event_loop_add_fd(host->server->loop, host->acquire_fd,
                                             WL_EVENT_READABLE, on_acquire, host);
  host->acquire_deadline = anland_pacing_now_ns() + SECOND_NS;
  host->acquire_cpu++;
  return host->acquire_watch ? 0 : -1;
}

static int prepare_inputs(struct host *host, struct rect damage) {
  int ready = dmabuf_prepare_scene(host->server, damage);
  if (ready == 0) {
    host->writer_at = anland_pacing_now_ns();
    host->writer_waits++;
  }
  return ready;
}

static int paint(struct host *host, struct slot *slot, int *fence) {
  struct rect damage = rect_union(slot->missed, host->server->damage);
  if (rect_empty(damage)) {
    /* No writes. The release fence is still a dependency for queueBuffer. */
    *fence = host->acquire_fd;
    host->acquire_fd = -1;
    host->reused++;
    return 1;
  }
  int ready = prepare_inputs(host, damage);
  if (ready <= 0)
    return ready;
  ready = prepare_write(host, host->gl && !host->cpu_only);
  if (ready <= 0)
    return ready;
#ifdef AW_HAVE_GL
  if (host->gl && !host->cpu_only) {
    if (aw_gl_render(host->gl, host->server, &slot->fb, damage, fence)) {
      clear_acquire(host);
      goto done;
    }
    if (host->renderer == RENDER_GLES) {
      server_log("GLES failed in strict renderer mode");
      host->failed = true;
      wl_display_terminate(host->server->display);
      return -1;
    }
    server_log("GLES failed, repainting this session on CPU");
    aw_gl_disconnect(host->gl);
    host->cpu_only = true;
    damage = slot->missed = screen(host);
    ready = prepare_inputs(host, damage);
    if (ready <= 0)
      return ready;
    ready = prepare_write(host, false);
    if (ready <= 0)
      return ready;
  }
#endif
  if (!paint_cpu(host, slot, damage))
    return -1;
#ifdef AW_HAVE_GL
done:
#endif
  if (host->stats) {
    const struct rect pixels = picture_rect(&host->panel, damage);
    const uint64_t area =
        (uint64_t)(pixels.x2 - pixels.x1) * (uint64_t)(pixels.y2 - pixels.y1);
    host->painted_pixels += area;
    host->painted_pixels_since_report += area;
  }
  return 1;
}

/* The protocol permits a software estimate, but queueBuffer success alone
 * does not imply that rendering has finished. Wait for both events without
 * tying presentation to availability of an unrelated slot. Preserve order
 * if a later fence signals first. No HW or VSYNC flags are advertised. */
static void clear_receipt(struct receipt *r) {
  remove_source(&r->watch);
  if (r->fd >= 0)
    close(r->fd);
  r->fd = -1;
}

static void finish_receipts(struct host *host) {
  while (host->inflight) {
    struct receipt *r = &host->receipts[host->first];
    if (r == host->unacked || (r->watch && !r->dropped))
      break;
    clear_receipt(r);
    if (r->dropped) {
      feedbacks_discarded(&r->feedbacks);
    } else {
      feedbacks_presented(host->server, &r->feedbacks);
      if (host->stats) {
        const uint64_t elapsed = anland_pacing_now_ns() - r->start;
        host->feedback_total += elapsed;
        host->feedback_count++;
        if (elapsed > host->feedback_worst)
          host->feedback_worst = elapsed;
      }
    }
    host->first = (host->first + 1) % ANLAND_DEVICE_MAX_BUFS;
    host->inflight--;
  }
}

static int on_rendered(int fd, uint32_t mask, void *data) {
  struct receipt *r = data;
  struct host *host = r->host;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP) || fence_state(fd) != 1) {
    aw_transport_lost(host);
    return 0;
  }
  clear_receipt(r);
  finish_receipts(host);
  aw_output_schedule(host);
  return 0;
}

static bool track_render(struct host *host, int fence, uint64_t start) {
  if (!host->events || !host->server->wants_time)
    return true;
  if (host->inflight >= ANLAND_DEVICE_MAX_BUFS || host->unacked)
    return false;
  unsigned index = (host->first + host->inflight) % ANLAND_DEVICE_MAX_BUFS;
  struct receipt *r = &host->receipts[index];
  *r = (struct receipt){.host = host, .start = start, .fd = -1};
  wl_list_init(&r->feedbacks);
  if (fence >= 0) {
    r->fd = fcntl(fence, F_DUPFD_CLOEXEC, 0);
    if (r->fd < 0)
      return false;
    r->watch = wl_event_loop_add_fd(host->server->loop, r->fd,
                                      WL_EVENT_READABLE, on_rendered, r);
    if (!r->watch) {
      clear_receipt(r);
      return false;
    }
  }
  host->unacked = r;
  host->inflight++;
  return true;
}

/* A callback alone needs a refresh tick, not another Android buffer. Keep
 * presentation requests on the normal path, even for unchanged pixels. */
static bool callbacks_only(const struct host *host) {
  return host->server->frame_pending && !host->server->wants_time &&
         rect_empty(host->server->damage);
}

/* No keepalive or polling when an idle-capable output has nothing to do.
 * Recent input can borrow half an
 * interval once every four intervals. The following frame stays on the
 * original cadence. An explicit rate limit always uses the full interval. */
void aw_output_schedule(void *data) {
  struct host *host = data;
  if (!host->server->shown)
    return;
  const uint64_t now = anland_pacing_now_ns();
  if (host->writer_at && !host->server->writer_watch) {
    const uint64_t elapsed = now - host->writer_at;
    host->writer_total += elapsed;
    if (elapsed > host->writer_max)
      host->writer_max = elapsed;
    host->writer_at = 0;
  }
  if (!host->frame_at && host->server->frame_pending)
    host->frame_at = now;
  uint64_t deadline = host->acquire_deadline;
  if (host->writer_at) {
    deadline = host->writer_at + FENCE_MS * UINT64_C(1000000);
  } else if (callbacks_only(host) ||
      (host->selected >= 0 && !host->acquire_watch &&
       host->inflight < ANLAND_DEVICE_MAX_BUFS)) {
    if (host->server->frame_pending) {
      deadline = host->next_frame;
      const uint64_t interval = host->pacing.refresh_interval_ns;
      const uint64_t early = host->last_draw + interval / 2;
      const bool rate_capped =
          host->max_refresh_mhz &&
          host->display_refresh_mhz > host->max_refresh_mhz;
      if (!host->fixed_pacing && !rate_capped && host->last_draw &&
          host->input_at > host->last_draw &&
          now - host->input_at < 2 * interval &&
          now - host->last_advance >= 4 * interval && early < deadline)
        deadline = early;
      if (deadline < now)
        deadline = now;
    } else if (!host->allow_idle) {
      deadline = host->idle_at;
    }
  }
  if (host->inflight) {
    const uint64_t timeout = host->receipts[host->first].start + SECOND_NS;
    if (!deadline || deadline > timeout)
      deadline = timeout;
  }
  /* Frames without a wp_presentation request have no receipt. They still
   * need a queue result to make progress on a negotiated channel. */
  if (host->events && host->flipped) {
    const uint64_t timeout = host->flipped + SECOND_NS;
    if (!deadline || deadline > timeout)
      deadline = timeout;
  }
  if (deadline == host->timer_at)
    return;
  struct itimerspec its = {.it_value = {.tv_sec = deadline / SECOND_NS,
                                        .tv_nsec = deadline % SECOND_NS}};
  if (timerfd_settime(host->timer_fd, TFD_TIMER_ABSTIME, &its, NULL) < 0) {
    server_log("Failed to schedule output frame");
    host->failed = true;
    wl_display_terminate(host->server->display);
  } else {
    host->timer_at = deadline;
  }
}

static void finish_frame(struct host *host, uint64_t start) {
  const uint64_t interval = host->pacing.refresh_interval_ns;
  const bool rate_capped = host->max_refresh_mhz &&
                           host->display_refresh_mhz > host->max_refresh_mhz;
  if (start < host->next_frame) {
    host->last_advance = start;
    host->advances++;
  }
  if (!host->next_frame || host->next_frame + interval <= start || rate_capped)
    host->next_frame = start;
  host->next_frame += interval;
  host->last_draw = start;
  if (host->stats && host->frame_at) {
    const uint64_t wait = start - host->frame_at;
    host->frame_wait_samples++;
    host->frame_wait_total += wait;
    if (wait > host->frame_wait_max)
      host->frame_wait_max = wait;
  }
  host->frame_at = 0;
  server_submitted(host->server);
}

static bool submit(struct host *host) {
  const int index = host->selected;
  struct slot *slot = &host->slots[index];
  struct server *server = host->server;
  if (anland_device_current_fb_raw(host->device) != index ||
      anland_device_commit(host->device, index) < 0)
    return false;
  const uint64_t start = anland_pacing_now_ns();
  int fence = -1;
  int rc = paint(host, slot, &fence);
  if (!rc)
    return true; /* Waiting for a client writer or an output slot fence. */
  if (rc < 0) {
    server_log("Failed to draw slot %d", index);
    return false;
  }
  if (!track_render(host, fence, start)) {
    if (fence >= 0)
      close(fence);
    return false;
  }
  /* pageflip owns fence on every path. Its success only signals handoff. */
  if (anland_device_pageflip(host->device, fence, NULL, NULL) < 0 ||
      !anland_device_is_connected(host->device))
    return false;
  host->fences += fence >= 0;
  host->flipped = anland_pacing_now_ns();
  host->submitted_at = start;
  anland_pacing_note_submitted(&host->pacing);
  anland_pacing_note_flip(&host->pacing, start, host->flipped);
  for (int i = 0; i < host->count; ++i)
    host->slots[i].missed =
        i == index ? (struct rect){0}
                   : rect_union(host->slots[i].missed, server->damage);
  host->selected = -1;
  if (server->frame_pending) {
    finish_frame(host, start);
    if (host->unacked) {
      wl_list_insert_list(&host->unacked->feedbacks, &server->submitted_feedbacks);
      wl_list_init(&server->submitted_feedbacks);
    }
  } else {
    host->keepalives++;
  }
  return true;
}

static int on_timer(int fd, uint32_t mask, void *data) {
  (void)mask;
  struct host *host = data;
  uint64_t ticks;
  if (read(fd, &ticks, sizeof(ticks)) != sizeof(ticks) || !host->server->shown)
    return 0;
  host->timer_at = 0;
  const uint64_t now = anland_pacing_now_ns();
  if ((host->acquire_deadline && now >= host->acquire_deadline) ||
      (host->writer_at && now >= host->writer_at + FENCE_MS * UINT64_C(1000000)) ||
      (host->events && host->flipped && now >= host->flipped + SECOND_NS) ||
      (host->inflight && now >= host->receipts[host->first].start + SECOND_NS)) {
    server_log("Frame completion timed out");
    aw_transport_lost(host);
    return 0;
  }
  if (callbacks_only(host) &&
      (host->allow_idle || host->selected < 0 || now < host->idle_at)) {
    host->callback_only++;
    finish_frame(host, now);
    aw_output_schedule(host);
    return 0;
  }
  if (anland_device_poll_buffer_ready(host->device, 0) < 0 ||
      (host->selected >= 0 && !host->acquire_watch && !submit(host))) {
    aw_transport_lost(host);
    return 0;
  }
  aw_output_schedule(host);
  return 0;
}

/* Only the first target is signaled on the eventfd after negotiation.
 * Queue result and next target then travel in order on one socket. */
static int on_frame_event(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct host *host = data;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP))
    goto lost;
  for (int i = 0; i < 2; ++i) {
    int event, acquire = -1;
    int rc = anland_device_read_frame_event(host->device, &event, &acquire);
    if (rc < 0)
      goto lost;
    if (!rc)
      break;
    if (event == ANLAND_DEVICE_QUEUED || event == ANLAND_DEVICE_DROPPED) {
      if (!host->flipped)
        goto lost;
      const bool dropped = event == ANLAND_DEVICE_DROPPED;
      if (dropped) {
        anland_pacing_note_dropped(&host->pacing);
        server_damage_all(host->server);
      } else {
        anland_pacing_note_ack(&host->pacing, host->submitted_at, host->flipped,
                               anland_pacing_now_ns());
      }
      host->flipped = 0;
      if (host->unacked) {
        host->unacked->dropped = dropped;
        host->unacked = NULL;
        finish_receipts(host);
      }
    } else {
      if (host->flipped || host->selected >= 0 || !host->pacing.frames_submitted ||
          event < 0 || event >= host->count) {
        if (acquire >= 0)
          close(acquire);
        goto lost;
      }
      host->selected = event;
      host->acquire_fd = acquire;
      host->acquire_count += acquire >= 0;
      host->idle_at = anland_pacing_now_ns() + IDLE_NS;
    }
  }
  aw_output_schedule(host);
  return 0;
lost:
  aw_transport_lost(host);
  return 0;
}

static int on_ready(int fd, uint32_t mask, void *data) {
  struct host *host = data;
  eventfd_t value;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP) ||
      (host->events && host->pacing.frames_submitted) ||
      anland_device_poll_buffer_ready(host->device, 0) != 1 ||
      eventfd_read(fd, &value) < 0 || value != 1 || host->selected >= 0)
    goto lost;
  int index = anland_device_current_fb_raw(host->device);
  if (index < 0 || index >= host->count)
    goto lost;
  host->selected = index;
  const uint64_t now = anland_pacing_now_ns();
  host->idle_at = now + IDLE_NS;
  if (host->flipped) {
    anland_pacing_note_ack(&host->pacing, host->submitted_at, host->flipped,
                           now);
    host->flipped = 0;
    feedbacks_presented(host->server, &host->server->submitted_feedbacks);
  }
  aw_output_schedule(host);
  return 0;
lost:
  aw_transport_lost(host);
  return 0;
}

void aw_output_refresh(struct host *host, uint32_t refresh_mhz) {
  if (refresh_mhz < 1000 || refresh_mhz > 1000000)
    return;
  host->display_refresh_mhz = refresh_mhz;
  if (host->max_refresh_mhz && refresh_mhz > host->max_refresh_mhz)
    refresh_mhz = host->max_refresh_mhz;
  if (host->panel.refresh_mhz == refresh_mhz)
    return;
  host->panel.refresh_mhz = refresh_mhz;
  anland_pacing_note_interval(&host->pacing, refresh_mhz);
  host->next_frame = 0;
  server_refresh_changed(host->server);
  aw_output_schedule(host);
}

bool aw_output_connect(struct host *host) {
  anland_device_output_t out;
  int count = anland_device_fb_count(host->device);
  if (anland_device_get_outputs(host->device, &out, 1) != 1 || !out.connected ||
      count < 1 || count > ANLAND_DEVICE_MAX_BUFS || !out.width ||
      !out.height || out.width > 16384 || out.height > 16384)
    return false;
  for (int i = 0; i < count; ++i) {
    struct slot *slot = &host->slots[i];
    if (anland_device_get_fb(host->device, i, &slot->fb) < 0)
      return false;
    host->count++;
    if (!valid_slot(slot, &out)) {
      server_log("Unsupported slot %d: %ux%u HAL %u, stride %u, offset %u, "
                 "modifier %#" PRIx64,
                 i, slot->fb.width, slot->fb.height, slot->fb.format,
                 slot->fb.stride, slot->fb.offset, slot->fb.modifier);
      return false;
    }
  }
  host->ready = wl_event_loop_add_fd(
      host->server->loop, anland_device_buffer_ready_fd(host->device),
      WL_EVENT_READABLE, on_ready, host);
  if (!host->ready)
    return false;
  int events = anland_device_enable_frame_events(host->device);
  if (events >= 0) {
    host->events = wl_event_loop_add_fd(host->server->loop, events,
                                        WL_EVENT_READABLE, on_frame_event, host);
    if (!host->events)
      return false;
  }
  host->cpu_only = false;
#ifdef AW_HAVE_GL
  aw_gl_reset_stats(host->gl);
#endif
  host->started = anland_pacing_now_ns();
  host->next_frame = host->flipped = host->last_draw = host->input_at = 0;
  host->last_advance = host->frame_at = 0;
  host->keepalives = host->reused = host->fences = 0;
  host->acquire_count = host->acquire_gpu = host->acquire_cpu = 0;
  host->writer_at = host->writer_waits = host->writer_total = host->writer_max = 0;
  host->feedback_total = host->feedback_worst = host->feedback_count = 0;
  host->advances = host->callback_only = host->painted_pixels = 0;
  host->painted_pixels_since_report = 0;
  host->frame_wait_samples = host->frame_wait_total = host->frame_wait_max = 0;
  host->allow_idle = !host->no_idle && anland_device_enable_idle(host->device);
  anland_pacing_reset(&host->pacing);
  host->display_refresh_mhz =
      out.refresh_mhz >= 1000 && out.refresh_mhz <= 1000000 ? out.refresh_mhz
                                                            : 60000;
  host->panel.refresh_mhz = host->display_refresh_mhz;
  if (host->max_refresh_mhz && host->max_refresh_mhz < host->panel.refresh_mhz)
    host->panel.refresh_mhz = host->max_refresh_mhz;
  anland_pacing_note_interval(&host->pacing, host->panel.refresh_mhz);
  panel_view(&host->panel, (int)out.width, (int)out.height, host->panel.zoom);
  for (int i = 0; i < count; ++i)
    host->slots[i].missed = screen(host);
  host->server->shown = true;
  server_resized(host->server);
  data_focus(host->server);
  server_log("Connected to %s: %ux%u, %d x %d logical, %u/%u mHz, %d slots, "
             "HAL %u, %s, %s",
             anland_device_socket_path(host->device), out.width, out.height,
             host->panel.width, host->panel.height, host->panel.refresh_mhz,
             host->display_refresh_mhz, count, host->slots[0].fb.format,
             host->allow_idle ? "idle without keepalive" : "legacy keepalive",
             host->events ? "queue events" : "legacy rotation");
  return true;
}

void aw_output_stats(struct host *host) {
  if (!host->server->shown)
    return;
  server_log("input writer_waits=%" PRIu64 " writer_mean_us=%" PRIu64
             " writer_max_us=%" PRIu64,
             host->writer_waits,
             host->writer_waits ? host->writer_total / host->writer_waits / 1000 : 0,
             host->writer_max / 1000);
  if (host->events) {
    server_log("queue acquire=%" PRIu64 " gpu_waits=%" PRIu64
               " deferred_waits=%" PRIu64 " feedback_count=%" PRIu64
               " feedback_mean_us=%" PRIu64 " feedback_worst_us=%" PRIu64,
               host->acquire_count, host->acquire_gpu, host->acquire_cpu,
               host->feedback_count,
               host->feedback_count ? host->feedback_total / host->feedback_count / 1000 : 0,
               host->feedback_worst / 1000);
  }
#ifdef AW_HAVE_GL
  if (host->gl) {
    const struct aw_gl_stats gl = aw_gl_get_stats(host->gl);
    server_log("gles input_imports=%" PRIu64 " input_reuses=%" PRIu64
               " dmabuf_uploads=%" PRIu64 " shm_uploads=%" PRIu64
               " finishes=%" PRIu64,
               gl.input_imports, gl.input_reuses, gl.dmabuf_uploads,
               gl.shm_uploads, gl.finishes);
  }
#endif
  char report[512];
  if (anland_pacing_format(&host->pacing, report, sizeof(report)) >= 0)
    server_log("%s elapsed_ms=%" PRIu64 " idle=%" PRIu64 " reused=%" PRIu64
               " fences=%" PRIu64 " advances=%" PRIu64 " callback_only=%" PRIu64
               " paint_pixels=%" PRIu64
               " paint_pixels_interval=%" PRIu64 " frame_wait_mean_us=%" PRIu64
               " frame_wait_max_us=%" PRIu64,
               report, (anland_pacing_now_ns() - host->started) / 1000000,
               host->keepalives, host->reused, host->fences, host->advances,
               host->callback_only,
               host->painted_pixels, host->painted_pixels_since_report,
               host->frame_wait_samples
                   ? host->frame_wait_total / host->frame_wait_samples / 1000
                   : 0,
               host->frame_wait_max / 1000);
  host->painted_pixels_since_report = 0;
}

void aw_output_disconnect(struct host *host) {
  if (host->stats)
    aw_output_stats(host);
  host->server->shown = host->server->frame_pending = false;
  dmabuf_cancel_wait(host->server);
  feedbacks_discarded(&host->server->submitted_feedbacks);
  clear_acquire(host);
  remove_source(&host->events);
  while (host->inflight) {
    struct receipt *r = &host->receipts[host->first];
    clear_receipt(r);
    feedbacks_discarded(&r->feedbacks);
    host->first = (host->first + 1) % ANLAND_DEVICE_MAX_BUFS;
    host->inflight--;
  }
  host->unacked = NULL;
  remove_source(&host->ready);
  if (host->timer_fd >= 0 && host->timer_at)
    timerfd_settime(host->timer_fd, 0, &(struct itimerspec){0}, NULL);
  host->timer_at = 0;
#ifdef AW_HAVE_GL
  aw_gl_disconnect(host->gl);
#endif
  for (int i = 0; i < host->count; ++i) {
    struct slot *slot = &host->slots[i];
    if (slot->map)
      munmap(slot->map, slot->bytes);
    close(slot->fb.fd);
    *slot = (struct slot){0};
  }
  host->selected = -1;
  host->count = 0;
}

bool aw_output_init(struct host *host) {
  host->timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
  if (host->timer_fd < 0)
    return false;
  host->timer = wl_event_loop_add_fd(host->server->loop, host->timer_fd,
                                     WL_EVENT_READABLE, on_timer, host);
  return host->timer != NULL;
}

void aw_output_finish(struct host *host) {
  remove_source(&host->timer);
  if (host->timer_fd >= 0)
    close(host->timer_fd);
}
