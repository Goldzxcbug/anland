/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Exercise the v1 wire protocol with a separate client for each fatal error. */
#include "color-management-v1-client-protocol.h"
#include "test.h"
#include <string.h>

#define SRGB_XY 640000, 330000, 300000, 600000, 150000, 60000, 312700, 329000
#define GAMMA22 WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_GAMMA22
#define PERCEPTUAL WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL

struct client {
  struct wl_display *display;
  struct wl_compositor *compositor;
  struct wl_output *output;
  struct wp_color_manager_v1 *manager;
};

static void bind_global(void *data, struct wl_registry *registry, uint32_t name,
                        const char *iface, uint32_t version) {
  struct client *c = data;
  if (!strcmp(iface, wp_color_manager_v1_interface.name)) {
    CHECK(version == 1 && !c->manager);
    c->manager =
        wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1);
  } else if (!strcmp(iface, wl_compositor_interface.name)) {
    c->compositor =
        wl_registry_bind(registry, name, &wl_compositor_interface, 1);
  } else if (!strcmp(iface, wl_output_interface.name)) {
    CHECK(version >= 3);
    c->output = wl_registry_bind(registry, name, &wl_output_interface, 3);
  }
}

static struct client connect_client(const char *socket) {
  struct client c = {.display = wl_display_connect(socket)};
  CHECK(c.display);
  struct wl_registry *registry = wl_display_get_registry(c.display);
  static const struct wl_registry_listener listener = {.global = bind_global};
  CHECK(!wl_registry_add_listener(registry, &listener, &c));
  CHECK(wl_display_roundtrip(c.display) >= 0 && c.manager && c.compositor &&
        c.output);
  wl_registry_destroy(registry);
  return c;
}

/* Both event sequences consist exclusively of integer fields, each delivered
 * once in unspecified order, followed by exactly one done. */
struct field {
  const char *name;
  uint32_t values[8];
};
static const struct field capabilities[] = {
    {"supported_intent", {PERCEPTUAL}},
    {"supported_feature", {WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC}},
    {"supported_feature", {WP_COLOR_MANAGER_V1_FEATURE_SET_PRIMARIES}},
    {"supported_feature", {WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES}},
    {"supported_primaries_named", {WP_COLOR_MANAGER_V1_PRIMARIES_SRGB}},
    {"supported_tf_named", {GAMMA22}},
    {NULL, {0}}};
static const struct field sdr[] = {
    {"primaries", {SRGB_XY}},
    {"primaries_named", {WP_COLOR_MANAGER_V1_PRIMARIES_SRGB}},
    {"tf_named", {GAMMA22}},
    {"luminances", {2000, 80, 80}},
    {"target_primaries", {SRGB_XY}},
    {"target_luminance", {2000, 80}},
    {NULL, {0}}};

static int field_event(const void *data, void *proxy, uint32_t opcode,
                       const struct wl_message *msg, union wl_argument *args) {
  (void)opcode;
  const struct field *fields = data;
  unsigned *seen = wl_proxy_get_user_data(proxy);
  unsigned i = 0;
  for (; fields[i].name; ++i) {
    if (strcmp(fields[i].name, msg->name) || fields[i].values[0] != args[0].u)
      continue;
    CHECK(!(*seen & (1u << i)));
    for (unsigned j = 0; msg->signature[j]; ++j)
      CHECK(j < 8 && args[j].u == fields[i].values[j]);
    *seen |= 1u << i;
    return 0;
  }
  CHECK(!strcmp(msg->name, "done") && *seen == (1u << i) - 1);
  *seen = UINT32_MAX;
  return 0;
}

static void check_info(struct client *c,
                       struct wp_image_description_v1 *image) {
  struct wp_image_description_info_v1 *info =
      wp_image_description_v1_get_information(image);
  unsigned seen = 0;
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)info, field_event, sdr,
                                 &seen));
  wp_image_description_v1_destroy(image);
  CHECK(wl_display_roundtrip(c->display) >= 0 && seen == UINT32_MAX);
  wp_image_description_info_v1_destroy(info);
}

static void preferred(void *data,
                      struct wp_color_management_surface_feedback_v1 *feedback,
                      uint32_t identity) {
  (void)feedback;
  CHECK(identity && !*(uint32_t *)data);
  *(uint32_t *)data = identity;
}

struct image_result {
  bool received;
  uint32_t identity;
};

static void ready(void *data, struct wp_image_description_v1 *image,
                  uint32_t identity) {
  (void)image;
  struct image_result *result = data;
  CHECK(identity && !result->received);
  result->received = true;
  result->identity = identity;
}

