/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ANLAND_WAYLAND_NESTED_H
#define ANLAND_WAYLAND_NESTED_H

#include <stdbool.h>
#include <sys/types.h>

struct server;
struct nested;
struct wl_event_loop;

/* The two translation units use the server and client sides of Wayland. */
struct nested *nested_create(struct server *server, struct wl_event_loop *loop,
                             const char *path);
void nested_destroy(struct nested *nested);
void nested_focus(struct nested *nested, pid_t pid);
void nested_publish(struct nested *nested);

pid_t process_parent(pid_t pid);
bool data_sensitive_mime(const char *mime);
bool data_has_android(struct server *server);
void data_nested_write(struct server *server, int fd);
int data_nested_read(struct server *server);
void data_nested_cancel(struct server *server);
void data_nested_changed(struct server *server);
#endif
