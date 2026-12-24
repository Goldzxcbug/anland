/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A real Wayland client and a simulated Android panel. Each gets the other
 * side's data only through the daemon, the producer and their public APIs. */
#define _GNU_SOURCE
#include "test.h"
#ifdef AW_TEST_GBM
#include "gbm_panel.h"
static bool use_gbm;
#endif
#include "fractional-scale-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "tablet-v2-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-shell-client-protocol.h"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SOCKET_NAME "wayland-test"
enum { WIDTH = 192, HEIGHT = 144, SLOTS = 3, PAD = 16 };
static char directory[] = "/tmp/anland-wayland-XXXXXX";
static char endpoint[sizeof(directory) + 16],
    socket_path[sizeof(directory) + 20];
static pid_t daemon_pid, compositor_pid, contender_pid;
static struct wl_display *display;

int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * (int64_t)1000 + ts.tv_nsec / 1000000;
}

static pid_t launch(char *const argv[]) {
  pid_t parent = getpid(), child = fork();
  CHECK(child >= 0);
  if (!child) {
    /* An external CTest timeout must not leave a server behind. */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
      _exit(126);
    execv(argv[0], argv);
    _exit(127);
  }
  return child;
}

static bool joined(pid_t *child, bool expected_success) {
  int status;
  int64_t end = now_ms() + 2000;
  while (now_ms() < end) {
    pid_t result = waitpid(*child, &status, WNOHANG);
    if (result == *child) {
      *child = 0;
      return WIFEXITED(status) &&
             (expected_success
                  ? WEXITSTATUS(status) == 0
                  : WEXITSTATUS(status) > 0 && WEXITSTATUS(status) < 126);
    }
    if (result < 0 && errno != EINTR)
      return false;
    usleep(2000);
  }
  return false;
}

static void cleanup(void) {
  pid_t children[] = {contender_pid, compositor_pid, daemon_pid};
  for (size_t i = 0; i < sizeof(children) / sizeof(*children); ++i) {
    if (children[i] > 0) {
      kill(children[i], SIGKILL);
      waitpid(children[i], NULL, 0);
    }
  }
  unlink(endpoint);
  unlink(socket_path);
  char lock[sizeof(socket_path) + 5];
  snprintf(lock, sizeof(lock), "%s.lock", socket_path);
  unlink(lock);
  rmdir(directory);
}

/* Android lends one slot at a time. Snapshot only after its completion
 * message and before publishing the next one, ignoring row padding. */
static display_ctx *consumer;
static int buffers[SLOTS], width, height, stride, offset;
static bool bgra;
static bool legacy_consumer;
static bool manual_panel, frame_events;
static const uint8_t *mapping[SLOTS];
static uint8_t snapshot[WIDTH * HEIGHT * 4], expected[sizeof(snapshot)];
static unsigned slots_seen, idle_frames;
static bool idle, stale_frame;
static pthread_t reader;
static pthread_mutex_t snapshot_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool channel_lost;

static void *read_panel(void *arg) {
  (void)arg;
  int slot = 0;
  while (select_dmabuf(consumer, slot) == 0) {
    int fence;
    int rc = wait_render_done(consumer, -1, &fence);
    if (rc < 0)
      break;
    if (rc == 1) {
      if (frame_events) {
        if (!display_frame_events_active(consumer) ||
            display_queue_result(consumer, true) < 0)
          break;
      }
#ifdef AW_TEST_GBM
      if (use_gbm)
        gpu_panel_begin(buffers[slot], fence);
      else
#endif
        CHECK(fence < 0); /* CPU finishes before submitting. */
      pthread_mutex_lock(&snapshot_lock);
      for (int y = 0; y < height; ++y)
        memcpy(snapshot + y * width * 4, mapping[slot] + offset + y * stride,
               width * 4);
      if (bgra) {
        for (size_t i = 0; i < sizeof(snapshot); i += 4) {
          uint8_t blue = snapshot[i];
          snapshot[i] = snapshot[i + 2];
          snapshot[i + 2] = blue;
        }
      }
#ifdef AW_TEST_GBM
      if (use_gbm)
        gpu_panel_end(buffers[slot]);
#endif
      slots_seen |= 1u << slot;
      if (idle) {
        ++idle_frames;
        if (memcmp(snapshot, expected, sizeof(snapshot)))
          stale_frame = true;
      }
      pthread_mutex_unlock(&snapshot_lock);
      slot = (slot + 1) % SLOTS;
    }
    usleep(rc ? 10000 : 1000);
  }
  atomic_store(&channel_lost, true);
  return NULL;
}

/* As in the APK's on_exit_fallback, report the live rate on each fresh
 * channel. SCREEN_INFO itself is only sent at producer HELLO. */
static void report_rate(void *ctx) {
  const struct InputEvent refresh = {.type = INPUT_TYPE_DISPLAY_REFRESH,
                                     .display.refresh_mhz = 60000};
  CHECK(!push_input_event(ctx, &refresh));
}

