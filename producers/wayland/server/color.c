/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Android path carries one SDR encoding. A surface with no description
 * already uses that encoding. Accept only descriptions for which copying the
 * encoded pixels is correct, including the default nested KWin output. */
#include "internal.h"

#include <color-management-v1-server-protocol.h>
#include <stdlib.h>
#include <string.h>

/* sRGB reference display, D65. xy is in millionths, minimum luminance in
 * 1/10000 cd/m², maximum and reference white in cd/m². */
#define SDR_XY 640000, 330000, 300000, 600000, 150000, 60000, 312700, 329000
enum { SDR_MIN = 2000, SDR_MAX = 80, SDR_ID = 1 };

static struct wl_resource *create(struct wl_client *client, uint32_t id,
                                  const struct wl_interface *interface,
                                  const void *impl, void *data,
                                  wl_resource_destroy_func_t cleanup) {
  struct wl_resource *resource = wl_resource_create(client, interface, 1, id);
  if (resource)
    wl_resource_set_implementation(resource, impl, data, cleanup);
  else
    wl_client_post_no_memory(client);
  return resource;
}

/* Output and preferred descriptions carry information. Client-created
 * descriptions are immutable too, but v1 disallows querying their contents. */
enum origin { FAILED, CLIENT, DISPLAY };

static enum origin origin(struct wl_resource *image) {
  return (enum origin)(uintptr_t)wl_resource_get_user_data(image);
}

