/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "internal.h"
#include "tablet.h"

#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>

struct finger {
  int32_t id; /* Anland's opaque id need not be a small slot number. */
  bool active, changed;
  double x, y;
  struct surface *surface;
  struct wl_listener surface_destroyed;
  int surface_x, surface_y, surface_scale;
};

struct touch_device {
  struct finger fingers[MAX_FINGERS];
  struct tablet_state *tablet;
};

/* A client can create another wl_touch midway through a gesture. Only objects
 * that received a contact's down event can receive its motion and up events. */
struct touch_stream {
  uint32_t contacts;
  bool pending;
};

static void cancel_stream(struct wl_resource *touch) {
  struct touch_stream *stream = wl_resource_get_user_data(touch);
  if (stream->contacts || stream->pending)
    wl_touch_send_cancel(touch);
  *stream = (struct touch_stream){0};
}

/* From the panel to the units of the surface under the finger. */
static wl_fixed_t to_surface(const struct finger *finger, double panel,
                             int surface) {
  return wl_fixed_from_double((panel - surface) / finger->surface_scale);
}

static void finger_forget(struct finger *finger) {
  if (finger->surface)
    wl_list_remove(&finger->surface_destroyed.link);
  finger->surface = NULL;
}

static void finger_surface_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct finger *finger = wl_container_of(listener, finger, surface_destroyed);
  struct wl_resource *touch;
  wl_resource_for_each(touch, &finger->surface->server->touches) {
    if (wl_resource_get_client(touch) ==
        wl_resource_get_client(finger->surface->resource))
      cancel_stream(touch);
  }
  finger_forget(finger);
}

static void send_contact(struct server *server, const struct finger *finger,
                         int slot, int action) {
  if (!finger->surface)
    return;
  struct wl_resource *touch, *surface = finger->surface->resource;
  const uint32_t bit = 1u << slot;
  const uint32_t serial = action == ANLAND_DEVICE_ACTION_MOVE
                              ? 0
                              : wl_display_next_serial(server->display);
  const uint32_t time = (uint32_t)now_ms();
  const wl_fixed_t x = to_surface(finger, finger->x, finger->surface_x),
                   y = to_surface(finger, finger->y, finger->surface_y);
  wl_resource_for_each(touch, &server->touches) {
    if (wl_resource_get_client(touch) != wl_resource_get_client(surface))
      continue;
    struct touch_stream *stream = wl_resource_get_user_data(touch);
    if (action == ANLAND_DEVICE_ACTION_DOWN) {
      stream->contacts |= bit;
      wl_touch_send_down(touch, serial, time, surface, slot, x, y);
    } else if (!(stream->contacts & bit)) {
      continue;
    } else if (action == ANLAND_DEVICE_ACTION_UP) {
      stream->contacts &= ~bit;
      wl_touch_send_up(touch, serial, time, slot);
    } else {
      wl_touch_send_motion(touch, time, slot, x, y);
    }
    stream->pending = true;
  }
}

void seat_cancel_touches(struct server *server) {
  struct wl_resource *touch;
  wl_resource_for_each(touch, &server->touches) cancel_stream(touch);
  for (int i = 0; i < MAX_FINGERS; i++) {
    struct finger *finger = &server->touch_device->fingers[i];
    finger_forget(finger);
    finger->active = finger->changed = false;
  }
  touchpad_cancel(&server->pad);
}

static void touch_frame(struct server *server) {
  struct wl_resource *touch;
  wl_resource_for_each(touch, &server->touches) {
    struct touch_stream *stream = wl_resource_get_user_data(touch);
    if (stream->pending) {
      wl_touch_send_frame(touch);
      stream->pending = false;
    }
  }
  /* The pad needs all contacts in a frame together, including the fingers
   * that stayed put. Coalesce several moves of a single id before a frame. */
  for (int i = 0; i < MAX_FINGERS; i++) {
    struct finger *finger = &server->touch_device->fingers[i];
    if (finger->changed) {
      touchpad_finger(&server->pad, i, finger->active, finger->x, finger->y);
      finger->changed = false;
    }
  }
  touchpad_packet(&server->pad);
}