static void attach_panel(int w, int h, bool rotated) {
  width = w;
  height = h;
  stride = (w + PAD) * 4;
  /* Exercise a new pool with a changed format and non-page-aligned
   * offset on rotation. The GBM pool has its own fixed allocation format. */
  bgra = rotated;
#ifdef AW_TEST_GBM
  if (use_gbm)
    bgra = false;
#endif
  offset = bgra ? 36 : 0;
  int format = bgra ? 5 : 1;
  CHECK(w * h == WIDTH * HEIGHT);
  memset(snapshot, 0, sizeof(snapshot));
  atomic_store(&channel_lost, false);
  uint32_t caps = legacy_consumer ? 0 : DISPLAY_CAPABILITY_IDLE_WAIT;
  if (frame_events)
    caps |= DISPLAY_CAPABILITY_FRAME_EVENTS;
  int64_t end = now_ms() + 3000;
  while (connect_to_deamon_with_capabilities(&consumer, endpoint, caps) != 0) {
    CHECK(now_ms() < end);
    usleep(2000);
  }
  CHECK(set_screen_info(consumer, w, h, format, 60000) == 0);
  CHECK(!set_exit_fallback_callback(consumer, report_rate, consumer));
  struct buf_info info[SLOTS];
  for (int i = 0; i < SLOTS; ++i) {
#ifdef AW_TEST_GBM
    if (use_gbm) {
      int pitch;
      buffers[i] = gpu_panel_slot(w, h, &pitch);
      CHECK(!i || pitch == stride);
      stride = pitch;
    } else
#endif
    {
      buffers[i] = memfd_create("test-screen", MFD_CLOEXEC);
      CHECK(buffers[i] >= 0 && !ftruncate(buffers[i], offset + stride * h));
    }
    mapping[i] =
        mmap(NULL, offset + stride * h, PROT_READ, MAP_SHARED, buffers[i], 0);
    CHECK(mapping[i] != MAP_FAILED);
    info[i] = (struct buf_info){.width = w,
                                .height = h,
                                .format = format,
                                .offset = offset,
                                .stride = stride};
  }
  CHECK(push_dmabufs(consumer, buffers, info, SLOTS) == 0);
  if (!manual_panel)
    CHECK(!pthread_create(&reader, NULL, read_panel, NULL));
}

static void detach_panel(void) {
  CHECK(!atomic_load(&channel_lost));
  interrupt_display(consumer);
  if (!manual_panel)
    CHECK(!pthread_join(reader, NULL));
  disconnect(consumer);
  for (int i = 0; i < SLOTS; ++i) {
    for (int j = 0; j < offset; ++j)
      CHECK(mapping[i][j] == 0);
    munmap((void *)mapping[i], offset + stride * height);
    close(buffers[i]);
  }
}

void dispatch(void) {
  CHECK(!atomic_load(&channel_lost));
  CHECK(wl_display_roundtrip(display) >= 0);
  usleep(2000);
}

static struct test_client client;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;
static struct wl_output *output;
static struct xdg_wm_base *shell;
static struct wp_viewporter *viewporter;
static struct wp_fractional_scale_manager_v1 *scales;
static struct wp_presentation *presentation;
static struct wp_viewport *viewport;
static int logical_w, logical_h;
static int output_w, output_h, refresh_mhz;
static uint32_t scale;
static bool frame_done;
static uint32_t refresh_ns;

