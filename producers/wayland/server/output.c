/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "internal.h"

#include <math.h>

static const struct wl_output_interface output_impl = {
    .release = destroy_resource};

/* Already turned: the guest sees a panel of that size, not a turned one. */
static void describe(struct wl_resource *resource, const struct panel *panel) {
  const int version = wl_resource_get_version(resource);
  wl_output_send_geometry(resource, 0, 0, panel->width_mm, panel->height_mm,
                          WL_OUTPUT_SUBPIXEL_UNKNOWN, "Anland", "Android",
                          WL_OUTPUT_TRANSFORM_NORMAL);
  wl_output_send_mode(resource,
                      WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                      panel->width, panel->height, (int)panel->refresh_mhz);
  if (version >= WL_OUTPUT_SCALE_SINCE_VERSION)
    wl_output_send_scale(resource, 1);
  if (version >= WL_OUTPUT_NAME_SINCE_VERSION)
    wl_output_send_name(resource, "ANLAND-1");
  if (version >= WL_OUTPUT_DONE_SINCE_VERSION)
    wl_output_send_done(resource);
}

static void output_bind(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  const struct panel *panel = ((struct server *)data)->panel;
  struct wl_resource *resource =
      wl_resource_create(client, &wl_output_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &output_impl, data, unlink_resource);
  wl_list_insert(&((struct server *)data)->outputs,
                 wl_resource_get_link(resource));
  describe(resource, panel);
}

void output_init(struct server *server) {
  wl_list_init(&server->outputs);
  wl_global_create(server->display, &wl_output_interface, 4, server,
                   output_bind);
}

void panel_view(struct panel *panel, int width, int height, int zoom) {
  panel->glass.width = width;
  panel->glass.height = height;
  panel->zoom = zoom;
  panel->width = width * 100 / zoom;
  panel->height = height * 100 / zoom;
  if (!panel->width)
    panel->width = 1;
  if (!panel->height)
    panel->height = 1;
  /* The Anland wire protocol supplies pixels only. Report 96 logical DPI. */
  panel->width_mm = (int)lround(panel->width * 25.4 / 96.0);
  panel->height_mm = (int)lround(panel->height * 25.4 / 96.0);
}

void server_resized(struct server *server) {
  struct wl_resource *resource;
  wl_resource_for_each(resource, &server->outputs)
      describe(resource, server->panel);
  fractional_resized(server);
  shell_resized(server);
  seat_resized(server);
  struct pointer *pointer = &server->pointer;
  if (pointer->x >= server->panel->width)
    pointer->x = server->panel->width - 1;
  if (pointer->y >= server->panel->height)
    pointer->y = server->panel->height - 1;
  server->damage = (struct rect){0};
  server_damage_all(server);
}

/* A refresh-rate switch changes neither input focus nor surface geometry. */
void server_refresh_changed(struct server *server) {
  struct wl_resource *resource;
  const struct panel *panel = server->panel;
  wl_resource_for_each(resource, &server->outputs) {
    wl_output_send_mode(resource,
                        WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                        panel->width, panel->height, (int)panel->refresh_mhz);
    if (wl_resource_get_version(resource) >= WL_OUTPUT_DONE_SINCE_VERSION)
      wl_output_send_done(resource);
  }
}
