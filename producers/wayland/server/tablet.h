/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ANLAND_WAYLAND_TABLET_H
#define ANLAND_WAYLAND_TABLET_H

#include "../input.h"

struct tablet_state;
struct tablet_state *tablet_create(struct server *server);
void tablet_destroy(struct tablet_state *state);
bool tablet_feed(struct tablet_state *state,
                 const anland_device_input_t *event);
void tablet_cancel(struct tablet_state *state);
bool tablet_pen_near(const struct tablet_state *state);
void tablet_release(struct tablet_state *state);

#endif
