/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "constraints.h"
#include "internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Regions */

/* Sizes come from the client, so their sum may not fit in an int. */
static struct rect rect_from_size(int x, int y, int width, int height) {
  const int64_t x2 = (int64_t)x + (width > 0 ? width : 0),
                y2 = (int64_t)y + (height > 0 ? height : 0);
  return (struct rect){x, y, x2 > INT32_MAX ? INT32_MAX : (int)x2,
                       y2 > INT32_MAX ? INT32_MAX : (int)y2};
}

static void region_op(struct wl_resource *resource, bool add, int x, int y,
                      int width, int height) {
  pixman_region32_t *region = wl_resource_get_user_data(resource), part;
  const struct rect r = rect_from_size(x, y, width, height);
  if (rect_empty(r))
    return;
  pixman_region32_init_rect(&part, x, y, r.x2 - x, r.y2 - y);
  if (!(add ? pixman_region32_union(region, region, &part)
            : pixman_region32_subtract(region, region, &part)))
    wl_resource_post_no_memory(resource);
  pixman_region32_fini(&part);
}

static void region_add(struct wl_client *client, struct wl_resource *resource,
                       int x, int y, int w, int h) {
  (void)client;
  region_op(resource, true, x, y, w, h);
}

static void region_subtract(struct wl_client *client,
                            struct wl_resource *resource, int x, int y, int w,
                            int h) {
  (void)client;
  region_op(resource, false, x, y, w, h);
}

static const struct wl_region_interface region_impl = {
    .destroy = destroy_resource,
    .add = region_add,
    .subtract = region_subtract};

static void region_free(struct wl_resource *resource) {
  pixman_region32_t *region = wl_resource_get_user_data(resource);
  pixman_region32_fini(region);
  free(region);
}

/* Buffers */

static void buffer_destroyed(struct wl_listener *listener, void *data) {
  (void)data;
  struct buffer *buffer = wl_container_of(listener, buffer, destroyed);
#ifndef AW_SHM_REF
  /* Older libwayland frees wl_shm_buffer with the resource. A client can
   * destroy it while this surface is still on screen, before a repaint or
   * a consumer reconnect. The destroy listener runs before the destructor. */
  if (buffer->shm) {
    const size_t row = (size_t)buffer->width * 4;
    const int stride = wl_shm_buffer_get_stride(buffer->shm);
    buffer->snapshot = malloc(row * (size_t)buffer->height);
    if (buffer->snapshot) {
      wl_shm_buffer_begin_access(buffer->shm);
      const uint8_t *src = wl_shm_buffer_get_data(buffer->shm);
      for (int y = 0; y < buffer->height; ++y)
        memcpy(buffer->snapshot + (size_t)y * row, src + (size_t)y * stride,
               row);
      wl_shm_buffer_end_access(buffer->shm);
    } else {
      wl_client_post_no_memory(wl_resource_get_client(buffer->resource));
    }
    buffer->shm = NULL;
  }
#endif
  buffer->resource = NULL;
  wl_list_remove(&buffer->destroyed.link);
  wl_list_init(&buffer->destroyed.link);
}

