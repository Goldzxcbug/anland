/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The focused Wayland client doubles as an inner compositor. Its socket and
 * selections belong to this test alone. Never open the user's clipboard. */
#define _GNU_SOURCE
#include "test.h"
#include <ext-data-control-v1-server-protocol.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server.h>

#define UTF8 "text/plain;charset=utf-8"
#define MARKER "application/x-anland-clipboard"
static struct wl_display *inner;
static struct wl_resource *device, *source;
static int writer = -1;
static unsigned selections, connections;
static bool marker, utf8;

static void step(void) {
  CHECK(!wl_event_loop_dispatch(wl_display_get_event_loop(inner), 0));
  wl_display_flush_clients(inner);
  dispatch();
}

#define UNTIL(cond)                                                            \
  do {                                                                         \
    int64_t end = now_ms() + 3500;                                             \
    while (!(cond) && now_ms() < end)                                          \
      step();                                                                  \
    CHECK(cond);                                                               \
  } while (0)

static void destroy(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  wl_resource_destroy(resource);
}

static void gone(struct wl_resource *resource) {
  if (resource == device)
    device = NULL;
  if (resource == source)
    source = NULL;
}

static void receive(struct wl_client *client, struct wl_resource *resource,
                    const char *mime, int fd) {
  (void)client;
  /* A null data pointer marks an offer that must never be requested. */
  CHECK(wl_resource_get_user_data(resource) && !strcmp(mime, UTF8));
  CHECK(writer < 0);
  writer = fd;
}

static void offer(bool allow, bool primary, const char *extra) {
  static const struct ext_data_control_offer_v1_interface impl = {
      .receive = receive, .destroy = destroy};
  struct wl_resource *item =
      wl_resource_create(wl_resource_get_client(device),
                         &ext_data_control_offer_v1_interface, 1, 0);
  CHECK(item);
  wl_resource_set_implementation(item, &impl, allow ? device : NULL, NULL);
  ext_data_control_device_v1_send_data_offer(device, item);
  ext_data_control_offer_v1_send_offer(item, "text/plain");
  ext_data_control_offer_v1_send_offer(item, UTF8);
  if (extra)
    ext_data_control_offer_v1_send_offer(item, extra);
  if (primary)
    ext_data_control_device_v1_send_primary_selection(device, item);
  else
    ext_data_control_device_v1_send_selection(device, item);
}

static void set_selection(struct wl_client *client,
                          struct wl_resource *resource,
                          struct wl_resource *selection) {
  (void)client;
  CHECK(resource == device);
  ++selections;
  source = selection;
  if (source) {
    CHECK(marker && utf8);
    offer(false, false, MARKER);
  } else {
    ext_data_control_device_v1_send_selection(device, NULL);
  }
}

static void get_device(struct wl_client *client, struct wl_resource *resource,
                       uint32_t id, struct wl_resource *seat) {
  (void)resource;
  CHECK(seat);
  static const struct ext_data_control_device_v1_interface impl = {
      .set_selection = set_selection, .destroy = destroy};
  device =
      wl_resource_create(client, &ext_data_control_device_v1_interface, 1, id);
  CHECK(device);
  wl_resource_set_implementation(device, &impl, NULL, gone);
  ++connections;
  offer(false, false, NULL); /* Initial private clipboard. */
  offer(false, true, NULL);  /* Primary (mouse) selection. */
}

static void offered(struct wl_client *client, struct wl_resource *resource,
                    const char *mime) {
  (void)client;
  (void)resource;
  marker |= !strcmp(mime, MARKER);
  utf8 |= !strcmp(mime, UTF8);
}

static void create_source(struct wl_client *client,
                          struct wl_resource *resource, uint32_t id) {
  (void)resource;
  static const struct ext_data_control_source_v1_interface impl = {
      .offer = offered, .destroy = destroy};
  struct wl_resource *s =
      wl_resource_create(client, &ext_data_control_source_v1_interface, 1, id);
  CHECK(s);
  marker = utf8 = false;
  wl_resource_set_implementation(s, &impl, NULL, gone);
}

