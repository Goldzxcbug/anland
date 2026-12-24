/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "tablet.h"
#include "anland_tablet.h"
#include "constraints.h"
#include "internal.h"

#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <tablet-v2-server-protocol.h>

struct stylus {
  struct tablet_state *state;
  double x, y;
  anland_tablet_sample sample;
  struct placed focus;
  struct wl_listener focus_gone;
  struct tablet_cursor cursor;
  uint64_t cursor_role;
  int64_t near_until;
  int device; /* first slot for this device_id */
  bool emulate;
};

/* One tablet and tool resource per object announced to this binding. A client
 * may bind more than once or destroy the tablet seat before its children. */
struct child {
  struct binding *binding;
  struct wl_resource *resource;
  struct stylus *tool;
  bool entered, down;
  uint32_t serial, buttons;
};

struct binding {
  struct wl_list link;
  struct wl_resource *seat;
  struct child tablets[ANLAND_TABLET_MAX_TOOLS];
  struct child tools[ANLAND_TABLET_MAX_TOOLS];
};

struct tablet_state {
  struct server *server;
  struct wl_list bindings;
  anland_tablet wire;
  struct stylus tools[ANLAND_TABLET_MAX_TOOLS];
  struct stylus *pointer_tool;
  uint64_t next_role;
};

static void damage_cursor(struct tablet_cursor *c) {
  if (!c->surface)
    return;
  const int scale = cursor_scale(c->surface);
  const int x = c->x - to_panel(c->hot_x, scale);
  const int y = c->y - to_panel(c->hot_y, scale);
  server_damage(c->surface->server,
                (struct rect){x, y,
                              x + to_panel(surface_width(c->surface), scale),
                              y + to_panel(surface_height(c->surface), scale)});
}

static void clear_cursor(struct tablet_cursor *c) {
  if (c->surface) {
    damage_cursor(c);
    wl_list_remove(&c->link);
    wl_list_remove(&c->gone.link);
    c->surface = NULL;
  }
}

static void cursor_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct tablet_cursor *c = wl_container_of(listener, c, gone);
  clear_cursor(c);
}

static void set_cursor(struct wl_client *client, struct wl_resource *resource,
                       uint32_t serial, struct wl_resource *target,
                       int32_t hot_x, int32_t hot_y) {
  (void)client;
  struct child *child = wl_resource_get_user_data(resource);
  if (!child || !child->entered || serial != child->serial)
    return;
  struct stylus *tool = child->tool;
  struct surface *surface = target ? wl_resource_get_user_data(target) : NULL;
  if (surface && surface->role != ROLE_NONE &&
      surface->tablet_cursor_owner != tool->cursor_role) {
    wl_resource_post_error(resource, ZWP_TABLET_TOOL_V2_ERROR_ROLE,
                           "the surface has a different role");
    return;
  }
  struct tablet_cursor *c = &tool->cursor;
  clear_cursor(c);
  if (!surface)
    return;
  surface->role = ROLE_CURSOR;
  surface->tablet_cursor_owner = tool->cursor_role;
  c->surface = surface;
  c->hot_x = hot_x;
  c->hot_y = hot_y;
  c->gone.notify = cursor_gone;
  wl_signal_add(&surface->destroyed, &c->gone);
  wl_list_insert(&surface->server->tablet_cursors, &c->link);
  damage_cursor(c);
}

static void send_switches(struct child *child, bool down, uint32_t buttons) {
  struct wl_resource *r = child->resource;
  struct wl_display *display = child->tool->focus.surface->server->display;
  if (child->down != down) {
    if (down)
      zwp_tablet_tool_v2_send_down(r, wl_display_next_serial(display));
    else
      zwp_tablet_tool_v2_send_up(r);
    child->down = down;
  }
  const uint32_t changed = child->buttons ^ buttons;
  for (uint32_t bit = TABLET_BUTTON_PRIMARY; bit <= TABLET_BUTTON_SECONDARY;
       bit <<= 1) {
    if (changed & bit)
      zwp_tablet_tool_v2_send_button(
          r, wl_display_next_serial(display),
          bit == TABLET_BUTTON_PRIMARY ? BTN_STYLUS : BTN_STYLUS2,
          (buttons & bit) ? ZWP_TABLET_TOOL_V2_BUTTON_STATE_PRESSED
                          : ZWP_TABLET_TOOL_V2_BUTTON_STATE_RELEASED);
  }
  child->buttons = buttons;
}

