/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "internal.h"

#include <stdlib.h>
#include <xdg-shell-server-protocol.h>

/* Every window gets the whole panel. A desktop is one window, and a lone app
 * looks right too. */

struct positioner {
  int width, height;
  struct rect anchor;
  uint32_t anchor_edge, gravity;
  int dx, dy;
};

static void toplevel_configure(struct xdg_surface *xdg);

/* Tells a window when another one covers it, and when that one is gone. */
static void activate_top(struct server *server) {
  struct xdg_surface *xdg;
  wl_list_for_each(xdg, &server->toplevels, link) {
    const bool top = xdg->link.next == &server->toplevels;
    if (xdg->active != top && xdg->role) {
      xdg->active = top;
      toplevel_configure(xdg);
    }
  }
  struct surface *focus = NULL;
  if (!wl_list_empty(&server->toplevels)) {
    xdg = wl_container_of(server->toplevels.prev, xdg, link);
    focus = xdg->surface;
  }
  keyboard_focus(server, focus);
}

static void set_mapped(struct xdg_surface *xdg, bool mapped) {
  if (xdg->mapped == mapped)
    return;
  struct server *server = xdg->server;
  xdg->mapped = mapped;
  if (mapped) {
    wl_list_insert(xdg->is_popup ? server->popups.prev : server->toplevels.prev,
                   &xdg->link);
  } else {
    wl_list_remove(&xdg->link);
    wl_list_init(&xdg->link);
    /* A popup cannot stay without what it belongs to. */
    struct xdg_surface *popup;
    wl_list_for_each(popup, &server->popups,
                     link) if (popup->parent == xdg && popup->role)
        xdg_popup_send_popup_done(popup->role);
  }
  activate_top(server);
  server_mapped_changed(server);
}

/* A window that draws at twice its size wants to be sharp, not small: it gets
 * the panel in its own units, and each of its pixels is one of the panel's. */
int xdg_surface_scale(const struct xdg_surface *xdg) {
  while (xdg && xdg->is_popup)
    xdg = xdg->parent;
  const int scale = xdg && xdg->surface ? xdg->surface->current.scale : 1;
  return scale < MAX_SCALE ? scale : MAX_SCALE;
}

void xdg_surface_place(const struct xdg_surface *xdg, int *x, int *y) {
  const struct server *server = xdg->surface->server;
  const int scale = xdg_surface_scale(xdg);
  if (xdg->is_popup) {
    *x = to_panel(xdg->x, scale) - to_panel(xdg->geometry.x1, scale);
    *y = to_panel(xdg->y, scale) - to_panel(xdg->geometry.y1, scale);
    if (xdg->parent && xdg->parent->surface) {
      int px, py;
      xdg_surface_place(xdg->parent, &px, &py);
      *x += px + to_panel(xdg->parent->geometry.x1, scale);
      *y += py + to_panel(xdg->parent->geometry.y1, scale);
    }
    return;
  }
  /* Center windows that did not accept the full output size. */
  const bool set = !rect_empty(xdg->geometry);
  const int width =
      set ? xdg->geometry.x2 - xdg->geometry.x1 : surface_width(xdg->surface);
  const int height =
      set ? xdg->geometry.y2 - xdg->geometry.y1 : surface_height(xdg->surface);
  *x = (server->panel->width - to_panel(width, scale)) / 2 -
       to_panel(xdg->geometry.x1, scale);
  *y = (server->panel->height - to_panel(height, scale)) / 2 -
       to_panel(xdg->geometry.y1, scale);
}

/* Popups */

static bool edge(uint32_t value, uint32_t plain, uint32_t corner1,
                 uint32_t corner2) {
  return value == plain || value == corner1 || value == corner2;
}

static int clamp(int value, int size, int limit) {
  if (value + size > limit)
    value = limit - size;
  return value < 0 ? 0 : value;
}

