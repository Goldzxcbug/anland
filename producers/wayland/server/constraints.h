/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ANLAND_WAYLAND_CONSTRAINTS_H
#define ANLAND_WAYLAND_CONSTRAINTS_H

#include <stdbool.h>
struct server;
struct surface;

bool pointer_is_locked(const struct server *server);
bool pointer_is_constrained(const struct server *server);
void pointer_constraint_changed(struct server *server);
void pointer_constraint_cache(struct surface *surface);
void pointer_constraint_commit(struct surface *surface);
void pointer_constraint_detach(struct surface *surface);
void pointer_constraint_leave(struct server *server);
void pointer_confine(struct server *server, double *x, double *y);
void pointer_relative(struct server *server, double dx, double dy, double raw_x,
                      double raw_y);

#endif
