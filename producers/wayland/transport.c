/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "anland_audio.h"
#include "host.h"
#include "input.h"

#include <stdlib.h>
#include <unistd.h>

/* The producer's deferred handshake and zero-timeout input calls preserve
 * partial records. Only this event loop touches the transport. */
#define RETRY_MS 200
#define PARTIAL_MS 5000
#define INPUT_BUDGET 128
#define MAX_FDS 64

static int on_retry(void *data);

static void update_interest(struct host *host) {
  if (!host->data)
    return;
  uint32_t mask = WL_EVENT_READABLE;
  if (host->capture != host->capture_sent ||
      anland_device_pending_output(host->device))
    mask |= WL_EVENT_WRITABLE;
  wl_event_source_fd_update(host->data, mask);
}

void aw_capture_mouse(struct server *server, bool capture) {
  struct host *host = server->host;
  host->capture = capture;
  update_interest(host);
}

void aw_send_clipboard(struct server *server, const char *text, size_t size) {
  struct host *host = server->host;
  if (!server->shown || host->no_clipboard)
    return;
  if (anland_device_queue_clipboard(host->device, text, size) < 0) {
    server_log("Clipboard update dropped, consumer queue unavailable");
    return;
  }
  update_interest(host);
}

static bool flush(struct host *host) {
  int rc = anland_device_flush_output(host->device);
  if (rc < 0)
    return false;
  if (!rc && host->capture != host->capture_sent) {
    if (anland_device_set_consumer_var(
            host->device, ANLAND_DEVICE_VAR_CAPTURE_MOUSE, host->capture) < 0)
      return false;
    host->capture_sent = host->capture;
  }
  update_interest(host);
  return true;
}

static void clear_input(struct host *host) {
  free(host->payload);
  host->payload = NULL;
  host->input.type = 0;
  if (host->input_deadline) {
    host->input_deadline = 0;
    wl_event_source_timer_update(host->retry, 0);
  }
}

/* Even unsupported services must consume their ancillary record so the next
 * input header starts at the right byte. */
static int read_fds(struct host *host) {
  uint32_t want = host->input.resource.fdnum;
  if (!want || want > MAX_FDS)
    return -1;
  int fds[MAX_FDS], count = 0;
  int rc = anland_device_read_fds(host->device, fds, MAX_FDS, &count, 0);
  if (rc <= 0)
    return rc;
  for (int i = 0; i < count; ++i)
    close(fds[i]);
  return (uint32_t)count == want ? 1 : -1;
}

static int read_text(struct host *host) {
  struct server *server = host->server;
  bool clipboard = host->input.type == ANLAND_DEVICE_IN_CLIPBOARD;
  size_t n =
      clipboard ? host->input.clipboard.size : host->input.text_input.size;
  if (n > ANLAND_DEVICE_MAX_PAYLOAD_SIZE)
    return -1;
  if (!host->payload) {
    host->payload = malloc(n + 1);
    if (!host->payload)
      return -1;
  }
  int rc = anland_device_read_input(host->device, host->payload, n, 0);
  if (rc <= 0)
    return rc;
  host->payload[n] = '\0';
  if (!text_valid(host->payload, n))
    return 1;
  if (clipboard) {
    if (!host->no_clipboard && host->clipboard_focus == server->clipboard_focus)
      data_from_android(server, host->payload, n);
  } else if (host->input_focus == server->text_generation) {
    text_commit_android(server, host->payload, n);
  }
  return 1;
}

static int read_one(struct host *host) {
  anland_device_input_t *ev = &host->input;
  if (!ev->type) {
    /* Do not retarget partial IME or clipboard data after focus changes. */
    if (!anland_device_input_header_pending(host->device)) {
      host->input_focus = host->server->text_generation;
      host->clipboard_focus = host->server->clipboard_focus;
    }
    int rc = anland_device_poll_input(host->device, ev, 0);
    if (rc <= 0)
      return rc;
  }
  switch (ev->type) {
  case ANLAND_DEVICE_IN_CLIPBOARD:
  case ANLAND_DEVICE_IN_TEXT_INPUT:
    return read_text(host);
  case ANLAND_DEVICE_IN_RESOURCE:
    return read_fds(host);
  case ANLAND_DEVICE_IN_DISPLAY_REFRESH:
    aw_output_refresh(host, ev->display.refresh_mhz);
    return 1;
  default:
    switch (ev->type) {
    case ANLAND_DEVICE_IN_TOUCH:
    case ANLAND_DEVICE_IN_KEY:
    case ANLAND_DEVICE_IN_PTR_MOTION:
    case ANLAND_DEVICE_IN_POINTER_RELATIVE:
    case ANLAND_DEVICE_IN_PTR_BUTTON:
    case ANLAND_DEVICE_IN_PTR_AXIS:
    case ANLAND_DEVICE_IN_TABLET_FRAME:
      host->input_at = anland_pacing_now_ns();
      break;
    default:
      break;
    }
    return aw_input_event(host->server, ev) ? 1 : -1;
  }
}