static struct buffer *buffer_create(struct wl_resource *resource) {
  struct wl_shm_buffer *shm = wl_shm_buffer_get(resource);
  struct dmabuf *dmabuf = shm ? NULL : dmabuf_get(resource);
  uint32_t pixel = 0;
  const bool single = !shm && !dmabuf && single_pixel_get(resource, &pixel);
  /* libwayland only wants a stride of one byte for each pixel, and render()
   * would read four times as far as the client's memory goes. */
  if (shm && wl_shm_buffer_get_stride(shm) / 4 < wl_shm_buffer_get_width(shm)) {
    wl_resource_post_error(resource, WL_SHM_ERROR_INVALID_STRIDE,
                           "stride %d for %d pixels of 4 bytes",
                           wl_shm_buffer_get_stride(shm),
                           wl_shm_buffer_get_width(shm));
    return NULL;
  }
  struct buffer *buffer =
      shm || dmabuf || single ? calloc(1, sizeof(*buffer)) : NULL;
  if (!buffer) {
    wl_resource_post_no_memory(resource);
    return NULL;
  }
  buffer->fence = -1;
  if (shm) {
#ifdef AW_SHM_REF
    buffer->shm = wl_shm_buffer_ref(shm);
#else
    buffer->shm = shm;
#endif
    buffer->width = wl_shm_buffer_get_width(shm);
    buffer->height = wl_shm_buffer_get_height(shm);
    buffer->opaque = wl_shm_buffer_get_format(shm) == WL_SHM_FORMAT_XRGB8888;
  } else if (single) {
    buffer->pixel = pixel;
    buffer->width = buffer->height = 1;
    buffer->opaque = pixel >> 24 == 0xff;
  } else {
    dmabuf->refs++;
    buffer->dmabuf = dmabuf;
    buffer->width = dmabuf->width;
    buffer->height = dmabuf->height;
    buffer->opaque = dmabuf->opaque;
  }
  buffer->resource = resource;
  buffer->destroyed.notify = buffer_destroyed;
  wl_resource_add_destroy_listener(resource, &buffer->destroyed);
  return buffer;
}

static void buffer_free(struct buffer *buffer, bool release) {
  if (!buffer)
    return;
  if (buffer->waiter) {
    struct server *server = buffer->waiter;
    dmabuf_cancel_wait(server);
    if (server->shown)
      server->schedule(server->host);
  }
  if (buffer->holds > 0) {
    buffer->gone = true;
    buffer->release = release;
    return;
  }
  /* The last GPU read to finish may belong to an earlier attach of this
   * same wl_buffer. Remember any deferred release until only the protocol
   * resource and the final attach are left. */
  if (buffer->dmabuf) {
    struct dmabuf *d = buffer->dmabuf;
    d->release_pending |= release;
    release = d->refs == 2 && d->release_pending;
    if (release)
      d->release_pending = false;
  }
  if (release && buffer->resource)
    wl_buffer_send_release(buffer->resource);
  wl_list_remove(&buffer->destroyed.link);
#ifdef AW_SHM_REF
  if (buffer->shm)
    wl_shm_buffer_unref(buffer->shm);
#endif
  free(buffer->snapshot);
  dmabuf_unref(buffer->dmabuf);
  if (buffer->fence >= 0)
    close(buffer->fence);
  free(buffer);
}

void buffer_drop(struct buffer *buffer) {
  if (buffer && --buffer->holds == 0 && buffer->gone)
    buffer_free(buffer, buffer->release);
}

/* Surface state */

static void state_init(struct surface_state *state) {
  *state = (struct surface_state){
      .scale = 1, .view = NO_VIEW, .input_everywhere = true};
  wl_list_init(&state->callbacks);
  wl_list_init(&state->feedbacks);
  pixman_region32_init(&state->input);
}

static void state_finish(struct surface_state *state) {
  buffer_free(state->buffer, true);
  struct wl_resource *callback, *next;
  wl_resource_for_each_safe(callback, next, &state->callbacks)
      wl_resource_destroy(callback);
  feedbacks_discarded(&state->feedbacks);
  pixman_region32_fini(&state->input);
}

/* Moves everything that was set in from into to. */
static void state_merge(struct surface_state *to, struct surface_state *from) {
  /* What was not shown before this came never will be. */
  if (!wl_list_empty(&from->feedbacks) || from->attached)
    feedbacks_discarded(&to->feedbacks);
  wl_list_insert_list(to->feedbacks.prev, &from->feedbacks);
  wl_list_init(&from->feedbacks);
  if (from->attached) {
    const bool same = to->buffer && from->buffer &&
                      to->buffer->resource == from->buffer->resource;
    buffer_free(to->buffer, !same);
    to->buffer = from->buffer;
    to->attached = true;
    from->buffer = NULL;
    from->attached = false;
  }
  to->scale = from->scale;
  to->view = from->view;
  to->damage = rect_union(to->damage, from->damage);
  to->buffer_damage = rect_union(to->buffer_damage, from->buffer_damage);
  from->damage = from->buffer_damage = (struct rect){0};
  wl_list_insert_list(to->callbacks.prev, &from->callbacks);
  wl_list_init(&from->callbacks);
  if (from->input_set) {
    pixman_region32_fini(&to->input);
    to->input = from->input;
    pixman_region32_init(&from->input);
    to->input_everywhere = from->input_everywhere;
    to->input_set = true;
    from->input_set = false;
  }
}