static void bind_global(void *data, struct wl_registry *registry, uint32_t id,
                        const char *name, uint32_t version) {
  (void)data;
#define BIND(obj, iface, rev)                                                  \
  if (strcmp(name, #iface) == 0) {                                             \
    CHECK(version >= rev);                                                     \
    obj = wl_registry_bind(registry, id, &iface##_interface, rev);             \
  }
  BIND(client.compositor, wl_compositor, 4)
  BIND(subcompositor, wl_subcompositor, 1)
  BIND(shm, wl_shm, 1)
  BIND(shell, xdg_wm_base, 1)
  BIND(viewporter, wp_viewporter, 1)
  BIND(scales, wp_fractional_scale_manager_v1, 1)
  BIND(presentation, wp_presentation, 1)
  BIND(client.seat, wl_seat, 7)
  BIND(output, wl_output, 3)
  BIND(client.data, wl_data_device_manager, 3)
  BIND(client.text, zwp_text_input_manager_v3, 1)
  BIND(client.tablets, zwp_tablet_manager_v2, 1)
  BIND(client.constraints, zwp_pointer_constraints_v1, 1)
  BIND(client.relative, zwp_relative_pointer_manager_v1, 1)
  BIND(client.gestures, zwp_pointer_gestures_v1, 3)
#ifdef AW_TEST_GBM
  if (use_gbm && !strcmp(name, "zwp_linux_dmabuf_v1"))
    gpu_panel_bind(registry, id, version);
#endif
#undef BIND
}

static int observe_output(const void *data, void *obj, uint32_t opcode,
                          const struct wl_message *msg,
                          union wl_argument *args) {
  (void)data;
  (void)obj;
  (void)opcode;
  if (!strcmp(msg->name, "mode") && (args[0].u & WL_OUTPUT_MODE_CURRENT)) {
    output_w = args[1].i;
    output_h = args[2].i;
    refresh_mhz = args[3].i;
  }
  return 0;
}

static void sized(void *data, struct xdg_toplevel *top, int w, int h,
                  struct wl_array *states) {
  (void)data;
  (void)top;
  (void)states;
  logical_w = w;
  logical_h = h;
}

static void configure(void *data, struct xdg_surface *xdg, uint32_t serial) {
  (void)data;
  xdg_surface_ack_configure(xdg, serial);
}

static void preferred(void *data, struct wp_fractional_scale_v1 *obj,
                      uint32_t value) {
  (void)data;
  (void)obj;
  scale = value;
}

static void done(void *data, struct wl_callback *cb, uint32_t time) {
  (void)data;
  (void)time;
  wl_callback_destroy(cb);
  frame_done = true;
}

static bool got_output, expect_drop, got_drop;

static void sync_output(void *data, struct wp_presentation_feedback *fb,
                        struct wl_output *resource) {
  (void)data;
  (void)fb;
  CHECK(resource == output && !got_output);
  got_output = true;
}

static void presented(void *data, struct wp_presentation_feedback *fb,
                      uint32_t hi, uint32_t lo, uint32_t nsec, uint32_t refresh,
                      uint32_t seq_hi, uint32_t seq_lo, uint32_t flags) {
  (void)data;
  (void)hi;
  (void)lo;
  (void)nsec;
  (void)seq_hi;
  (void)seq_lo;
  CHECK(got_output);
  CHECK(!(flags & (WP_PRESENTATION_FEEDBACK_KIND_VSYNC |
                   WP_PRESENTATION_FEEDBACK_KIND_HW_CLOCK |
                   WP_PRESENTATION_FEEDBACK_KIND_HW_COMPLETION |
                   WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY)));
  refresh_ns = refresh;
  wp_presentation_feedback_destroy(fb);
}

static void discarded(void *data, struct wp_presentation_feedback *fb) {
  (void)data;
  wp_presentation_feedback_destroy(fb);
  CHECK(expect_drop && !got_output);
  got_drop = true;
}

static uint32_t image[WIDTH * HEIGHT];

static bool matches(void) {
  pthread_mutex_lock(&snapshot_lock);
  bool ok = !memcmp(snapshot, expected, sizeof(snapshot));
  pthread_mutex_unlock(&snapshot_lock);
  return ok;
}

static void request_feedback(void) {
  static const struct wl_callback_listener callback = {.done = done};
  static const struct wp_presentation_feedback_listener feedback = {
      .sync_output = sync_output,
      .presented = presented,
      .discarded = discarded,
  };
  frame_done = false;
  got_output = false;
  got_drop = false;
  refresh_ns = 0;
  wl_callback_add_listener(wl_surface_frame(client.surface), &callback, NULL);
  wp_presentation_feedback_add_listener(
      wp_presentation_feedback(presentation, client.surface), &feedback, NULL);
  wl_surface_commit(client.surface);
}

static void commit(struct wl_buffer *buffer) {
  request_feedback();
  /* A client can destroy the protocol object after its commit, before the
   * compositor repaints. Keep the backing bytes intact. */
  if (buffer)
    wl_buffer_destroy(buffer);
  WAIT(frame_done && refresh_ns && matches());
  CHECK(refresh_mhz > 0 && refresh_ns == 1000000000000ull / refresh_mhz);
}

/* Drive the two directions independently so an accidental dependency on the
 * next selection cannot hide behind the render thread immediately rotating. */
static void start_manual_panel(void) {
  int fence, rc;
  int64_t until = now_ms() + 3000;
  do {
    CHECK(now_ms() < until);
    usleep(1000);
    CHECK(!select_dmabuf(consumer, 0));
    rc = wait_render_done(consumer, -1, &fence);
  } while (!rc);
  CHECK(rc == 1 && fence == -1 && display_frame_events_active(consumer));
  CHECK(!display_queue_result(consumer, true));
}

static struct wl_buffer *make_buffer(const uint32_t *pixels, int w, int h,
                                     uint32_t format) {
#ifdef AW_TEST_GBM
  if (use_gbm && format == WL_SHM_FORMAT_XRGB8888)
    return gpu_panel_buffer(pixels, w, h);
#endif
  const int pitch = (w + 3) * 4, bytes = pitch * h;
  int fd = memfd_create("test-window", MFD_CLOEXEC);
  CHECK(fd >= 0 && !ftruncate(fd, bytes));
  for (int y = 0; y < h; ++y)
    CHECK(pwrite(fd, pixels + w * y, w * 4, pitch * y) == w * 4);
  struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, bytes);
  close(fd);
  struct wl_buffer *buffer =
      wl_shm_pool_create_buffer(pool, 0, w, h, pitch, format);
  wl_shm_pool_destroy(pool);
  return buffer;
}

/* Client pixels are XRGB. Anland HAL format 1 is RGBA in memory order. */
static void submit(int step, bool crop) {
  int x0 = step ? step * 11 : 0, y0 = step ? 17 : 0;
  int w = step ? 10 : width, h = step ? 8 : height;
  for (int y = y0; y < y0 + h; ++y)
    for (int x = x0; x < x0 + w; ++x)
      image[y * width + x] = 0xff000000u | (x << 16) | (y << 8) | (0xe0 + step);
  struct wl_buffer *buffer =
      make_buffer(image, width, height, WL_SHM_FORMAT_XRGB8888);
  wp_viewport_set_destination(viewport, logical_w, logical_h);
  if (crop)
    wp_viewport_set_source(
        viewport, wl_fixed_from_int(width / 4), wl_fixed_from_int(height / 4),
        wl_fixed_from_int(width / 2), wl_fixed_from_int(height / 2));
  else
    wp_viewport_set_source(viewport, -256, -256, -256, -256);
  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; ++x) {
      uint32_t color =
          crop ? image[(height / 4 + y / 2) * width + width / 4 + x / 2]
               : image[y * width + x];
      uint8_t *pixel = expected + (y * width + x) * 4;
      pixel[0] = color >> 16;
      pixel[1] = color >> 8;
      pixel[2] = color;
      pixel[3] = 255;
    }
  }
  wl_surface_attach(client.surface, buffer, 0, 0);
  wl_surface_damage_buffer(client.surface, x0, y0, w, h);
  commit(buffer);
}

