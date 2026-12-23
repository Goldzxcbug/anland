/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Decode the actual wl_keyboard keymaps and events as an application would. */
#include "test.h"
#include "text-input-unstable-v3-client-protocol.h"

#include <linux/input-event-codes.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

static struct xkb_context *context;
static struct xkb_state *state;
static struct xkb_keymap *original;
static char *baseline;
static unsigned overlays, restores;
static uint32_t pressed;
static bool focused, overlay;
static char received[512];
static size_t length;

static void keymap(int fd, uint32_t size) {
  CHECK(size > 1);
  char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  CHECK(map != MAP_FAILED && !map[size - 1]);
  struct xkb_keymap *km = xkb_keymap_new_from_string(
      context, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  CHECK(km && !pressed);
  if (!baseline) {
    baseline = strdup(map);
    CHECK(baseline);
    original = xkb_keymap_ref(km);
  } else if (!strcmp(map, baseline)) {
    CHECK(overlay);
    ++restores;
    overlay = false;
  } else {
    CHECK(focused);
    ++overlays;
    overlay = true;
  }
  munmap(map, size);
  xkb_state_unref(state);
  state = xkb_state_new(km);
  xkb_keymap_unref(km);
  CHECK(state && xkb_state_key_get_one_sym(state, KEY_A + 8) == XKB_KEY_a);
}

static int observe(const void *data, void *obj, uint32_t opcode,
                   const struct wl_message *msg, union wl_argument *a) {
  (void)data;
  (void)obj;
  (void)opcode;
  if (!strcmp(msg->name, "keymap")) {
    CHECK(a[0].u == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1);
    keymap(a[1].h, a[2].u);
  } else if (!strcmp(msg->name, "enter")) {
    focused = true;
  } else if (!strcmp(msg->name, "leave")) {
    focused = false;
  } else if (!strcmp(msg->name, "modifiers")) {
    CHECK(state);
    xkb_state_update_mask(state, a[1].u, a[2].u, a[3].u, 0, 0, a[4].u);
  } else if (!strcmp(msg->name, "key")) {
    uint32_t code = a[2].u + 8;
    CHECK(focused && state && code >= 9 && code <= 255);
    if (a[3].u == WL_KEYBOARD_KEY_STATE_PRESSED) {
      CHECK(!pressed);
      pressed = code;
      if (code != KEY_BACKSPACE + 8 && code != KEY_A + 8)
        CHECK(overlay && !xkb_keymap_num_layouts_for_key(original, code));
      int n = xkb_state_key_get_utf8(state, code, received + length,
                                     sizeof(received) - length);
      CHECK(n > 0 && (size_t)n < sizeof(received) - length);
      length += (size_t)n;
    } else {
      CHECK(pressed == code);
      pressed = 0;
    }
  }
  return 0;
}

static void type_text(display_ctx *ctx, char *text) {
  const struct InputEvent event = {.type = INPUT_TYPE_TEXT_INPUT,
                                   .text_input.size = strlen(text)};
  CHECK(!push_input_event_with_length(ctx, &event, text, strlen(text)));
}

static void physical_key(display_ctx *ctx, int key) {
  struct InputEvent event = {.type = INPUT_TYPE_KEY,
                             .key = {INPUT_ACTION_DOWN, key}};
  CHECK(!push_input_event(ctx, &event));
  event.key.action = INPUT_ACTION_UP;
  CHECK(!push_input_event(ctx, &event));
}

void check_ime_keys(display_ctx *ctx, const struct test_client *client) {
  context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  CHECK(context);
  struct wl_keyboard *keyboard = wl_seat_get_keyboard(client->seat);
  CHECK(!wl_proxy_add_dispatcher((struct wl_proxy *)keyboard, observe, NULL,
                                 NULL));
  WAIT(focused && state);

  /* Repeated code points, multiple batches and an edit between commits. */
  char first[] = "中文中文🎹ABCDEFGH0123456789abcdefghijklmn";
  char last[] = "繁體";
  char expected[sizeof(received)];
  snprintf(expected, sizeof(expected), "%s\b%sa", first, last);
  type_text(ctx, "\xed\xa0\x80");
  type_text(ctx, first);
  physical_key(ctx, KEY_BACKSPACE);
  type_text(ctx, last);
  WAIT(restores && !overlay && length == strlen(expected) - 1);
  CHECK(overlays >= 2 && !pressed);
  physical_key(ctx, KEY_A);
  WAIT(length == strlen(expected) && !pressed);
  CHECK(!strcmp(received, expected));

  /* Binding native text input must cancel a pending fallback batch. A
   * disabled native input must never receive keyboard fallback either. */
  unsigned previous = overlays;
  type_text(ctx, "取消");
  WAIT(overlay);
  struct zwp_text_input_v3 *input =
      zwp_text_input_manager_v3_get_text_input(client->text, client->seat);
  WAIT(!overlay);
  type_text(ctx, "忽略");
  physical_key(ctx, KEY_A);
  WAIT(length == strlen(expected) + 1 && !pressed);
  CHECK(received[length - 1] == 'a' && overlays == previous + 1);
  zwp_text_input_v3_destroy(input);
  dispatch();

  /* Unmapping the focused surface must also retract a pending map. */
  type_text(ctx, "撤回");
  WAIT(overlay);
  wl_surface_attach(client->surface, NULL, 0, 0);
  wl_surface_commit(client->surface);
  WAIT(!focused && !overlay);
  CHECK(length == strlen(expected) + 1 && !pressed);
  wl_keyboard_release(keyboard);
  dispatch();
  free(baseline);
  xkb_state_unref(state);
  xkb_keymap_unref(original);
  xkb_context_unref(context);
}
