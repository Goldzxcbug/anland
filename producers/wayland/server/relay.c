/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Nested KWin maintains its own keymap and runs its input method as a child.
 * Only that child's connection can accept commits for the focused desktop. */
#include "ime_keys.h"
#include "internal.h"
#include "nested.h"
#include <anland-text-relay-v1-server-protocol.h>

#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

struct text_relay {
  struct wl_resource *resource;
  struct server *server;
  pid_t parent;
  uint32_t serial;
  bool enabled;
};

static pid_t desktop(struct wl_client *client, const char *program) {
  pid_t pid;
  uid_t uid;
  wl_client_get_credentials(client, &pid, &uid, NULL);
  if (uid != geteuid() || pid <= 1)
    return -1;
  char path[64];
  struct stat actual, expected;
  snprintf(path, sizeof(path), "/proc/%d/exe", pid);
  if (stat(path, &actual) || stat(program, &expected) ||
      actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino)
    return -1;
  return process_parent(pid);
}

pid_t process_parent(pid_t pid) {
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/status", pid);
  FILE *status = fopen(path, "re");
  if (!status)
    return -1;
  char line[256];
  pid_t parent = -1;
  while (fgets(line, sizeof(line), status))
    if (sscanf(line, "PPid:%d", &parent) == 1)
      break;
  fclose(status);
  return parent;
}

static bool focused(const struct text_relay *relay) {
  const struct surface *surface = relay->server->keyboard.focus;
  if (!surface)
    return false;
  pid_t pid;
  uid_t uid;
  wl_client_get_credentials(wl_resource_get_client(surface->resource), &pid,
                            &uid, NULL);
  return uid == geteuid() && pid == relay->parent;
}

static void focus(struct wl_client *client, struct wl_resource *resource,
                  uint32_t serial, uint32_t enabled) {
  (void)client;
  struct text_relay *relay = wl_resource_get_user_data(resource);
  relay->enabled = enabled != 0;
  relay->serial = serial;
  if (focused(relay)) {
    ime_keys_cancel(relay->server);
    ++relay->server->text_generation;
  }
}

static const struct anland_text_relay_v1_interface implementation = {
    .destroy = destroy_resource, .focus = focus};

static void gone(struct wl_resource *resource) {
  struct text_relay *relay = wl_resource_get_user_data(resource);
  if (focused(relay))
    ++relay->server->text_generation;
  wl_list_remove(wl_resource_get_link(resource));
  free(relay);
}

static void bind_relay(struct wl_client *client, void *data, uint32_t version,
                       uint32_t id) {
  struct server *server = data;
  pid_t parent = desktop(client, server->input_method);
  if (parent <= 1) {
    wl_client_post_implementation_error(client, "Unexpected text relay client");
    return;
  }
  struct text_relay *relay = calloc(1, sizeof(*relay));
  if (relay)
    relay->resource = wl_resource_create(
        client, &anland_text_relay_v1_interface, (int)version, id);
  if (!relay || !relay->resource) {
    free(relay);
    wl_client_post_no_memory(client);
    return;
  }
  relay->server = server;
  relay->parent = parent;
  wl_resource_set_implementation(relay->resource, &implementation, relay, gone);
  wl_list_insert(&server->text_relays, wl_resource_get_link(relay->resource));
  if (focused(relay)) {
    ime_keys_cancel(server);
    ++server->text_generation;
  }
}

bool text_relay_init(struct server *server, const char *program) {
  server->input_method = program;
  return wl_global_create(server->display, &anland_text_relay_v1_interface, 1,
                          server, bind_relay) != NULL;
}

bool text_relay_commit(struct server *server, char *text, size_t size) {
  struct wl_resource *resource;
  wl_resource_for_each(resource, &server->text_relays) {
    struct text_relay *relay = wl_resource_get_user_data(resource);
    if (!focused(relay))
      continue;
    /* Do not fall back to temporary keys when a field is disabled. Recheck
     * the peer before sending so an orphan or reused PID cannot receive it. */
    if (!relay->enabled || !server->shown ||
        desktop(wl_resource_get_client(resource), server->input_method) !=
            relay->parent)
      return true;
    while (size) {
      size_t n = text_chunk(text, size);
      char saved = text[n];
      text[n] = '\0';
      anland_text_relay_v1_send_commit_string(resource, relay->serial, text);
      text[n] = saved;
      text += n;
      size -= n;
    }
    return true;
  }
  return false;
}