static void information(struct wl_client *client, struct wl_resource *image,
                        uint32_t id) {
  if (origin(image) != DISPLAY) {
    wl_resource_post_error(image,
                           origin(image) == FAILED
                               ? WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY
                               : WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION,
                           "no information for this image description");
    return;
  }
  struct wl_resource *info = create(
      client, id, &wp_image_description_info_v1_interface, NULL, NULL, NULL);
  if (!info)
    return;
  wp_image_description_info_v1_send_primaries(info, SDR_XY);
  wp_image_description_info_v1_send_primaries_named(
      info, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
  wp_image_description_info_v1_send_tf_named(
      info, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
  wp_image_description_info_v1_send_luminances(info, SDR_MIN, SDR_MAX, SDR_MAX);
  wp_image_description_info_v1_send_target_primaries(info, SDR_XY);
  wp_image_description_info_v1_send_target_luminance(info, SDR_MIN, SDR_MAX);
  wp_image_description_info_v1_send_done(info);
  wl_resource_destroy(info);
}

static const struct wp_image_description_v1_interface image_impl = {
    .destroy = destroy_resource, .get_information = information};

static void describe(struct wl_client *client, uint32_t id, enum origin source,
                     uint32_t identity) {
  struct wl_resource *image =
      create(client, id, &wp_image_description_v1_interface, &image_impl,
             (void *)(uintptr_t)source, NULL);
  if (!image)
    return;
  if (source == FAILED)
    wp_image_description_v1_send_failed(
        image, WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED,
        "only the sRGB reference display is supported");
  else
    wp_image_description_v1_send_ready(image, identity);
}

static void output_description(struct wl_client *client,
                               struct wl_resource *output, uint32_t id) {
  (void)output;
  describe(client, id, DISPLAY, SDR_ID);
}

static const struct wp_color_management_output_v1_interface output_impl = {
    .destroy = destroy_resource, .get_image_description = output_description};

static void get_output(struct wl_client *client, struct wl_resource *manager,
                       uint32_t id, struct wl_resource *output) {
  (void)manager;
  (void)output; /* The single output global outlives wl_output.release. */
  create(client, id, &wp_color_management_output_v1_interface, &output_impl,
         NULL, NULL);
}

/* Feedback objects can coexist with each other and with a color surface.
 * Destroying the wl_surface makes all of them inert, in either teardown order.
 */
struct binding {
  struct surface *surface;
  struct wl_listener gone;
  bool owner;
};

static void surface_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct binding *b = wl_container_of(listener, b, gone);
  wl_list_remove(&b->gone.link);
  b->surface = NULL;
}

static void detach(struct wl_resource *resource) {
  struct binding *b = wl_resource_get_user_data(resource);
  if (b->surface) {
    if (b->owner)
      b->surface->color_managed = false;
    wl_list_remove(&b->gone.link);
  }
  free(b);
}

static bool live(struct wl_resource *resource) {
  const struct binding *b = wl_resource_get_user_data(resource);
  if (b->surface)
    return true;
  wl_resource_post_error(
      resource,
      b->owner ? WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT
               : WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT,
      "wl_surface was destroyed");
  return false;
}

static void set_image(struct wl_client *client, struct wl_resource *resource,
                      struct wl_resource *image, uint32_t intent) {
  (void)client;
  if (!live(resource))
    return;
  if (origin(image) == FAILED)
    wl_resource_post_error(
        resource, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION,
        "image description is not ready");
  else if (intent != WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL)
    wl_resource_post_error(resource,
                           WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT,
                           "unsupported rendering intent");
  /* All ready descriptions and the unset state have the very same encoding.
   * No pending transform or link to the client's image needs to survive. */
}

static void unset_image(struct wl_client *client,
                        struct wl_resource *resource) {
  (void)client;
  live(resource);
}

static void preferred(struct wl_client *client, struct wl_resource *resource,
                      uint32_t id) {
  if (live(resource))
    describe(client, id, DISPLAY, SDR_ID);
}

static const struct wp_color_management_surface_v1_interface surface_impl = {
    .destroy = destroy_resource,
    .set_image_description = set_image,
    .unset_image_description = unset_image};
static const struct wp_color_management_surface_feedback_v1_interface
    feedback_impl = {.destroy = destroy_resource,
                     .get_preferred = preferred,
                     .get_preferred_parametric = preferred};

static void bind_surface(struct wl_client *client, struct wl_resource *manager,
                         uint32_t id, struct wl_resource *target, bool owner) {
  struct surface *surface = wl_resource_get_user_data(target);
  if (owner && surface->color_managed) {
    wl_resource_post_error(manager, WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS,
                           "wl_surface already has a color surface");
    return;
  }
  struct binding *b = calloc(1, sizeof(*b));
  if (!b) {
    wl_resource_post_no_memory(manager);
    return;
  }
  struct wl_resource *resource =
      owner ? create(client, id, &wp_color_management_surface_v1_interface,
                     &surface_impl, b, detach)
            : create(client, id,
                     &wp_color_management_surface_feedback_v1_interface,
                     &feedback_impl, b, detach);
  if (!resource) {
    free(b);
    return;
  }
  b->surface = surface;
  b->owner = owner;
  b->gone.notify = surface_gone;
  wl_signal_add(&surface->destroyed, &b->gone);
  if (owner)
    surface->color_managed = true;
  else
    wp_color_management_surface_feedback_v1_send_preferred_changed(resource,
                                                                   SDR_ID);
}

static void get_surface(struct wl_client *client, struct wl_resource *manager,
                        uint32_t id, struct wl_resource *surface) {
  bind_surface(client, manager, id, surface, true);
}

static void get_feedback(struct wl_client *client, struct wl_resource *manager,
                         uint32_t id, struct wl_resource *surface) {
  bind_surface(client, manager, id, surface, false);
}

struct params {
  bool tf, primaries, unsupported, luminances, cll_set, fall_set;
  uint32_t min, max, cll, fall;
};

static bool set_once(struct wl_resource *resource, bool *set) {
  if (*set) {
    wl_resource_post_error(
        resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET,
        "parameter already set");
    return false;
  }
  *set = true;
  return true;
}

static void set_tf(struct wl_client *client, struct wl_resource *resource,
                   uint32_t tf) {
  (void)client;
  struct params *p = wl_resource_get_user_data(resource);
  if (set_once(resource, &p->tf) &&
      tf != WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22)
    wl_resource_post_error(
        resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF,
        "unsupported transfer function");
}

static void set_named(struct wl_client *client, struct wl_resource *resource,
                      uint32_t primaries) {
  (void)client;
  struct params *p = wl_resource_get_user_data(resource);
  if (set_once(resource, &p->primaries) &&
      primaries != WP_COLOR_MANAGER_V1_PRIMARIES_SRGB)
    wl_resource_post_error(
        resource,
        WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED,
        "unsupported named primaries");
}

static void set_xy(struct wl_client *client, struct wl_resource *resource,
                   int32_t rx, int32_t ry, int32_t gx, int32_t gy, int32_t bx,
                   int32_t by, int32_t wx, int32_t wy) {
  (void)client;
  struct params *p = wl_resource_get_user_data(resource);
  const int32_t xy[] = {rx, ry, gx, gy, bx, by, wx, wy};
  const int32_t srgb[] = {SDR_XY};
  if (set_once(resource, &p->primaries) && memcmp(xy, srgb, sizeof(xy)))
    p->unsupported = true;
}

static void invalid_luminance(struct wl_resource *resource) {
  wl_resource_post_error(
      resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE,
      "invalid luminance range");
}

static void set_luminances(struct wl_client *client,
                           struct wl_resource *resource, uint32_t min,
                           uint32_t max, uint32_t white) {
  (void)client;
  struct params *p = wl_resource_get_user_data(resource);
  if (!set_once(resource, &p->luminances))
    return;
  if (min >= (uint64_t)max * 10000 || min >= (uint64_t)white * 10000) {
    invalid_luminance(resource);
    return;
  }
  p->min = min;
  p->max = max;
  if (min != SDR_MIN || max != SDR_MAX || white != SDR_MAX)
    p->unsupported = true;
}

static void set_cll(struct wl_client *client, struct wl_resource *resource,
                    uint32_t cll) {
  (void)client;
  struct params *p = wl_resource_get_user_data(resource);
  if (set_once(resource, &p->cll_set))
    p->cll = cll;
}

static void set_fall(struct wl_client *client, struct wl_resource *resource,
                     uint32_t fall) {
  (void)client;
  struct params *p = wl_resource_get_user_data(resource);
  if (set_once(resource, &p->fall_set))
    p->fall = fall;
}

static void create_image(struct wl_client *client, struct wl_resource *resource,
                         uint32_t id) {
  const struct params *p = wl_resource_get_user_data(resource);
  if (!p->tf || !p->primaries) {
    wl_resource_post_error(
        resource, WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET,
        "missing transfer function or primaries");
    return;
  }
  /* Version 1 also bounds content light levels by mastering luminance,
   * which defaults to the primary range. Check even unsupported profiles. */
  if ((p->cll_set && ((uint64_t)p->cll * 10000 <= p->min || p->cll > p->max)) ||
      (p->fall_set &&
       ((uint64_t)p->fall * 10000 <= p->min || p->fall > p->max)) ||
      (p->fall_set && p->cll_set && p->fall > p->cll)) {
    invalid_luminance(resource);
    return;
  }
  if (p->unsupported) {
    describe(client, id, FAILED, 0);
  } else {
    /* Distinct optional metadata needs distinct identities. Zero means unset
     * and each value fits in [0, SDR_MAX] for every accepted description. */
    describe(client, id, CLIENT, SDR_ID + p->cll + (SDR_MAX + 1) * p->fall);
  }
  wl_resource_destroy(resource);
}

static void unsupported_param(struct wl_resource *resource) {
  wl_resource_post_error(
      resource,
      WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE,
      "unsupported color parameter");
}

static void set_power(struct wl_client *client, struct wl_resource *resource,
                      uint32_t exponent) {
  (void)client;
  (void)exponent;
  unsupported_param(resource);
}

static void set_mastering(struct wl_client *client,
                          struct wl_resource *resource, int32_t rx, int32_t ry,
                          int32_t gx, int32_t gy, int32_t bx, int32_t by,
                          int32_t wx, int32_t wy) {
  (void)client;
  (void)rx;
  (void)ry;
  (void)gx;
  (void)gy;
  (void)bx;
  (void)by;
  (void)wx;
  (void)wy;
  unsupported_param(resource);
}

static void set_mastering_luminance(struct wl_client *client,
                                    struct wl_resource *resource, uint32_t min,
                                    uint32_t max) {
  (void)client;
  (void)min;
  (void)max;
  unsupported_param(resource);
}

static const struct wp_image_description_creator_params_v1_interface
    params_impl = {
        .create = create_image,
        .set_tf_named = set_tf,
        .set_tf_power = set_power,
        .set_primaries_named = set_named,
        .set_primaries = set_xy,
        .set_luminances = set_luminances,
        .set_mastering_display_primaries = set_mastering,
        .set_mastering_luminance = set_mastering_luminance,
        .set_max_cll = set_cll,
        .set_max_fall = set_fall,
};

static void free_params(struct wl_resource *resource) {
  free(wl_resource_get_user_data(resource));
}

static void create_params(struct wl_client *client, struct wl_resource *manager,
                          uint32_t id) {
  struct params *p = calloc(1, sizeof(*p));
  if (!p) {
    wl_resource_post_no_memory(manager);
    return;
  }
  p->min = SDR_MIN;
  p->max = SDR_MAX;
  if (!create(client, id, &wp_image_description_creator_params_v1_interface,
              &params_impl, p, free_params))
    free(p);
}

static void unsupported(struct wl_client *client, struct wl_resource *manager,
                        uint32_t id) {
  (void)client;
  (void)id;
  wl_resource_post_error(
      manager, WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE,
      "only parametric SDR image descriptions are supported");
}

static const struct wp_color_manager_v1_interface manager_impl = {
    .destroy = destroy_resource,
    .get_output = get_output,
    .get_surface = get_surface,
    .get_surface_feedback = get_feedback,
    .create_icc_creator = unsupported,
    .create_parametric_creator = create_params,
    .create_windows_scrgb = unsupported,
};

static void bind_manager(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  (void)data;
  (void)version;
  struct wl_resource *manager = create(
      client, id, &wp_color_manager_v1_interface, &manager_impl, NULL, NULL);
  if (!manager)
    return;
  wp_color_manager_v1_send_supported_intent(
      manager, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
  wp_color_manager_v1_send_supported_feature(
      manager, WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC);
  wp_color_manager_v1_send_supported_feature(
      manager, WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES);
  wp_color_manager_v1_send_supported_feature(
      manager, WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES);
  wp_color_manager_v1_send_supported_tf_named(
      manager, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22);
  wp_color_manager_v1_send_supported_primaries_named(
      manager, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
  wp_color_manager_v1_send_done(manager);
}

bool color_init(struct server *server) {
  return wl_global_create(server->display, &wp_color_manager_v1_interface, 1,
                          NULL, bind_manager) != NULL;
}
