/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <wayland-client.h>

bool gpu_panel_open(void);
void gpu_panel_close(void);
int gpu_panel_slot(int width, int height, int *stride);
int gpu_window_slot(int width, int height, int *stride);
void gpu_window_access(int fd, bool end);
struct wl_buffer *gpu_window_import(int fd, int width, int height, int stride);
void gpu_panel_begin(int fd, int fence);
void gpu_panel_end(int fd);
void gpu_panel_bind(struct wl_registry *registry, uint32_t id,
                    uint32_t version);
struct wl_buffer *gpu_panel_buffer(const uint32_t *pixels, int width,
                                   int height);
