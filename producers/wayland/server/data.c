/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
/* Local copy and paste uses wl_data_device_manager. The server passes the
 * MIME types and pipe directly between clients. Only the Android text bridge
 * reads selection data itself.
 *
 * Drag and drop is not here. Each window has the whole panel, so a drag from
 * one client has no other window to land on, and a desktop drags between its
 * own windows without us. A source given to start_drag is cancelled at once. */
#include "anland_device.h"
#include "internal.h"
#include "nested.h"

#include <errno.h>
#include <fcntl.h>

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAX_MIME 256 /* bytes of one mime type, with its end */
#define MAX_MIMES 64 /* of one source. Xwayland passes on what X apps offer */
#define ALL_ACTIONS                                                            \
  (WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |                                    \
   WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE |                                    \
   WL_DATA_DEVICE_MANAGER_DND_ACTION_ASK)

struct data_source {
  struct server *server;
  struct wl_resource *resource;
  struct wl_array mimes; /* each ends in a 0 */
  int count;
  bool used, actions_set, sensitive;
  struct wl_list offers; /* wl_data_offer resources that read from it */
};

#define FOR_EACH_MIME(m, source)                                               \
  for (const char *m = (source)->mimes.data;                                   \
       m && m < (const char *)(source)->mimes.data + (source)->mimes.size;     \
       m += strlen(m) + 1)

/* The Android selection is a local source without a wl_data_source resource.
 * Only text crosses the boundary. Other MIME types still pass directly
 * between Wayland clients. Never wait for a clipboard pipe on the main loop. */
static char text_mimes[] = "text/plain;charset=utf-8\0text/plain\0UTF8_STRING";

struct transfer {
  struct server *server;
  struct wl_event_source *watch, *timeout;
  struct wl_list link;
  int fd;
  bool reading, nested;
  size_t used, size;
  char bytes[];
};

struct clipboard {
  struct data_source android;
  struct transfer *reader;
  struct wl_list transfers;
  char *bytes;
  size_t size;
};

static struct clipboard *get_clipboard(struct server *server) {
  if (!server->clipboard) {
    struct clipboard *clip = calloc(1, sizeof(*clip));
    if (!clip)
      return NULL;
    clip->android.server = server;
    clip->android.mimes =
        (struct wl_array){.data = text_mimes, .size = sizeof(text_mimes)};
    wl_list_init(&clip->android.offers);
    wl_list_init(&clip->transfers);
    server->clipboard = clip;
  }
  return server->clipboard;
}

static int transfer_end(void *data) {
  struct transfer *t = data;
  if (t->reading)
    t->server->clipboard->reader = NULL;
  if (t->watch)
    wl_event_source_remove(t->watch);
  if (t->timeout)
    wl_event_source_remove(t->timeout);
  wl_list_remove(&t->link);
  close(t->fd);
  free(t);
  return 0;
}

static int transfer_ready(int fd, uint32_t mask, void *data) {
  struct transfer *t = data;
  for (int budget = 0; budget < 16 && t->used < t->size; ++budget) {
    char *p = t->bytes + t->used;
    size_t remaining = t->size - t->used;
    ssize_t n = t->reading ? read(fd, p, remaining) : write(fd, p, remaining);
    if (n > 0) {
      t->used += (size_t)n;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
      return 0;
    if (!n && t->reading && text_valid(t->bytes, t->used))
      aw_send_clipboard(t->server, t->bytes, t->used);
    return transfer_end(t);
  }
  /* One extra byte detects oversized sources without sending a prefix. */
  return t->used == t->size ? transfer_end(t) : 0;
}

static void transfer_start(struct server *server, int fd, bool reading,
                           bool nested) {
  struct clipboard *clip = server->clipboard;
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0 ||
      wl_list_length(&clip->transfers) >= 8) {
    close(fd);
    return;
  }
  size_t size = reading ? ANLAND_DEVICE_MAX_PAYLOAD_SIZE + 1 : clip->size;
  struct transfer *t = malloc(sizeof(*t) + size);
  if (!t) {
    close(fd);
    return;
  }
  *t = (struct transfer){.server = server,
                         .fd = fd,
                         .size = size,
                         .reading = reading,
                         .nested = nested};
  if (reading)
    clip->reader = t;
  else
    memcpy(t->bytes, clip->bytes, size);
  wl_list_insert(&clip->transfers, &t->link);
  t->timeout = wl_event_loop_add_timer(server->loop, transfer_end, t);
  t->watch = wl_event_loop_add_fd(
      server->loop, fd, reading ? WL_EVENT_READABLE : WL_EVENT_WRITABLE,
      transfer_ready, t);
  if (!t->watch || !t->timeout ||
      wl_event_source_timer_update(t->timeout, 5000) < 0)
    transfer_end(t);
}

