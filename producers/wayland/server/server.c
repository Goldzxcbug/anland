/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "internal.h"
#include "nested.h"

#include <stdlib.h>

/* A callback permits another frame independently of Android queue results,
 * GPU completion, and the availability of another output buffer. */
void server_submitted(struct server *server) {
  server->frame_pending = false;
  server->damage = (struct rect){0};
  if (server->wants_time) {
    scene_submitted(server);
    server->wants_time = false;
  }
  struct wl_resource *callback, *next;
  wl_resource_for_each_safe(callback, next, &server->callbacks) {
    wl_callback_send_done(callback, (uint32_t)now_ms());
    wl_resource_destroy(callback);
  }
  wl_display_flush_clients(server->display);
}

void server_schedule_frame(struct server *server) {
  if (!server->shown || server->frame_pending)
    return;
  server->frame_pending = true;
  server->schedule(server->host);
}

void server_damage(struct server *server, struct rect area) {
  area = rect_intersect(
      area, (struct rect){0, 0, server->panel->width, server->panel->height});
  server->damage = rect_union(server->damage, area);
  server_schedule_frame(server);
}

void server_damage_all(struct server *server) {
  server_damage(
      server, (struct rect){0, 0, server->panel->width, server->panel->height});
}

void server_mapped_changed(struct server *server) {
  pointer_refocus(server);
  server_damage_all(server);
}

struct server *server_create(struct wl_display *display, struct panel *panel,
                             void (*schedule)(void *), void *host) {
  struct server *server = calloc(1, sizeof(*server));
  if (!server)
    return NULL;
  server->display = display;
  server->loop = wl_display_get_event_loop(display);
  server->panel = panel;
  server->schedule = schedule;
  server->host = host;
  wl_list_init(&server->toplevels);
  wl_list_init(&server->popups);
  wl_list_init(&server->callbacks);
  wl_list_init(&server->submitted_feedbacks);
  wl_array_init(&server->placed);
  if (wl_display_init_shm(display) < 0 ||
      !touchpad_init(&server->pad, server)) {
    touchpad_destroy(&server->pad);
    free(server);
    return NULL;
  }
  compositor_init(server);
  shell_init(server);
  server->format_table = -1;
  if (!seat_init(server)) {
    server_destroy(server);
    return NULL;
  }
  output_init(server);
  dmabuf_init(server);
  presentation_init(server);
  viewporter_init(server);
  fractional_init(server);
  single_pixel_init(server);
#ifdef AW_COLOR_MANAGEMENT
  if (!color_init(server)) {
    server_destroy(server);
    return NULL;
  }
#endif
  constraints_init(server);
  gestures_init(server);
  data_init(server);
  text_init(server);
  return server;
}

void server_destroy(struct server *server) {
  server->shown = false;
  wl_display_destroy_clients(server->display);
  data_disconnected(server);
#ifdef AW_NESTED_CLIPBOARD
  nested_destroy(server->nested);
#endif
  seat_finish(server);
  dmabuf_finish(server);
  touchpad_destroy(&server->pad);
  wl_array_release(&server->placed);
  free(server->blend);
  free(server);
}
