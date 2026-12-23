/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-24. */
/* Buffers of one pixel and one colour, which a viewport stretches. A nested
 * KWin does not start without them from 6.5 on. */
#include "internal.h"

#include <single-pixel-buffer-v1-server-protocol.h>
#include <stdint.h>

static const struct wl_buffer_interface buffer_impl = {
    .destroy = destroy_resource};

/* The colour is the resource's data, so there is nothing to free. */
bool single_pixel_get(struct wl_resource *buffer, uint32_t *pixel) {
  if (!wl_resource_instance_of(buffer, &wl_buffer_interface, &buffer_impl))
    return false;
  *pixel = (uint32_t)(uintptr_t)wl_resource_get_user_data(buffer);
  return true;
}

/* Premultiplied already. The top 8 bits of each are all the panel shows. */
static void create_buffer(struct wl_client *client,
                          struct wl_resource *resource, uint32_t id, uint32_t r,
                          uint32_t g, uint32_t b, uint32_t a) {
  struct wl_resource *buffer =
      wl_resource_create(client, &wl_buffer_interface, 1, id);
  if (!buffer) {
    wl_resource_post_no_memory(resource);
    return;
  }
  const uint32_t argb = (a & 0xff000000u) | (r >> 24) << 16 | (g >> 24) << 8 |
                        b >> 24; /* as wl_shm's ARGB8888 */
  wl_resource_set_implementation(buffer, &buffer_impl, (void *)(uintptr_t)argb,
                                 NULL);
}

static const struct wp_single_pixel_buffer_manager_v1_interface manager_impl = {
    .destroy = destroy_resource, .create_u32_rgba_buffer = create_buffer};

static void manager_bind(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  struct wl_resource *resource = wl_resource_create(
      client, &wp_single_pixel_buffer_manager_v1_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &manager_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void single_pixel_init(struct server *server) {
  wl_global_create(server->display,
                   &wp_single_pixel_buffer_manager_v1_interface, 1, server,
                   manager_bind);
}