static void check_frame_events(void) {
  const uint32_t color = 0xff1e2d3c;
  struct wl_buffer *buffer = make_buffer(&color, 1, 1, WL_SHM_FORMAT_XRGB8888);
  wp_viewport_set_destination(viewport, logical_w, logical_h);
  wl_surface_attach(client.surface, buffer, 0, 0);
  wl_surface_damage_buffer(client.surface, 0, 0, 1, 1);
  request_feedback();
  int acquire = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), fence;
  CHECK(acquire >= 0);
  CHECK(!select_dmabuf_with_fence(consumer, 1, acquire));
  usleep(50000);
  /* The server continues to process roundtrips but must not write yet. */
  dispatch();
  CHECK(!frame_done && !refresh_ns && !mapping[1][0]);
  CHECK(!eventfd_write(acquire, 1));
  close(acquire);
  CHECK(wait_render_done(consumer, -1, &fence) == 1 && fence == -1);
  CHECK(!memcmp(mapping[1], (uint8_t[]){0x1e, 0x2d, 0x3c, 0xff}, 4));
  WAIT(frame_done);
  CHECK(!refresh_ns);
  CHECK(!display_queue_result(consumer, true));
  WAIT(refresh_ns); /* No next buffer selected. */

  /* A callback with no damage or presentation request does not depend on
   * queue rotation. The panel is still holding every slot here. */
  static const struct wl_callback_listener callback = {.done = done};
  for (int i = 0; i < 3; ++i) {
    frame_done = false;
    wl_callback_add_listener(wl_surface_frame(client.surface), &callback, NULL);
    wl_surface_commit(client.surface);
    WAIT(frame_done);
  }

  expect_drop = true;
  request_feedback();
  CHECK(!select_dmabuf(consumer, 2));
  WAIT(frame_done);
  CHECK(wait_render_done(consumer, -1, &fence) == 1 && fence == -1);
  CHECK(!display_queue_result(consumer, false));
  WAIT(got_drop);
  CHECK(!refresh_ns);
  expect_drop = false;

  /* Restore the dropped picture on every slot. Then a damage-free commit
   * must send the acquire dependency back with no CPU write. */
  for (int i = 0; i < SLOTS; i++) {
    request_feedback();
    CHECK(!select_dmabuf(consumer, i));
    WAIT(frame_done);
    CHECK(wait_render_done(consumer, -1, &fence) == 1 && fence == -1);
    CHECK(!display_queue_result(consumer, true));
    WAIT(refresh_ns);
    CHECK(mapping[i][0] == 0x1e);
  }
  acquire = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  CHECK(acquire >= 0);
  CHECK(!select_dmabuf_with_fence(consumer, 0, acquire));
  /* A callback must also leave a selected slot and its acquire fence alone. */
  frame_done = false;
  wl_callback_add_listener(wl_surface_frame(client.surface), &callback, NULL);
  wl_surface_commit(client.surface);
  WAIT(frame_done);
  request_feedback();
  WAIT(frame_done);
  CHECK(wait_render_done(consumer, -1, &fence) == 1 && fence >= 0);
  CHECK(!display_queue_result(consumer, true));
  dispatch();
  CHECK(!refresh_ns);
  CHECK(!eventfd_write(acquire, 1));
  WAIT(refresh_ns);
  CHECK(poll(&(struct pollfd){.fd = fence, .events = POLLIN}, 1, 0) == 1);
  close(fence);
  close(acquire);

  /* No stale acknowledgement may cross a connection boundary. */
  expect_drop = true;
  request_feedback();
  CHECK(!select_dmabuf(consumer, 1));
  WAIT(frame_done);
  CHECK(wait_render_done(consumer, -1, &fence) == 1 && fence == -1);
  detach_panel();
  WAIT(got_drop);
  CHECK(!refresh_ns);
  expect_drop = false;
  wl_buffer_destroy(buffer);
  manual_panel = frame_events = false;
  attach_panel(WIDTH, HEIGHT, false);
  WAIT(refresh_mhz == 60000);
}