static void popup_position(struct xdg_surface *xdg,
                           const struct positioner *p) {
  const struct rect a = p->anchor;
  int x = (a.x1 + a.x2) / 2, y = (a.y1 + a.y2) / 2;
  if (edge(p->anchor_edge, XDG_POSITIONER_ANCHOR_LEFT,
           XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT))
    x = a.x1;
  else if (edge(p->anchor_edge, XDG_POSITIONER_ANCHOR_RIGHT,
                XDG_POSITIONER_ANCHOR_TOP_RIGHT,
                XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT))
    x = a.x2;
  if (edge(p->anchor_edge, XDG_POSITIONER_ANCHOR_TOP,
           XDG_POSITIONER_ANCHOR_TOP_LEFT, XDG_POSITIONER_ANCHOR_TOP_RIGHT))
    y = a.y1;
  else if (edge(p->anchor_edge, XDG_POSITIONER_ANCHOR_BOTTOM,
                XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
                XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT))
    y = a.y2;

  if (edge(p->gravity, XDG_POSITIONER_GRAVITY_LEFT,
           XDG_POSITIONER_GRAVITY_TOP_LEFT, XDG_POSITIONER_GRAVITY_BOTTOM_LEFT))
    x -= p->width;
  else if (!edge(p->gravity, XDG_POSITIONER_GRAVITY_RIGHT,
                 XDG_POSITIONER_GRAVITY_TOP_RIGHT,
                 XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT))
    x -= p->width / 2;
  if (edge(p->gravity, XDG_POSITIONER_GRAVITY_TOP,
           XDG_POSITIONER_GRAVITY_TOP_LEFT, XDG_POSITIONER_GRAVITY_TOP_RIGHT))
    y -= p->height;
  else if (!edge(p->gravity, XDG_POSITIONER_GRAVITY_BOTTOM,
                 XDG_POSITIONER_GRAVITY_BOTTOM_LEFT,
                 XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT))
    y -= p->height / 2;
  x += p->dx;
  y += p->dy;

  /* shortcut: always slides into the panel, whatever the client allows. Add
   * flipping if menus end up on top of the button that opened them. */
  int px = 0, py = 0;
  const int scale = xdg_surface_scale(xdg);
  if (xdg->parent && xdg->parent->surface) {
    xdg_surface_place(xdg->parent, &px, &py);
    px = px / scale + xdg->parent->geometry.x1;
    py = py / scale + xdg->parent->geometry.y1;
  }
  const struct panel *panel = xdg->surface->server->panel;
  xdg->x = clamp(x + px, p->width, panel->width / scale) - px;
  xdg->y = clamp(y + py, p->height, panel->height / scale) - py;
  xdg_popup_send_configure(xdg->role, xdg->x, xdg->y, p->width, p->height);
}

static void popup_grab(struct wl_client *client, struct wl_resource *resource,
                       struct wl_resource *seat, uint32_t serial) {
  (void)client;
  (void)seat;
  (void)serial;
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  if (xdg)
    xdg->grabbed = true;
}

static void popup_reposition(struct wl_client *client,
                             struct wl_resource *resource,
                             struct wl_resource *positioner, uint32_t token);

static const struct xdg_popup_interface popup_impl = {
    .destroy = destroy_resource,
    .grab = popup_grab,
    .reposition = popup_reposition};

/* Windows */

static void send_configure(struct xdg_surface *xdg) {
  xdg_surface_send_configure(
      xdg->resource, wl_display_next_serial(xdg->surface->server->display));
}

static void toplevel_configure(struct xdg_surface *xdg) {
  struct wl_array states;
  wl_array_init(&states);
  const uint32_t all[] = {XDG_TOPLEVEL_STATE_FULLSCREEN,
                          XDG_TOPLEVEL_STATE_ACTIVATED};
  for (int i = 0; i < (xdg->active ? 2 : 1); i++) {
    uint32_t *state = wl_array_add(&states, sizeof(*state));
    if (state)
      *state = all[i];
  }
  const struct panel *panel = xdg->surface->server->panel;
  xdg->scale = xdg_surface_scale(xdg);
  xdg_toplevel_send_configure(xdg->role, panel->width / xdg->scale,
                              panel->height / xdg->scale, &states);
  wl_array_release(&states);
  send_configure(xdg);
}

void shell_resized(struct server *server) {
  struct xdg_surface *xdg;
  /* Android may appear between the initial configure and the first buffer. */
  wl_list_for_each(xdg, &server->xdg_surfaces,
                   all_link) if (xdg->surface && xdg->configured &&
                                 !xdg->is_popup) toplevel_configure(xdg);
}

static void ignore_resource(struct wl_client *client,
                            struct wl_resource *resource,
                            struct wl_resource *other) {
  (void)client;
  (void)resource;
  (void)other;
}

static void ignore_string(struct wl_client *client,
                          struct wl_resource *resource, const char *text) {
  (void)client;
  (void)resource;
  (void)text;
}

