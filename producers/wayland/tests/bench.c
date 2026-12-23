/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Manual benchmark. The private Android panel and Wayland client use the same
 * public interfaces as integration.c. A pointer coordinate carries a serial
 * which the client paints into a 32x32 square. The panel timestamps only the
 * first completed buffer containing each serial, after waiting for its fence.
 * This measures handoff to a readable buffer, not physical scanout. */
#define _GNU_SOURCE
#include "test.h"
#include "xdg-shell-client-protocol.h"
#ifdef AW_TEST_GBM
#include "gbm_panel.h"
#endif

#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SECOND INT64_C(1000000000)
#define SOCKET_NAME "wayland-bench"
enum { SLOTS = 3, PATCH = 32, WARMUP = 12 };
static int width = 1920, height = 1080, hz = 60, max_fps, frames = 240,
           period = 1;
static int idle_ms = 6000;
static bool gbm, dmabuf, jitter, stats, fixed_pacing, frame_events;
static char directory[] = "/tmp/aw-bench-XXXXXX", endpoint[80], path[80];
static pid_t daemon_pid, compositor_pid;
static display_ctx *consumer;
static struct wl_display *display;
static struct sample {
  int64_t input, motion, commit, pixel;
} *samples;

static int64_t timestamp(clockid_t clock) {
  struct timespec ts;
  CHECK(!clock_gettime(clock, &ts));
  return ts.tv_sec * SECOND + ts.tv_nsec;
}

int64_t now_ms(void) { return timestamp(CLOCK_MONOTONIC) / 1000000; }

static void sleep_until(int64_t ns) {
  struct timespec ts = {.tv_sec = ns / SECOND, .tv_nsec = ns % SECOND};
  int rc;
  do {
    rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
  } while (rc == EINTR);
  CHECK(!rc);
}

static pid_t launch(char *const argv[]) {
  pid_t parent = getpid(), child = fork();
  CHECK(child >= 0);
  if (!child) {
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
      _exit(126);
    execv(argv[0], argv);
    _exit(127);
  }
  return child;
}

static void cleanup(void) {
  pid_t children[] = {compositor_pid, daemon_pid};
  for (int i = 0; i < 2; ++i) {
    if (children[i] > 0) {
      kill(children[i], SIGKILL);
      waitpid(children[i], NULL, 0);
    }
  }
  unlink(endpoint);
  unlink(path);
  char lock[sizeof(path) + 5];
  snprintf(lock, sizeof(lock), "%s.lock", path);
  unlink(lock);
  rmdir(directory);
}

static void stop(pid_t *child) {
  CHECK(!kill(*child, SIGTERM));
  int status;
  int64_t end = now_ms() + 2000;
  while (!waitpid(*child, &status, WNOHANG)) {
    CHECK(now_ms() < end);
    usleep(1000);
  }
  *child = 0;
  CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}

static int buffers[SLOTS], stride;
static const uint8_t *mapping[SLOTS];
static atomic_int last_pixel, submissions;
static atomic_bool lost;
static pthread_t reader;

