/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "constraints.h"
#include "internal.h"

#include <linux/input-event-codes.h>

/* Every wl_pointer of the client under the mouse. */
#define FOR_EACH_POINTER(p, pointer)                                           \
  wl_resource_for_each(                                                        \
      p, &(pointer)->resources) if ((pointer)->focus &&                        \
                                    wl_resource_get_client(p) ==               \
                                        wl_resource_get_client(                \
                                            (pointer)->focus->resource))

static void damage_cursor(struct server *server) {
  const struct pointer *pointer = &server->pointer;
  if (!pointer->visible || !pointer->cursor)
    return;
  const int scale = cursor_scale(pointer->cursor);
  const int x = (int)pointer->x - to_panel(pointer->hot_x, scale),
            y = (int)pointer->y - to_panel(pointer->hot_y, scale);
  server_damage(
      server,
      (struct rect){x, y, x + to_panel(surface_width(pointer->cursor), scale),
                    y + to_panel(surface_height(pointer->cursor), scale)});
}

static void set_cursor(struct server *server, struct surface *cursor, int hot_x,
                       int hot_y) {
  struct pointer *pointer = &server->pointer;
  damage_cursor(server);
  if (pointer->cursor)
    wl_list_remove(&pointer->cursor_gone.link);
  pointer->cursor = cursor;
  pointer->hot_x = hot_x;
  pointer->hot_y = hot_y;
  if (cursor)
    wl_signal_add(&cursor->destroyed, &pointer->cursor_gone);
  damage_cursor(server);
}

static void cursor_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct server *server =
      wl_container_of(listener, server, pointer.cursor_gone);
  set_cursor(server, NULL, 0, 0);
}

static void focus_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct pointer *pointer = wl_container_of(listener, pointer, focus_gone);
  struct server *server = wl_container_of(pointer, server, pointer);
  pointer_constraint_leave(server);
  gestures_end(server, true);
  set_cursor(server, NULL, 0, 0);
  wl_list_remove(&pointer->focus_gone.link);
  pointer->focus = NULL;
  pointer->refocus = false;
  pointer->buttons = 0;
  for (int i = 0; i < POINTER_SOURCES; i++)
    pointer->held[i] = 0;
}

/* From the panel to the units of the surface under the mouse. */
static wl_fixed_t focus_x(const struct pointer *pointer) {
  return wl_fixed_from_double((pointer->x - pointer->focus_x) /
                              pointer->focus_scale);
}

static wl_fixed_t focus_y(const struct pointer *pointer) {
  return wl_fixed_from_double((pointer->y - pointer->focus_y) /
                              pointer->focus_scale);
}

static void send_enter(struct server *server, struct wl_resource *resource) {
  const struct pointer *pointer = &server->pointer;
  wl_pointer_send_enter(resource, wl_display_next_serial(server->display),
                        pointer->focus->resource, focus_x(pointer),
                        focus_y(pointer));
  if (wl_resource_get_version(resource) >= WL_POINTER_FRAME_SINCE_VERSION)
    wl_pointer_send_frame(resource);
}

static void set_focus(struct server *server, const struct placed *placed) {
  struct pointer *pointer = &server->pointer;
  struct surface *surface = placed ? placed->surface : NULL;
  const int x = placed ? placed->x : 0, y = placed ? placed->y : 0;
  const int scale = placed ? placed->scale : 1;
  struct wl_resource *p;
  if (surface != pointer->focus) {
    const struct wl_client *before =
        pointer->focus ? wl_resource_get_client(pointer->focus->resource)
                       : NULL;
    if (pointer->focus) {
      pointer_constraint_leave(server);
      gestures_end(server, true);
      const uint32_t serial = wl_display_next_serial(server->display);
      FOR_EACH_POINTER(p, pointer) {
        wl_pointer_send_leave(p, serial, pointer->focus->resource);
        if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION)
          wl_pointer_send_frame(p);
      }
      wl_list_remove(&pointer->focus_gone.link);
    }
    if (!surface || wl_resource_get_client(surface->resource) != before)
      set_cursor(server, NULL, 0, 0); /* the next client brings its own */
    pointer->focus = surface;
    pointer->focus_x = x;
    pointer->focus_y = y;
    pointer->focus_scale = scale;
    if (surface) {
      wl_signal_add(&surface->destroyed, &pointer->focus_gone);
      FOR_EACH_POINTER(p, pointer) send_enter(server, p);
    }
  }
  pointer->focus_x = x;
  pointer->focus_y = y;
  pointer->focus_scale = scale;
}

