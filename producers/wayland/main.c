/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "gl_renderer.h"
#include "host.h"
#include "server/nested.h"

#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/un.h>

static void usage(FILE *out) {
  fprintf(
      out,
      "Usage: anland-wayland [options]\n"
      "  --socket NAME          Wayland socket (default wayland-anland)\n"
      "  --anland-socket PATH   Use only this daemon (default $ANLAND_SOCKET "
      "or auto)\n"
      "  --renderer MODE        auto (default), gles or cpu\n"
      "  --render-node PATH     GPU device (default /dev/dri/renderD128)\n"
      "  --ubwc                 Offer Adreno UBWC inputs when supported\n"
      "  --scale PERCENT        Logical display scale, 50-400 (default 100)\n"
      "  --max-fps FPS          Cap the advertised refresh and frame rate\n"
      "  --fixed-pacing         Disable early submission after input\n"
      "  --legacy-keepalive     Submit static frames even with a new consumer\n"
      "  --touchpad             Use touchscreen as a multi-finger touchpad\n"
      "  --palm-rejection       Ignore touchscreen input while a pen is near\n"
      "  --mouse-speed PERCENT  Relative motion, 1-1000 (default 100)\n"
      "  --no-audio             Disable Anland PipeWire devices\n"
#ifdef AW_NESTED_CLIPBOARD
      "  --nested-clipboard PATH Share UTF-8 text with the focused desktop "
      "socket\n"
#endif
      "  --no-clipboard         Disable clipboard exchange with Android\n"
      "  --ime-keys             Send IME text as keys to clients without "
      "text-input-v3\n"
      "  --ime-fcitx PATH       Relay IME text to a nested desktop's Fcitx 5 "
      "executable\n"
      "  --stats                Log frame timing on SIGUSR1 and disconnect\n"
      "  --help                 Show this help\n");
}

static int number(const char *s, int min, int max) {
  char *end;
  long n = strtol(s, &end, 10);
  return !*end && n >= min && n <= max ? (int)n : 0;
}

static int on_signal(int sig, void *data) {
  struct host *host = data;
  if (sig == SIGUSR1)
    aw_output_stats(host);
  else
    wl_display_terminate(host->server->display);
  return 0;
}

