/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-24. */
/* Tells a client how much larger the panel shows its picture, so it can draw
 * that many more pixels: a viewport keeps the size it was told, and its pixels
 * are the glass's. A nested KWin takes it as its display's scale from 6.4 on.
 */
#include "internal.h"

#include <fractional-scale-v1-server-protocol.h>

static const struct wp_fractional_scale_v1_interface scale_impl = {
    .destroy = destroy_resource};

/* In 120ths. Below 100 the guest already draws more pixels than the glass has,
 * and fewer would only be less sharp. */
static void tell(struct wl_resource *resource, const struct panel *panel) {
  wp_fractional_scale_v1_send_preferred_scale(
      resource,
      ((uint32_t)(panel->zoom > 100 ? panel->zoom : 100) * 120 + 50) / 100);
}

static void scale_free(struct wl_resource *resource) {
  struct surface *surface = wl_resource_get_user_data(resource);
  wl_list_remove(wl_resource_get_link(resource));
  if (surface)
    surface->fractional = NULL;
}

static void get_scale(struct wl_client *client, struct wl_resource *resource,
                      uint32_t id, struct wl_resource *surface_resource) {
  struct surface *surface = wl_resource_get_user_data(surface_resource);
  if (surface->fractional) {
    wl_resource_post_error(
        resource, WP_FRACTIONAL_SCALE_MANAGER_V1_ERROR_FRACTIONAL_SCALE_EXISTS,
        "the surface has a fractional scale");
    return;
  }
  struct wl_resource *scale =
      wl_resource_create(client, &wp_fractional_scale_v1_interface, 1, id);
  if (!scale) {
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(scale, &scale_impl, surface, scale_free);
  wl_list_insert(&surface->server->fractionals, wl_resource_get_link(scale));
  surface->fractional = scale;
  tell(scale, surface->server->panel);
}

static const struct wp_fractional_scale_manager_v1_interface manager_impl = {
    .destroy = destroy_resource, .get_fractional_scale = get_scale};

static void manager_bind(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  struct wl_resource *resource = wl_resource_create(
      client, &wp_fractional_scale_manager_v1_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &manager_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void fractional_resized(struct server *server) {
  struct wl_resource *resource;
  wl_resource_for_each(resource, &server->fractionals)
      tell(resource, server->panel);
}

void fractional_init(struct server *server) {
  wl_list_init(&server->fractionals);
  wl_global_create(server->display, &wp_fractional_scale_manager_v1_interface,
                   1, server, manager_bind);
}