static void send_out(struct child *child, uint32_t time) {
  if (!child->entered)
    return;
  send_switches(child, false, 0);
  zwp_tablet_tool_v2_send_proximity_out(child->resource);
  zwp_tablet_tool_v2_send_frame(child->resource, time);
  child->entered = false;
}

static void send_sample(struct child *child) {
  if (!child->resource || !child->tool->focus.surface || child->tool->emulate)
    return;
  const struct stylus *tool = child->tool;
  const struct placed *focus = &tool->focus;
  struct wl_resource *r = child->resource;
  struct wl_resource *device = child->binding->tablets[tool->device].resource;
  if (!device || wl_resource_get_client(r) !=
                     wl_resource_get_client(focus->surface->resource))
    return;
  if (!child->entered) {
    child->serial = wl_display_next_serial(tool->state->server->display);
    child->entered = true;
    zwp_tablet_tool_v2_send_proximity_in(r, child->serial, device,
                                         focus->surface->resource);
  }
  const anland_tablet_sample *s = &tool->sample;
  zwp_tablet_tool_v2_send_motion(
      r, wl_fixed_from_double((tool->x - focus->x) / focus->scale),
      wl_fixed_from_double((tool->y - focus->y) / focus->scale));
  if (s->capabilities & TABLET_CAP_PRESSURE)
    zwp_tablet_tool_v2_send_pressure(r,
                                     (uint32_t)lround(s->pressure * 65535.0));
  if (s->capabilities & TABLET_CAP_TILT)
    zwp_tablet_tool_v2_send_tilt(r, wl_fixed_from_double(s->tilt_x),
                                 wl_fixed_from_double(s->tilt_y));
  if (s->capabilities & TABLET_CAP_DISTANCE)
    zwp_tablet_tool_v2_send_distance(r,
                                     (uint32_t)lround(s->distance * 65535.0));
  send_switches(child, (s->flags & TABLET_FLAG_TIP_DOWN) != 0, s->buttons);
  zwp_tablet_tool_v2_send_frame(r, s->time_msec);
}

static bool has_native_client(const struct stylus *tool) {
  const struct wl_client *client =
      wl_resource_get_client(tool->focus.surface->resource);
  const struct binding *binding;
  wl_list_for_each(binding, &tool->state->bindings, link) {
    const struct child *child = &binding->tools[tool - tool->state->tools];
    if (child->resource && binding->tablets[tool->device].resource &&
        wl_resource_get_client(child->resource) == client)
      return true;
  }
  return false;
}

static void pen_buttons(struct server *server, bool tip, uint32_t buttons) {
  pointer_button(server, POINTER_PEN, BTN_LEFT, tip);
  pointer_button(server, POINTER_PEN, BTN_RIGHT,
                 buttons & TABLET_BUTTON_PRIMARY);
  pointer_button(server, POINTER_PEN, BTN_MIDDLE,
                 buttons & TABLET_BUTTON_SECONDARY);
  pointer_frame(server);
}

static void stop_emulating(struct stylus *tool) {
  tool->emulate = false;
  if (tool->state->pointer_tool == tool) {
    tool->state->pointer_tool = NULL;
    pen_buttons(tool->state->server, false, 0);
  }
}

/* A legacy client has only wl_pointer. Keep its stroke on the same path even
 * when it binds a tablet midway, and never steal an unrelated mouse grab. */