/* The viewport's destination, else its source, else the buffer's. */
int surface_width(const struct surface *surface) {
  const struct surface_state *s = &surface->current;
  return !s->buffer             ? 0
         : s->view.to_width > 0 ? s->view.to_width
         : s->view.width > 0    ? wl_fixed_to_int(s->view.width)
                                : s->buffer->width / s->scale;
}

int surface_height(const struct surface *surface) {
  const struct surface_state *s = &surface->current;
  return !s->buffer              ? 0
         : s->view.to_height > 0 ? s->view.to_height
         : s->view.height > 0    ? wl_fixed_to_int(s->view.height)
                                 : s->buffer->height / s->scale;
}

bool surface_viewed(const struct surface *surface) {
  const struct surface_state *s = &surface->current;
  const struct view *v = &s->view;
  if (!s->buffer)
    return false;
  const bool whole =
      v->width < 0 ||
      (v->x == 0 && v->y == 0 &&
       (int64_t)v->width * s->scale == (int64_t)s->buffer->width * 256 &&
       (int64_t)v->height * s->scale == (int64_t)s->buffer->height * 256);
  const bool same_size =
      v->to_width < 0 ||
      ((int64_t)v->to_width * s->scale == s->buffer->width &&
       (int64_t)v->to_height * s->scale == s->buffer->height);
  return !whole || !same_size;
}

bool surface_takes_input(const struct surface *surface, double x, double y) {
  return surface->role != ROLE_CURSOR && x >= 0 && y >= 0 &&
         x < surface_width(surface) && y < surface_height(surface) &&
         (surface->current.input_everywhere ||
          pixman_region32_contains_point(&surface->current.input, (int)x,
                                         (int)y, NULL));
}

static bool is_sync(const struct surface *surface) {
  for (const struct subsurface *sub = surface->sub; sub && sub->parent;
       sub = sub->parent->sub)
    if (sub->sync)
      return true;
  return false;
}

static void apply(struct surface *surface, struct surface_state *state);

/* Stacking belongs to the parent's commit, even for a desynchronized child.
 * Keep the visible order intact until then. Multiple pending moves that end
 * where they started need no repaint. */
static bool apply_order(struct wl_list *current, struct wl_list *pending) {
  struct wl_list *after = current;
  struct subsurface *sub;
  bool changed = false;
  wl_list_for_each(sub, pending, next_link) {
    if (after->next != &sub->link) {
      wl_list_remove(&sub->link);
      wl_list_insert(after, &sub->link);
      changed = true;
    }
    after = &sub->link;
  }
  return changed;
}

static void apply_children(struct wl_list *children) {
  struct subsurface *sub;
  wl_list_for_each(sub, children, link) {
    if (sub->x != sub->next_x || sub->y != sub->next_y) {
      sub->x = sub->next_x;
      sub->y = sub->next_y;
      pointer_refocus(sub->surface->server);
      server_damage_all(sub->surface->server);
    }
    if (sub->has_cached) {
      sub->has_cached = false;
      apply(sub->surface, &sub->surface->cached);
    }
  }
}

/* Past the edge, and not all of it: measured on something else. A nested KWin
 * 6.3.6 turned or scaled in its own settings measures on itself, and the rest
 * of its picture would stay old. "Everything" is often sent as INT32_MAX, so
 * that alone says nothing. */
static bool lies(struct rect d, int width, int height) {
  return (d.x1 < 0 || d.y1 < 0 || d.x2 > width || d.y2 > height) &&
         !(d.x1 <= 0 && d.y1 <= 0 && d.x2 >= width && d.y2 >= height);
}

