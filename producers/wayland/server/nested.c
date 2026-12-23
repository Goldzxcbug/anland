/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A nested compositor owns the clipboard of the applications running inside
 * it. Opt in to a specific inner socket and use ext-data-control only while
 * its desktop has the outer keyboard focus. All I/O uses the host loop. */
#include "nested.h"
#include "server.h"
#include <ext-data-control-v1-client-protocol.h>
#include <wayland-server-core.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define UTF8 "text/plain;charset=utf-8"
#define MARKER "application/x-anland-clipboard"

struct nested {
  struct server *server;
  struct wl_event_loop *loop;
  struct sockaddr_un address;
  pid_t focus;
  struct wl_event_source *retry, *io;
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_seat *seat;
  struct ext_data_control_manager_v1 *manager;
  struct ext_data_control_device_v1 *device;
  struct ext_data_control_source_v1 *source;
  struct ext_data_control_offer_v1 *offer;
  char mime[sizeof(UTF8)];
  bool sensitive, marker, initialized, finished, pending;
};

static void reset(struct nested *n) {
  data_nested_cancel(n->server);
  if (n->io)
    wl_event_source_remove(n->io);
  if (n->offer)
    ext_data_control_offer_v1_destroy(n->offer);
  if (n->source)
    ext_data_control_source_v1_destroy(n->source);
  if (n->device)
    ext_data_control_device_v1_destroy(n->device);
  if (n->manager)
    ext_data_control_manager_v1_destroy(n->manager);
  if (n->seat)
    wl_seat_release(n->seat);
  if (n->registry)
    wl_registry_destroy(n->registry);
  if (n->display)
    wl_display_disconnect(n->display);
  n->io = NULL;
  n->display = NULL;
  n->registry = NULL;
  n->seat = NULL;
  n->manager = NULL;
  n->device = NULL;
  n->source = NULL;
  n->offer = NULL;
  n->initialized = n->finished = false;
}

static bool flush(struct nested *n) {
  uint32_t events = WL_EVENT_READABLE;
  if (wl_display_flush(n->display) < 0) {
    if (errno != EAGAIN)
      return false;
    events |= WL_EVENT_WRITABLE;
  }
  return wl_event_source_fd_update(n->io, events) == 0;
}

static void send_text(void *data, struct ext_data_control_source_v1 *source,
                      const char *mime, int fd) {
  struct nested *n = data;
  if (source == n->source &&
      (!strcmp(mime, UTF8) || !strcmp(mime, "text/plain") ||
       !strcmp(mime, "UTF8_STRING")))
    data_nested_write(n->server, fd);
  else
    close(fd);
}

static void cancelled(void *data, struct ext_data_control_source_v1 *source) {
  struct nested *n = data;
  if (source == n->source)
    n->source = NULL;
  ext_data_control_source_v1_destroy(source);
}

/* Called after the first selection so the desktop's previous clipboard never
 * races a new Android selection or gets exported on connection. */
static void publish(struct nested *n) {
  n->pending = false;
  struct ext_data_control_source_v1 *old = n->source;
  if (!data_has_android(n->server)) {
    if (old) {
      ext_data_control_device_v1_set_selection(n->device, NULL);
      ext_data_control_source_v1_destroy(old);
      n->source = NULL;
    }
    return;
  }
  struct ext_data_control_source_v1 *source =
      ext_data_control_manager_v1_create_data_source(n->manager);
  if (!source)
    return;
  n->source = source;
  static const struct ext_data_control_source_v1_listener listener = {
      .send = send_text, .cancelled = cancelled};
  ext_data_control_source_v1_add_listener(n->source, &listener, n);
  ext_data_control_source_v1_offer(n->source, MARKER);
  ext_data_control_source_v1_offer(n->source, UTF8);
  ext_data_control_source_v1_offer(n->source, "text/plain");
  ext_data_control_source_v1_offer(n->source, "UTF8_STRING");
  ext_data_control_device_v1_set_selection(n->device, n->source);
  if (old)
    ext_data_control_source_v1_destroy(old);
}

void nested_publish(struct nested *n) {
  if (!n)
    return;
  if (!n->initialized) {
    n->pending = data_has_android(n->server);
    return;
  }
  publish(n);
  if (!flush(n)) {
    reset(n);
    wl_event_source_timer_update(n->retry, 1000);
  }
}

static void mime_type(void *data, struct ext_data_control_offer_v1 *offer,
                      const char *mime) {
  struct nested *n = data;
  if (offer != n->offer)
    return;
  if (!strcmp(mime, MARKER))
    n->marker = true;
  if (data_sensitive_mime(mime))
    n->sensitive = true;
  if (!strcasecmp(mime, UTF8) ||
      (!n->mime[0] &&
       (!strcasecmp(mime, "text/plain") || !strcmp(mime, "UTF8_STRING"))))
    strcpy(n->mime, mime);
}

/* The protocol delivers one offer and its MIME list immediately before
 * either selection or primary_selection. Never mirror mouse selections. */
static void offered(void *data, struct ext_data_control_device_v1 *device,
                    struct ext_data_control_offer_v1 *offer) {
  (void)device;
  struct nested *n = data;
  static const struct ext_data_control_offer_v1_listener listener = {
      .offer = mime_type};
  if (n->offer)
    ext_data_control_offer_v1_destroy(n->offer);
  n->offer = offer;
  n->marker = n->sensitive = false;
  n->mime[0] = '\0';
  ext_data_control_offer_v1_add_listener(offer, &listener, n);
}