static void emulate_pointer(struct stylus *tool) {
  struct server *server = tool->state->server;
  if (pointer_is_constrained(server) ||
      (server->pointer.buttons && tool->state->pointer_tool != tool)) {
    if (tool->state->pointer_tool == tool)
      pen_buttons(server, false, 0);
    return;
  }
  tool->state->pointer_tool = tool;
  pointer_warp(server, tool->x, tool->y);
  if (server->pointer.focus == tool->focus.surface)
    pen_buttons(server, tool->sample.flags & TABLET_FLAG_TIP_DOWN,
                tool->sample.buttons);
  else
    pen_buttons(server, false, 0);
}

static void leave(struct stylus *tool, uint32_t time) {
  if (!tool->focus.surface)
    return;
  stop_emulating(tool);
  struct binding *binding;
  wl_list_for_each(binding, &tool->state->bindings, link)
      send_out(&binding->tools[tool - tool->state->tools], time);
  clear_cursor(&tool->cursor);
  wl_list_remove(&tool->focus_gone.link);
  tool->focus.surface = NULL;
}

static void focus_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct stylus *tool = wl_container_of(listener, tool, focus_gone);
  leave(tool, (uint32_t)now_ms());
}

static void publish(struct stylus *tool, const anland_tablet_sample *sample) {
  const bool grabbed =
      tool->focus.surface &&
      ((tool->sample.flags & TABLET_FLAG_TIP_DOWN) || tool->sample.buttons);
  tool->sample = *sample;
  if (!(sample->flags & TABLET_FLAG_PROXIMITY)) {
    leave(tool, sample->time_msec);
    return;
  }
  struct server *server = tool->state->server;
  const struct panel *panel = server->panel;
  tool->x = (double)sample->x * panel->width / panel->glass.width;
  tool->y = (double)sample->y * panel->height / panel->glass.height;
  if (!grabbed) {
    const struct placed *placed = placed_at(server, tool->x, tool->y);
    if (!placed || !placed->surface || placed->surface != tool->focus.surface) {
      leave(tool, sample->time_msec);
      if (!placed || !placed->surface)
        return;
      tool->focus_gone.notify = focus_gone;
      wl_signal_add(&placed->surface->destroyed, &tool->focus_gone);
    }
    tool->focus = *placed;
    if (!has_native_client(tool))
      tool->emulate = true;
    else if (tool->emulate)
      stop_emulating(tool);
    if (sample->flags & TABLET_FLAG_TIP_DOWN)
      popups_dismiss(server, wl_resource_get_client(placed->surface->resource));
  }
  if (tool->emulate) {
    emulate_pointer(tool);
    return;
  }
  damage_cursor(&tool->cursor);
  tool->cursor.x = (int)tool->x;
  tool->cursor.y = (int)tool->y;
  damage_cursor(&tool->cursor);
  struct binding *binding;
  wl_list_for_each(binding, &tool->state->bindings, link)
      send_sample(&binding->tools[tool - tool->state->tools]);
}

static void collect(struct binding *binding) {
  if (binding->seat)
    return;
  for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i)
    if (binding->tablets[i].resource || binding->tools[i].resource)
      return;
  wl_list_remove(&binding->link);
  free(binding);
}

static void seat_gone(struct wl_resource *resource) {
  struct binding *binding = wl_resource_get_user_data(resource);
  binding->seat = NULL;
  collect(binding);
}

static void child_gone(struct wl_resource *resource) {
  struct child *child = wl_resource_get_user_data(resource);
  if (!child)
    return; /* already removed on disconnect */
  struct binding *binding = child->binding;
  if (child->tool) {
    if (child->entered)
      clear_cursor(&child->tool->cursor);
  } else {
    for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i) {
      struct child *item = &binding->tools[i];
      if (item->entered && &binding->tablets[item->tool->device] == child) {
        send_out(item, (uint32_t)now_ms());
        clear_cursor(&item->tool->cursor);
      }
    }
  }
  *child = (struct child){0};
  collect(binding);
}