static void *read_panel(void *unused) {
  (void)unused;
  int slot = 0;
  while (!select_dmabuf(consumer, slot)) {
    int fence;
    int rc = wait_render_done(consumer, -1, &fence);
    if (rc < 0)
      break;
    if (!rc) {
      usleep(1000);
      continue;
    }
    /* Model queueBuffer accepting the dependency before the consumer reads
     * pixels. Timestamp the pixels only after the actual fence below. */
    if (frame_events) {
      CHECK(display_frame_events_active(consumer));
      CHECK(!display_queue_result(consumer, true));
    }
#ifdef AW_TEST_GBM
    if (gbm)
      gpu_panel_begin(buffers[slot], fence);
    else
#endif
      CHECK(fence < 0);
    const uint8_t *p = mapping[slot] + (height / 2) * stride + (width / 2) * 4;
    /* Anland format 1 is RGBA. Ignore blank output before the first map. */
    int id = (p[0] << 8) | p[1];
    bool valid = p[2] == 0xa5 && p[3] == 0xff;
    int64_t received = timestamp(CLOCK_MONOTONIC);
    int previous = atomic_load(&last_pixel);
    if (valid || previous) {
      CHECK(valid && id >= previous && id <= frames + WARMUP);
      CHECK(!memcmp(p, p - (PATCH / 2) * (stride + 4), 4));
      CHECK(!memcmp(p, p + (PATCH / 2 - 1) * (stride + 4), 4));
    }
#ifdef AW_TEST_GBM
    if (gbm)
      gpu_panel_end(buffers[slot]);
#endif
    ++submissions;
    if (valid && id > previous) {
      samples[id].pixel = received;
      atomic_store(&last_pixel, id);
    }
    slot = (slot + 1) % SLOTS;
  }
  atomic_store(&lost, true);
  return NULL;
}

static void attach_panel(void) {
  int64_t end = now_ms() + 3000;
  const uint32_t caps = DISPLAY_CAPABILITY_IDLE_WAIT |
                        (frame_events ? DISPLAY_CAPABILITY_FRAME_EVENTS : 0);
  while (connect_to_deamon_with_capabilities(&consumer, endpoint, caps)) {
    CHECK(now_ms() < end);
    usleep(2000);
  }
  CHECK(!set_screen_info(consumer, width, height, 1, hz * 1000));
  struct buf_info info[SLOTS];
  stride = width * 4;
  for (int i = 0; i < SLOTS; ++i) {
#ifdef AW_TEST_GBM
    if (gbm) {
      int pitch;
      buffers[i] = gpu_panel_slot(width, height, &pitch);
      CHECK(!i || pitch == stride);
      stride = pitch;
    } else
#endif
    {
      buffers[i] = memfd_create("bench-panel", MFD_CLOEXEC);
      CHECK(buffers[i] >= 0 && !ftruncate(buffers[i], stride * height));
    }
    mapping[i] =
        mmap(NULL, stride * height, PROT_READ, MAP_SHARED, buffers[i], 0);
    CHECK(mapping[i] != MAP_FAILED);
    info[i] = (struct buf_info){
        .width = width, .height = height, .format = 1, .stride = stride};
  }
  CHECK(!push_dmabufs(consumer, buffers, info, SLOTS));
  CHECK(!pthread_create(&reader, NULL, read_panel, NULL));
}

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct wl_output *output;
static struct xdg_wm_base *shell;
static struct wl_surface *surface;
static struct wl_pointer *pointer;
static struct xdg_surface *xdg;
static struct xdg_toplevel *top;
static bool configured, mode;
static int sent, committed;
static struct window_buffer {
  struct wl_buffer *buffer;
  uint32_t *pixels;
  int fd, stride;
  bool busy;
} pool[SLOTS];

void dispatch(void) {
  CHECK(!atomic_load(&lost) && wl_display_roundtrip(display) >= 0);
  usleep(1000);
}