static void failed(void *data, struct wp_image_description_v1 *image,
                   uint32_t cause, const char *message) {
  (void)image;
  struct image_result *result = data;
  CHECK(cause == WP_IMAGE_DESCRIPTION_V1_CAUSE_UNSUPPORTED && message[0]);
  CHECK(!result->received);
  result->received = true;
}

/* Zero denotes a failed description. All ready identities are nonzero. */
static uint32_t read_description(struct client *c,
                                 struct wp_image_description_v1 *image,
                                 bool query) {
  static const struct wp_image_description_v1_listener events = {
      .ready = ready, .failed = failed};
  struct image_result result = {0};
  CHECK(!wp_image_description_v1_add_listener(image, &events, &result));
  CHECK(wl_display_roundtrip(c->display) >= 0 && result.received);
  if (query)
    check_info(c, image);
  else
    wp_image_description_v1_destroy(image);
  return result.identity;
}

static struct wp_image_description_creator_params_v1 *named(struct client *c) {
  struct wp_image_description_creator_params_v1 *p =
      wp_color_manager_v1_create_parametric_creator(c->manager);
  wp_image_description_creator_params_v1_set_primaries_named(
      p, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
  wp_image_description_creator_params_v1_set_tf_named(p, GAMMA22);
  return p;
}

static void check_sdr(struct client *c) {
  unsigned seen = 0;
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)c->manager, field_event,
                                 capabilities, &seen));
  CHECK(wl_display_roundtrip(c->display) >= 0 && seen == UINT32_MAX);
  struct wl_surface *surface = wl_compositor_create_surface(c->compositor);
  struct wp_color_management_surface_v1 *color =
      wp_color_manager_v1_get_surface(c->manager, surface);
  struct wp_color_management_surface_feedback_v1 *feedback =
      wp_color_manager_v1_get_surface_feedback(c->manager, surface);
  static const struct wp_color_management_surface_feedback_v1_listener events =
      {.preferred_changed = preferred};
  uint32_t id = 0;
  CHECK(!wp_color_management_surface_feedback_v1_add_listener(feedback, &events,
                                                              &id));
  CHECK(wl_display_roundtrip(c->display) >= 0 && id);

  /* KWin 6.6.7 requests information and destroys the image without waiting for
   * ready. Its layer also sets and destroys a new description before commit. */
  check_info(c,
             wp_color_management_surface_feedback_v1_get_preferred_parametric(
                 feedback));
  struct wp_image_description_creator_params_v1 *p = named(c);
  wp_image_description_creator_params_v1_set_luminances(p, 2000, 80, 80);
  struct wp_image_description_v1 *image =
      wp_image_description_creator_params_v1_create(p);
  wp_color_management_surface_v1_set_image_description(color, image,
                                                       PERCEPTUAL);
  wp_image_description_v1_destroy(image);
  wl_surface_commit(surface);
  CHECK(wl_display_roundtrip(c->display) >= 0);
  wp_color_management_surface_v1_unset_image_description(color);
  wl_surface_commit(surface);

  struct wp_color_management_surface_feedback_v1 *second =
      wp_color_manager_v1_get_surface_feedback(c->manager, surface);
  image = wp_color_management_surface_feedback_v1_get_preferred(second);
  wp_color_management_surface_feedback_v1_destroy(second);
  CHECK(read_description(c, image, true) == id);
  struct wp_color_management_output_v1 *output =
      wp_color_manager_v1_get_output(c->manager, c->output);
  wl_output_release(c->output);
  image = wp_color_management_output_v1_get_image_description(output);
  wp_color_management_output_v1_destroy(output);
  CHECK(read_description(c, image, true) == id);

  /* Unsupported combinations must leave this connection usable. */
  p = named(c);
  wp_image_description_creator_params_v1_set_luminances(p, 2000, 1000, 203);
  image = wp_image_description_creator_params_v1_create(p);
  CHECK(!read_description(c, image, false));
  p = wp_color_manager_v1_create_parametric_creator(c->manager);
  wp_image_description_creator_params_v1_set_tf_named(p, GAMMA22);
  wp_image_description_creator_params_v1_set_primaries(
      p, 680000, 320000, 265000, 690000, 150000, 60000, 312700, 329000);
  image = wp_image_description_creator_params_v1_create(p);
  CHECK(!read_description(c, image, false));
  p = wp_color_manager_v1_create_parametric_creator(c->manager);
  wp_image_description_creator_params_v1_set_tf_named(p, GAMMA22);
  wp_image_description_creator_params_v1_set_primaries(p, SRGB_XY);
  image = wp_image_description_creator_params_v1_create(p);
  CHECK(read_description(c, image, false) == id);

  /* Equal content and frame-average peaks at the SDR limit are valid. */
  p = named(c);
  wp_image_description_creator_params_v1_set_max_cll(p, 80);
  wp_image_description_creator_params_v1_set_max_fall(p, 80);
  image = wp_image_description_creator_params_v1_create(p);
  uint32_t with_metadata = read_description(c, image, false);
  CHECK(with_metadata && with_metadata != id);

  wp_color_management_surface_v1_destroy(color);
  color = wp_color_manager_v1_get_surface(c->manager, surface);
  p = named(c);
  wp_color_manager_v1_destroy(c->manager);
  image = wp_image_description_creator_params_v1_create(p);
  wp_color_management_surface_v1_set_image_description(color, image,
                                                       PERCEPTUAL);
  wp_image_description_v1_destroy(image);
  wl_surface_commit(surface);
  wl_surface_destroy(surface);
  wp_color_management_surface_feedback_v1_destroy(feedback);
  wp_color_management_surface_v1_destroy(color);
  wl_compositor_destroy(c->compositor);
  CHECK(wl_display_roundtrip(c->display) >= 0);
}

