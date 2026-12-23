/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "test.h"
#include "text-input-unstable-v3-client-protocol.h"

#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define UTF8 "text/plain;charset=utf-8"
static const char snippet[] = "Wayland → Android\n日本語 🍵";
static const char *copied;
static struct wl_data_offer *selection;
static bool offered_utf8, cancelled;
static unsigned sends;
static uint32_t enter_serial;

static void mime(void *data, struct wl_data_offer *obj, const char *type) {
  (void)data;
  (void)obj;
  if (!strcmp(type, UTF8))
    offered_utf8 = true;
}

static void new_offer(void *data, struct wl_data_device *device,
                      struct wl_data_offer *offer) {
  (void)data;
  (void)device;
  static const struct wl_data_offer_listener listener = {.offer = mime};
  offered_utf8 = false;
  wl_data_offer_add_listener(offer, &listener, NULL);
}

static void selected(void *data, struct wl_data_device *device,
                     struct wl_data_offer *offer) {
  (void)data;
  (void)device;
  if (selection)
    wl_data_offer_destroy(selection);
  selection = offer;
}

static void send_selection(void *data, struct wl_data_source *source,
                           const char *mime_type, int fd) {
  (void)data;
  (void)source;
  CHECK(!strcmp(mime_type, UTF8));
  const size_t length = strlen(copied);
  for (size_t i = 0; i < length;) {
    ssize_t n = write(fd, copied + i, length - i);
    CHECK(n > 0);
    i += n;
  }
  close(fd);
  ++sends;
}

static void cancel(void *data, struct wl_data_source *source) {
  (void)data;
  (void)source;
  cancelled = true;
}

static void receive(struct wl_data_offer *offer, const char *text) {
  int fds[2];
  CHECK(!pipe2(fds, O_CLOEXEC));
  CHECK(!fcntl(fds[0], F_SETFL, O_NONBLOCK));
  /* Exercise partial writes from the compositor and keep dispatching
   * Wayland events while the clipboard pipe is full. */
  CHECK(fcntl(fds[0], F_SETPIPE_SZ, 4096) >= 4096);
  wl_data_offer_receive(offer, UTF8, fds[1]);
  close(fds[1]);
  dispatch();
  size_t offset = 0, length = strlen(text);
  int64_t until = now_ms() + 3000;
  for (;;) {
    char buffer[4096];
    ssize_t n = read(fds[0], buffer, sizeof(buffer));
    if (!n)
      break;
    if (n < 0) {
      CHECK((errno == EINTR || errno == EAGAIN) && now_ms() < until);
      dispatch();
      continue;
    }
    CHECK(offset + n <= length && !memcmp(text + offset, buffer, n));
    offset += n;
  }
  close(fds[0]);
  CHECK(offset == length);
}

static struct wl_data_source *publish(const struct test_client *client,
                                      struct wl_data_device *device,
                                      const char *text, bool sensitive) {
  static const struct wl_data_source_listener events = {
      .send = send_selection,
      .cancelled = cancel,
  };
  struct wl_data_source *source =
      wl_data_device_manager_create_data_source(client->data);
  copied = text;
  wl_data_source_add_listener(source, &events, NULL);
  wl_data_source_offer(source, "image/png");
  wl_data_source_offer(source, UTF8);
  if (sensitive)
    wl_data_source_offer(source, "x-kde-passwordManagerHint");
  wl_data_device_set_selection(device, source, enter_serial);
  return source;
}