static void overlay(void) {
  uint8_t background[sizeof(expected)];
  memcpy(background, expected, sizeof(background));
  struct wl_surface *child = wl_compositor_create_surface(client.compositor);
  struct wl_subsurface *sub =
      wl_subcompositor_get_subsurface(subcompositor, child, client.surface);
  struct wp_viewport *view = wp_viewporter_get_viewport(viewporter, child);
  const uint32_t red = 0x80800000u;
  struct wl_buffer *buffer = make_buffer(&red, 1, 1, WL_SHM_FORMAT_ARGB8888);
  wl_subsurface_set_position(sub, 12, 14);
  wp_viewport_set_destination(view, 8, 10);
  wl_surface_attach(child, buffer, 0, 0);
  wl_surface_damage_buffer(child, 0, 0, 1, 1);
  wl_surface_commit(child);
  /* Synchronized child, 150% zoom. The destination is 12 by 15 pixels. */
  for (int y = 21; y < 36; ++y) {
    for (int x = 18; x < 30; ++x) {
      uint8_t *p = expected + (y * width + x) * 4;
      for (int i = 0; i < 3; ++i)
        p[i] = (p[i] * 127 + 127) / 255 + (i == 0 ? 128 : 0);
    }
  }
  commit(buffer);
  /* Reordering is part of the parent commit. A desynchronized child update
   * in between still appears above the parent, in the previous order. */
  wl_subsurface_set_desync(sub);
  wl_subsurface_place_below(sub, client.surface);
  const uint32_t green = 0xff00ff00u;
  buffer = make_buffer(&green, 1, 1, WL_SHM_FORMAT_XRGB8888);
  wl_surface_attach(child, buffer, 0, 0);
  wl_surface_damage_buffer(child, 0, 0, 1, 1);
  wl_surface_commit(child);
  for (int y = 21; y < 36; ++y)
    for (int x = 18; x < 30; ++x)
      memcpy(expected + (y * width + x) * 4, (uint8_t[]){0, 255, 0, 255}, 4);
  WAIT(matches());
  memcpy(expected, background, sizeof(background));
  commit(buffer);
  wl_subsurface_place_above(sub, client.surface);
  wl_subsurface_place_below(sub, client.surface);
  commit(NULL);
  wl_subsurface_place_above(sub, client.surface);
  wl_subsurface_place_above(sub, client.surface);
  for (int y = 21; y < 36; ++y)
    for (int x = 18; x < 30; ++x)
      memcpy(expected + (y * width + x) * 4, (uint8_t[]){0, 255, 0, 255}, 4);
  commit(NULL);
  wl_subsurface_place_below(sub, client.surface);
  wp_viewport_destroy(view);
  wl_subsurface_destroy(sub);
  wl_surface_destroy(child);
}

static void released(void *data, struct wl_buffer *buffer) {
  (void)buffer;
  ++*(unsigned *)data;
}

static void check_scale(void) {
  /* Some zoom factors do not divide the glass size. A logical full-screen
   * surface still has to cover the last physical row and column. */
  const uint32_t pixel = 0xff5a3c81;
  struct wl_buffer *buffer = make_buffer(&pixel, 1, 1, WL_SHM_FORMAT_XRGB8888);
  for (size_t i = 0; i < sizeof(expected); i += 4)
    memcpy(expected + i, (const uint8_t[]){0x5a, 0x3c, 0x81, 0xff}, 4);
  wp_viewport_set_destination(viewport, logical_w, logical_h);
  static const struct wl_buffer_listener listener = {.release = released};
  unsigned releases = 0;
  wl_buffer_add_listener(buffer, &listener, &releases);
  /* Reattaching the same buffer must not release the current image. */
  for (int i = 0; i < 2; ++i) {
    wl_surface_attach(client.surface, buffer, 0, 0);
    wl_surface_damage_buffer(client.surface, 0, 0, 1, 1);
    commit(NULL);
    CHECK(!releases);
  }
  struct wl_buffer *next = make_buffer(&pixel, 1, 1, WL_SHM_FORMAT_XRGB8888);
  wl_surface_attach(client.surface, next, 0, 0);
  wl_surface_damage_buffer(client.surface, 0, 0, 1, 1);
  commit(next);
  WAIT(releases == 1);
  wl_buffer_destroy(buffer);
}

static void check_idle(bool legacy) {
  pthread_mutex_lock(&snapshot_lock);
  CHECK(slots_seen == (1u << SLOTS) - 1);
  idle = true;
  pthread_mutex_unlock(&snapshot_lock);
  /* Cross the previous five-second limit. The compatible connection needs
   * no queueBuffer equivalent. The legacy connection must keep its image. */
  usleep(5600000);
  pthread_mutex_lock(&snapshot_lock);
  idle = false;
  CHECK(!stale_frame &&
        (legacy ? idle_frames > 0 && idle_frames < 12 : idle_frames == 0));
  pthread_mutex_unlock(&snapshot_lock);
  CHECK(!atomic_load(&channel_lost) && matches());
}

/* audio.py starts a private graph only after the compositor has connected.
 * Check real, ordered stereo samples on the APK side (not just node names). */