static void ignore_menu(struct wl_client *client, struct wl_resource *resource,
                        struct wl_resource *seat, uint32_t serial, int x,
                        int y) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
  (void)x;
  (void)y;
}

static void ignore_move(struct wl_client *client, struct wl_resource *resource,
                        struct wl_resource *seat, uint32_t serial) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
}

static void ignore_resize(struct wl_client *client,
                          struct wl_resource *resource,
                          struct wl_resource *seat, uint32_t serial,
                          uint32_t edges) {
  (void)client;
  (void)resource;
  (void)seat;
  (void)serial;
  (void)edges;
}

static void ignore_size(struct wl_client *client, struct wl_resource *resource,
                        int width, int height) {
  (void)client;
  (void)resource;
  (void)width;
  (void)height;
}

static void ignore(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  (void)resource;
}

/* The protocol wants an answer to every one of these, even when nothing
 * changes. */
static void answer(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  if (xdg && xdg->surface && xdg->configured)
    toplevel_configure(xdg);
}

static void answer_fullscreen(struct wl_client *client,
                              struct wl_resource *resource,
                              struct wl_resource *output) {
  (void)output;
  answer(client, resource);
}

static const struct xdg_toplevel_interface toplevel_impl = {
    .destroy = destroy_resource,
    .set_parent = ignore_resource,
    .set_title = ignore_string,
    .set_app_id = ignore_string,
    .show_window_menu = ignore_menu,
    .move = ignore_move,
    .resize = ignore_resize,
    .set_max_size = ignore_size,
    .set_min_size = ignore_size,
    .set_maximized = answer,
    .unset_maximized = answer,
    .set_fullscreen = answer_fullscreen,
    .unset_fullscreen = answer,
    .set_minimized = ignore,
};

static void role_gone(struct wl_resource *resource) {
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  if (!xdg)
    return;
  set_mapped(xdg, false);
  xdg->role = NULL;
  xdg->configured = false;
  /* It may get a role again, and then nothing of this one must be left. */
  wl_list_remove(&xdg->parent_destroyed.link);
  wl_list_init(&xdg->parent_destroyed.link);
  xdg->parent = NULL;
  xdg->is_popup = xdg->grabbed = false;
}

/* xdg_surface */

static struct wl_resource *give_role(struct wl_client *client,
                                     struct wl_resource *resource, uint32_t id,
                                     const struct wl_interface *interface,
                                     const void *impl) {
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  if (!xdg->surface || xdg->role) {
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_ALREADY_CONSTRUCTED,
                           "the surface has a role");
    return NULL;
  }
  xdg->role = wl_resource_create(client, interface,
                                 wl_resource_get_version(resource), id);
  if (!xdg->role) {
    wl_resource_post_no_memory(resource);
    return NULL;
  }
  wl_resource_set_implementation(xdg->role, impl, xdg, role_gone);
  return xdg->role;
}

static void xdg_get_toplevel(struct wl_client *client,
                             struct wl_resource *resource, uint32_t id) {
  if (give_role(client, resource, id, &xdg_toplevel_interface, &toplevel_impl))
    ((struct xdg_surface *)wl_resource_get_user_data(resource))->active = true;
}

static void parent_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct xdg_surface *xdg = wl_container_of(listener, xdg, parent_destroyed);
  xdg->parent = NULL;
  wl_list_init(&xdg->parent_destroyed.link);
}

static void xdg_get_popup(struct wl_client *client,
                          struct wl_resource *resource, uint32_t id,
                          struct wl_resource *parent,
                          struct wl_resource *positioner) {
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  const struct positioner *p = wl_resource_get_user_data(positioner);
  if (p->width < 1 || p->height < 1) {
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_POSITIONER,
                           "the popup has no size");
    return;
  }
  /* Placing a popup walks up its parents, so they must not form a loop or go on
   * forever. */
  int depth = 0;
  for (const struct xdg_surface *up = parent ? wl_resource_get_user_data(parent)
                                             : NULL;
       up; up = up->parent) {
    /* What already hangs on this one counts too, or two chains could be
     * joined into one that is too long. */
    if (up == xdg || ++depth + xdg->height > MAX_DEPTH) {
      wl_resource_post_error(resource, XDG_WM_BASE_ERROR_INVALID_POPUP_PARENT,
                             "bad popup parent");
      return;
    }
  }
  if (!give_role(client, resource, id, &xdg_popup_interface, &popup_impl))
    return;
  xdg->is_popup = true;
  if (parent) {
    xdg->parent = wl_resource_get_user_data(parent);
    int height = xdg->height;
    for (struct xdg_surface *up = xdg->parent; up; up = up->parent)
      if (up->height < ++height)
        up->height = height;
    xdg->parent_destroyed.notify = parent_gone;
    wl_resource_add_destroy_listener(parent, &xdg->parent_destroyed);
  }
  popup_position(xdg, p);
}

