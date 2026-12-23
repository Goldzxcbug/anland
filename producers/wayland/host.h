/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ANLAND_WAYLAND_HOST_H
#define ANLAND_WAYLAND_HOST_H

#include "anland_device.h"
#include "anland_pacing.h"
#include "server/internal.h"

enum renderer { RENDER_AUTO, RENDER_CPU, RENDER_GLES };

struct slot {
  anland_device_fb_t fb;
  void *map;
  size_t bytes;
  struct rect missed; /* Logical damage since this particular slot was drawn. */
};

/* Queue acknowledgement and render completion may arrive in either order.
 * Keep presentation requests separate even if the next slot is already lent. */
struct receipt {
  struct host *host;
  struct wl_list feedbacks;
  struct wl_event_source *watch;
  uint64_t start;
  int fd;
  bool dropped;
};

struct host {
  struct server *server;
  struct panel panel;
  struct aw_gl *gl;
  enum renderer renderer;
  bool stats, no_clipboard, audio, failed;
  const char *endpoint;
  anland_device *device;
  struct wl_event_source *retry, *control, *handshake, *data, *ready, *timer;
  int timer_fd;
  struct wl_event_source *events, *acquire_watch;
  int acquire_fd;
  uint64_t acquire_deadline, acquire_count, acquire_gpu, acquire_cpu;
  uint64_t writer_at, writer_waits, writer_total, writer_max;
  struct receipt receipts[ANLAND_DEVICE_MAX_BUFS], *unacked;
  unsigned first, inflight;
  uint64_t feedback_count, feedback_total, feedback_worst;
  struct slot slots[ANLAND_DEVICE_MAX_BUFS];
  int count, selected;
  bool cpu_only, capture, capture_sent, allow_idle, no_idle, fixed_pacing;
  uint32_t max_refresh_mhz, display_refresh_mhz;
  uint64_t next_frame, started, flipped, last_draw, input_at, last_advance;
  uint64_t timer_at, idle_at, frame_at, submitted_at;
  anland_pacing pacing;
  uint64_t keepalives, reused, fences, advances, callback_only, painted_pixels;
  uint64_t painted_pixels_since_report;
  uint64_t frame_wait_samples, frame_wait_total, frame_wait_max;
  anland_device_input_t input;
  char *payload;
  uint64_t input_focus, clipboard_focus;
  int64_t input_deadline;
};

static inline void remove_source(struct wl_event_source **source) {
  if (*source) {
    wl_event_source_remove(*source);
    *source = NULL;
  }
}

/* output.c */
bool aw_output_init(struct host *host);
void aw_output_finish(struct host *host);
bool aw_output_connect(struct host *host);
void aw_output_disconnect(struct host *host);
void aw_output_schedule(void *data);
void aw_output_refresh(struct host *host, uint32_t refresh_mhz);
void aw_output_stats(struct host *host);

/* transport.c */
bool aw_transport_init(struct host *host);
void aw_transport_finish(struct host *host);
void aw_transport_lost(struct host *host);

#endif