static double limit(double value, int size) {
  /* The last physical pixel may be a fraction of a logical pixel from the
   * edge. Keep it addressable without rounding outside the surface. */
  const double last = size - 1.0 / 256;
  return value < 0 ? 0 : value > last ? last : value;
}

void pointer_refocus(struct server *server) {
  struct pointer *pointer = &server->pointer;
  if (!server->shown || pointer->buttons)
    return;
  set_focus(server, placed_at(server, pointer->x, pointer->y));
  pointer_constraint_changed(server);
}

static void move(struct server *server, double x, double y, double dx,
                 double dy, double raw_x, double raw_y) {
  struct pointer *pointer = &server->pointer;
  if (pointer_is_locked(server)) {
    pointer_relative(server, dx, dy, raw_x, raw_y);
    return;
  }
  damage_cursor(server);
  pointer->visible = true;
  x = limit(x, server->panel->width);
  y = limit(y, server->panel->height);
  pointer_confine(server, &x, &y);
  pointer->x = x;
  pointer->y = y;
  damage_cursor(server);
  /* While a button is down, all goes to where it went down. */
  if (!pointer->buttons)
    set_focus(server, placed_at(server, pointer->x, pointer->y));
  struct wl_resource *p;
  FOR_EACH_POINTER(p, pointer)
  wl_pointer_send_motion(p, (uint32_t)now_ms(), focus_x(pointer),
                         focus_y(pointer));
  pointer_relative(server, dx, dy, raw_x, raw_y);
  pointer_constraint_changed(server);
}

void pointer_motion(struct server *server, double dx, double dy) {
  const struct pointer *p = &server->pointer;
  move(server, p->x + dx * p->speed, p->y + dy * p->speed, dx * p->speed,
       dy * p->speed, dx, dy);
}

void pointer_absolute(struct server *server, double x, double y, double dx,
                      double dy) {
  /* The APK also includes unclipped deltas on its primary display. It keeps
   * sending those even after Android's cursor reaches the panel edge. */
  if (pointer_is_constrained(server) && (dx || dy)) {
    pointer_motion(server, dx, dy);
    return;
  }
  if (!dx && !dy && !pointer_is_locked(server)) {
    dx = x - server->pointer.x;
    dy = y - server->pointer.y;
  }
  move(server, x, y, dx, dy, dx, dy);
}

void pointer_warp(struct server *server, double x, double y) {
  move(server, x, y, 0, 0, 0, 0);
}

void pointer_button(struct server *server, enum pointer_source source,
                    uint32_t button, bool down) {
  struct pointer *pointer = &server->pointer;
  if (button < BTN_MOUSE || button >= BTN_JOYSTICK)
    return;
  const uint32_t bit = 1u << (button - BTN_MOUSE);
  if (!!(pointer->held[source] & bit) == down)
    return;
  if (down) {
    if (!pointer->focus || !pointer->visible)
      pointer_motion(server, 0, 0);
    popups_dismiss(server, pointer->focus ? wl_resource_get_client(
                                                pointer->focus->resource)
                                          : NULL);
  }
  if (!pointer->focus)
    return;
  pointer->held[source] ^= bit;
  const uint32_t old = pointer->buttons;
  pointer->buttons = 0;
  for (int i = 0; i < POINTER_SOURCES; i++)
    pointer->buttons |= pointer->held[i];
  if (old == pointer->buttons)
    return;
  pointer->refocus = !pointer->buttons;
  const uint32_t serial = wl_display_next_serial(server->display);
  struct wl_resource *p;
  FOR_EACH_POINTER(p, pointer)
  wl_pointer_send_button(p, serial, (uint32_t)now_ms(), button,
                         down ? WL_POINTER_BUTTON_STATE_PRESSED
                              : WL_POINTER_BUTTON_STATE_RELEASED);
}

void pointer_wheel(struct server *server, enum wl_pointer_axis axis,
                   double value, int steps) {
  struct wl_resource *p;
  FOR_EACH_POINTER(p, &server->pointer) {
    if (wl_resource_get_version(p) >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
      wl_pointer_send_axis_source(p, WL_POINTER_AXIS_SOURCE_WHEEL);
      if (steps)
        wl_pointer_send_axis_discrete(p, axis, steps);
    }
    wl_pointer_send_axis(p, (uint32_t)now_ms(), axis,
                         wl_fixed_from_double(value));
  }
}