/* The client's numbers can make more of it than an int holds. */
static int within(double at, int most) {
  return at <= 0 ? 0 : at >= most ? most : (int)at;
}

/* What has to be drawn again, in surface coordinates. */
static struct rect damaged(struct surface *surface, int width, int height) {
  const struct surface_state *s = &surface->current;
  const struct view *v = &s->view;
  const struct rect whole = {0, 0, width, height}, b = s->buffer_damage;
  if (!s->buffer || (rect_empty(s->damage) && rect_empty(b)))
    return (struct rect){0};
  const bool viewed = surface_viewed(surface);
  /* Be conservative for this commit only. A panel animation can validly
   * extend past the buffer edge. It says nothing about subsequent commits,
   * especially on a long-lived nested compositor surface. */
  if (lies(s->damage, width, height) ||
      lies(b, s->buffer->width, s->buffer->height) ||
      (viewed && !rect_empty(s->damage)))
    return whole;
  /* The viewport's part of the buffer, over all of the surface */
  const bool part = viewed && v->width >= 0;
  const double x = part ? wl_fixed_to_double(v->x) * s->scale : 0,
               y = part ? wl_fixed_to_double(v->y) * s->scale : 0,
               across = width / (part ? wl_fixed_to_double(v->width) * s->scale
                                      : s->buffer->width),
               down = height / (part ? wl_fixed_to_double(v->height) * s->scale
                                     : s->buffer->height);
  const struct rect in = rect_intersect(
      b, (struct rect){0, 0, s->buffer->width, s->buffer->height});
  return rect_intersect(
      whole,
      rect_union(s->damage,
                 (struct rect){within(floor((in.x1 - x) * across), width),
                               within(floor((in.y1 - y) * down), height),
                               within(ceil((in.x2 - x) * across), width),
                               within(ceil((in.y2 - y) * down), height)}));
}

static void apply(struct surface *surface, struct surface_state *state) {
  struct server *server = surface->server;
  const int width = surface_width(surface), height = surface_height(surface);
  const int scale = surface->current.scale;
  const struct view view = surface->current.view;
  const bool input_changed = state->input_set;
  surface->current.damage = surface->current.buffer_damage = (struct rect){0};
  state_merge(&surface->current, state);
  if (surface->restack) {
    bool changed = apply_order(&surface->below, &surface->next_below);
    changed |= apply_order(&surface->above, &surface->next_above);
    surface->restack = false;
    if (changed) {
      pointer_refocus(server);
      server_damage_all(server);
    }
  }
  apply_children(&surface->below);
  apply_children(&surface->above);
  if (surface->xdg)
    xdg_surface_committed(surface->xdg);
  if (input_changed || surface_width(surface) != width ||
      surface_height(surface) != height || surface->current.scale != scale)
    pointer_refocus(server);
  if (surface->constraint)
    pointer_constraint_commit(surface);
  /* Also when nothing changed in it: the client waits for the answer, and a
   * nested KWin draws nothing more until it comes. */
  if (!wl_list_empty(&surface->current.feedbacks))
    server->wants_time = true;

  wl_list_insert_list(server->callbacks.prev, &surface->current.callbacks);
  wl_list_init(&surface->current.callbacks);
  if (surface_width(surface) != width || surface_height(surface) != height ||
      surface->current.scale != scale ||
      memcmp(&surface->current.view, &view, sizeof(view))) {
    server_damage_all(server);
  } else {
    const struct rect d = damaged(surface, width, height);
    int count = 0;
    const struct placed *placed =
        rect_empty(d) ? NULL : scene(server, &count, NULL);
    for (int i = 0; i < count; i++)
      if (placed[i].surface == surface)
        server_damage(
            server,
            (struct rect){placed[i].x + to_panel(d.x1, placed[i].scale),
                          placed[i].y + to_panel(d.y1, placed[i].scale),
                          placed[i].x + to_panel(d.x2, placed[i].scale),
                          placed[i].y + to_panel(d.y2, placed[i].scale)});
  }
  if (server->wants_time || !wl_list_empty(&server->callbacks))
    server_schedule_frame(server);
}