static void bind_global(struct wl_client *client, void *data, uint32_t version,
                        uint32_t id) {
  static const struct wl_seat_interface seat = {.release = destroy};
  static const struct ext_data_control_manager_v1_interface manager = {
      .create_data_source = create_source,
      .get_data_device = get_device,
      .destroy = destroy};
  struct wl_resource *object = wl_resource_create(client, data, version, id);
  CHECK(object);
  wl_resource_set_implementation(
      object,
      data == &wl_seat_interface ? (const void *)&seat : (const void *)&manager,
      NULL, NULL);
}

static void android_copy(display_ctx *ctx, char *text) {
  struct InputEvent event = {.type = INPUT_TYPE_CLIPBOARD,
                             .clipboard.size = strlen(text)};
  unsigned before = selections;
  CHECK(!push_input_event_with_length(ctx, &event, text, strlen(text)));
  UNTIL(selections > before);
  if (!*text) {
    CHECK(!source);
    return;
  }
  CHECK(source);
  int fds[2];
  CHECK(!pipe2(fds, O_CLOEXEC | O_NONBLOCK));
  ext_data_control_source_v1_send_send(source, UTF8, fds[1]);
  close(fds[1]);
  char copy[128];
  int64_t end = now_ms() + 2000;
  ssize_t size;
  do {
    step();
    size = read(fds[0], copy, sizeof(copy));
    CHECK(now_ms() < end);
  } while (size < 0 && errno == EAGAIN);
  close(fds[0]);
  CHECK(size == (ssize_t)strlen(text) && !memcmp(copy, text, size));
}

static void inner_copy(display_ctx *ctx, const char *text) {
  if (source)
    ext_data_control_source_v1_send_cancelled(source);
  offer(true, false, NULL);
  UNTIL(writer >= 0);
  CHECK(write(writer, text, strlen(text)) == (ssize_t)strlen(text));
  close(writer);
  writer = -1;
  struct OutputEvent event;
  CHECK(poll_output_event(ctx, &event, 1500) == 1);
  CHECK(event.type == OUTPUT_TYPE_CLIPBOARD &&
        event.clipboard.size == strlen(text));
  char copy[128];
  CHECK(strlen(text) <= sizeof(copy));
  CHECK(poll_output_event_extend_data(ctx, copy, strlen(text), 1000) == 1);
  CHECK(!memcmp(copy, text, strlen(text)));
}

void check_nested(display_ctx *ctx, struct wl_surface *surface) {
  inner = wl_display_create();
  CHECK(inner && !wl_display_add_socket(inner, "inner"));
  CHECK(wl_global_create(inner, &wl_seat_interface, 5,
                         (void *)&wl_seat_interface, bind_global));
  CHECK(wl_global_create(inner, &ext_data_control_manager_v1_interface, 1,
                         (void *)&ext_data_control_manager_v1_interface,
                         bind_global));
  UNTIL(device);
  android_copy(ctx, "Android → 桌面");
  android_copy(ctx, "😊 Second");
  android_copy(ctx, "");
  inner_copy(ctx, "Desktop → Android");
  android_copy(ctx, "Android → 桌面");
  inner_copy(ctx, "Android → 桌面"); /* Deliberate same-text copy. */
  offer(true, false, NULL);
  UNTIL(writer >= 0);
  CHECK(write(writer, "stale", 5) == 5);
  offer(false, false, "x-kde-passwordManagerHint");
  struct pollfd pipe = {.fd = writer, .events = 0};
  UNTIL(poll(&pipe, 1, 0) == 1 && (pipe.revents & POLLERR));
  close(writer);
  writer = -1;
  inner_copy(ctx, "after cancellation");
  ext_data_control_device_v1_send_finished(device);
  UNTIL(connections == 2 && device);
  inner_copy(ctx, "reconnected");
  offer(true, false, NULL);
  UNTIL(writer >= 0);
  CHECK(write(writer, "no focus", 8) == 8);
  wl_surface_attach(surface, NULL, 0, 0);
  wl_surface_commit(surface);
  UNTIL(!device);
  close(writer);
  writer = -1;
  struct OutputEvent event;
  CHECK(!poll_output_event(ctx, &event, 100));
  wl_display_destroy_clients(inner);
  wl_display_destroy(inner);
}