static void check_copy(display_ctx *ctx, const struct test_client *client,
                       struct wl_data_device *device) {
  /* Larger than the default UNIX socket buffer. The output channel must
   * drain asynchronously while the compositor keeps serving Wayland. */
  static char desktop[256 * 1024 + 1];
  memcpy(desktop, snippet, sizeof(snippet) - 1);
  for (size_t i = sizeof(snippet) - 1; i < sizeof(desktop) - 1; ++i)
    desktop[i] = 'A' + i % 19;
  /* The password hint can come after text. Local paste must still work. */
  struct wl_data_source *secret = publish(client, device, snippet, true);
  WAIT(selection && offered_utf8);
  dispatch();
  CHECK(!sends);
  receive(selection, snippet);
  CHECK(sends == 1);
  wl_data_source_destroy(secret);
  dispatch();
  sends = 0;
  struct wl_data_source *source = publish(client, device, desktop, false);
  int64_t until = now_ms() + 3000;
  for (;;) {
    struct OutputEvent event;
    dispatch();
    int rc = poll_output_event(ctx, &event, 10);
    CHECK(rc >= 0 && now_ms() < until);
    if (!rc || event.type != OUTPUT_TYPE_CLIPBOARD)
      continue;
    /* If an Android selection was echoed, the first payload is wrong. */
    CHECK(sends == 1 && event.clipboard.size == sizeof(desktop) - 1);
    dispatch();
    char bytes[16384];
    for (size_t i = 0; i < event.clipboard.size; i += sizeof(bytes)) {
      CHECK(poll_output_event_extend_data(ctx, bytes, sizeof(bytes), 1000) ==
            1);
      CHECK(!memcmp(bytes, desktop + i, sizeof(bytes)));
    }
    break;
  }
  static char large[65537];
  for (size_t i = 0; i < sizeof(large) - 1; ++i)
    large[i] = 'a' + i % 23;
  const struct InputEvent paste = {.type = INPUT_TYPE_CLIPBOARD,
                                   .clipboard.size = sizeof(large) - 1};
  CHECK(!push_input_event_with_length(ctx, &paste, large, sizeof(large) - 1));
  WAIT(cancelled && selection && offered_utf8);
  receive(selection, large);
  wl_data_source_destroy(source);
}

static struct wl_surface *focus;
static const char *expected;
static bool pending;
static unsigned commits, done_serial;

static int observe(const void *data, void *obj, uint32_t opcode,
                   const struct wl_message *msg, union wl_argument *args) {
  (void)data;
  (void)opcode;
  if (!strcmp(wl_proxy_get_class(obj), "wl_keyboard")) {
    if (!strcmp(msg->name, "keymap"))
      close(args[1].h);
    if (!strcmp(msg->name, "enter"))
      enter_serial = args[0].u;
  } else if (!strcmp(msg->name, "enter")) {
    focus = (struct wl_surface *)args[0].o;
  } else if (!strcmp(msg->name, "leave")) {
    focus = NULL;
  } else if (!strcmp(msg->name, "commit_string")) {
    CHECK(focus && !pending && expected && args[0].s);
    size_t length = strlen(args[0].s);
    CHECK(length && length <= 4000 && !strncmp(args[0].s, expected, length));
    expected += length;
    CHECK(((unsigned char)*expected & 0xc0) != 0x80); /* UTF-8 boundary */
    pending = true;
  } else if (!strcmp(msg->name, "done") && pending) {
    if (!*expected) {
      ++commits;
      expected = NULL;
    }
    done_serial = args[0].u;
    pending = false;
  }
  return 0;
}

static void type_text(display_ctx *ctx, char *text) {
  const struct InputEvent event = {.type = INPUT_TYPE_TEXT_INPUT,
                                   .text_input.size = strlen(text)};
  CHECK(!push_input_event_with_length(ctx, &event, text, strlen(text)));
}

static void enable_during_transfer(display_ctx *ctx,
                                   struct zwp_text_input_v3 *input) {
  /* A stream can split a UTF-8 message across a change of input field.
   * Wait until the compositor has consumed the prefix before enabling the
   * new field. The suffix must not make the old text appear there. */
  char stale[] = "old field";
  const struct InputEvent event = {.type = INPUT_TYPE_TEXT_INPUT,
                                   .text_input.size = sizeof(stale) - 1};
  int fd = dup_display_data_fd(ctx);
  CHECK(fd >= 0 && !push_input_event_with_length(ctx, &event, stale, 3));
  int queued;
  int64_t until = now_ms() + 2000;
  do {
    dispatch();
    CHECK(!ioctl(fd, TIOCOUTQ, &queued) && now_ms() < until);
  } while (queued);
  zwp_text_input_v3_enable(input);
  zwp_text_input_v3_commit(input);
  dispatch();
  size_t remaining = sizeof(stale) - 4;
  CHECK(send(fd, stale + 3, remaining, MSG_NOSIGNAL) == (ssize_t)remaining);
  close(fd);
}