static void touch_event(struct server *server,
                        const anland_device_input_t *ev) {
  struct finger *fingers = server->touch_device->fingers;
  int slot = -1, vacant = -1;
  for (int i = 0; i < MAX_FINGERS; i++) {
    if (fingers[i].active && fingers[i].id == ev->touch.pointer_id)
      slot = i;
    if (!fingers[i].active && !fingers[i].changed && vacant < 0)
      vacant = i;
  }
  const int action = ev->touch.action;
  if (action == ANLAND_DEVICE_ACTION_DOWN) {
    if (slot >= 0 || vacant < 0)
      return;
    slot = vacant;
  } else if (slot < 0) {
    return; /* A contact already in progress at connection time. */
  }
  struct finger *finger = &fingers[slot];
  const struct panel *panel = server->panel;
  finger->x = (double)ev->touch.x * panel->width / panel->glass.width;
  finger->y = (double)ev->touch.y * panel->height / panel->glass.height;
  finger->active = action != ANLAND_DEVICE_ACTION_UP;
  finger->changed = true;
  finger->id = ev->touch.pointer_id;
  if (server->pad.on) {
    if (!server->pointer.visible || !server->pointer.focus) {
      pointer_motion(server, 0, 0);
      pointer_frame(server);
    }
    return;
  }
  if (action == ANLAND_DEVICE_ACTION_DOWN) {
    pointer_hide(server);
    const struct placed *placed = placed_at(server, finger->x, finger->y);
    if (placed) {
      finger->surface = placed->surface;
      finger->surface_x = placed->x;
      finger->surface_y = placed->y;
      finger->surface_scale = placed->scale;
      finger->surface_destroyed.notify = finger_surface_gone;
      wl_signal_add(&finger->surface->destroyed, &finger->surface_destroyed);
    }
    popups_dismiss(server, finger->surface ? wl_resource_get_client(
                                                 finger->surface->resource)
                                           : NULL);
  }
  send_contact(server, finger, slot, action);
  if (!finger->active)
    finger_forget(finger);
}

void server_mouse_speed(struct server *server, int percent) {
  if (percent > 0)
    server->pointer.speed = percent / 100.0;
}

void server_touchpad(struct server *server, bool on) {
  if (server->pad.on == on)
    return;
  seat_cancel_touches(server);
  server->pad.on = on;
  if (on) {
    pointer_motion(server, 0, 0);
    pointer_frame(server);
  } else {
    pointer_hide(server);
  }
}

void seat_resized(struct server *server) {
  seat_cancel_touches(server);
  tablet_cancel(server->touch_device->tablet);
  /* The provisional display can be much larger than the attached one. A
   * relative device must not start pinned to the lower right corner. */
  if (!server->pointer.focus && !server->pointer.buttons) {
    server->pointer.x = server->panel->width / 2;
    server->pointer.y = server->panel->height / 2;
  }
  if (server->pad.on)
    server->pointer.visible = true;
  pointer_refocus(server);
}

void seat_release_all(struct server *server) {
  seat_cancel_touches(server);
  tablet_release(server->touch_device->tablet);
  keyboard_release_all(server);
  pointer_release_all(server);
  pointer_hide(server);
}

void seat_finish(struct server *server) {
  if (server->touch_device) {
    tablet_destroy(server->touch_device->tablet);
    free(server->touch_device);
  }
  keyboard_finish(server);
}