static void discard(void *data, struct ext_data_control_device_v1 *device,
                    struct ext_data_control_offer_v1 *offer) {
  (void)device;
  struct nested *n = data;
  if (offer && n->offer == offer) {
    ext_data_control_offer_v1_destroy(offer);
    n->offer = NULL;
  }
}

static void selection(void *data, struct ext_data_control_device_v1 *device,
                      struct ext_data_control_offer_v1 *offer) {
  struct nested *n = data;
  if (!n->initialized) {
    n->initialized = true;
    if (n->pending)
      publish(n);
  } else if (!offer || (offer == n->offer && !n->marker)) {
    /* Even a non-text or sensitive selection invalidates a pending read.
     * Never request the initial clipboard, a primary selection or our echo. */
    data_nested_changed(n->server);
    if (offer && !n->sensitive && n->mime[0]) {
      int fd = data_nested_read(n->server);
      if (fd >= 0) {
        ext_data_control_offer_v1_receive(offer, n->mime, fd);
        close(fd);
      }
    }
  }
  discard(data, device, offer);
}

static void finished(void *data, struct ext_data_control_device_v1 *device) {
  (void)device;
  ((struct nested *)data)->finished = true;
}

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version) {
  struct nested *n = data;
  if (!n->seat && !strcmp(interface, wl_seat_interface.name) && version >= 5)
    n->seat = wl_registry_bind(registry, name, &wl_seat_interface, 5);
  if (!n->manager &&
      !strcmp(interface, ext_data_control_manager_v1_interface.name))
    n->manager = wl_registry_bind(registry, name,
                                  &ext_data_control_manager_v1_interface, 1);
  if (n->seat && n->manager && !n->device) {
    static const struct ext_data_control_device_v1_listener listener = {
        .data_offer = offered,
        .selection = selection,
        .finished = finished,
        .primary_selection = discard};
    n->device =
        ext_data_control_manager_v1_get_data_device(n->manager, n->seat);
    if (n->device)
      ext_data_control_device_v1_add_listener(n->device, &listener, n);
  }
}

static void removed(void *data, struct wl_registry *registry, uint32_t name) {
  (void)data;
  (void)registry;
  (void)name;
}

/* wl_display_dispatch can wait for a complete event. The display server must
 * keep serving frames even if an inner compositor sends a partial message. */
static bool read_events(struct wl_display *display) {
  while (wl_display_prepare_read(display) < 0)
    if (wl_display_dispatch_pending(display) < 0)
      return false;
  return wl_display_read_events(display) == 0 &&
         wl_display_dispatch_pending(display) >= 0;
}

static int dispatch(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct nested *n = data;
  if ((mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) ||
      ((mask & WL_EVENT_READABLE) && !read_events(n->display)) || n->finished ||
      !flush(n)) {
    reset(n);
    wl_event_source_timer_update(n->retry, 1000);
  }
  return 0;
}

static int open_display(void *data) {
  struct nested *n = data;
  if (n->focus <= 0 || n->display)
    return 0;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  struct ucred peer;
  socklen_t length = sizeof(peer);
  /* kwin_wayland_wrapper can create the listening socket for its child. */
  if (fd < 0 ||
      connect(fd, (struct sockaddr *)&n->address, sizeof(n->address)) ||
      getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) ||
      peer.uid != geteuid() || peer.pid == getpid() ||
      (peer.pid != n->focus && peer.pid != process_parent(n->focus))) {
    if (fd >= 0)
      close(fd);
    goto retry;
  }
  n->display = wl_display_connect_to_fd(fd);
  if (!n->display || !(n->registry = wl_display_get_registry(n->display)))
    goto retry;
  static const struct wl_registry_listener globals = {.global = global,
                                                      .global_remove = removed};
  wl_registry_add_listener(n->registry, &globals, n);
  n->io = wl_event_loop_add_fd(n->loop, fd, WL_EVENT_READABLE, dispatch, n);
  if (n->io && flush(n))
    return 0;
retry:
  reset(n);
  wl_event_source_timer_update(n->retry, 1000);
  return 0;
}

void nested_focus(struct nested *n, pid_t pid) {
  if (!n || pid == n->focus)
    return;
  if (n->focus > 0)
    n->pending = false;
  reset(n);
  n->focus = pid;
  wl_event_source_timer_update(n->retry, pid > 0 ? 1 : 0);
}

struct nested *nested_create(struct server *server, struct wl_event_loop *loop,
                             const char *path) {
  struct nested *n = calloc(1, sizeof(*n));
  if (!n)
    return NULL;
  n->server = server;
  n->loop = loop;
  n->address.sun_family = AF_UNIX;
  if (*path != '/' || strlen(path) >= sizeof(n->address.sun_path) ||
      !(n->retry = wl_event_loop_add_timer(loop, open_display, n))) {
    free(n);
    return NULL;
  }
  strcpy(n->address.sun_path, path);
  return n;
}

void nested_destroy(struct nested *n) {
  if (n) {
    reset(n);
    wl_event_source_remove(n->retry);
    free(n);
  }
}
