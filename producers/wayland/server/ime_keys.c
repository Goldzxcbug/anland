/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A bounded fallback for clients without text-input-v3. Only this client's
 * wl_keyboard objects see the overlay. Never replace a physical key's symbol
 * or feed synthetic presses back into the seat's XKB state. */
#include "ime_keys.h"

#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

/* X clients fetch their new keymap asynchronously after MapNotify. The
 * second delay keeps the symbols available until they process the keys. */
enum { QUEUE = 4096, BATCH = 32, SETTLE_MS = 75, HOLD_MS = 100 };

struct ime_event {
  xkb_keysym_t symbol; /* zero for a real editing key from Android */
  uint32_t key;
  bool pressed;
};

struct ime_keys {
  struct wl_event_source *timer;
  uint64_t generation;
  bool mapped, replaying;
  unsigned count, batch;
  uint32_t used[KEYS / 32];
  struct ime_event events[QUEUE];
};

static bool can_type(struct server *server) {
  if (!server->shown || !server->keyboard.focus || server->active_text)
    return false;
  struct wl_client *client =
      wl_resource_get_client(server->keyboard.focus->resource);
  /* A native editor that disabled input explicitly must stay disabled. */
  struct wl_resource *r;
  wl_resource_for_each(r, &server->text_inputs) if (wl_resource_get_client(r) ==
                                                    client) return false;
  FOR_EACH_KEYBOARD(r, &server->keyboard)
  return true;
  return false;
}