bool data_sensitive_mime(const char *mime) {
  return !strcasecmp(mime, "application/x-kde-passwordManagerHint") ||
         !strcasecmp(mime, "x-kde-passwordManagerHint");
}

static void copy_to_android(struct data_source *source) {
  if (source->sensitive)
    return;
  const char *mime = NULL;
  FOR_EACH_MIME(m, source) {
    if (!strcasecmp(m, "text/plain;charset=utf-8")) {
      mime = m;
      break;
    }
    if (!strcasecmp(m, "text/plain") || !strcmp(m, "UTF8_STRING"))
      mime = m;
  }
  int pipe_fds[2];
  if (!mime || !get_clipboard(source->server) || pipe2(pipe_fds, O_CLOEXEC) < 0)
    return;
  wl_data_source_send_send(source->resource, mime, pipe_fds[1]);
  close(pipe_fds[1]);
  transfer_start(source->server, pipe_fds[0], true, false);
}

/* wl_data_offer. Its data is the source, NULL once that is gone or no longer
 * the selection: a receive then gets nothing. */

static void offer_accept(struct wl_client *client, struct wl_resource *resource,
                         uint32_t serial, const char *mime) {
  (void)client;
  (void)resource;
  (void)serial;
  (void)mime; /* for drag and drop only */
}

static void offer_receive(struct wl_client *client,
                          struct wl_resource *resource, const char *mime,
                          int32_t fd) {
  const struct data_source *source = wl_resource_get_user_data(resource);
  if (source && source->server->keyboard.focus &&
      wl_resource_get_client(source->server->keyboard.focus->resource) ==
          client)
    FOR_EACH_MIME(m, source) {
      if (!strcmp(m, mime)) {
        if (!source->resource) {
          transfer_start(source->server, fd, false, false);
          return;
        }
        wl_data_source_send_send(source->resource, mime, fd); /* sends a dup */
        break;
      }
    }
  close(fd);
}

/* Every offer here is a selection's, and these two are for drag and drop. */
static void offer_finish(struct wl_client *client,
                         struct wl_resource *resource) {
  (void)client;
  wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_FINISH,
                         "finish on a selection");
}

static void offer_set_actions(struct wl_client *client,
                              struct wl_resource *resource, uint32_t actions,
                              uint32_t preferred) {
  (void)client;
  (void)actions;
  (void)preferred;
  wl_resource_post_error(resource, WL_DATA_OFFER_ERROR_INVALID_OFFER,
                         "set_actions on a selection");
}

static const struct wl_data_offer_interface offer_impl = {
    .accept = offer_accept,
    .receive = offer_receive,
    .destroy = destroy_resource,
    .finish = offer_finish,
    .set_actions = offer_set_actions};

static void forget_offers(struct data_source *source) {
  struct wl_resource *offer, *next;
  wl_resource_for_each_safe(offer, next, &source->offers) {
    wl_resource_set_user_data(offer, NULL);
    wl_list_remove(wl_resource_get_link(offer));
    wl_list_init(wl_resource_get_link(offer)); /* for unlink_resource */
  }
}

/* A new offer for the selection, or NULL when there is none. */
static void offer_to(struct data_source *source, struct wl_resource *device) {
  struct wl_resource *offer = NULL;
  if (source) {
    offer = wl_resource_create(wl_resource_get_client(device),
                               &wl_data_offer_interface,
                               wl_resource_get_version(device), 0);
    if (!offer) {
      wl_resource_post_no_memory(device);
      return;
    }
    wl_resource_set_implementation(offer, &offer_impl, source, unlink_resource);
    wl_list_insert(&source->offers, wl_resource_get_link(offer));
    wl_data_device_send_data_offer(device, offer);
    FOR_EACH_MIME(m, source) wl_data_offer_send_offer(offer, m);
  }
  wl_data_device_send_selection(device, offer);
}

void data_send_selection(struct server *server) {
  if (!server->keyboard.focus)
    return;
  const struct wl_client *client =
      wl_resource_get_client(server->keyboard.focus->resource);
  struct wl_resource *device;
  wl_resource_for_each(device, &server->data_devices) {
    if (wl_resource_get_client(device) == client)
      offer_to(server->selection, device);
  }
}

static void set_selection_to(struct server *server,
                             struct data_source *source) {
  struct data_source *old = server->selection;
  if (server->clipboard && server->clipboard->reader)
    transfer_end(server->clipboard->reader);
  if (old == source)
    return;
  server->selection = source;
  if (old) {
    forget_offers(old);
    if (old->resource)
      wl_data_source_send_cancelled(old->resource);
    else {
      free(server->clipboard->bytes);
      server->clipboard->bytes = NULL;
      server->clipboard->size = 0;
    }
  }
  data_send_selection(server);
}