static void check_audio(int stage) {
  int fd = dup_display_audio_fd(consumer);
  CHECK(fd >= 0);
  const struct {
    struct audio_msg header;
    struct audio_format format;
  } format = {{AUDIO_MSG_FORMAT, sizeof(struct audio_format)},
              {48000, 2, AUDIO_FORMAT_S16LE, AUDIO_ROLE_PLAYBACK, 480}};
  CHECK(send(fd, &format, sizeof(format), MSG_NOSIGNAL) == sizeof(format));
  /* Use synthetic mono samples on the reverse channel. The test graph has
   * no hardware devices and pw-cat targets only our virtual source. */
  struct {
    struct audio_msg header;
    int16_t samples[4800];
  } mic = {.header = {AUDIO_MSG_PCM, 4800 * sizeof(int16_t)}};
  for (unsigned i = 0; i < 4800; ++i)
    mic.samples[i] = stage * 1500;
  CHECK(send(fd, &mic, sizeof(mic), MSG_NOSIGNAL) == sizeof(mic));
  printf("audio %d %s\n", stage, directory);
  fflush(stdout);
  int64_t deadline = now_ms() + 8000;
  int count = 0;
  while (count < 512 && now_ms() < deadline) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    if (poll(&p, 1, 50) == 0) {
      dispatch();
      continue;
    }
    struct {
      struct audio_msg header;
      int16_t samples[32768];
    } packet;
    ssize_t len = recv(fd, &packet, sizeof(packet), MSG_DONTWAIT);
    CHECK(len > (ssize_t)sizeof(packet.header));
    CHECK(packet.header.type == AUDIO_MSG_PCM && packet.header.size % 4 == 0 &&
          packet.header.size == (size_t)len - sizeof(packet.header));
    for (unsigned i = 0; i < packet.header.size / sizeof(int16_t); i += 2) {
      int left = packet.samples[i], right = packet.samples[i + 1];
      if (abs(left - stage * 3000) < 100 && abs(right + stage * 2000) < 100)
        ++count;
    }
  }
  close(fd);
  CHECK(count >= 512);
  /* Keep the sink alive until pw-cat has drained the rest of the stream. */
  CHECK(getchar() == '0' + stage);
}

static void check_socket(char **argv) {
  struct stat before, after;
  CHECK(!stat(socket_path, &before));
  contender_pid = launch(argv);
  CHECK(joined(&contender_pid, false));
  CHECK(!stat(socket_path, &after) && before.st_ino == after.st_ino);
  struct wl_display *second = wl_display_connect(SOCKET_NAME);
  CHECK(second && wl_display_roundtrip(second) >= 0);
  wl_display_disconnect(second);
}

/* An unsolicited secondary output must not consume the input that follows
 * its ancillary record. Closing all copies of the peer wakes the sender. */
static void check_unused_resources(void) {
  display_ctx *secondary;
  int fds[DISPLAY_DIRECT_FDS];
  CHECK(!create_display_ctx_direct(&secondary, fds));
  CHECK(!send_display_resources(consumer, 7, 1, fds));
  for (int i = 0; i < DISPLAY_DIRECT_FDS; ++i)
    close(fds[i]);
  struct pollfd probe = {.fd = get_data_fd(secondary), .events = POLLIN};
  CHECK(poll(&probe, 1, 2000) == 1 && (probe.revents & POLLHUP));
  disconnect(secondary);
}

static struct wl_display *connect_wayland(void) {
  int64_t end = now_ms() + 5000;
  struct wl_display *connection;
  while (!(connection = wl_display_connect(SOCKET_NAME))) {
    CHECK(now_ms() < end);
    usleep(3000);
  }
  return connection;
}

static void check_isolation(char *program) {
  /* A second producer HELLO would evict the first producer. Put a private
   * listener in place of an existing session and check that a missing
   * explicit endpoint never causes a connection to the environment path. */
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", endpoint);
  int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  CHECK(listener >= 0 &&
        !bind(listener, (struct sockaddr *)&addr, sizeof(addr)));
  CHECK(!listen(listener, 4));
  char missing[sizeof(endpoint)];
  snprintf(missing, sizeof(missing), "%s/missing", directory);
  char *args[] = {program,      "--socket",   SOCKET_NAME,
                  "--renderer", "cpu",        "--anland-socket",
                  missing,      "--no-audio", NULL};
  compositor_pid = launch(args);
  display = connect_wayland();
  CHECK(wl_display_roundtrip(display) >= 0);
  struct pollfd probe = {.fd = listener, .events = POLLIN};
  CHECK(poll(&probe, 1, 450) == 0); /* Initial attempt and two retries. */
  CHECK(wl_display_roundtrip(display) >= 0);
  wl_display_disconnect(display);
  CHECK(!kill(compositor_pid, SIGTERM) && joined(&compositor_pid, true));
  close(listener);
}

static void relay_step(int fd, unsigned step) {
  unsigned reply;
  CHECK(write(fd, &step, sizeof(step)) == sizeof(step));
  CHECK(read(fd, &reply, sizeof(reply)) == sizeof(reply) && reply == step);
}

static void relay_text(char *text, uint32_t rate) {
  const struct InputEvent event = {.type = INPUT_TYPE_TEXT_INPUT,
                                   .text_input.size = strlen(text)};
  CHECK(!push_input_event_with_length(consumer, &event, text, strlen(text)));
  /* A refresh on the same stream confirms the host processed this text. */
  const struct InputEvent hz = {.type = INPUT_TYPE_DISPLAY_REFRESH,
                                .display.refresh_mhz = rate};
  CHECK(!push_input_event(consumer, &hz));
  WAIT(refresh_mhz == (int)rate);
}