static void bind_global(void *data, struct wl_registry *registry, uint32_t id,
                        const char *name, uint32_t version) {
  (void)data;
#define BIND(obj, iface, rev)                                                  \
  if (!strcmp(name, #iface)) {                                                 \
    CHECK(version >= rev);                                                     \
    obj = wl_registry_bind(registry, id, &iface##_interface, rev);             \
  }
  BIND(compositor, wl_compositor, 4)
  BIND(shm, wl_shm, 1)
  BIND(seat, wl_seat, 7)
  BIND(output, wl_output, 3)
  BIND(shell, xdg_wm_base, 1)
#undef BIND
#ifdef AW_TEST_GBM
  if (gbm && !strcmp(name, "zwp_linux_dmabuf_v1"))
    gpu_panel_bind(registry, id, version);
#endif
}

static void release_buffer(void *data, struct wl_buffer *buffer) {
  (void)buffer;
  ((struct window_buffer *)data)->busy = false;
}

static void draw(int id) {
  struct window_buffer *b = &pool[id % SLOTS];
  CHECK(!b->busy);
  b->busy = true;
  int x0 = (width - PATCH) / 2, y0 = (height - PATCH) / 2;
#ifdef AW_TEST_GBM
  if (dmabuf)
    gpu_window_access(b->fd, false);
#endif
  for (int y = y0; y < y0 + PATCH; ++y)
    for (int x = x0; x < x0 + PATCH; ++x)
      b->pixels[y * (b->stride / 4) + x] = 0xff0000a5u | ((uint32_t)id << 8);
#ifdef AW_TEST_GBM
  if (dmabuf)
    gpu_window_access(b->fd, true);
#endif
  wl_surface_attach(surface, b->buffer, 0, 0);
  if (id == 1)
    wl_surface_damage_buffer(surface, 0, 0, width, height);
  else
    wl_surface_damage_buffer(surface, x0, y0, PATCH, PATCH);
  samples[id].commit = timestamp(CLOCK_MONOTONIC);
  wl_surface_commit(surface);
  CHECK(wl_display_flush(display) >= 0);
  committed = id;
}

static int observe(const void *data, void *obj, uint32_t opcode,
                   const struct wl_message *msg, union wl_argument *args) {
  (void)data;
  (void)opcode;
  if (obj == output && !strcmp(msg->name, "mode") &&
      (args[0].u & WL_OUTPUT_MODE_CURRENT)) {
    int expected_hz = max_fps > 0 && max_fps < hz ? max_fps : hz;
    mode = args[1].i == width && args[2].i == height &&
           args[3].i == expected_hz * 1000;
  } else if (obj == xdg && !strcmp(msg->name, "configure")) {
    xdg_surface_ack_configure(xdg, args[0].u);
    configured = true;
  } else if (obj == pointer && !strcmp(msg->name, "motion")) {
    int id = wl_fixed_to_int(args[1].f) + width * wl_fixed_to_int(args[2].f);
    CHECK(id == sent && id > committed);
    samples[id].motion = timestamp(CLOCK_MONOTONIC);
    draw(id);
  }
  return 0;
}

static void open_window(void) {
  int64_t end = now_ms() + 5000;
  while (!(display = wl_display_connect(SOCKET_NAME))) {
    CHECK(now_ms() < end);
    usleep(3000);
  }
  static const struct wl_registry_listener globals = {.global = bind_global};
  struct wl_registry *registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &globals, NULL);
  dispatch();
  CHECK(compositor && shm && seat && output && shell);
  wl_registry_destroy(registry);
  pointer = wl_seat_get_pointer(seat);
  surface = wl_compositor_create_surface(compositor);
  xdg = xdg_wm_base_get_xdg_surface(shell, surface);
  top = xdg_surface_get_toplevel(xdg);
  CHECK(
      !wl_proxy_add_dispatcher((struct wl_proxy *)output, observe, NULL, NULL));
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)xdg, observe, NULL, NULL));
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)pointer, observe, NULL,
                                 NULL));
  wl_surface_commit(surface);
  WAIT(configured && mode);
  static const struct wl_buffer_listener listener = {.release = release_buffer};
  for (int i = 0; i < SLOTS; ++i) {
    struct window_buffer *b = &pool[i];
    b->stride = width * 4;
    b->fd = -1;
#ifdef AW_TEST_GBM
    if (dmabuf) {
      b->fd = gpu_window_slot(width, height, &b->stride);
      b->pixels =
          mmap(NULL, b->stride * height, PROT_WRITE, MAP_SHARED, b->fd, 0);
      CHECK(b->pixels != MAP_FAILED);
      gpu_window_access(b->fd, false);
      memset(b->pixels, 0x33, b->stride * height);
      gpu_window_access(b->fd, true);
      b->buffer = gpu_window_import(b->fd, width, height, b->stride);
    } else
#endif
    {
      int bytes = b->stride * height;
      int fd = memfd_create("bench-window", MFD_CLOEXEC);
      CHECK(fd >= 0 && !ftruncate(fd, bytes));
      b->pixels = mmap(NULL, bytes, PROT_WRITE, MAP_SHARED, fd, 0);
      CHECK(b->pixels != MAP_FAILED);
      memset(b->pixels, 0x33, bytes);
      struct wl_shm_pool *p = wl_shm_create_pool(shm, fd, bytes);
      close(fd);
      b->buffer = wl_shm_pool_create_buffer(p, 0, width, height, b->stride,
                                            WL_SHM_FORMAT_XRGB8888);
      wl_shm_pool_destroy(p);
    }
    wl_buffer_add_listener(b->buffer, &listener, b);
  }
  draw(1);
  WAIT(atomic_load(&last_pixel) == 1);
}