static void send_map(struct server *server, int fd, uint32_t size) {
  struct wl_resource *r;
  FOR_EACH_KEYBOARD(r, &server->keyboard) {
    wl_keyboard_send_keymap(r, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    keyboard_modifiers(server, r);
  }
}

void ime_keys_cancel(struct server *server) {
  struct keyboard *kb = &server->keyboard;
  struct ime_keys *ime = kb->ime;
  if (!ime)
    return;
  kb->ime = NULL;
  wl_event_source_remove(ime->timer);
  if (ime->mapped)
    send_map(server, kb->keymap_fd, kb->keymap_size);
  /* Only releases of keys already delivered can survive a focus change. */
  for (unsigned i = 0; i < ime->count; ++i) {
    const struct ime_event *ev = &ime->events[i];
    if (!ev->symbol && !ev->pressed)
      keyboard_key(server, ev->key, false);
  }
  free(ime);
}

bool ime_keys_defer(struct server *server, uint32_t key, bool down) {
  struct ime_keys *ime = server->keyboard.ime;
  if (ime->replaying)
    return false;
  /* An unusual physical device can still report an unassigned evdev code. */
  if ((ime->used[key / 32] >> (key % 32)) & 1) {
    ime_keys_cancel(server);
    return false;
  }
  if (!ime->count)
    return false;
  /* Android sends edits to composing text as BackSpace, etc. Keep those
   * ordered with its commits. Ordinary physical keys remain immediate. */
  switch (key) {
  case KEY_BACKSPACE:
  case KEY_DELETE:
  case KEY_ENTER:
  case KEY_TAB:
  case KEY_LEFT:
  case KEY_RIGHT:
  case KEY_UP:
  case KEY_DOWN:
  case KEY_ESC:
    if (ime->count == QUEUE) {
      ime_keys_cancel(server);
      return false;
    }
    ime->events[ime->count++] = (struct ime_event){.key = key, .pressed = down};
    return true;
  default:
    return false;
  }
}

/* Use only spare XKB keys visible to X11. Reuse a code for repeated symbols
 * in the same batch. Physical modifiers, layouts and bindings stay intact. */
static bool prepare(struct server *server, struct ime_keys *ime) {
  struct keyboard *kb = &server->keyboard;
  struct xkb_keymap *keymap = xkb_state_get_keymap(kb->state);
  char extras[BATCH * 96];
  size_t length = 0;
  xkb_keycode_t code = 9;
  memset(ime->used, 0, sizeof(ime->used));
  for (unsigned i = 0; i < ime->count && i < BATCH; ++i) {
    struct ime_event *ev = &ime->events[i];
    if (!ev->symbol)
      break;
    for (unsigned j = 0; j < i; ++j)
      if (ime->events[j].symbol == ev->symbol) {
        ev->key = ime->events[j].key;
        break;
      }
    if (!ev->key) {
      while (code <= 255 &&
             (!xkb_keymap_key_get_name(keymap, code) ||
              xkb_keymap_num_layouts_for_key(keymap, code) ||
              ((kb->down[(code - 8) / 32] >> ((code - 8) % 32)) & 1)))
        code++;
      if (code > 255)
        break;
      const char *name = xkb_keymap_key_get_name(keymap, code);
      int n =
          snprintf(extras + length, sizeof(extras) - length,
                   "\n key <%s> { type=\"ONE_LEVEL\", repeat=no, [ 0x%x ] };",
                   name, ev->symbol);
      if (n < 0 || (size_t)n >= sizeof(extras) - length)
        return false;
      length += (size_t)n;
      ev->key = code++ - 8;
      ime->used[ev->key / 32] |= 1u << (ev->key % 32);
    }
    ++ime->batch;
  }
  if (!ime->batch || kb->keymap_size > UINT32_MAX - length)
    return false;
  char *base = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
  char *symbols = base ? strstr(base, "\nxkb_symbols") : NULL;
  char *at = symbols ? strchr(symbols, '{') : NULL;
  if (!at || strlen(base) + 1 != kb->keymap_size) {
    free(base);
    return false;
  }
  size_t offset = (size_t)(at + 1 - base);
  uint32_t size = kb->keymap_size + (uint32_t)length;
  char *map = realloc(base, size);
  if (!map) {
    free(base);
    return false;
  }
  memmove(map + offset + length, map + offset, kb->keymap_size - offset);
  memcpy(map + offset, extras, length);
  int fd = keyboard_create_map(map, size);
  free(map);
  if (fd < 0)
    return false;
  send_map(server, fd, size);
  close(fd);
  ime->mapped = true;
  return true;
}

static void deliver(struct server *server, struct ime_keys *ime) {
  struct wl_resource *r;
  const uint32_t time = (uint32_t)now_ms();
  uint32_t serial = wl_display_next_serial(server->display);
  FOR_EACH_KEYBOARD(r, &server->keyboard)
  wl_keyboard_send_modifiers(r, serial, 0, 0, 0, 0);
  for (unsigned i = 0; i < ime->batch; ++i) {
    uint32_t press = wl_display_next_serial(server->display);
    uint32_t release = wl_display_next_serial(server->display);
    uint32_t key = ime->events[i].key;
    FOR_EACH_KEYBOARD(r, &server->keyboard) {
      wl_keyboard_send_key(r, press, time, key, WL_KEYBOARD_KEY_STATE_PRESSED);
      wl_keyboard_send_key(r, release, time, key,
                           WL_KEYBOARD_KEY_STATE_RELEASED);
    }
  }
  FOR_EACH_KEYBOARD(r, &server->keyboard)
  keyboard_modifiers(server, r);
  unsigned consumed = ime->batch;
  ime->batch = 0;
  ime->replaying = true;
  while (consumed < ime->count && !ime->events[consumed].symbol) {
    const struct ime_event *ev = &ime->events[consumed++];
    keyboard_key(server, ev->key, ev->pressed);
  }
  ime->replaying = false;
  ime->count -= consumed;
  memmove(ime->events, ime->events + consumed,
          ime->count * sizeof(*ime->events));
}

static int tick(void *data) {
  struct server *server = data;
  struct ime_keys *ime = server->keyboard.ime;
  if (!ime->count || !can_type(server) ||
      ime->generation != server->text_generation)
    goto cancel;
  if (ime->batch) {
    deliver(server, ime);
    if (wl_event_source_timer_update(ime->timer, HOLD_MS) < 0)
      goto cancel;
  } else if (!prepare(server, ime) ||
             wl_event_source_timer_update(ime->timer, SETTLE_MS) < 0) {
    goto cancel;
  }
  return 0;
cancel:
  ime_keys_cancel(server);
  return 0;
}

/* text_valid() checks all boundaries and scalar values up front. */
static xkb_keysym_t next_symbol(const uint8_t **cursor) {
  uint32_t cp = *(*cursor)++;
  if (cp >= 0x80) {
    unsigned n = cp < 0xe0 ? 1 : cp < 0xf0 ? 2 : 3;
    cp &= 0x3fu >> n;
    while (n--)
      cp = (cp << 6) | (*(*cursor)++ & 0x3f);
  }
  switch (cp) {
  case '\t':
    return XKB_KEY_Tab;
  case '\b':
    return XKB_KEY_BackSpace;
  case '\r':
  case '\n':
    return XKB_KEY_Return;
  default:
    if (cp < 32 || (cp >= 127 && cp < 160))
      return XKB_KEY_NoSymbol;
    return xkb_utf32_to_keysym(cp);
  }
}

bool keyboard_commit_text(struct server *server, const char *text,
                          size_t size) {
  if (!size || size > QUEUE * 4 || !text || !text_valid(text, size) ||
      !can_type(server))
    return false;
  struct keyboard *kb = &server->keyboard;
  if (kb->ime && kb->ime->generation != server->text_generation)
    ime_keys_cancel(server);
  struct ime_keys *ime = kb->ime ? kb->ime : calloc(1, sizeof(*ime));
  if (!ime)
    return false;
  unsigned count = ime->count;
  const uint8_t *cursor = (const uint8_t *)text, *end = cursor + size;
  while (cursor < end) {
    xkb_keysym_t symbol = next_symbol(&cursor);
    if (!symbol || count == QUEUE) {
      if (!kb->ime)
        free(ime);
      return false;
    }
    ime->events[count++] = (struct ime_event){.symbol = symbol};
  }
  ime->count = count;
  if (!kb->ime) {
    ime->generation = server->text_generation;
    ime->timer = wl_event_loop_add_timer(server->loop, tick, server);
    if (!ime->timer || wl_event_source_timer_update(ime->timer, 1) < 0) {
      if (ime->timer)
        wl_event_source_remove(ime->timer);
      free(ime);
      return false;
    }
    kb->ime = ime;
  }
  return true;
}