static void popup_reposition(struct wl_client *client,
                             struct wl_resource *resource,
                             struct wl_resource *positioner, uint32_t token) {
  (void)client;
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  const struct positioner *p = wl_resource_get_user_data(positioner);
  if (!xdg || !xdg->surface)
    return;
  xdg_popup_send_repositioned(resource, token);
  popup_position(xdg, p);
  send_configure(xdg);
  server_damage_all(xdg->server);
}

static void xdg_geometry(struct wl_client *client, struct wl_resource *resource,
                         int x, int y, int width, int height) {
  (void)client;
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  if (width < 1 || height < 1 || x > INT32_MAX - width ||
      y > INT32_MAX - height) {
    wl_resource_post_error(resource, XDG_SURFACE_ERROR_INVALID_SIZE,
                           "geometry %dx%d", width, height);
    return;
  }
  /* As far away as anything real, so that sums with it fit in an int. */
  xdg->geometry = (struct rect){to_panel(x, 1), to_panel(y, 1),
                                to_panel(x, 1) + to_panel(width, 1),
                                to_panel(y, 1) + to_panel(height, 1)};
  server_damage_all(xdg->server);
}

static void xdg_ack(struct wl_client *client, struct wl_resource *resource,
                    uint32_t serial) {
  (void)client;
  (void)resource;
  (void)serial;
}

static const struct xdg_surface_interface xdg_surface_impl = {
    .destroy = destroy_resource,
    .get_toplevel = xdg_get_toplevel,
    .get_popup = xdg_get_popup,
    .set_window_geometry = xdg_geometry,
    .ack_configure = xdg_ack,
};

void xdg_surface_committed(struct xdg_surface *xdg) {
  if (!xdg->role)
    return;
  if (!xdg->configured) {
    xdg->configured = true;
    if (xdg->is_popup)
      send_configure(xdg);
    else
      toplevel_configure(xdg);
  } else if (!xdg->is_popup && xdg->scale != xdg_surface_scale(xdg)) {
    toplevel_configure(xdg);
  }
  const bool was_mapped = xdg->mapped;
  set_mapped(xdg, xdg->surface->current.buffer != NULL);
  /* A window that comes at another size than it was told is told once more.
   * wlroots hands the first size to its desktop before it has switched its
   * output on, and phoc, cage and labwc then stay at 1280x720. */
  if (!was_mapped && xdg->mapped && !xdg->is_popup) {
    const struct panel *panel = xdg->server->panel;
    if (surface_width(xdg->surface) != panel->width / xdg->scale ||
        surface_height(xdg->surface) != panel->height / xdg->scale)
      toplevel_configure(xdg);
  }
  if (was_mapped && !xdg->mapped)
    xdg->configured = false; /* the next commit is a first one again */
}

void xdg_surface_gone(struct xdg_surface *xdg) {
  set_mapped(xdg, false);
  xdg->surface = NULL;
}

static void xdg_free(struct wl_resource *resource) {
  struct xdg_surface *xdg = wl_resource_get_user_data(resource);
  wl_list_remove(&xdg->all_link);
  set_mapped(xdg, false);
  if (xdg->role)
    wl_resource_set_user_data(xdg->role, NULL);
  if (xdg->surface)
    xdg->surface->xdg = NULL;
  wl_list_remove(&xdg->parent_destroyed.link);
  free(xdg);
}

void popups_dismiss(struct server *server, struct wl_client *except) {
  struct xdg_surface *popup;
  wl_list_for_each_reverse(popup, &server->popups,
                           link) if (popup->grabbed && popup->role &&
                                     wl_resource_get_client(popup->role) !=
                                         except)
      xdg_popup_send_popup_done(popup->role);
}

/* xdg_positioner */

static void positioner_size(struct wl_client *client,
                            struct wl_resource *resource, int width,
                            int height) {
  (void)client;
  struct positioner *p = wl_resource_get_user_data(resource);
  if (width < 1 || height < 1 || width > 1 << 20 || height > 1 << 20) {
    wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT,
                           "size %dx%d", width, height);
    return;
  }
  p->width = width;
  p->height = height;
}

