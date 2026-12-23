/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#ifndef ZG_SERVER_H
#define ZG_SERVER_H

#include "panel.h"

struct server;

struct wl_display;

void server_log(const char *format, ...) __attribute__((format(printf, 1, 2)));
struct server *server_create(struct wl_display *display, struct panel *panel,
                             void (*schedule)(void *), void *host);
void server_destroy(struct server *server);
void server_resized(struct server *server);
void server_refresh_changed(struct server *server);
void server_touchpad(struct server *server, bool on);
void server_mouse_speed(struct server *server, int percent);
void server_submitted(struct server *server);

#endif
