/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-24. */
/* Lets a client show a part of its buffer, at another size. A nested KWin does
 * not start without it from 6.5 on, and Xwayland ignores -fullscreen. */
#include "internal.h"

#include <viewporter-server-protocol.h>

/* Its surface goes back to the buffer's own size with the next commit. */
static void viewport_free(struct wl_resource *resource) {
  struct surface *surface = wl_resource_get_user_data(resource);
  if (!surface)
    return;
  surface->pending.view = NO_VIEW;
  surface->viewport = NULL;
}

static struct surface *viewed(struct wl_resource *resource) {
  struct surface *surface = wl_resource_get_user_data(resource);
  if (!surface)
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_NO_SURFACE,
                           "the surface is gone");
  return surface;
}

static void set_source(struct wl_client *client, struct wl_resource *resource,
                       wl_fixed_t x, wl_fixed_t y, wl_fixed_t width,
                       wl_fixed_t height) {
  (void)client;
  struct surface *surface = viewed(resource);
  const wl_fixed_t unset = wl_fixed_from_int(-1);
  if (!surface)
    return;
  if (!(x == unset && y == unset && width == unset && height == unset) &&
      (x < 0 || y < 0 || width <= 0 || height <= 0)) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
                           "source %g,%g %gx%g", wl_fixed_to_double(x),
                           wl_fixed_to_double(y), wl_fixed_to_double(width),
                           wl_fixed_to_double(height));
    return;
  }
  struct view *view = &surface->pending.view;
  view->x = x;
  view->y = y;
  view->width = width;
  view->height = height;
}

static void set_destination(struct wl_client *client,
                            struct wl_resource *resource, int width,
                            int height) {
  (void)client;
  struct surface *surface = viewed(resource);
  if (!surface)
    return;
  if (!(width == -1 && height == -1) && (width <= 0 || height <= 0)) {
    wl_resource_post_error(resource, WP_VIEWPORT_ERROR_BAD_VALUE,
                           "destination %dx%d", width, height);
    return;
  }
  surface->pending.view.to_width = width;
  surface->pending.view.to_height = height;
}

static const struct wp_viewport_interface viewport_impl = {
    .destroy = destroy_resource,
    .set_source = set_source,
    .set_destination = set_destination,
};

bool viewport_check(const struct surface *surface,
                    const struct buffer *buffer) {
  const struct view *view = &surface->pending.view;
  if (!surface->viewport || view->width < 0)
    return true;
  /* The surface's size would not be whole units. */
  if (view->to_width < 0 && (view->width % 256 || view->height % 256)) {
    wl_resource_post_error(surface->viewport, WP_VIEWPORT_ERROR_BAD_SIZE,
                           "source %gx%g and no destination",
                           wl_fixed_to_double(view->width),
                           wl_fixed_to_double(view->height));
    return false;
  }
  /* In 256ths of the buffer's pixels. Each is below 2^32 times a scale below
   * 2^31, so the products fit. */
  const int64_t scale = surface->pending.scale;
  if (buffer && (((int64_t)view->x + view->width) * scale >
                     (int64_t)buffer->width * 256 ||
                 ((int64_t)view->y + view->height) * scale >
                     (int64_t)buffer->height * 256)) {
    wl_resource_post_error(surface->viewport, WP_VIEWPORT_ERROR_OUT_OF_BUFFER,
                           "source outside the %dx%d buffer at scale %d",
                           buffer->width, buffer->height,
                           surface->pending.scale);
    return false;
  }
  return true;
}

static void get_viewport(struct wl_client *client, struct wl_resource *resource,
                         uint32_t id, struct wl_resource *surface_resource) {
  struct surface *surface = wl_resource_get_user_data(surface_resource);
  if (surface->viewport) {
    wl_resource_post_error(resource, WP_VIEWPORTER_ERROR_VIEWPORT_EXISTS,
                           "the surface has a viewport");
    return;
  }
  struct wl_resource *viewport =
      wl_resource_create(client, &wp_viewport_interface, 1, id);
  if (!viewport) {
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(viewport, &viewport_impl, surface,
                                 viewport_free);
  surface->viewport = viewport;
}

static const struct wp_viewporter_interface viewporter_impl = {
    .destroy = destroy_resource, .get_viewport = get_viewport};

static void viewporter_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  struct wl_resource *resource =
      wl_resource_create(client, &wp_viewporter_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &viewporter_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void viewporter_init(struct server *server) {
  wl_global_create(server->display, &wp_viewporter_interface, 1, server,
                   viewporter_bind);
}