int main(int argc, char **argv) {
  static const struct option options[] = {
      {"socket", required_argument, NULL, 's'},
      {"anland-socket", required_argument, NULL, 'a'},
      {"renderer", required_argument, NULL, 'r'},
      {"render-node", required_argument, NULL, 'd'},
      {"ubwc", no_argument, NULL, 'u'},
      {"scale", required_argument, NULL, 'z'},
      {"max-fps", required_argument, NULL, 'F'},
      {"fixed-pacing", no_argument, NULL, 'P'},
      {"legacy-keepalive", no_argument, NULL, 'K'},
      {"touchpad", no_argument, NULL, 't'},
      {"palm-rejection", no_argument, NULL, 'R'},
      {"mouse-speed", required_argument, NULL, 'm'},
      {"no-audio", no_argument, NULL, 'A'},
#ifdef AW_NESTED_CLIPBOARD
      {"nested-clipboard", required_argument, NULL, 'c'},
#endif
      {"no-clipboard", no_argument, NULL, 'n'},
      {"ime-keys", no_argument, NULL, 'i'},
      {"ime-fcitx", required_argument, NULL, 'f'},
      {"stats", no_argument, NULL, 'p'},
      {"help", no_argument, NULL, 'h'},
      {0}};
  struct host host = {.timer_fd = -1, .selected = -1, .acquire_fd = -1};
  const char *endpoint = getenv("ANLAND_SOCKET");
  if (endpoint && *endpoint)
    host.endpoint = endpoint;
  const char *disable_audio = getenv("ANLAND_DISABLE_AUDIO");
  host.audio = !disable_audio || !strtol(disable_audio, NULL, 10);
  const char *socket = "wayland-anland", *node = NULL;
  int scale = 100, speed = 100;
  bool touchpad = false, palm_rejection = false, ime_keys = false, ubwc = false;
  const char *input_method = NULL, *nested_path = NULL;
  for (int opt; (opt = getopt_long(argc, argv, "h", options, NULL)) != -1;) {
    switch (opt) {
    case 's':
      socket = optarg;
      break;
    case 'a':
      host.endpoint = optarg;
      break;
    case 'd':
      node = optarg;
      break;
    case 'u':
      ubwc = true;
      break;
    case 'z':
      scale = number(optarg, 50, 400);
      break;
    case 'F':
      host.max_refresh_mhz = (uint32_t)number(optarg, 1, 1000) * 1000;
      if (!host.max_refresh_mhz)
        goto invalid;
      break;
    case 'P':
      host.fixed_pacing = true;
      break;
    case 'K':
      host.no_idle = true;
      break;
    case 'm':
      speed = number(optarg, 1, 1000);
      break;
    case 'A':
      host.audio = false;
      break;
    case 't':
      touchpad = true;
      break;
    case 'R':
      palm_rejection = true;
      break;
    case 'c':
      nested_path = optarg;
      break;
    case 'n':
      host.no_clipboard = true;
      break;
    case 'i':
      ime_keys = true;
      break;
    case 'f':
      input_method = optarg;
      break;
    case 'p':
      host.stats = true;
      break;
    case 'r':
      if (!strcmp(optarg, "cpu"))
        host.renderer = RENDER_CPU;
      else if (!strcmp(optarg, "gles"))
        host.renderer = RENDER_GLES;
      else if (!strcmp(optarg, "auto"))
        host.renderer = RENDER_AUTO;
      else
        goto invalid;
      break;
    case 'h':
      usage(stdout);
      return EXIT_SUCCESS;
    default:
      goto invalid;
    }
  }
  if (optind != argc || !speed || !scale || !*socket || (node && !*node) ||
      (input_method && input_method[0] != '/') ||
      (nested_path && (*nested_path != '/' || host.no_clipboard)) ||
      (host.endpoint &&
       (!*host.endpoint || strlen(host.endpoint) >=
                               sizeof(((struct sockaddr_un *)0)->sun_path)))) {
  invalid:
    usage(stderr);
    return EXIT_FAILURE;
  }

  /* A closed clipboard reader must not take down the display. */
  signal(SIGPIPE, SIG_IGN);
  struct wl_display *display = wl_display_create();
  if (!display)
    return EXIT_FAILURE;
  int result = EXIT_FAILURE;
  struct wl_event_source *signals[3] = {0};
  const int watched[] = {SIGTERM, SIGINT, SIGUSR1};
  if (wl_display_add_socket(display, socket) < 0) {
    server_log("Cannot listen on %s: %s", socket, strerror(errno));
    goto out;
  }
  for (int i = 0; i < 3; i++) {
    signals[i] = wl_event_loop_add_signal(wl_display_get_event_loop(display),
                                          watched[i], on_signal, &host);
    if (!signals[i])
      goto out;
  }
  /* A guest can start before Android opens its window. Its first real set of
   * buffers replaces the provisional mode without replacing the wl_output. */
  panel_view(&host.panel, 1280, 720, scale);
  host.panel.refresh_mhz = 60000;
  if (host.max_refresh_mhz && host.max_refresh_mhz < host.panel.refresh_mhz)
    host.panel.refresh_mhz = host.max_refresh_mhz;
#ifdef AW_HAVE_GL
  if (host.renderer != RENDER_CPU) {
    host.gl = aw_gl_create(node);
    if (host.gl)
      host.panel.gpu = aw_gl_device(host.gl);
    if (ubwc && host.panel.gpu)
      host.panel.ubwc = aw_gl_ubwc_device(host.gl);
  }
#endif
  if (ubwc)
    server_log("UBWC inputs: %s", host.panel.ubwc ? "enabled" : "unavailable, linear only");
  if (!host.gl && host.renderer == RENDER_GLES) {
    server_log("Requested GLES renderer unavailable");
    goto out;
  }
  if (!host.gl)
    server_log("Using the CPU renderer");
  host.server = server_create(display, &host.panel, aw_output_schedule, &host);
  if (!host.server ||
      (input_method && !text_relay_init(host.server, input_method)) ||
      !aw_output_init(&host) || !aw_transport_init(&host)) {
    server_log("Could not initialize compositor");
    goto out;
  }
  host.server->bridge_clipboard = !host.no_clipboard;
#ifdef AW_NESTED_CLIPBOARD
  if (nested_path && !(host.server->nested = nested_create(
                           host.server, host.server->loop, nested_path))) {
    server_log("Could not initialize the nested clipboard");
    goto out;
  }
#endif
  host.server->keyboard.ime_enabled = ime_keys;
  host.server->palm_rejection = palm_rejection;
  server_mouse_speed(host.server, speed);
  server_touchpad(host.server, touchpad);
  server_log("Listening on WAYLAND_DISPLAY=%s, scale %d%%", socket, scale);
  wl_display_run(display);
  result = host.failed ? EXIT_FAILURE : EXIT_SUCCESS;
out:
  if (host.server) {
    aw_transport_finish(&host);
    aw_output_finish(&host);
  }
#ifdef AW_HAVE_GL
  aw_gl_destroy(host.gl);
#endif
  if (host.server)
    server_destroy(host.server);
  for (int i = 0; i < 3; i++)
    if (signals[i])
      wl_event_source_remove(signals[i]);
  wl_display_destroy(display);
  return result;
}