void pointer_scroll(struct server *server, double x, double y) {
  struct wl_resource *p;
  FOR_EACH_POINTER(p, &server->pointer) {
    const bool knows =
        wl_resource_get_version(p) >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION;
    const uint32_t time = (uint32_t)now_ms();
    if (knows)
      wl_pointer_send_axis_source(p, WL_POINTER_AXIS_SOURCE_FINGER);
    if (y != 0)
      wl_pointer_send_axis(p, time, WL_POINTER_AXIS_VERTICAL_SCROLL,
                           wl_fixed_from_double(y));
    if (x != 0)
      wl_pointer_send_axis(p, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                           wl_fixed_from_double(x));
    if (knows && x == 0 && y == 0) {
      wl_pointer_send_axis_stop(p, time, WL_POINTER_AXIS_VERTICAL_SCROLL);
      wl_pointer_send_axis_stop(p, time, WL_POINTER_AXIS_HORIZONTAL_SCROLL);
    }
  }
}

void pointer_frame(struct server *server) {
  struct wl_resource *p;
  FOR_EACH_POINTER(p, &server->pointer)
  if (wl_resource_get_version(p) >= WL_POINTER_FRAME_SINCE_VERSION)
    wl_pointer_send_frame(p);
  if (server->pointer.refocus) {
    server->pointer.refocus = false;
    pointer_refocus(server);
  }
}

void pointer_release_all(struct server *server) {
  for (int source = 0; source < POINTER_SOURCES; source++)
    for (uint32_t i = 0; i < 16; i++)
      if (server->pointer.held[source] >> i & 1)
        pointer_button(server, source, BTN_MOUSE + i, false);
  pointer_frame(server);
  set_focus(server, NULL);
}

void pointer_hide(struct server *server) {
  damage_cursor(server);
  server->pointer.visible = false;
}

/* wl_pointer */

static void request_cursor(struct wl_client *client,
                           struct wl_resource *resource, uint32_t serial,
                           struct wl_resource *surface_resource, int hot_x,
                           int hot_y) {
  (void)serial;
  struct server *server = wl_resource_get_user_data(resource);
  struct surface *surface =
      surface_resource ? wl_resource_get_user_data(surface_resource) : NULL;
  if (surface &&
      ((surface->role != ROLE_NONE && surface->role != ROLE_CURSOR) ||
       surface->tablet_cursor_owner)) {
    wl_resource_post_error(resource, WL_POINTER_ERROR_ROLE,
                           "the surface has a role");
    return;
  }
  if (surface)
    surface->role = ROLE_CURSOR;
  const struct surface *focus = server->pointer.focus;
  if (!focus || wl_resource_get_client(focus->resource) != client)
    return;
  if (hot_x < -4096 || hot_x > 4096 || hot_y < -4096 || hot_y > 4096)
    return;
  set_cursor(server, surface, hot_x, hot_y);
}

static const struct wl_pointer_interface pointer_impl = {
    .set_cursor = request_cursor, .release = destroy_resource};

void pointer_get(struct wl_client *client, struct wl_resource *seat,
                 uint32_t id) {
  struct server *server = wl_resource_get_user_data(seat);
  struct wl_resource *p = wl_resource_create(client, &wl_pointer_interface,
                                             wl_resource_get_version(seat), id);
  if (!p) {
    wl_resource_post_no_memory(seat);
    return;
  }
  wl_resource_set_implementation(p, &pointer_impl, server, unlink_resource);
  wl_list_insert(&server->pointer.resources, wl_resource_get_link(p));
  if (server->pointer.focus &&
      wl_resource_get_client(server->pointer.focus->resource) == client)
    send_enter(server, p);
}

void pointer_init(struct server *server) {
  struct pointer *pointer = &server->pointer;
  wl_list_init(&pointer->resources);
  pointer->focus_gone.notify = focus_gone;
  pointer->cursor_gone.notify = cursor_gone;
  pointer->focus_scale = 1;
  pointer->speed = 1.0; /* Android already applies its pointer speed. */
  pointer->x = server->panel->width / 2;
  pointer->y = server->panel->height / 2;
}
