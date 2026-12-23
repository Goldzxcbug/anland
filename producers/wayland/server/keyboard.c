/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#include "constraints.h"
#include "ime_keys.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

static bool is_down(const struct keyboard *keyboard, uint32_t key) {
  return keyboard->down[key / 32] >> key % 32 & 1;
}

void keyboard_modifiers(struct server *server, struct wl_resource *resource) {
  struct xkb_state *state = server->keyboard.state;
  wl_keyboard_send_modifiers(
      resource, wl_display_next_serial(server->display),
      xkb_state_serialize_mods(state, XKB_STATE_MODS_DEPRESSED),
      xkb_state_serialize_mods(state, XKB_STATE_MODS_LATCHED),
      xkb_state_serialize_mods(state, XKB_STATE_MODS_LOCKED),
      xkb_state_serialize_layout(state, XKB_STATE_LAYOUT_EFFECTIVE));
}

static void send_enter(struct server *server, struct wl_resource *resource) {
  struct wl_array keys;
  wl_array_init(&keys);
  for (uint32_t key = 0; key < KEYS; key++) {
    uint32_t *down = is_down(&server->keyboard, key)
                         ? wl_array_add(&keys, sizeof(*down))
                         : NULL;
    if (down)
      *down = key;
  }
  wl_keyboard_send_enter(resource, wl_display_next_serial(server->display),
                         server->keyboard.focus->resource, &keys);
  wl_array_release(&keys);
  keyboard_modifiers(server, resource);
}

static void focus_gone(struct wl_listener *listener, void *data) {
  (void)data;
  struct keyboard *keyboard = wl_container_of(listener, keyboard, focus_gone);
  struct server *server = wl_container_of(keyboard, server, keyboard);
  ime_keys_cancel(server);
  wl_list_remove(&keyboard->focus_gone.link);
  keyboard->focus = NULL;
  data_focus(server);
  text_focus(server);
  pointer_constraint_changed(server);
}

/* shortcut: popups never get it. A client that wants keys for its menu sees
 * them on the window, which the toolkits handle. */
void keyboard_focus(struct server *server, struct surface *surface) {
  struct keyboard *keyboard = &server->keyboard;
  struct wl_resource *k;
  if (surface == keyboard->focus)
    return;
  ime_keys_cancel(server);
  const struct wl_client *had =
      keyboard->focus ? wl_resource_get_client(keyboard->focus->resource)
                      : NULL;
  if (keyboard->focus) {
    const uint32_t serial = wl_display_next_serial(server->display);
    FOR_EACH_KEYBOARD(k, keyboard)
    wl_keyboard_send_leave(k, serial, keyboard->focus->resource);
    wl_list_remove(&keyboard->focus_gone.link);
  }
  keyboard->focus = surface;
  if (surface) {
    wl_signal_add(&surface->destroyed, &keyboard->focus_gone);
    /* Before the enter, says the protocol, and not again for another window of
     * the same client. After a focused window is gone, that client hears it
     * once more, which costs it one offer. */
    if (wl_resource_get_client(surface->resource) != had)
      data_send_selection(server);
    FOR_EACH_KEYBOARD(k, keyboard) send_enter(server, k);
  }
  data_focus(server);
  text_focus(server);
  pointer_constraint_changed(server);
}

void keyboard_key(struct server *server, uint32_t key, bool down) {
  struct keyboard *keyboard = &server->keyboard;
  if (key >= KEYS || (keyboard->ime && ime_keys_defer(server, key, down)) ||
      is_down(keyboard, key) == down)
    return;
  keyboard->down[key / 32] ^= 1u << key % 32;
  /* Anland and wl_keyboard use evdev codes. Only the XKB state uses +8. */
  const enum xkb_state_component changed = xkb_state_update_key(
      keyboard->state, key + 8, down ? XKB_KEY_DOWN : XKB_KEY_UP);
  const uint32_t serial = wl_display_next_serial(server->display);
  struct wl_resource *k;
  FOR_EACH_KEYBOARD(k, keyboard) {
    wl_keyboard_send_key(k, serial, (uint32_t)now_ms(), key,
                         down ? WL_KEYBOARD_KEY_STATE_PRESSED
                              : WL_KEYBOARD_KEY_STATE_RELEASED);
    if (changed)
      keyboard_modifiers(server, k);
  }
}

