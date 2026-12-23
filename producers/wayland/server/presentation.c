/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
/* Tells a client that its picture is on its way to the panel, and how often
 * the panel shows one. A nested KWin takes the panel for a 60 Hz one without
 * it, and from 6.6 on does not start. */
#include "internal.h"

#include <presentation-time-server-protocol.h>
#include <time.h>

/* Software presentation estimate after queue acceptance and rendering
 * (or legacy rotation). No hardware timestamp, MSC or scanout guarantee. */
void feedbacks_presented(struct server *server, struct wl_list *feedbacks) {
  struct wl_resource *feedback, *next;
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  wl_resource_for_each_safe(feedback, next, feedbacks) {
    struct wl_resource *output;
    wl_resource_for_each(output, &server->outputs) {
      if (wl_resource_get_client(output) == wl_resource_get_client(feedback))
        wp_presentation_feedback_send_sync_output(feedback, output);
    }
    wp_presentation_feedback_send_presented(
        feedback, (uint32_t)((uint64_t)now.tv_sec >> 32), (uint32_t)now.tv_sec,
        (uint32_t)now.tv_nsec,
        (uint32_t)(1000000000000ull / server->panel->refresh_mhz), 0, 0, 0);
    wl_resource_destroy(feedback);
  }
}

void feedbacks_discarded(struct wl_list *feedbacks) {
  struct wl_resource *feedback, *next;
  wl_resource_for_each_safe(feedback, next, feedbacks) {
    wp_presentation_feedback_send_discarded(feedback);
    wl_resource_destroy(feedback);
  }
}

static void presentation_feedback(struct wl_client *client,
                                  struct wl_resource *resource,
                                  struct wl_resource *surface_resource,
                                  uint32_t id) {
  struct surface *surface = wl_resource_get_user_data(surface_resource);
  struct wl_resource *feedback =
      wl_resource_create(client, &wp_presentation_feedback_interface, 1, id);
  if (!feedback) {
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(feedback, NULL, NULL, unlink_resource);
  wl_list_insert(surface->pending.feedbacks.prev,
                 wl_resource_get_link(feedback));
}

static const struct wp_presentation_interface presentation_impl = {
    .destroy = destroy_resource, .feedback = presentation_feedback};

static void presentation_bind(struct wl_client *client, void *data,
                              uint32_t version, uint32_t id) {
  struct wl_resource *resource =
      wl_resource_create(client, &wp_presentation_interface, (int)version, id);
  if (!resource) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(resource, &presentation_impl, data, NULL);
  wp_presentation_send_clock_id(resource, CLOCK_MONOTONIC);
}

void presentation_init(struct server *server) {
  wl_global_create(server->display, &wp_presentation_interface, 1, server,
                   presentation_bind);
}