/* wl_surface */

static void surface_attach(struct wl_client *client,
                           struct wl_resource *resource,
                           struct wl_resource *buffer, int x, int y) {
  (void)client;
  (void)x;
  (void)y;
  struct surface *surface = wl_resource_get_user_data(resource);
  buffer_free(surface->pending.buffer, false);
  surface->pending.buffer = NULL;
  surface->pending.attached = true;
  if (buffer) /* which ends the client if it cannot be used */
    surface->pending.buffer = buffer_create(buffer);
}

static void surface_damage(struct wl_client *client,
                           struct wl_resource *resource, int x, int y, int w,
                           int h) {
  (void)client;
  struct surface *surface = wl_resource_get_user_data(resource);
  surface->pending.damage =
      rect_union(surface->pending.damage, rect_from_size(x, y, w, h));
}

static void surface_damage_buffer(struct wl_client *client,
                                  struct wl_resource *resource, int x, int y,
                                  int w, int h) {
  (void)client;
  struct surface *surface = wl_resource_get_user_data(resource);
  surface->pending.buffer_damage =
      rect_union(surface->pending.buffer_damage, rect_from_size(x, y, w, h));
}

static void surface_frame(struct wl_client *client,
                          struct wl_resource *resource, uint32_t id) {
  struct surface *surface = wl_resource_get_user_data(resource);
  struct wl_resource *callback =
      wl_resource_create(client, &wl_callback_interface, 1, id);
  if (!callback) {
    wl_resource_post_no_memory(resource);
    return;
  }
  wl_resource_set_implementation(callback, NULL, NULL, unlink_resource);
  wl_list_insert(surface->pending.callbacks.prev,
                 wl_resource_get_link(callback));
}

static void surface_opaque(struct wl_client *client,
                           struct wl_resource *resource,
                           struct wl_resource *region) {
  /* Only a hint, and the pixel format already says it. */
  (void)client;
  (void)resource;
  (void)region;
}

static void surface_input(struct wl_client *client,
                          struct wl_resource *resource,
                          struct wl_resource *region) {
  (void)client;
  struct surface *surface = wl_resource_get_user_data(resource);
  surface->pending.input_set = true;
  surface->pending.input_everywhere = !region;
  if (region && !pixman_region32_copy(&surface->pending.input,
                                      wl_resource_get_user_data(region)))
    wl_resource_post_no_memory(resource);
}

static void surface_commit(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  struct surface *surface = wl_resource_get_user_data(resource);
  const struct buffer *buffer =
      surface->pending.attached ? surface->pending.buffer
      : surface->sub && surface->sub->has_cached && surface->cached.attached
          ? surface->cached.buffer
          : surface->current.buffer;
  if (!viewport_check(surface, buffer))
    return;
  if (surface->constraint)
    pointer_constraint_cache(surface);
  if (is_sync(surface)) {
    state_merge(&surface->cached, &surface->pending);
    surface->sub->has_cached = true;
    return;
  }
  if (surface->sub && surface->sub->has_cached) {
    surface->sub->has_cached = false;
    state_merge(&surface->cached, &surface->pending);
    apply(surface, &surface->cached);
    return;
  }
  apply(surface, &surface->pending);
}

static void surface_transform(struct wl_client *client,
                              struct wl_resource *resource, int transform) {
  /* shortcut: turned buffers are shown unturned, add it when a client really
   * uses them */
  (void)client;
  (void)resource;
  (void)transform;
}

static void surface_scale(struct wl_client *client,
                          struct wl_resource *resource, int scale) {
  (void)client;
  struct surface *surface = wl_resource_get_user_data(resource);
  if (scale < 1)
    wl_resource_post_error(resource, WL_SURFACE_ERROR_INVALID_SCALE, "scale %d",
                           scale);
  else
    surface->pending.scale = scale;
}

static void surface_offset(struct wl_client *client,
                           struct wl_resource *resource, int x, int y) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
}