static const struct zwp_tablet_v2_interface device_impl = {
    .destroy = destroy_resource};
static const struct zwp_tablet_tool_v2_interface tool_impl = {
    .set_cursor = set_cursor, .destroy = destroy_resource};
static const struct zwp_tablet_seat_v2_interface seat_impl = {
    .destroy = destroy_resource};

static void announce(struct binding *binding, struct stylus *tool) {
  if (!binding->seat)
    return;
  const int index = (int)(tool - tool->state->tools);
  struct wl_client *client = wl_resource_get_client(binding->seat);
  const int version = wl_resource_get_version(binding->seat);
  if (index == tool->device) {
    struct wl_resource *r =
        wl_resource_create(client, &zwp_tablet_v2_interface, version, 0);
    if (!r) {
      wl_resource_post_no_memory(binding->seat);
      return;
    }
    struct child *device = &binding->tablets[index];
    *device = (struct child){.resource = r, .binding = binding};
    wl_resource_set_implementation(r, &device_impl, device, child_gone);
    zwp_tablet_seat_v2_send_tablet_added(binding->seat, r);
    zwp_tablet_v2_send_name(r, "Anland tablet");
    zwp_tablet_v2_send_done(r);
  }
  struct wl_resource *r =
      wl_resource_create(client, &zwp_tablet_tool_v2_interface, version, 0);
  if (!r) {
    wl_resource_post_no_memory(binding->seat);
    return;
  }
  struct child *child = &binding->tools[index];
  *child = (struct child){.binding = binding, .resource = r, .tool = tool};
  wl_resource_set_implementation(r, &tool_impl, child, child_gone);
  zwp_tablet_seat_v2_send_tool_added(binding->seat, r);
  zwp_tablet_tool_v2_send_type(r, tool->sample.tool_type == TABLET_TOOL_ERASER
                                      ? ZWP_TABLET_TOOL_V2_TYPE_ERASER
                                      : ZWP_TABLET_TOOL_V2_TYPE_PEN);
  if (tool->sample.capabilities & TABLET_CAP_PRESSURE)
    zwp_tablet_tool_v2_send_capability(r,
                                       ZWP_TABLET_TOOL_V2_CAPABILITY_PRESSURE);
  if (tool->sample.capabilities & TABLET_CAP_DISTANCE)
    zwp_tablet_tool_v2_send_capability(r,
                                       ZWP_TABLET_TOOL_V2_CAPABILITY_DISTANCE);
  if (tool->sample.capabilities & TABLET_CAP_TILT)
    zwp_tablet_tool_v2_send_capability(r, ZWP_TABLET_TOOL_V2_CAPABILITY_TILT);
  zwp_tablet_tool_v2_send_done(r);
  send_sample(child); /* A newly bound client may already be under the pen. */
}

static void get_seat(struct wl_client *client, struct wl_resource *manager,
                     uint32_t id, struct wl_resource *seat) {
  (void)seat;
  struct tablet_state *state = wl_resource_get_user_data(manager);
  struct binding *binding = calloc(1, sizeof(*binding));
  if (!binding || !(binding->seat = wl_resource_create(
                        client, &zwp_tablet_seat_v2_interface,
                        wl_resource_get_version(manager), id))) {
    free(binding);
    wl_resource_post_no_memory(manager);
    return;
  }
  wl_resource_set_implementation(binding->seat, &seat_impl, binding, seat_gone);
  wl_list_insert(&state->bindings, &binding->link);
  for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i)
    if (state->tools[i].state)
      announce(binding, &state->tools[i]);
}

static const struct zwp_tablet_manager_v2_interface manager_impl = {
    .get_tablet_seat = get_seat, .destroy = destroy_resource};