static void send_motion(int id) {
  struct InputEvent event = {
      .type = INPUT_TYPE_POINTER_MOTION,
      .pointer_motion = {.x = id % width, .y = id / width}};
  sent = id;
  samples[id].input = timestamp(CLOCK_MONOTONIC);
  CHECK(!push_input_event(consumer, &event));
  /* Dispatch immediately. A round trip or an artificial polling sleep here
   * would dominate input latency. Do not wait for panel completion. */
  int64_t end = now_ms() + 3000;
  while (committed != id) {
    struct pollfd fd = {.fd = wl_display_get_fd(display), .events = POLLIN};
    CHECK(!atomic_load(&lost) && now_ms() < end && poll(&fd, 1, 3000) == 1);
    CHECK(wl_display_dispatch(display) >= 0);
  }
}

struct counters {
  int64_t wall, compositor, daemon;
  int submits;
};

static struct counters snapshot(void) {
  clockid_t server_clock, daemon_clock;
  CHECK(!clock_getcpuclockid(compositor_pid, &server_clock));
  CHECK(!clock_getcpuclockid(daemon_pid, &daemon_clock));
  return (struct counters){timestamp(CLOCK_MONOTONIC), timestamp(server_clock),
                           timestamp(daemon_clock), atomic_load(&submissions)};
}

static void usage_stats(const char *phase, struct counters begin) {
  struct counters end = snapshot();
  double elapsed = end.wall - begin.wall;
  printf("%s seconds=%.4f submissions=%d compositor_cpu_pct=%.4f "
         "daemon_cpu_pct=%.4f compositor_cpu_ms=%.3f\n",
         phase, elapsed / SECOND, end.submits - begin.submits,
         (end.compositor - begin.compositor) * 100 / elapsed,
         (end.daemon - begin.daemon) * 100 / elapsed,
         (end.compositor - begin.compositor) / 1e6);
}

static void query_host_stats(void) {
  if (stats) {
    CHECK(!kill(compositor_pid, SIGUSR1));
    usleep(10000);
  }
}

static int compare(const void *a, const void *b) {
  int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
  return (x > y) - (x < y);
}

static void percentiles(const char *name, int64_t *values, int n) {
  CHECK(n > 0);
  qsort(values, n, sizeof(*values), compare);
  printf("%s n=%d p50_ms=%.4f p95_ms=%.4f p99_ms=%.4f\n", name, n,
         values[(n * 50 - 1) / 100] / 1e6, values[(n * 95 - 1) / 100] / 1e6,
         values[(n * 99 - 1) / 100] / 1e6);
}