bool aw_input_event(struct server *server, const anland_device_input_t *ev) {
  if (!server || !ev)
    return false;
  if (!server->shown)
    return true;
  const struct panel *panel = server->panel;
  const double sx = (double)panel->width / panel->glass.width,
               sy = (double)panel->height / panel->glass.height;
  switch (ev->type) {
  case ANLAND_DEVICE_IN_TOUCH:
    if (ev->touch.action < ANLAND_DEVICE_ACTION_DOWN ||
        ev->touch.action > ANLAND_DEVICE_ACTION_MOVE ||
        !isfinite(ev->touch.x) || !isfinite(ev->touch.y))
      return false;
    if (!server->palm_rejection || !tablet_pen_near(server->touch_device->tablet))
      touch_event(server, ev);
    break;
  case ANLAND_DEVICE_IN_TOUCH_FRAME:
    touch_frame(server);
    break;
  case ANLAND_DEVICE_IN_KEY:
    if (ev->key.action != ANLAND_DEVICE_ACTION_DOWN &&
        ev->key.action != ANLAND_DEVICE_ACTION_UP)
      return false;
    keyboard_key(server, (uint32_t)ev->key.keycode,
                 ev->key.action == ANLAND_DEVICE_ACTION_DOWN);
    break;
  case ANLAND_DEVICE_IN_PTR_MOTION:
    if (!isfinite(ev->pointer_motion.x) || !isfinite(ev->pointer_motion.y) ||
        !isfinite(ev->pointer_motion.dx) || !isfinite(ev->pointer_motion.dy))
      return false;
    pointer_absolute(server, ev->pointer_motion.x * sx,
                     ev->pointer_motion.y * sy, ev->pointer_motion.dx * sx,
                     ev->pointer_motion.dy * sy);
    pointer_frame(server);
    break;
  case ANLAND_DEVICE_IN_POINTER_RELATIVE:
    if (!isfinite(ev->pointer_motion.dx) || !isfinite(ev->pointer_motion.dy))
      return false;
    pointer_motion(server, ev->pointer_motion.dx * sx,
                   ev->pointer_motion.dy * sy);
    pointer_frame(server);
    break;
  case ANLAND_DEVICE_IN_PTR_BUTTON:
    pointer_button(server, POINTER_MOUSE, ev->pointer_button.button,
                   ev->pointer_button.pressed != 0);
    pointer_frame(server);
    break;
  case ANLAND_DEVICE_IN_PTR_AXIS:
    if (ev->pointer_axis.axis > WL_POINTER_AXIS_HORIZONTAL_SCROLL ||
        !isfinite(ev->pointer_axis.value))
      return false;
    if (!server->pointer.focus)
      pointer_motion(server, 0, 0);
    pointer_wheel(server, ev->pointer_axis.axis, ev->pointer_axis.value,
                  ev->pointer_axis.discrete);
    pointer_frame(server);
    break;
  case ANLAND_DEVICE_IN_TABLET_TOOL:
  case ANLAND_DEVICE_IN_TABLET_POSITION:
  case ANLAND_DEVICE_IN_TABLET_TILT:
  case ANLAND_DEVICE_IN_TABLET_FRAME:
    return tablet_feed(server->touch_device->tablet, ev);
  default:
    break;
  }
  return true;
}

/* wl_seat */

static const struct wl_touch_interface touch_impl = {
    .release = destroy_resource};

static void touch_gone(struct wl_resource *resource) {
  free(wl_resource_get_user_data(resource));
  wl_list_remove(wl_resource_get_link(resource));
}

static void get_touch(struct wl_client *client, struct wl_resource *resource,
                      uint32_t id) {
  struct server *server = wl_resource_get_user_data(resource);
  struct wl_resource *touch = wl_resource_create(
      client, &wl_touch_interface, wl_resource_get_version(resource), id);
  struct touch_stream *stream = touch ? calloc(1, sizeof(*stream)) : NULL;
  if (!stream) {
    if (touch)
      wl_resource_destroy(touch);
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(touch, &touch_impl, stream, touch_gone);
  wl_list_insert(&server->touches, wl_resource_get_link(touch));
}

static const struct wl_seat_interface seat_impl = {.get_pointer = pointer_get,
                                                   .get_keyboard = keyboard_get,
                                                   .get_touch = get_touch,
                                                   .release = destroy_resource};

static void seat_bind(struct wl_client *client, void *data, uint32_t version,
                      uint32_t id) {
  struct wl_resource *resource =
      wl_resource_create(client, &wl_seat_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &seat_impl, data, NULL);
  wl_seat_send_capabilities(resource, WL_SEAT_CAPABILITY_TOUCH |
                                          WL_SEAT_CAPABILITY_KEYBOARD |
                                          WL_SEAT_CAPABILITY_POINTER);
  if (version >= WL_SEAT_NAME_SINCE_VERSION)
    wl_seat_send_name(resource, "seat0");
}

bool seat_init(struct server *server) {
  wl_list_init(&server->touches);
  wl_list_init(&server->tablet_cursors);
  pointer_init(server);
  if (!keyboard_init(server))
    return false;
  server->touch_device = calloc(1, sizeof(*server->touch_device));
  if (!server->touch_device)
    return false;
  server->touch_device->tablet = tablet_create(server);
  return server->touch_device->tablet &&
         wl_global_create(server->display, &wl_seat_interface, 7, server,
                          seat_bind);
}