void keyboard_release_all(struct server *server) {
  ime_keys_cancel(server);
  for (uint32_t key = 0; key < KEYS; key++)
    keyboard_key(server, key, false);
}

/* wl_keyboard */

static const struct wl_keyboard_interface keyboard_impl = {
    .release = destroy_resource};

static void keyboard_gone(struct wl_resource *resource) {
  struct server *server = wl_resource_get_user_data(resource);
  wl_list_remove(wl_resource_get_link(resource));
  if (server->keyboard.ime && server->keyboard.focus &&
      wl_resource_get_client(server->keyboard.focus->resource) ==
          wl_resource_get_client(resource))
    ime_keys_cancel(server);
}

void keyboard_get(struct wl_client *client, struct wl_resource *seat,
                  uint32_t id) {
  struct server *server = wl_resource_get_user_data(seat);
  if (server->keyboard.ime && server->keyboard.focus &&
      wl_resource_get_client(server->keyboard.focus->resource) == client)
    ime_keys_cancel(server);
  struct wl_resource *k = wl_resource_create(client, &wl_keyboard_interface,
                                             wl_resource_get_version(seat), id);
  if (!k) {
    wl_resource_post_no_memory(seat);
    return;
  }
  wl_resource_set_implementation(k, &keyboard_impl, server, keyboard_gone);
  wl_list_insert(&server->keyboard.resources, wl_resource_get_link(k));
  wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                          server->keyboard.keymap_fd,
                          server->keyboard.keymap_size);
  if (wl_resource_get_version(k) >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION)
    wl_keyboard_send_repeat_info(k, 25, 500);
  if (server->keyboard.focus &&
      wl_resource_get_client(server->keyboard.focus->resource) == client)
    send_enter(server, k);
}

/* A sealed map can be shared by every wl_keyboard without giving a client
 * the ability to change the keymap other clients receive. */
int keyboard_create_map(const char *map, size_t size) {
  const int fd = memfd_create("anland-keymap", MFD_ALLOW_SEALING | MFD_CLOEXEC);
  if (fd < 0)
    return -1;
  size_t sent = 0;
  while (sent < size) {
    const ssize_t n = write(fd, map + sent, size - sent);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      break;
    sent += (size_t)n;
  }
  if (sent == size &&
      fcntl(fd, F_ADD_SEALS,
            F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) == 0)
    return fd;
  close(fd);
  return -1;
}

bool keyboard_init(struct server *server) {
  struct keyboard *keyboard = &server->keyboard;
  wl_list_init(&keyboard->resources);
  keyboard->focus_gone.notify = focus_gone;
  keyboard->keymap_fd = -1;
  struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!ctx)
    return false;
  struct xkb_keymap *keymap =
      xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
  xkb_context_unref(ctx);
  if (!keymap) {
    server_log("Cannot load the XKB keymap. Check xkeyboard-config and "
               "XKB_DEFAULT_*.");
    return false;
  }
  keyboard->state = xkb_state_new(keymap);
  char *map = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
  xkb_keymap_unref(keymap);
  if (map && keyboard->state) {
    const size_t size = strlen(map) + 1;
    if (size <= UINT32_MAX) {
      keyboard->keymap_fd = keyboard_create_map(map, size);
      keyboard->keymap_size = (uint32_t)size;
    }
  }
  free(map);
  return keyboard->keymap_fd >= 0;
}

void keyboard_finish(struct server *server) {
  ime_keys_cancel(server);
  if (server->keyboard.keymap_fd >= 0)
    close(server->keyboard.keymap_fd);
  xkb_state_unref(server->keyboard.state);
}