static void check_relay(void) {
  int control[2];
  CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, control));
  CHECK(!fcntl(control[0], F_SETFD, FD_CLOEXEC));
  char number[24];
  snprintf(number, sizeof(number), "%d", control[1]);
  char *helper[] = {"/proc/self/exe", "--relay-helper", number, NULL};
  contender_pid = launch(helper);
  close(control[1]);
  relay_step(control[0], 0);
  relay_text("disabled", 90000);
  relay_step(control[0], 1);

  char stale[] = "previous input field";
  const struct InputEvent event = {.type = INPUT_TYPE_TEXT_INPUT,
                                   .text_input.size = sizeof(stale) - 1};
  int fd = dup_display_data_fd(consumer);
  CHECK(fd >= 0 && !push_input_event_with_length(consumer, &event, stale, 3));
  int queued;
  int64_t deadline = now_ms() + 2500;
  do {
    dispatch();
    CHECK(!ioctl(fd, TIOCOUTQ, &queued) && now_ms() < deadline);
  } while (queued);
  relay_step(control[0], 2);
  size_t rest = sizeof(stale) - 4;
  CHECK(send(fd, stale + 3, rest, MSG_NOSIGNAL) == (ssize_t)rest);
  close(fd);
  relay_text("中文測試Aa9", 60000);
  relay_step(control[0], 3);
  wl_surface_attach(client.surface, NULL, 0, 0);
  wl_surface_commit(client.surface);
  dispatch();
  relay_text("not focused", 90000);
  relay_step(control[0], 4);
  close(control[0]);
  CHECK(joined(&contender_pid, true));
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--relay-helper"))
    return relay_test_client(atoi(argv[2]), SOCKET_NAME);
  char *renderer = "cpu";
  bool legacy = false;
#ifdef AW_TEST_GBM
  if (argc == 4 && !strcmp(argv[3], "--gbm")) {
    if (!gpu_panel_open()) {
      fprintf(stderr, "SKIP no linear GBM render device\n");
      return 77;
    }
    use_gbm = true;
    frame_events = true;
    renderer = "gles";
    --argc;
  }
#endif
  if (argc == 4 && !strcmp(argv[3], "--legacy-consumer")) {
    legacy_consumer = true;
    legacy = true;
    --argc;
  } else if (argc == 4 && !strcmp(argv[3], "--legacy-keepalive")) {
    legacy = true;
    --argc;
  }
  CHECK((argc == 3 || argc == 4) && mkdtemp(directory));
  snprintf(endpoint, sizeof(endpoint), "%s/display", directory);
  snprintf(socket_path, sizeof(socket_path), "%s/" SOCKET_NAME, directory);
  CHECK(!atexit(cleanup));
  CHECK(!setenv("XDG_RUNTIME_DIR", directory, 1));
  CHECK(!setenv("ANLAND_SOCKET", endpoint, 1));
  unsetenv("WAYLAND_SOCKET");
  if (argc == 4 && !strcmp(argv[3], "--isolation")) {
    check_isolation(argv[2]);
    return EXIT_SUCCESS;
  }
  bool local_only = argc == 4 && !strcmp(argv[3], "--no-clipboard");
  if (argc == 4 && !strcmp(argv[3], "--frame-events"))
    manual_panel = frame_events = true;
  bool ime_keys = argc == 4 && !strcmp(argv[3], "--ime-keys");
  bool palm = argc == 4 && !strcmp(argv[3], "--palm-rejection");
  bool relay = argc == 4 && !strcmp(argv[3], "--relay");
  bool audio = argc == 4 && !strcmp(argv[3], "--audio");
  bool color = false;
#ifdef AW_COLOR_MANAGEMENT
  color = argc == 4 && !strcmp(argv[3], "--color");
#endif
  bool nested = false;
#ifdef AW_NESTED_CLIPBOARD
  nested = argc == 4 && !strcmp(argv[3], "--nested-clipboard");
#endif
  if (audio) {
    CHECK(!setenv("PIPEWIRE_RUNTIME_DIR", directory, 1));
    unsetenv("PIPEWIRE_REMOTE");
    unsetenv("ANLAND_DISABLE_AUDIO");
  }
  char *zoom = argc == 4 && argv[3][0] != '-' ? argv[3] : "150";
  CHECK(argc != 4 || argv[3][0] != '-' || local_only || ime_keys || relay ||
        audio || nested || color || manual_panel || palm);
  int percent = atoi(zoom);
  CHECK(percent >= 75 && percent <= 300);
  char *daemon_args[] = {argv[1], endpoint, NULL};
  char path[64];
  if (relay)
    snprintf(path, sizeof(path), "/proc/%d/exe", getpid());
  if (nested)
    snprintf(path, sizeof(path), "%s/inner", directory);
  char *extra = legacy_consumer ? NULL
                : legacy        ? "--legacy-keepalive"
                : relay ? "--ime-fcitx"
                        : (local_only || ime_keys || nested || palm ? argv[3] : NULL);
  char *server_args[] = {argv[2],     "--anland-socket",
                         endpoint,    "--socket",
                         SOCKET_NAME, "--renderer",
                         renderer,    "--scale",
                         zoom,        audio ? NULL : "--no-audio",
                         extra,       relay || nested ? path : NULL,
                         NULL};
  daemon_pid = launch(daemon_args);
  if (local_only) {
    int64_t until = now_ms() + 3000;
    while (access(endpoint, F_OK)) {
      CHECK(now_ms() < until);
      usleep(2000);
    }
  } else {
    attach_panel(WIDTH, HEIGHT, false);
  }
  compositor_pid = launch(server_args);
  if (manual_panel)
    start_manual_panel();
  display = connect_wayland();
  static const struct wl_registry_listener globals = {.global = bind_global};
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &globals, NULL);
  dispatch();
  CHECK(client.compositor && subcompositor && shm && shell && viewporter &&
        scales && client.seat && client.tablets && presentation && output &&
        client.data && client.text && client.constraints && client.relative &&
        client.gestures);
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)output, observe_output,
                                 NULL, NULL));
  static const struct xdg_surface_listener xdg_events = {.configure =
                                                             configure};
  static const struct xdg_toplevel_listener top_events = {.configure = sized};
  static const struct wp_fractional_scale_v1_listener scale_events = {
      .preferred_scale = preferred};
  client.surface = wl_compositor_create_surface(client.compositor);
  struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(shell, client.surface);
  xdg_surface_add_listener(xdg, &xdg_events, NULL);
  struct xdg_toplevel *top = xdg_surface_get_toplevel(xdg);
  xdg_toplevel_add_listener(top, &top_events, NULL);
  struct wp_fractional_scale_v1 *density =
      wp_fractional_scale_manager_v1_get_fractional_scale(scales,
                                                          client.surface);
  wp_fractional_scale_v1_add_listener(density, &scale_events, NULL);
  viewport = wp_viewporter_get_viewport(viewporter, client.surface);
  wl_surface_commit(client.surface);
  if (local_only) {
    /* Configure before the APK appears. Its real mode must reach even
     * clients that have not submitted their first buffer yet. */
    WAIT(logical_w > 0 && logical_h > 0);
    attach_panel(WIDTH, HEIGHT, false);
  }
  WAIT(logical_w == width * 100 / percent &&
       logical_h == height * 100 / percent &&
       scale == (uint32_t)(percent > 100 ? percent : 100) * 120 / 100 &&
       output_w == logical_w && output_h == logical_h && refresh_mhz == 60000);
  if (manual_panel)
    check_frame_events();
  check_scale();
  if (palm)
    check_palm_rejection(consumer, &client);