static const struct wl_surface_interface surface_impl = {
    .destroy = destroy_resource,
    .attach = surface_attach,
    .damage = surface_damage,
    .frame = surface_frame,
    .set_opaque_region = surface_opaque,
    .set_input_region = surface_input,
    .commit = surface_commit,
    .set_buffer_transform = surface_transform,
    .set_buffer_scale = surface_scale,
    .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};

static void surface_free(struct wl_resource *resource) {
  struct surface *surface = wl_resource_get_user_data(resource);
  wl_signal_emit_mutable(&surface->destroyed, surface);
  if (surface->viewport)
    wl_resource_set_user_data(surface->viewport, NULL);
  if (surface->fractional)
    wl_resource_set_user_data(surface->fractional, NULL);
  if (surface->constraint)
    pointer_constraint_detach(surface);
  if (surface->xdg)
    xdg_surface_gone(surface->xdg);
  if (surface->sub) {
    surface->sub->surface = NULL;
    if (surface->sub->parent)
      server_damage_all(surface->server);
    wl_list_remove(&surface->sub->link);
    wl_list_init(&surface->sub->link);
    wl_list_remove(&surface->sub->next_link);
    wl_list_init(&surface->sub->next_link);
    pointer_refocus(surface->server);
  }
  state_finish(&surface->pending);
  state_finish(&surface->cached);
  state_finish(&surface->current);
  free(surface);
}

/* wl_subsurface */

static void sub_position(struct wl_client *client, struct wl_resource *resource,
                         int x, int y) {
  (void)client;
  struct subsurface *sub = wl_resource_get_user_data(resource);
  sub->next_x = x;
  sub->next_y = y;
}

static void sub_restack(struct wl_resource *resource, struct wl_resource *other,
                        bool above) {
  struct subsurface *sub = wl_resource_get_user_data(resource);
  struct surface *sibling = wl_resource_get_user_data(other);
  if (!sub->surface || !sub->parent)
    return;
  struct wl_list *place;
  if (sibling == sub->parent) {
    place = above ? &sub->parent->next_above : sub->parent->next_below.prev;
  } else if (sibling->sub && sibling->sub != sub &&
             sibling->sub->parent == sub->parent) {
    place = above ? &sibling->sub->next_link : sibling->sub->next_link.prev;
  } else {
    wl_resource_post_error(resource, WL_SUBSURFACE_ERROR_BAD_SURFACE,
                           "not a sibling or the parent");
    return;
  }
  if (place == &sub->next_link || place == sub->next_link.prev)
    return;
  wl_list_remove(&sub->next_link);
  wl_list_insert(place, &sub->next_link);
  sub->parent->restack = true;
}

static void sub_above(struct wl_client *client, struct wl_resource *resource,
                      struct wl_resource *sibling) {
  (void)client;
  sub_restack(resource, sibling, true);
}

static void sub_below(struct wl_client *client, struct wl_resource *resource,
                      struct wl_resource *sibling) {
  (void)client;
  sub_restack(resource, sibling, false);
}

static void sub_set_sync(struct wl_client *client,
                         struct wl_resource *resource) {
  (void)client;
  ((struct subsurface *)wl_resource_get_user_data(resource))->sync = true;
}

static void sub_set_desync(struct wl_client *client,
                           struct wl_resource *resource) {
  (void)client;
  struct subsurface *sub = wl_resource_get_user_data(resource);
  sub->sync = false;
  if (sub->surface && sub->has_cached && !is_sync(sub->surface)) {
    sub->has_cached = false;
    apply(sub->surface, &sub->surface->cached);
  }
}

static const struct wl_subsurface_interface subsurface_impl = {
    .destroy = destroy_resource,
    .set_position = sub_position,
    .place_above = sub_above,
    .place_below = sub_below,
    .set_sync = sub_set_sync,
    .set_desync = sub_set_desync,
};

static void sub_free(struct wl_resource *resource) {
  struct subsurface *sub = wl_resource_get_user_data(resource);
  if (sub->surface) {
    sub->surface->sub = NULL;
    server_damage_all(sub->surface->server);
  }
  wl_list_remove(&sub->link);
  wl_list_remove(&sub->next_link);
  wl_list_remove(&sub->parent_destroyed.link);
  if (sub->surface)
    pointer_refocus(sub->surface->server);
  free(sub);
}