static int on_data(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct host *host = data;
  if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR) ||
      ((mask & WL_EVENT_WRITABLE) && !flush(host)))
    goto lost;
  if (!(mask & WL_EVENT_READABLE))
    return 0;
  for (int i = 0; i < INPUT_BUDGET; ++i) {
    int rc = read_one(host);
    if (rc < 0)
      goto lost;
    if (!rc) {
      if (!host->input_deadline &&
          (host->input.type ||
           anland_device_input_header_pending(host->device))) {
        host->input_deadline = now_ms() + PARTIAL_MS;
        wl_event_source_timer_update(host->retry, PARTIAL_MS);
      }
      break;
    }
    clear_input(host);
  }
  /* Flush the input batch before a repaint can spend time on the GPU. */
  wl_display_flush_clients(host->server->display);
  return 0;
lost:
  aw_transport_lost(host);
  return 0;
}

static void disconnect_consumer(struct host *host) {
  remove_source(&host->handshake);
  remove_source(&host->control);
  remove_source(&host->data);
  if (host->audio)
    anland_audio_set_fd(-1);
  clear_input(host);
  bool was_shown = host->server->shown;
  aw_output_disconnect(host);
  if (was_shown) {
    seat_release_all(host->server);
    data_disconnected(host->server);
    server_log("Consumer disconnected");
  }
  host->capture_sent = false;
  if (host->device)
    anland_device_force_fallback(host->device);
}

void aw_transport_lost(struct host *host) {
  disconnect_consumer(host);
  wl_event_source_timer_update(host->retry, RETRY_MS);
}

static int on_control(int fd, uint32_t mask, void *data) {
  (void)fd;
  (void)mask;
  struct host *host = data;
  /* Once a pool is live, the daemon sends no control records. Readability
   * then means EOF or a protocol violation. In either case drop the fd. */
  aw_transport_lost(host);
  anland_device_close(host->device);
  host->device = NULL;
  return 0;
}

static int on_handshake(int fd, uint32_t mask, void *data) {
  (void)fd;
  (void)mask;
  return on_retry(data);
}

/* Leave wl_display and all clients alive through a consumer or daemon restart.
 * An in-progress pickup owns its fds until connect_result resolves it. */
static int on_retry(void *data) {
  struct host *host = data;
  if (host->server->shown) {
    if (host->input_deadline && now_ms() >= host->input_deadline)
      aw_transport_lost(host);
    return 0;
  }
  remove_source(&host->handshake);
  remove_source(&host->control);
  if (!host->device)
    host->device = host->endpoint
                       ? anland_device_open_deferred_at(host->endpoint)
                       : anland_device_open_deferred(NULL);
  if (host->device) {
    switch (anland_device_connect_result(host->device)) {
    case ANLAND_DEVICE_CONNECT_READY:
      host->control = wl_event_loop_add_fd(
          host->server->loop, anland_device_daemon_fd(host->device),
          WL_EVENT_READABLE, on_control, host);
      host->data = wl_event_loop_add_fd(host->server->loop,
                                        anland_device_data_fd(host->device),
                                        WL_EVENT_READABLE, on_data, host);
      if (!host->control || !host->data || !aw_output_connect(host)) {
        aw_transport_lost(host);
      } else {
        if (host->audio)
          anland_audio_set_fd(anland_device_audio_fd(host->device));
        update_interest(host);
      }
      return 0;
    case ANLAND_DEVICE_CONNECT_DAEMON_LOST:
      anland_device_close(host->device);
      host->device = NULL;
      break;
    case ANLAND_DEVICE_CONNECT_NO_CONSUMER: {
      bool writable;
      int fd = anland_device_connect_fd(host->device, &writable);
      if (fd < 0)
        break;
      host->handshake = wl_event_loop_add_fd(
          host->server->loop, fd,
          writable ? WL_EVENT_WRITABLE : WL_EVENT_READABLE, on_handshake, host);
      if (fd != anland_device_daemon_fd(host->device))
        host->control = wl_event_loop_add_fd(
            host->server->loop, anland_device_daemon_fd(host->device),
            WL_EVENT_READABLE, on_control, host);
      if (host->handshake &&
          (fd == anland_device_daemon_fd(host->device) || host->control))
        return 0;
      remove_source(&host->handshake);
      remove_source(&host->control);
      break;
    }
    }
  }
  wl_event_source_timer_update(host->retry, RETRY_MS);
  return 0;
}

bool aw_transport_init(struct host *host) {
  host->retry = wl_event_loop_add_timer(host->server->loop, on_retry, host);
  if (!host->retry)
    return false;
  /* Publish the devices before Plasma starts. Keep them across APK reconnects
   * and let the engine retry if the user's PipeWire service starts later. */
  if (host->audio && anland_audio_start() < 0) {
    server_log("Cannot start PipeWire audio, continuing without sound");
    host->audio = false;
  }
  on_retry(host);
  return true;
}

void aw_transport_finish(struct host *host) {
  disconnect_consumer(host);
  if (host->audio)
    anland_audio_stop();
  remove_source(&host->retry);
  anland_device_close(host->device);
  host->device = NULL;
}