void data_from_android(struct server *server, const char *text, size_t size) {
  if (!size) {
    set_selection_to(server, NULL);
#ifdef AW_NESTED_CLIPBOARD
    data_nested_cancel(server);
    nested_publish(server->nested);
#endif
    return;
  }
  struct clipboard *clip = get_clipboard(server);
  if (!clip || (clip->size == size && !memcmp(text, clip->bytes, size)))
    return;
  char *copy = malloc(size);
  if (!copy)
    return;
#ifdef AW_NESTED_CLIPBOARD
  data_nested_cancel(server);
#endif
  memcpy(copy, text, size);
  bool replace = server->selection == &clip->android;
  if (replace) {
    forget_offers(&clip->android);
    free(clip->bytes);
  }
  clip->bytes = copy;
  clip->size = size;
  if (replace)
    data_send_selection(server);
  else
    set_selection_to(server, &clip->android);
#ifdef AW_NESTED_CLIPBOARD
  nested_publish(server->nested);
#endif
}

void data_focus(struct server *server) {
  ++server->clipboard_focus;
  /* An outstanding copy must not complete on behalf of a new client. */
  if (server->clipboard && server->clipboard->reader &&
      !server->clipboard->reader->nested &&
      (!server->keyboard.focus || !server->selection ||
       !server->selection->resource ||
       wl_resource_get_client(server->keyboard.focus->resource) !=
           wl_resource_get_client(server->selection->resource)))
    transfer_end(server->clipboard->reader);
#ifdef AW_NESTED_CLIPBOARD
  if (!server->nested)
    return;
  pid_t pid = 0;
  if (server->shown && server->keyboard.focus) {
    uid_t uid;
    wl_client_get_credentials(
        wl_resource_get_client(server->keyboard.focus->resource), &pid, &uid,
        NULL);
    if (uid != geteuid())
      pid = 0;
  }
  nested_focus(server->nested, pid);
#endif
}

#ifdef AW_NESTED_CLIPBOARD
bool data_has_android(struct server *server) {
  return server->clipboard && server->selection == &server->clipboard->android;
}

void data_nested_cancel(struct server *server) {
  if (!server->clipboard)
    return;
  struct transfer *t, *next;
  wl_list_for_each_safe(t, next, &server->clipboard->transfers,
                        link) if (t->nested) transfer_end(t);
}

void data_nested_changed(struct server *server) {
  data_nested_cancel(server);
  if (data_has_android(server))
    set_selection_to(server, NULL);
}

void data_nested_write(struct server *server, int fd) {
  if (!data_has_android(server)) {
    close(fd);
    return;
  }
  transfer_start(server, fd, false, true);
}

int data_nested_read(struct server *server) {
  struct clipboard *clip = get_clipboard(server);
  int fds[2];
  if (!clip || pipe2(fds, O_CLOEXEC) < 0)
    return -1;
  if (clip->reader)
    transfer_end(clip->reader);
  transfer_start(server, fds[0], true, true);
  if (!clip->reader) {
    close(fds[1]);
    return -1;
  }
  return fds[1];
}
#endif

void data_disconnected(struct server *server) {
  data_focus(server);
  struct clipboard *clip = server->clipboard;
  if (!clip)
    return;
  struct transfer *t, *next;
  wl_list_for_each_safe(t, next, &clip->transfers, link) transfer_end(t);
  if (server->selection == &clip->android)
    set_selection_to(server, NULL);
  free(clip);
  server->clipboard = NULL;
}

/* wl_data_source */

static void source_offer(struct wl_client *client, struct wl_resource *resource,
                         const char *mime) {
  (void)client;
  struct data_source *source = wl_resource_get_user_data(resource);
  if (data_sensitive_mime(mime))
    source->sensitive = true;
  const size_t length = strlen(mime) + 1;
  /* No error in the protocol fits, and ending Xwayland for one target of an X
   * app too many would end the desktop. Those are not offered. */
  if (source->count >= MAX_MIMES || length > MAX_MIME)
    return;
  char *copy = wl_array_add(&source->mimes, length);
  if (!copy) {
    wl_resource_post_no_memory(resource);
    return;
  }
  memcpy(copy, mime, length);
  source->count++;
}

static void source_set_actions(struct wl_client *client,
                               struct wl_resource *resource, uint32_t actions) {
  (void)client;
  struct data_source *source = wl_resource_get_user_data(resource);
  if (source->actions_set || actions & ~ALL_ACTIONS)
    wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_ACTION_MASK,
                           "actions set twice, or unknown ones");
  else if (source->used)
    wl_resource_post_error(resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                           "actions on a source in use");
  else
    source->actions_set = true;
}

static const struct wl_data_source_interface source_impl = {
    .offer = source_offer,
    .destroy = destroy_resource,
    .set_actions = source_set_actions};

