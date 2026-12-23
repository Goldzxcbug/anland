/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Android sends committed UTF-8 separately from its evdev key events. There
 * is no surrounding-text or preedit channel back to the Android IME. */
#include "ime_keys.h"
#include "internal.h"

#include <stdlib.h>
#include <text-input-unstable-v3-server-protocol.h>

struct text_input {
  struct server *server;
  struct wl_resource *resource, *focus;
  uint32_t serial;
  enum { UNCHANGED, ENABLE, DISABLE } pending;
};

/* A Wayland string cannot carry embedded NULs, invalid UTF-8, surrogates or
 * overlong encodings. Validate before sending even the first fragment. */
bool text_valid(const char *text, size_t size) {
  const uint8_t *s = (const uint8_t *)text;
  for (size_t i = 0; i < size;) {
    uint8_t lead = s[i++];
    if (!lead || lead > 0xf4 || (lead >= 0x80 && lead < 0xc2))
      return false;
    if (lead < 0x80)
      continue;
    size_t n = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    if (size - i < n || (lead == 0xe0 && s[i] < 0xa0) ||
        (lead == 0xed && s[i] >= 0xa0) || (lead == 0xf0 && s[i] < 0x90) ||
        (lead == 0xf4 && s[i] >= 0x90))
      return false;
    while (n--)
      if ((s[i++] & 0xc0) != 0x80)
        return false;
  }
  return true;
}

/* Leave room for the header and serial in a 4096-byte Wayland message. */
size_t text_chunk(const char *text, size_t size) {
  size_t n = size < 4000 ? size : 4000;
  while (n < size && ((uint8_t)text[n] & 0xc0) == 0x80)
    --n;
  return n;
}

void text_commit_android(struct server *server, char *text, size_t size) {
  struct text_input *input = server->active_text;
  if (!input) {
    if (text_relay_commit(server, text, size))
      return;
    if (server->keyboard.ime_enabled)
      keyboard_commit_text(server, text, size);
    return;
  }
  while (size) {
    size_t n = text_chunk(text, size);
    char saved = text[n];
    text[n] = '\0';
    zwp_text_input_v3_send_commit_string(input->resource, text);
    zwp_text_input_v3_send_done(input->resource, input->serial);
    text[n] = saved;
    text += n;
    size -= n;
  }
}

static void enter(struct text_input *input) {
  struct surface *focus = input->server->keyboard.focus;
  if (focus && wl_resource_get_client(focus->resource) ==
                   wl_resource_get_client(input->resource)) {
    input->focus = focus->resource;
    zwp_text_input_v3_send_enter(input->resource, input->focus);
  }
}

void text_focus(struct server *server) {
  struct wl_resource *resource;
  server->active_text = NULL;
  server->text_generation++;
  wl_resource_for_each(resource, &server->text_inputs) {
    struct text_input *input = wl_resource_get_user_data(resource);
    if (input->focus)
      zwp_text_input_v3_send_leave(resource, input->focus);
    input->focus = NULL;
    input->pending = UNCHANGED;
  }
  wl_resource_for_each(resource, &server->text_inputs)
      enter(wl_resource_get_user_data(resource));
}

static void gone(struct wl_resource *resource) {
  struct text_input *input = wl_resource_get_user_data(resource);
  if (input == input->server->active_text) {
    input->server->active_text = NULL;
    input->server->text_generation++;
  }
  wl_list_remove(wl_resource_get_link(resource));
  free(input);
}

static void enable(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  struct text_input *input = wl_resource_get_user_data(resource);
  if (input->focus)
    input->pending = ENABLE;
}

static void disable(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  struct text_input *input = wl_resource_get_user_data(resource);
  if (input->focus)
    input->pending = DISABLE;
}

static void commit(struct wl_client *client, struct wl_resource *resource) {
  (void)client;
  struct text_input *input = wl_resource_get_user_data(resource);
  struct server *server = input->server;
  input->serial++;
  if (input->pending != UNCHANGED && input->focus &&
      (!server->active_text || server->active_text == input)) {
    server->active_text = input->pending == ENABLE ? input : NULL;
    server->text_generation++;
  }
  input->pending = UNCHANGED;
}

static void surrounding(struct wl_client *client, struct wl_resource *resource,
                        const char *text, int32_t cursor, int32_t anchor) {
  (void)client;
  (void)resource;
  (void)text;
  (void)cursor;
  (void)anchor;
}
static void cause(struct wl_client *client, struct wl_resource *resource,
                  uint32_t value) {
  (void)client;
  (void)resource;
  (void)value;
}
static void content(struct wl_client *client, struct wl_resource *resource,
                    uint32_t hint, uint32_t purpose) {
  (void)client;
  (void)resource;
  (void)hint;
  (void)purpose;
}
static void rectangle(struct wl_client *client, struct wl_resource *resource,
                      int32_t x, int32_t y, int32_t w, int32_t h) {
  (void)client;
  (void)resource;
  (void)x;
  (void)y;
  (void)w;
  (void)h;
}

static const struct zwp_text_input_v3_interface text_impl = {
    .destroy = destroy_resource,
    .enable = enable,
    .disable = disable,
    .commit = commit,
    .set_surrounding_text = surrounding,
    .set_text_change_cause = cause,
    .set_content_type = content,
    .set_cursor_rectangle = rectangle};

static void get_input(struct wl_client *client, struct wl_resource *manager,
                      uint32_t id, struct wl_resource *seat) {
  (void)seat;
  struct server *server = wl_resource_get_user_data(manager);
  struct text_input *input = calloc(1, sizeof(*input));
  if (input)
    input->resource =
        wl_resource_create(client, &zwp_text_input_v3_interface, 1, id);
  if (!input || !input->resource) {
    free(input);
    wl_client_post_no_memory(client);
    return;
  }
  input->server = server;
  if (server->keyboard.focus &&
      wl_resource_get_client(server->keyboard.focus->resource) == client) {
    ime_keys_cancel(server);
    server->text_generation++;
  }
  wl_resource_set_implementation(input->resource, &text_impl, input, gone);
  wl_list_insert(&server->text_inputs, wl_resource_get_link(input->resource));
  enter(input);
}

static const struct zwp_text_input_manager_v3_interface manager_impl = {
    .destroy = destroy_resource, .get_text_input = get_input};

static void bind_manager(struct wl_client *client, void *data, uint32_t version,
                         uint32_t id) {
  struct wl_resource *manager = wl_resource_create(
      client, &zwp_text_input_manager_v3_interface, (int)version, id);
  if (manager)
    wl_resource_set_implementation(manager, &manager_impl, data, NULL);
  else
    wl_client_post_no_memory(client);
}

void text_init(struct server *server) {
  wl_list_init(&server->text_inputs);
  wl_list_init(&server->text_relays);
  wl_global_create(server->display, &zwp_text_input_manager_v3_interface, 1,
                   server, bind_manager);
}
