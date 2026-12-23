/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ANLAND_WAYLAND_IME_KEYS_H
#define ANLAND_WAYLAND_IME_KEYS_H

#include "internal.h"

/* Only wl_keyboard objects owned by the focused surface's client may see
 * the temporary mapping or its key presses. */
#define FOR_EACH_KEYBOARD(k, keyboard)                                         \
  wl_resource_for_each(                                                        \
      k, &(keyboard)->resources) if ((keyboard)->focus &&                      \
                                     wl_resource_get_client(k) ==              \
                                         wl_resource_get_client(               \
                                             (keyboard)->focus->resource))

int keyboard_create_map(const char *map, size_t size);
void keyboard_modifiers(struct server *server, struct wl_resource *resource);
void ime_keys_cancel(struct server *server);
bool ime_keys_defer(struct server *server, uint32_t key, bool down);

#endif
