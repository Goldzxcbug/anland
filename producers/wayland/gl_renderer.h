/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ANLAND_WAYLAND_GL_RENDERER_H
#define ANLAND_WAYLAND_GL_RENDERER_H

#include "anland_device.h"
#include "server/panel.h"

struct aw_gl;
struct server;

/* Use on the compositor thread. Destroy before the server and its event loop.
 */
struct aw_gl *aw_gl_create(const char *render_node);
/* dev_t for linux-dmabuf feedback, zero if there is no DRM render node. */
uint64_t aw_gl_device(struct aw_gl *gl);
/* Returns a borrowed GBM device only if both XRGB and ARGB single-plane
 * UBWC are usable as normal 2D textures. */
struct gbm_device *aw_gl_ubwc_device(struct aw_gl *gl);
/* Count input image creations, successful cache hits and completed uploads.
 * SHM includes retained snapshots. Finishes exclude normal pool teardown.
 * Reset on connection, keeping diagnostics across a switch to CPU rendering. */
struct aw_gl_stats {
  uint64_t input_imports, input_reuses, dmabuf_uploads, shm_uploads, finishes;
};
struct aw_gl_stats aw_gl_get_stats(const struct aw_gl *gl);
void aw_gl_reset_stats(struct aw_gl *gl);

/* Call before closing or replacing any consumer slots, even on reconnect
 * with the same dimensions. The next frame starts a new pool. */
void aw_gl_disconnect(struct aw_gl *gl);
void aw_gl_destroy(struct aw_gl *gl);

/* Borrow an output acquire sync_file. True queues a wait for subsequent GL
 * commands only. On false, or before CPU fallback, wait for fd separately.
 * An unchanged slot must pass its acquire fence through to the consumer. */
bool aw_gl_wait_acquire(struct aw_gl *gl, int fd);

/* Keep one stable target object per slot for the lifetime of the pool.
 * Damage is in logical panel coordinates and includes all changes this slot
 * missed. A new slot or changed layout always gets a complete picture.
 * The consumer owns target. On success the caller owns *fence_fd, or it is
 * -1 when drawing is complete. On failure the CPU must repaint the full slot.
 */
bool aw_gl_render(struct aw_gl *gl, struct server *server,
                  const anland_device_fb_t *target, struct rect damage,
                  int *fence_fd);

#endif
