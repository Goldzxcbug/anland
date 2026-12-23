/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ANLAND_WAYLAND_INPUT_H
#define ANLAND_WAYLAND_INPUT_H

#include "anland_device.h"

struct server;

/* The host consumes payloads, resources and display events separately.
 * On a malformed input stream release the seat and drop the session. */
bool aw_input_event(struct server *server, const anland_device_input_t *event);

/* A Wayland pointer lock or confinement needs deltas past Android's edges. */
void aw_capture_mouse(struct server *server, bool capture);

#endif
