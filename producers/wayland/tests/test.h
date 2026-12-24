/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "display_consumer.h"
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <wayland-client.h>

/* Keep checks active in Release builds. */
#define CHECK(test)                                                            \
  do {                                                                         \
    if (!(test)) {                                                             \
      fprintf(stderr, "%s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #test,     \
              errno);                                                          \
      exit(EXIT_FAILURE);                                                      \
    }                                                                          \
  } while (0)

int64_t now_ms(void);
void dispatch(void);
#define WAIT(test)                                                             \
  do {                                                                         \
    int64_t wait_deadline = now_ms() + 4000;                                   \
    while (!(test) && now_ms() < wait_deadline)                                \
      dispatch();                                                              \
    CHECK(test);                                                               \
  } while (0)

struct test_client {
  struct wl_compositor *compositor;
  struct wl_surface *surface;
  struct wl_seat *seat;
  struct wl_data_device_manager *data;
  struct zwp_text_input_manager_v3 *text;
  struct zwp_tablet_manager_v2 *tablets;
  struct zwp_pointer_constraints_v1 *constraints;
  struct zwp_relative_pointer_manager_v1 *relative;
  struct zwp_pointer_gestures_v1 *gestures;
};

void check_text(display_ctx *ctx, const struct test_client *client,
                bool local_only);
void check_ime_keys(display_ctx *ctx, const struct test_client *client);
void check_input(display_ctx *ctx, const struct test_client *client);
void check_palm_rejection(display_ctx *ctx, const struct test_client *client);
void check_releases(void);
int relay_test_client(int fd, const char *socket_name);
#ifdef AW_COLOR_MANAGEMENT
void check_color(const char *socket_name);
#endif
#ifdef AW_NESTED_CLIPBOARD
void check_nested(display_ctx *ctx, struct wl_surface *surface);
#endif