void check_text(display_ctx *ctx, const struct test_client *client,
                bool local_only) {
  static const struct wl_data_device_listener clipboard = {
      .data_offer = new_offer,
      .selection = selected,
  };
  struct wl_data_device *device =
      wl_data_device_manager_get_data_device(client->data, client->seat);
  wl_data_device_add_listener(device, &clipboard, NULL);
  struct wl_keyboard *keyboard = wl_seat_get_keyboard(client->seat);
  struct zwp_text_input_v3 *input =
      zwp_text_input_manager_v3_get_text_input(client->text, client->seat);
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)keyboard, observe, NULL,
                                 NULL));
  CHECK(
      !wl_proxy_add_dispatcher((struct wl_proxy *)input, observe, NULL, NULL));
  WAIT(focus == client->surface && enter_serial);
  zwp_text_input_v3_enable(input);
  zwp_text_input_v3_set_content_type(input, 0,
                                     ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
  zwp_text_input_v3_set_surrounding_text(input, "abcd", 2, 2);
  zwp_text_input_v3_set_cursor_rectangle(input, 2, 3, 1, 10);
  zwp_text_input_v3_commit(input);
  dispatch();
  char pasted[] = "Android → Wayland\n中文";
  const struct InputEvent paste = {.type = INPUT_TYPE_CLIPBOARD,
                                   .clipboard.size = sizeof(pasted) - 1};
  struct wl_data_source *local = NULL;
  if (local_only) {
    local = publish(client, device, snippet, false);
    WAIT(selection && offered_utf8);
    CHECK(
        !push_input_event_with_length(ctx, &paste, pasted, sizeof(pasted) - 1));
  }
  char text[] = "中文輸入 🎹";
  expected = text;
  type_text(ctx, "\xed\xa0\x80"); /* Invalid UTF-8 is discarded, without losing
                                     the next frame. */
  type_text(ctx, text);
  WAIT(commits == 1 && done_serial == 1);
  if (local_only) {
    /* No Android read or write. Local Wayland offers still work. */
    CHECK(!sends && !cancelled);
    receive(selection, snippet);
    CHECK(sends == 1);
    wl_data_source_destroy(local);
    goto finish;
  }

  zwp_text_input_v3_disable(input);
  zwp_text_input_v3_commit(input);
  dispatch();
  type_text(ctx, "ignored");
  /* The next message on the same channel serves as a processing barrier. */
  CHECK(!push_input_event_with_length(ctx, &paste, pasted, sizeof(pasted) - 1));
  WAIT(selection && offered_utf8);
  CHECK(commits == 1 && !pending);
  receive(selection, pasted);
  struct wl_data_offer *old = selection;
  selection = NULL;
  check_copy(ctx, client, device);
  receive(old, ""); /* An expired offer must no longer expose the old text. */
  wl_data_offer_destroy(old);

  enable_during_transfer(ctx, input);
  /* The four-byte emoji straddles the 4000-byte Wayland message limit. */
  char long_text[8200];
  memset(long_text, 'x', sizeof(long_text));
  memcpy(long_text + 3998, "🍵", 4);
  memcpy(long_text + 7997, "輸", 3);
  long_text[sizeof(long_text) - 1] = 0;
  expected = long_text;
  type_text(ctx, long_text);
  WAIT(commits == 2 && done_serial == 3);
finish:
  zwp_text_input_v3_destroy(input);
  wl_keyboard_release(keyboard);
  wl_data_offer_destroy(selection);
  selection = NULL;
  wl_data_device_release(device);
  dispatch();
}