#ifdef AW_COLOR_MANAGEMENT
  if (color)
    check_color(SOCKET_NAME);
#endif
  if (local_only)
    check_text(consumer, &client, true);
  if (ime_keys)
    check_ime_keys(consumer, &client);
  if (relay)
    check_relay();
#ifdef AW_NESTED_CLIPBOARD
  if (nested)
    check_nested(consumer, client.surface);
#endif
  if (audio) {
    check_audio(1);
    detach_panel();
    attach_panel(WIDTH, HEIGHT, false);
    WAIT(matches());
    check_audio(2);
    check_audio(3);
  }
  if (argc == 3) {
    submit(0, false);
    check_socket(server_args);
    for (int i = 1; i <= 6; ++i)
      submit(i, false);
    overlay();
    submit(0, true);
    submit(0, false);
    check_idle(legacy);
    submit(1, false);

    /* Apply an Android refresh change without a new buffer set. */
    const struct InputEvent hz = {.type = INPUT_TYPE_DISPLAY_REFRESH,
                                  .display.refresh_mhz = 90000};
    CHECK(!push_input_event(consumer, &hz));
    WAIT(refresh_mhz == 90000);
    submit(2, false);
    detach_panel();
    attach_panel(WIDTH, HEIGHT, false);
    /* No new Wayland commit. The old image must be restored on its own. */
    WAIT(refresh_mhz == 60000 && matches());
    check_unused_resources();
    check_text(consumer, &client, false);
    check_input(consumer, &client);
    detach_panel();
    attach_panel(HEIGHT, WIDTH, true);
    WAIT(logical_w == width * 100 / percent &&
         logical_h == height * 100 / percent && output_w == logical_w &&
         output_h == logical_h);
    check_releases();
    submit(0, false);
    submit(1, false);

    detach_panel();
    CHECK(!kill(daemon_pid, SIGTERM) && joined(&daemon_pid, true));
    /* The existing Wayland client remains responsive without the daemon. */
    CHECK(wl_display_roundtrip(display) >= 0);
    daemon_pid = launch(daemon_args);
    attach_panel(HEIGHT, WIDTH, false);
    WAIT(matches());
    submit(2, false);
  }
  xdg_toplevel_destroy(top);
  xdg_surface_destroy(xdg);
  wp_fractional_scale_v1_destroy(density);
  wp_viewport_destroy(viewport);
  wl_surface_destroy(client.surface);
#ifdef AW_TEST_GBM
  if (use_gbm)
    gpu_panel_close();
#endif
  zwp_pointer_gestures_v1_release(client.gestures);
  zwp_relative_pointer_manager_v1_destroy(client.relative);
  zwp_pointer_constraints_v1_destroy(client.constraints);
  zwp_tablet_manager_v2_destroy(client.tablets);
  zwp_text_input_manager_v3_destroy(client.text);
  wl_data_device_manager_destroy(client.data);
  wl_output_release(output);
  wl_seat_release(client.seat);
  wp_presentation_destroy(presentation);
  wp_fractional_scale_manager_v1_destroy(scales);
  wp_viewporter_destroy(viewporter);
  xdg_wm_base_destroy(shell);
  wl_shm_destroy(shm);
  wl_subcompositor_destroy(subcompositor);
  wl_compositor_destroy(client.compositor);
  wl_registry_destroy(registry);
  dispatch();
  wl_display_disconnect(display);
  detach_panel();
  CHECK(!kill(compositor_pid, SIGTERM) && joined(&compositor_pid, true));
  CHECK(!kill(daemon_pid, SIGTERM) && joined(&daemon_pid, true));
  return EXIT_SUCCESS;
}