static void source_gone(struct wl_resource *resource) {
  struct data_source *source = wl_resource_get_user_data(resource);
  forget_offers(source);
  if (source->server->selection == source) {
    struct clipboard *clip = source->server->clipboard;
    if (clip && clip->reader && !clip->reader->nested)
      transfer_end(clip->reader);
    source->server->selection = NULL;
    data_send_selection(source->server);
  }
  wl_array_release(&source->mimes);
  free(source);
}

/* wl_data_device */

/* A source is for one selection or one drag, once. */
static bool take(struct wl_resource *device, struct data_source *source) {
  if (source->used) {
    wl_resource_post_error(device, WL_DATA_DEVICE_ERROR_USED_SOURCE,
                           "the source was used already");
    return false;
  }
  source->used = true;
  return true;
}

/* The origin, the icon and the serial do not matter for a drag that never
 * starts. A drag without a source stays in its client, which carries it. */
static void device_start_drag(struct wl_client *client,
                              struct wl_resource *device,
                              struct wl_resource *source_resource,
                              struct wl_resource *origin,
                              struct wl_resource *icon, uint32_t serial) {
  (void)client;
  (void)origin;
  (void)icon;
  (void)serial;
  struct data_source *source =
      source_resource ? wl_resource_get_user_data(source_resource) : NULL;
  if (!source || !take(device, source))
    return;
  /* Older sources hear it only when replaced, says the protocol. */
  if (wl_resource_get_version(source_resource) >=
      WL_DATA_SOURCE_ACTION_SINCE_VERSION)
    wl_data_source_send_cancelled(source_resource);
}

/* shortcut: any serial is taken, so a client without the keyboard can set the
 * selection too, as wl-copy does. Check it if a guest abuses that. */
static void device_set_selection(struct wl_client *client,
                                 struct wl_resource *device,
                                 struct wl_resource *source_resource,
                                 uint32_t serial) {
  (void)client;
  (void)serial;
  struct data_source *source =
      source_resource ? wl_resource_get_user_data(source_resource) : NULL;
  if (source && source->actions_set) {
    wl_resource_post_error(source_resource, WL_DATA_SOURCE_ERROR_INVALID_SOURCE,
                           "a drag source as the selection");
    return;
  }
  if (source && !take(device, source))
    return;
  struct server *server = wl_resource_get_user_data(device);
  set_selection_to(server, source);
  if (server->shown && server->bridge_clipboard && server->keyboard.focus &&
      wl_resource_get_client(server->keyboard.focus->resource) == client) {
    if (source)
      copy_to_android(source);
    else
      aw_send_clipboard(server, NULL, 0);
  }
}

static const struct wl_data_device_interface device_impl = {
    .start_drag = device_start_drag,
    .set_selection = device_set_selection,
    .release = destroy_resource};

/* wl_data_device_manager */

static void create_data_source(struct wl_client *client,
                               struct wl_resource *manager, uint32_t id) {
  struct data_source *source = calloc(1, sizeof(*source));
  struct wl_resource *resource =
      source ? wl_resource_create(client, &wl_data_source_interface,
                                  wl_resource_get_version(manager), id)
             : NULL;
  if (!resource) {
    free(source);
    wl_client_post_no_memory(client);
    return;
  }
  source->server = wl_resource_get_user_data(manager);
  source->resource = resource;
  wl_array_init(&source->mimes);
  wl_list_init(&source->offers);
  wl_resource_set_implementation(resource, &source_impl, source, source_gone);
}

/* There is one seat, so which one does not matter. */
static void get_data_device(struct wl_client *client,
                            struct wl_resource *manager, uint32_t id,
                            struct wl_resource *seat) {
  (void)seat;
  struct server *server = wl_resource_get_user_data(manager);
  struct wl_resource *device = wl_resource_create(
      client, &wl_data_device_interface, wl_resource_get_version(manager), id);
  if (!device) {
    wl_client_post_no_memory(client);
    return;
  }
  wl_resource_set_implementation(device, &device_impl, server, unlink_resource);
  wl_list_insert(&server->data_devices, wl_resource_get_link(device));
  /* It may have the keyboard already, and would not hear of the selection
   * until it lost it and got it back. */
  if (server->keyboard.focus &&
      wl_resource_get_client(server->keyboard.focus->resource) == client)
    offer_to(server->selection, device);
}

static const struct wl_data_device_manager_interface manager_impl = {
    .create_data_source = create_data_source,
    .get_data_device = get_data_device};

static void manager_bind(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  struct wl_resource *resource = wl_resource_create(
      client, &wl_data_device_manager_interface, (int)version, id);
  if (resource)
    wl_resource_set_implementation(resource, &manager_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void data_init(struct server *server) {
  wl_list_init(&server->data_devices);
  wl_global_create(server->display, &wl_data_device_manager_interface, 3,
                   server, manager_bind);
}