static void sub_parent_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct subsurface *sub = wl_container_of(listener, sub, parent_destroyed);
  sub->parent = NULL;
  wl_list_remove(&sub->link);
  wl_list_init(&sub->link);
  wl_list_remove(&sub->next_link);
  wl_list_init(&sub->next_link);
  wl_list_remove(&sub->parent_destroyed.link);
  wl_list_init(&sub->parent_destroyed.link);
}

static void subcompositor_get(struct wl_client *client,
                              struct wl_resource *resource, uint32_t id,
                              struct wl_resource *surface_resource,
                              struct wl_resource *parent_resource) {
  struct surface *surface = wl_resource_get_user_data(surface_resource);
  struct surface *parent = wl_resource_get_user_data(parent_resource);
  if (surface->sub ||
      (surface->role != ROLE_NONE && surface->role != ROLE_SUBSURFACE)) {
    wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_SURFACE,
                           "the surface has a role");
    return;
  }
  /* Drawing walks down the children, so they must not form a loop or go on
   * forever. */
  int depth = 0;
  for (const struct surface *up = parent; up;
       up = up->sub ? up->sub->parent : NULL) {
    /* What is already in this one counts too, or two trees could be joined
     * into one that is too deep. */
    if (up == surface || ++depth + surface->height > MAX_DEPTH) {
      wl_resource_post_error(resource, WL_SUBCOMPOSITOR_ERROR_BAD_PARENT,
                             "bad parent");
      return;
    }
  }
  struct subsurface *sub = calloc(1, sizeof(*sub));
  struct wl_resource *created =
      sub ? wl_resource_create(client, &wl_subsurface_interface, 1, id) : NULL;
  if (!created) {
    free(sub);
    wl_resource_post_no_memory(resource);
    return;
  }
  surface->role = ROLE_SUBSURFACE;
  surface->sub = sub;
  sub->surface = surface;
  sub->parent = parent;
  sub->sync = true;
  int height = surface->height;
  for (struct surface *up = parent; up; up = up->sub ? up->sub->parent : NULL)
    if (up->height < ++height)
      up->height = height;
  sub->parent_destroyed.notify = sub_parent_gone;
  wl_signal_add(&parent->destroyed, &sub->parent_destroyed);
  wl_list_insert(parent->above.prev, &sub->link);
  wl_list_insert(parent->next_above.prev, &sub->next_link);
  wl_resource_set_implementation(created, &subsurface_impl, sub, sub_free);
}

static const struct wl_subcompositor_interface subcompositor_impl = {
    .destroy = destroy_resource, .get_subsurface = subcompositor_get};

/* wl_compositor */

static void create_surface(struct wl_client *client,
                           struct wl_resource *resource, uint32_t id) {
  struct surface *surface = calloc(1, sizeof(*surface));
  struct wl_resource *created =
      surface ? wl_resource_create(client, &wl_surface_interface,
                                   wl_resource_get_version(resource), id)
              : NULL;
  if (!created) {
    free(surface);
    wl_resource_post_no_memory(resource);
    return;
  }
  surface->server = wl_resource_get_user_data(resource);
  surface->resource = created;
  state_init(&surface->pending);
  state_init(&surface->cached);
  state_init(&surface->current);
  wl_list_init(&surface->above);
  wl_list_init(&surface->below);
  wl_list_init(&surface->next_above);
  wl_list_init(&surface->next_below);
  wl_signal_init(&surface->destroyed);
  wl_resource_set_implementation(created, &surface_impl, surface, surface_free);
}

static void create_region(struct wl_client *client,
                          struct wl_resource *resource, uint32_t id) {
  pixman_region32_t *region = calloc(1, sizeof(*region));
  struct wl_resource *created =
      region ? wl_resource_create(client, &wl_region_interface, 1, id) : NULL;
  if (!created) {
    free(region);
    wl_resource_post_no_memory(resource);
    return;
  }
  pixman_region32_init(region);
  wl_resource_set_implementation(created, &region_impl, region, region_free);
}

