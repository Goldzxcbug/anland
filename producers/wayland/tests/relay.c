/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A child of the focused desktop models the Fcitx frontend. Run it in a
 * separate process so the compositor checks the real peer and parent PIDs. */
#include "test.h"
#include "anland-text-relay-v1-client-protocol.h"

#include <string.h>
#include <unistd.h>

static struct anland_text_relay_v1 *relay;
static unsigned commits;

static void receive(void *data, struct anland_text_relay_v1 *object,
                    uint32_t serial, const char *text) {
  (void)data;
  CHECK(object == relay && serial == 2 && !commits);
  CHECK(!strcmp(text, "中文測試Aa9"));
  ++commits;
}

static void bind_relay(void *data, struct wl_registry *registry, uint32_t name,
                       const char *iface, uint32_t version) {
  (void)data;
  (void)version;
  if (!strcmp(iface, anland_text_relay_v1_interface.name)) {
    static const struct anland_text_relay_v1_listener listener = {receive};
    relay = wl_registry_bind(registry, name, &anland_text_relay_v1_interface, 1);
    CHECK(relay && !anland_text_relay_v1_add_listener(relay, &listener, NULL));
  }
}

int relay_test_client(int fd, const char *socket_name) {
  struct wl_display *display = wl_display_connect(socket_name);
  CHECK(display);
  struct wl_registry *registry = wl_display_get_registry(display);
  static const struct wl_registry_listener events = {.global = bind_relay};
  CHECK(!wl_registry_add_listener(registry, &events, NULL));
  CHECK(wl_display_roundtrip(display) >= 0 && relay);
  for (unsigned i = 0; i < 5; ++i) {
    unsigned step;
    CHECK(read(fd, &step, sizeof(step)) == sizeof(step) && step == i);
    if (i <= 2)
      anland_text_relay_v1_focus(relay, i, i != 0);
    CHECK(wl_display_roundtrip(display) >= 0);
    CHECK(commits == (i >= 3));
    CHECK(write(fd, &step, sizeof(step)) == sizeof(step));
  }
  anland_text_relay_v1_destroy(relay);
  wl_registry_destroy(registry);
  wl_display_disconnect(display);
  close(fd);
  return EXIT_SUCCESS;
}