static void benchmark(void) {
  for (int i = 2; i <= WARMUP; ++i) {
    send_motion(i);
    WAIT(atomic_load(&last_pixel) == i);
  }
  /* Separate mandatory initial full-slot initialization from the steady-state
   * area measured by SIGUSR1 after the active workload. */
  query_host_stats();
  /* Absolute deadlines avoid accumulating scheduling and rendering delays.
   * Deterministic jitter samples a different phase within each period. */
  struct counters begin = snapshot();
  uint32_t seed = 42;
  for (int i = 1; i <= frames; ++i) {
    seed = seed * 1664525u + 1013904223u;
    int64_t phase = jitter ? (seed >> 16) * SECOND / (65536 * hz) : 0;
    sleep_until(begin.wall + i * period * SECOND / hz + phase);
    send_motion(i + WARMUP);
  }
  int64_t end = now_ms() + 3000;
  while (atomic_load(&last_pixel) != frames + WARMUP) {
    CHECK(!atomic_load(&lost) && now_ms() < end);
    usleep(100);
  }
  usage_stats("active", begin);
  query_host_stats();
  int64_t *data = calloc(frames * 4, sizeof(*data));
  CHECK(data);
  int64_t *motion = data, *commit = motion + frames, *panel = commit + frames,
          *total = panel + frames;
  int matched = 0;
  for (int i = 0; i < frames; ++i) {
    const struct sample *s = &samples[i + WARMUP + 1];
    CHECK(s->input > 0 && s->motion >= s->input && s->commit >= s->motion);
    motion[i] = s->motion - s->input;
    commit[i] = s->commit - s->input;
    if (s->pixel) {
      CHECK(s->pixel >= s->commit);
      panel[matched] = s->pixel - s->commit;
      total[matched++] = s->pixel - s->input;
    }
  }
  printf("input=%d matched=%d missed=%d\n", frames, matched, frames - matched);
  percentiles("input_to_motion", motion, frames);
  percentiles("input_to_commit", commit, frames);
  percentiles("commit_to_pixel", panel, matched);
  percentiles("input_to_pixel", total, matched);
  free(data);
  fflush(stdout);
  if (idle_ms) {
    begin = snapshot();
    sleep_until(begin.wall + idle_ms * INT64_C(1000000));
    CHECK(!atomic_load(&lost));
    usage_stats("idle", begin);
    query_host_stats();
  }
}

static void finish(void) {
  CHECK(!atomic_load(&lost));
  interrupt_display(consumer);
  CHECK(!pthread_join(reader, NULL));
  disconnect(consumer);
  for (int i = 0; i < SLOTS; ++i) {
    munmap((void *)mapping[i], stride * height);
    close(buffers[i]);
    wl_buffer_destroy(pool[i].buffer);
    munmap(pool[i].pixels, pool[i].stride * height);
    if (pool[i].fd >= 0)
      close(pool[i].fd);
  }
#ifdef AW_TEST_GBM
  if (gbm)
    gpu_panel_close();
#endif
  xdg_toplevel_destroy(top);
  xdg_surface_destroy(xdg);
  wl_surface_destroy(surface);
  wl_pointer_release(pointer);
  wl_output_release(output);
  wl_seat_release(seat);
  xdg_wm_base_destroy(shell);
  wl_shm_destroy(shm);
  wl_compositor_destroy(compositor);
  wl_display_disconnect(display);
  stop(&compositor_pid);
  stop(&daemon_pid);
  free(samples);
}

static void usage(void) {
  fprintf(stderr, "Usage: aw_bench DAEMON COMPOSITOR [--gbm|--dmabuf] "
                  "[--stats] [--frame-events] [--fixed-pacing] [--producer-max-fps 60] "
                  "[--width 1920] [--height 1080] [--hz 60] [--frames 240] "
                  "[--period 1|2|3] [--jitter] [--idle-ms 6000]\n");
  exit(EXIT_FAILURE);
}

static int number(const char *arg, int min, int max) {
  char *end;
  long value = strtol(arg, &end, 10);
  if (arg == end || *end || value < min || value > max)
    usage();
  return value;
}