static void expect_error(struct client *c, void *object, uint32_t code) {
  const struct wl_interface *interface;
  uint32_t id;
  CHECK(wl_display_roundtrip(c->display) < 0 &&
        wl_display_get_error(c->display) == EPROTO);
  CHECK(wl_display_get_protocol_error(c->display, &interface, &id) == code);
  /* A destructor request has already removed the creator's client proxy. */
  if (object)
    CHECK(interface && !strcmp(interface->name, wl_proxy_get_class(object)) &&
          id == wl_proxy_get_id(object));
  wl_proxy_destroy((struct wl_proxy *)c->manager);
  wl_proxy_destroy((struct wl_proxy *)c->output);
  wl_compositor_destroy(c->compositor);
}

enum invalid_param {
  PQ,
  BT2020,
  POWER,
  MASTERING,
  DUPLICATE,
  BAD_RANGE,
  BAD_WHITE,
  INCOMPLETE,
  HIGH_CLL,
  HIGH_FALL,
  FALL_OVER_CLL
};

static void check_param_error(const char *socket, enum invalid_param invalid) {
  struct client c = connect_client(socket);
  struct wp_image_description_creator_params_v1 *p =
      wp_color_manager_v1_create_parametric_creator(c.manager);
  uint32_t code =
      WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_LUMINANCE;
  switch (invalid) {
  case PQ:
    wp_image_description_creator_params_v1_set_tf_named(
        p, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    code = WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_TF;
    break;
  case BT2020:
    wp_image_description_creator_params_v1_set_primaries_named(
        p, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    code = WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INVALID_PRIMARIES_NAMED;
    break;
  case POWER:
    wp_image_description_creator_params_v1_set_tf_power(p, 22000);
    code = WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE;
    break;
  case MASTERING:
    wp_image_description_creator_params_v1_set_mastering_luminance(p, 10, 1000);
    code = WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_UNSUPPORTED_FEATURE;
    break;
  case DUPLICATE:
    wp_image_description_creator_params_v1_set_primaries_named(
        p, WP_COLOR_MANAGER_V1_PRIMARIES_SRGB);
    wp_image_description_creator_params_v1_set_primaries(p, SRGB_XY);
    code = WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_ALREADY_SET;
    break;
  case BAD_RANGE:
    wp_image_description_creator_params_v1_set_luminances(p, 800000, 80, 100);
    break;
  case BAD_WHITE:
    wp_image_description_creator_params_v1_set_luminances(p, 10000, 80, 1);
    break;
  case INCOMPLETE:
  case HIGH_CLL:
  case HIGH_FALL:
  case FALL_OVER_CLL:
    wp_image_description_creator_params_v1_set_tf_named(p, GAMMA22);
    if (invalid == INCOMPLETE) {
      code = WP_IMAGE_DESCRIPTION_CREATOR_PARAMS_V1_ERROR_INCOMPLETE_SET;
    } else {
      wp_image_description_creator_params_v1_set_primaries(p, SRGB_XY);
      if (invalid == HIGH_CLL)
        wp_image_description_creator_params_v1_set_max_cll(p, 81);
      else if (invalid == HIGH_FALL)
        wp_image_description_creator_params_v1_set_max_fall(p, 81);
      else {
        wp_image_description_creator_params_v1_set_max_cll(p, 60);
        wp_image_description_creator_params_v1_set_max_fall(p, 61);
      }
    }
    wp_image_description_v1_destroy(
        wp_image_description_creator_params_v1_create(p));
    p = NULL;
    break;
  }
  expect_error(&c, p, code);
  if (p)
    wp_image_description_creator_params_v1_destroy(p);
  wl_display_disconnect(c.display);
}

enum invalid_use {
  ICC,
  SCRGB,
  DUPLICATE_SURFACE,
  INERT_SURFACE,
  INERT_FEEDBACK,
  BAD_INTENT,
  FAILED_IMAGE,
  FAILED_INFO,
  CLIENT_INFO
};

static void check_use_error(const char *socket, enum invalid_use invalid) {
  struct client c = connect_client(socket);
  struct wl_surface *surface = wl_compositor_create_surface(c.compositor);
  struct wp_color_management_surface_v1 *color =
      wp_color_manager_v1_get_surface(c.manager, surface);
  struct wp_color_management_surface_feedback_v1 *feedback =
      wp_color_manager_v1_get_surface_feedback(c.manager, surface);
  switch (invalid) {
  case ICC:
    wp_image_description_creator_icc_v1_destroy(
        wp_color_manager_v1_create_icc_creator(c.manager));
    expect_error(&c, c.manager, WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE);
    break;
  case SCRGB:
    wp_image_description_v1_destroy(
        wp_color_manager_v1_create_windows_scrgb(c.manager));
    expect_error(&c, c.manager, WP_COLOR_MANAGER_V1_ERROR_UNSUPPORTED_FEATURE);
    break;
  case DUPLICATE_SURFACE:
    wp_color_management_surface_v1_destroy(
        wp_color_manager_v1_get_surface(c.manager, surface));
    expect_error(&c, c.manager, WP_COLOR_MANAGER_V1_ERROR_SURFACE_EXISTS);
    break;
  case INERT_SURFACE:
  case INERT_FEEDBACK:
    wl_surface_destroy(surface);
    surface = NULL;
    if (invalid == INERT_SURFACE) {
      wp_color_management_surface_v1_unset_image_description(color);
      expect_error(&c, color, WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_INERT);
    } else {
      wp_image_description_v1_destroy(
          wp_color_management_surface_feedback_v1_get_preferred(feedback));
      expect_error(&c, feedback,
                   WP_COLOR_MANAGEMENT_SURFACE_FEEDBACK_V1_ERROR_INERT);
    }
    break;
  case BAD_INTENT:
  case FAILED_IMAGE:
  case FAILED_INFO:
  case CLIENT_INFO: {
    struct wp_image_description_creator_params_v1 *p = named(&c);
    if (invalid == FAILED_IMAGE || invalid == FAILED_INFO)
      wp_image_description_creator_params_v1_set_luminances(p, 2000, 1000, 203);
    struct wp_image_description_v1 *image =
        wp_image_description_creator_params_v1_create(p);
    if (invalid == BAD_INTENT || invalid == FAILED_IMAGE) {
      wp_color_management_surface_v1_set_image_description(
          color, image,
          invalid == BAD_INTENT ? WP_COLOR_MANAGER_V1_RENDER_INTENT_RELATIVE
                                : PERCEPTUAL);
      expect_error(
          &c, color,
          invalid == BAD_INTENT
              ? WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_RENDER_INTENT
              : WP_COLOR_MANAGEMENT_SURFACE_V1_ERROR_IMAGE_DESCRIPTION);
    } else {
      wp_image_description_info_v1_destroy(
          wp_image_description_v1_get_information(image));
      expect_error(&c, image,
                   invalid == FAILED_INFO
                       ? WP_IMAGE_DESCRIPTION_V1_ERROR_NOT_READY
                       : WP_IMAGE_DESCRIPTION_V1_ERROR_NO_INFORMATION);
    }
    wl_proxy_destroy((struct wl_proxy *)image);
    break;
  }
  }
  if (surface)
    wl_proxy_destroy((struct wl_proxy *)surface);
  wl_proxy_destroy((struct wl_proxy *)feedback);
  wl_proxy_destroy((struct wl_proxy *)color);
  wl_display_disconnect(c.display);
}

void check_color(const char *socket_name) {
  struct client c = connect_client(socket_name);
  check_sdr(&c);
  for (enum invalid_param p = PQ; p <= FALL_OVER_CLL; ++p)
    check_param_error(socket_name, p);
  for (enum invalid_use use = ICC; use <= CLIENT_INFO; ++use)
    check_use_error(socket_name, use);
  CHECK(wl_display_roundtrip(c.display) >= 0);
  wl_display_disconnect(c.display);
}