static void bind_manager(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  struct wl_resource *r = wl_resource_create(
      client, &zwp_tablet_manager_v2_interface, (int)version, id);
  if (r)
    wl_resource_set_implementation(r, &manager_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

struct tablet_state *tablet_create(struct server *server) {
  struct tablet_state *state = calloc(1, sizeof(*state));
  if (!state)
    return NULL;
  state->server = server;
  wl_list_init(&state->bindings);
  if (!wl_global_create(server->display, &zwp_tablet_manager_v2_interface,
                        zwp_tablet_manager_v2_interface.version, state,
                        bind_manager)) {
    free(state);
    return NULL;
  }
  return state;
}

bool tablet_pen_near(const struct tablet_state *state) {
  const int64_t now = now_ms();
  for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i)
    if (state->tools[i].near_until > now)
      return true;
  return false;
}

bool tablet_feed(struct tablet_state *state,
                 const anland_device_input_t *event) {
  anland_tablet_sample previous, sample;
  if (event->type == ANLAND_DEVICE_IN_TABLET_POSITION &&
      (fabsf(event->tablet_position.x) > (1 << 20) ||
       fabsf(event->tablet_position.y) > (1 << 20)))
    return false;
  int result = anland_tablet_feed(&state->wire, event, &previous, &sample);
  if (result < 0)
    return false;
  if (!result && event->type != ANLAND_DEVICE_IN_TABLET_TOOL)
    return true;
  uint32_t id = result ? sample.tool_id : event->tablet_tool.tool_id;
  for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i) {
    const anland_tablet_slot *slot = &state->wire.tools[i];
    if (!slot->occupied || slot->current.tool_id != id)
      continue;
    struct stylus *tool = &state->tools[i];
    if (!tool->state) {
      tool->state = state;
      tool->sample = slot->current;
      tool->cursor_role = ++state->next_role;
      tool->device = i;
      for (int j = 0; j < i; ++j) {
        if (state->tools[j].sample.device_id == tool->sample.device_id) {
          tool->device = j;
          break;
        }
      }
      struct binding *binding;
      wl_list_for_each(binding, &state->bindings, link) announce(binding, tool);
    }
    if (result && state->server->palm_rejection) {
      /* Zygone's one-second guard, per tool. A missing proximity-out must
       * not disable touch indefinitely. Only validated frames count. */
      const int64_t now = now_ms();
      const bool near = sample.flags & TABLET_FLAG_PROXIMITY;
      if (near && tool->near_until <= now)
        seat_cancel_touches(state->server);
      tool->near_until = near ? now + 1000 : 0;
    }
    if (result)
      publish(tool, &sample);
    return true;
  }
  return false;
}

void tablet_cancel(struct tablet_state *state) {
  for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i) {
    state->tools[i].near_until = 0;
    leave(&state->tools[i], (uint32_t)now_ms());
  }
}

void tablet_release(struct tablet_state *state) {
  tablet_cancel(state);
  struct binding *binding, *next;
  wl_list_for_each_safe(binding, next, &state->bindings, link) {
    /* Retired resources remain inert until the client sends destroy. No
     * reference to a new display's tool may survive in an old resource. */
    for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i) {
      struct child *child = &binding->tools[i];
      if (child->resource) {
        zwp_tablet_tool_v2_send_removed(child->resource);
        wl_resource_set_user_data(child->resource, NULL);
        *child = (struct child){0};
      }
    }
    for (int i = 0; i < ANLAND_TABLET_MAX_TOOLS; ++i) {
      struct child *child = &binding->tablets[i];
      if (child->resource) {
        zwp_tablet_v2_send_removed(child->resource);
        wl_resource_set_user_data(child->resource, NULL);
        *child = (struct child){0};
      }
    }
    collect(binding);
  }
  memset(state->tools, 0, sizeof(state->tools));
  memset(&state->wire, 0, sizeof(state->wire));
}

void tablet_destroy(struct tablet_state *state) {
  if (state) {
    tablet_release(state);
    free(state);
  }
}