int main(int argc, char **argv) {
  if (argc < 3)
    usage();
  for (int i = 3; i < argc; ++i) {
    const char *arg = argv[i];
    if (!strcmp(arg, "--gbm"))
      gbm = true;
    else if (!strcmp(arg, "--dmabuf"))
      gbm = dmabuf = true;
    else if (!strcmp(arg, "--fixed-pacing"))
      fixed_pacing = true;
    else if (!strcmp(arg, "--frame-events"))
      frame_events = true;
    else if (!strcmp(arg, "--jitter"))
      jitter = true;
    else if (!strcmp(arg, "--stats"))
      stats = true;
    else if (++i >= argc)
      usage();
    else if (!strcmp(arg, "--width"))
      width = number(argv[i], PATCH, 8192);
    else if (!strcmp(arg, "--height"))
      height = number(argv[i], PATCH, 8192);
    else if (!strcmp(arg, "--hz"))
      hz = number(argv[i], 1, 1000);
    else if (!strcmp(arg, "--producer-max-fps"))
      max_fps = number(argv[i], 1, 1000);
    else if (!strcmp(arg, "--frames"))
      frames = number(argv[i], 1, 65535 - WARMUP);
    else if (!strcmp(arg, "--period"))
      period = number(argv[i], 1, 3);
    else if (!strcmp(arg, "--idle-ms"))
      idle_ms = number(argv[i], 0, 600000);
    else
      usage();
  }
  if (width * height <= frames + WARMUP)
    usage();
  if (max_fps > hz)
    usage();
  CHECK(mkdtemp(directory));
  snprintf(endpoint, sizeof(endpoint), "%s/display", directory);
  snprintf(path, sizeof(path), "%s/" SOCKET_NAME, directory);
  CHECK(!atexit(cleanup));
  CHECK(!setenv("XDG_RUNTIME_DIR", directory, 1));
  CHECK(!setenv("ANLAND_SOCKET", endpoint, 1));
  unsetenv("WAYLAND_SOCKET");
  if (gbm) {
#ifdef AW_TEST_GBM
    if (!gpu_panel_open())
#endif
    {
      fprintf(stderr, "SKIP no linear GBM render device or GLES build\n");
      return 77;
    }
  }
  printf("renderer=%s window=%s size=%dx%d hz=%d patch=%dx%d "
         "period=%d jitter=%d max_fps=%d pacing=%s frame_events=%d\n",
         gbm ? "gles" : "cpu", dmabuf ? "dmabuf" : "wl_shm", width, height, hz,
         PATCH, PATCH, period, jitter, max_fps,
         fixed_pacing ? "fixed" : "input-aware", frame_events);
  samples = calloc(frames + WARMUP + 1, sizeof(*samples));
  CHECK(samples);
  char *daemon_args[] = {argv[1], endpoint, NULL};
  char max_fps_arg[16];
  snprintf(max_fps_arg, sizeof(max_fps_arg), "%d", max_fps);
  char *server_args[20];
  size_t server_argc = 0;
#define APPEND_ARG(value) server_args[server_argc++] = (char *)(value)
  APPEND_ARG(argv[2]);
  APPEND_ARG("--anland-socket");
  APPEND_ARG(endpoint);
  APPEND_ARG("--socket");
  APPEND_ARG(SOCKET_NAME);
  APPEND_ARG("--renderer");
  APPEND_ARG(gbm ? "gles" : "cpu");
  APPEND_ARG("--no-audio");
  APPEND_ARG("--no-clipboard");
  if (max_fps) {
    APPEND_ARG("--max-fps");
    APPEND_ARG(max_fps_arg);
  }
  if (fixed_pacing)
    APPEND_ARG("--fixed-pacing");
  if (stats)
    APPEND_ARG("--stats");
  server_args[server_argc] = NULL;
#undef APPEND_ARG
  daemon_pid = launch(daemon_args);
  attach_panel();
  compositor_pid = launch(server_args);
  open_window();
  benchmark();
  finish();
  return EXIT_SUCCESS;
}