static int small(int value) {
  return value < -(1 << 20) ? -(1 << 20) : value > 1 << 20 ? 1 << 20 : value;
}

static void positioner_anchor_rect(struct wl_client *client,
                                   struct wl_resource *resource, int x, int y,
                                   int width, int height) {
  (void)client;
  struct positioner *p = wl_resource_get_user_data(resource);
  if (width < 0 || height < 0) {
    wl_resource_post_error(resource, XDG_POSITIONER_ERROR_INVALID_INPUT,
                           "anchor %dx%d", width, height);
    return;
  }
  p->anchor = (struct rect){small(x), small(y), small(x) + small(width),
                            small(y) + small(height)};
}

static void positioner_anchor(struct wl_client *client,
                              struct wl_resource *resource, uint32_t anchor) {
  (void)client;
  ((struct positioner *)wl_resource_get_user_data(resource))->anchor_edge =
      anchor;
}

static void positioner_gravity(struct wl_client *client,
                               struct wl_resource *resource, uint32_t gravity) {
  (void)client;
  ((struct positioner *)wl_resource_get_user_data(resource))->gravity = gravity;
}

static void positioner_offset(struct wl_client *client,
                              struct wl_resource *resource, int x, int y) {
  (void)client;
  struct positioner *p = wl_resource_get_user_data(resource);
  p->dx = small(x);
  p->dy = small(y);
}

static void ignore_uint(struct wl_client *client, struct wl_resource *resource,
                        uint32_t value) {
  (void)client;
  (void)resource;
  (void)value;
}

static const struct xdg_positioner_interface positioner_impl = {
    .destroy = destroy_resource,
    .set_size = positioner_size,
    .set_anchor_rect = positioner_anchor_rect,
    .set_anchor = positioner_anchor,
    .set_gravity = positioner_gravity,
    .set_constraint_adjustment = ignore_uint,
    .set_offset = positioner_offset,
    .set_reactive = ignore,
    .set_parent_size = ignore_size,
    .set_parent_configure = ignore_uint,
};

static void positioner_free(struct wl_resource *resource) {
  free(wl_resource_get_user_data(resource));
}

/* xdg_wm_base */

static void base_positioner(struct wl_client *client,
                            struct wl_resource *resource, uint32_t id) {
  struct positioner *p = calloc(1, sizeof(*p));
  struct wl_resource *created =
      p ? wl_resource_create(client, &xdg_positioner_interface,
                             wl_resource_get_version(resource), id)
        : NULL;
  if (!created) {
    free(p);
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(created, &positioner_impl, p, positioner_free);
}

static void base_xdg_surface(struct wl_client *client,
                             struct wl_resource *resource, uint32_t id,
                             struct wl_resource *surface_resource) {
  struct surface *surface = wl_resource_get_user_data(surface_resource);
  if (surface->xdg ||
      (surface->role != ROLE_NONE && surface->role != ROLE_XDG)) {
    wl_resource_post_error(resource, XDG_WM_BASE_ERROR_ROLE,
                           "the surface has a role");
    return;
  }
  struct xdg_surface *xdg = calloc(1, sizeof(*xdg));
  struct wl_resource *created =
      xdg ? wl_resource_create(client, &xdg_surface_interface,
                               wl_resource_get_version(resource), id)
          : NULL;
  if (!created) {
    free(xdg);
    wl_resource_post_no_memory(resource);
    return;
  }
  surface->role = ROLE_XDG;
  surface->xdg = xdg;
  xdg->server = surface->server;
  xdg->surface = surface;
  xdg->resource = created;
  wl_list_insert(&surface->server->xdg_surfaces, &xdg->all_link);
  wl_list_init(&xdg->link);
  wl_list_init(&xdg->parent_destroyed.link);
  wl_resource_set_implementation(created, &xdg_surface_impl, xdg, xdg_free);
}

static const struct xdg_wm_base_interface base_impl = {
    .destroy = destroy_resource,
    .create_positioner = base_positioner,
    .get_xdg_surface = base_xdg_surface,
    .pong = ignore_uint,
};

static void base_bind(struct wl_client *client, void *data, uint32_t version,
                      uint32_t id) {
  struct wl_resource *resource =
      wl_resource_create(client, &xdg_wm_base_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &base_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void shell_init(struct server *server) {
  wl_list_init(&server->xdg_surfaces);
  wl_global_create(server->display, &xdg_wm_base_interface, 3, server,
                   base_bind);
}