static const struct wl_compositor_interface compositor_impl = {
    .create_surface = create_surface, .create_region = create_region};

static void compositor_bind(struct wl_client *client, void *data,
                            uint32_t version, uint32_t id) {
  struct wl_resource *resource =
      wl_resource_create(client, &wl_compositor_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &compositor_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

static void subcompositor_bind(struct wl_client *client, void *data,
                               uint32_t version, uint32_t id) {
  struct wl_resource *resource =
      wl_resource_create(client, &wl_subcompositor_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &subcompositor_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void compositor_init(struct server *server) {
  /* 5: from 6 on, surfaces expect to be told a preferred scale. */
  wl_global_create(server->display, &wl_compositor_interface, 5, server,
                   compositor_bind);
  wl_global_create(server->display, &wl_subcompositor_interface, 1, server,
                   subcompositor_bind);
}

/* The scene */

static void place(struct surface *surface, int x, int y, int scale) {
  struct subsurface *sub;
  if (!surface->current.buffer)
    return; /* and nothing on top of it either */
  wl_list_for_each(sub, &surface->below, link)
      place(sub->surface, x + to_panel(sub->x, scale),
            y + to_panel(sub->y, scale), scale);
  struct placed *placed =
      wl_array_add(&surface->server->placed, sizeof(*placed));
  if (placed)
    *placed = (struct placed){surface, x, y, scale};
  wl_list_for_each(sub, &surface->above, link)
      place(sub->surface, x + to_panel(sub->x, scale),
            y + to_panel(sub->y, scale), scale);
}

const struct placed *scene(struct server *server, int *count, int *windows) {
  server->placed.size = 0;
  struct xdg_surface *xdg;
  int x, y;
  wl_list_for_each(xdg, &server->toplevels, link) {
    xdg_surface_place(xdg, &x, &y);
    place(xdg->surface, x, y, xdg_surface_scale(xdg));
  }
  wl_list_for_each(xdg, &server->popups, link) {
    xdg_surface_place(xdg, &x, &y);
    place(xdg->surface, x, y, xdg_surface_scale(xdg));
  }
  if (windows)
    *windows = (int)(server->placed.size / sizeof(struct placed));
  const struct pointer *pointer = &server->pointer;
  /* At its own scale, not the window's: one of its pixels for one of the
   * panel's. A nested KWin or wlroots draws it for its own scale already. */
  if (pointer->visible && pointer->cursor) {
    const int scale = cursor_scale(pointer->cursor);
    place(pointer->cursor, (int)pointer->x - to_panel(pointer->hot_x, scale),
          (int)pointer->y - to_panel(pointer->hot_y, scale), scale);
  }
  const struct tablet_cursor *cursor;
  wl_list_for_each(cursor, &server->tablet_cursors, link) {
    const int scale = cursor_scale(cursor->surface);
    place(cursor->surface, cursor->x - to_panel(cursor->hot_x, scale),
          cursor->y - to_panel(cursor->hot_y, scale), scale);
  }
  *count = (int)(server->placed.size / sizeof(struct placed));
  return server->placed.data;
}

void scene_submitted(struct server *server) {
  int count;
  const struct placed *placed = scene(server, &count, NULL);
  for (int i = 0; i < count; i++) {
    struct wl_list *feedbacks = &placed[i].surface->current.feedbacks;
    wl_list_insert_list(server->submitted_feedbacks.prev, feedbacks);
    wl_list_init(feedbacks);
  }
}

const struct placed *placed_at(struct server *server, double x, double y) {
  int count, all;
  const struct placed *placed = scene(server, &all, &count);
  while (count > 0 && !surface_takes_input(
                          placed[count - 1].surface,
                          (x - placed[count - 1].x) / placed[count - 1].scale,
                          (y - placed[count - 1].y) / placed[count - 1].scale))
    count--;
  return count > 0 ? &placed[count - 1] : NULL;
}
