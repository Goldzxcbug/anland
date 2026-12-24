/* Copyright (C) 2026 ravindu644 <droidcasts@protonmail.com>
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Modified for the Anland Wayland producer, 2026-12-23. */
#ifndef ZG_SERVER_INTERNAL_H
#define ZG_SERVER_INTERNAL_H

#include "server.h"

#include <pixman.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

#define MAX_FINGERS 16
#define KEYS 768     /* Linux KEY_CNT */
#define MAX_DEPTH 32 /* of surfaces in surfaces, and popups on popups */
#define MAX_SCALE 8
#define FENCE_MS 1000 /* a GPU that takes longer hangs */
struct surface;
struct data_source;
struct buffer;

enum pointer_source {
  POINTER_MOUSE,
  POINTER_PAD,
  POINTER_PEN,
  POINTER_SOURCES
};

struct pointer {
  struct wl_list resources;       /* wl_pointer */
  struct wl_list relatives;       /* zwp_relative_pointer_v1 */
  double x, y;                    /* on the panel */
  double speed;                   /* pixels for one step of the mouse */
  bool visible;                   /* not while fingers are used */
  bool refocus;                   /* a button grab ends with its last frame */
  uint32_t buttons;               /* that are down, from BTN_MOUSE */
  uint32_t held[POINTER_SOURCES]; /* several devices may hold one button */
  struct surface *focus, *cursor;
  struct wl_listener focus_gone, cursor_gone;
  int focus_x, focus_y, focus_scale, hot_x, hot_y;
};

struct tablet_cursor {
  struct wl_list link;
  struct surface *surface;
  struct wl_listener gone;
  int x, y, hot_x, hot_y;
};

/* touchpad.c's states. */
enum tap {
  TAP_SAME, /* only in its table: stay */
  TAP_IDLE,
  TAP_ONE, /* fingers that may be a tap still */
  TAP_ONE_HELD,
  TAP_TWO,
  TAP_TWO_HELD,
  TAP_TWO_LESS_ONE, /* one of them lifted in time */
  TAP_THREE,
  TAP_THREE_HELD,
  TAP_THREE_LESS_ONE,
  TAP_THREE_LESS_TWO,
  TAP_TAPPED, /* the button is down, from here to TAP_DRAG_AGAIN */
  TAP_DRAG_OR_TAP,
  TAP_DRAG,
  TAP_DRAG_TWO,    /* with a second finger */
  TAP_DRAG_PAUSED, /* lifted at the edge */
  TAP_DRAG_AGAIN,
  TAP_DEAD, /* no tap any more, whatever these fingers do */
  TAP_STATES
};

enum motion {
  MOTION_NONE,
  MOTION_UNKNOWN,
  MOTION_HOLD,
  MOTION_MOUSE,
  MOTION_SCROLL,
  MOTION_SWIPE,
  MOTION_PINCH
};

enum gesture {
  GESTURE_NONE = -1, GESTURE_SWIPE, GESTURE_PINCH, GESTURE_HOLD, GESTURES
};

struct pad_finger {
  bool down, landed, lifted;         /* the last two in this packet */
  double x, y, dx, dy, tap_x, tap_y; /* in panel pixels */
  double from_x, from_y;             /* where it was when the motion began */
};

/* Anland delivers touch contacts here and physical buttons via the pointer. */
struct pad {
  struct server *server;
  bool on; /* touchscreen acts as a touchpad */
  struct pad_finger fingers[MAX_FINGERS];
  struct wl_event_source *tap_timer, *hold_timer, *count_timer;

  enum tap tap;
  int touching;    /* fingers, as far as the taps have heard */
  uint32_t button; /* that a tap holds, or 0 */

  enum motion motion;
  int count, next_count; /* fingers in it, and what COUNT_MS will make it */
  int64_t began_ms;
  struct pad_finger *first, *second; /* the two that are followed */
  struct scroll {
    bool across, along; /* the axes it is on */
    int across_ms, along_ms;
    double x, y; /* where it goes, in mm */
    int64_t last_ms;
  } scroll;
  struct pinch {
    double distance, angle, x, y, began; /* began: the distance then */
  } pinch;

  int most; /* fingers at once in this touch, for the tap of four */
  bool no_tap;
  int64_t most_ms; /* when its first finger landed */
};

struct keyboard {
  struct wl_list resources; /* wl_keyboard */
  struct ime_keys *ime;     /* only while delivering fallback text */
  bool ime_enabled;
  uint32_t down[KEYS / 32];
  struct xkb_state *state;
  int keymap_fd;
  uint32_t keymap_size;
  struct surface *focus;
  struct wl_listener focus_gone;
};

struct server {
  struct wl_display *display;
  struct wl_event_loop *loop;
  struct panel *panel;
  void (*schedule)(void *data);
  void *host;
  struct wl_array placed;
  struct wl_list submitted_feedbacks;
  struct clipboard *clipboard;
  struct nested *nested;
  struct wl_list text_inputs;
  struct wl_list text_relays;
  const char *input_method;
  struct text_input *active_text;
  uint64_t text_generation, clipboard_focus;
  struct wl_list
      xdg_surfaces; /* includes configured but not yet mapped windows */

  struct wl_list
      toplevels; /* struct xdg_surface.link, bottom first, mapped ones only */
  struct wl_list popups; /* the same for popups */
  struct wl_list
      callbacks; /* wl_callback resources waiting for the next frame */

  bool shown, frame_pending, wants_time, bridge_clipboard;
  struct rect damage;
  struct buffer *writer; /* the current attach blocking this repaint, if any */
  struct wl_event_source *writer_watch;

  struct wl_list outputs;     /* wl_output resources */
  struct wl_list fractionals; /* wp_fractional_scale_v1 resources */
  struct pointer pointer;
  struct pad pad;
  struct wl_list gestures[GESTURES]; /* resources, of each kind */
  enum gesture gesture;
  struct keyboard keyboard;
  struct wl_list data_devices;   /* wl_data_device resources */
  struct data_source *selection; /* what a paste gets, or NULL */
  struct wl_list touches;        /* wl_touch resources */
  struct touch_device *touch_device;
  bool palm_rejection;
  struct wl_list tablet_cursors; /* tools with a cursor in proximity */
  int format_table;

  /* The panel's size, drawn here when a surface is blended over another, then
   * written out: render.c. NULL until needed. */
  uint32_t *blend;
  size_t blend_size; /* pixels */
};

/* Memory that a GPU draws into. */
struct dmabuf {
  int refs, fd;
  uint64_t modifier;
  uint32_t offset;
  struct gbm_device *gbm;
  void *map;
  size_t size;
  int width, height, stride;
  bool opaque, y_invert, release_pending;
};

/* A client's pixels, from attach until the surface shows something else. */
struct buffer {
  struct wl_shm_buffer *shm; /* one of these two, or a single pixel */
  uint8_t *snapshot; /* retained SHM on libwayland without wl_shm_buffer_ref */
  struct dmabuf *dmabuf;
  uint32_t pixel;  /* ARGB, as wl_shm's */
  bool ready;      /* prior DMA-BUF writer has finished for this attach */
  struct server *waiter; /* cancels a pending read when this attach is replaced */
  int fence;       /* until the client's GPU is done with it, or -1 */
  int holds;       /* by the panel. It goes when they end. */
  bool gone, release;
  bool opaque;
  struct wl_resource *resource; /* NULL once the client destroyed it */
  struct wl_listener destroyed;
  int width, height;
};

/* What wp_viewport asked for: a part of the buffer, in surface units and
 * 256ths of them, shown at another size. Each is -1 when not set. */
struct view {
  wl_fixed_t x, y, width, height;
  int to_width, to_height;
};
#define NO_VIEW ((struct view){-256, -256, -256, -256, -1, -1})

struct surface_state {
  bool attached; /* buffer was set, maybe to NULL */
  struct buffer *buffer;
  int scale;
  struct view view;
  struct rect damage;        /* in surface coordinates */
  struct rect buffer_damage; /* and in the buffer's pixels */
  struct wl_list callbacks;
  struct wl_list feedbacks; /* wp_presentation_feedback, for this content */
  bool input_set, input_everywhere;
  pixman_region32_t input;
};

enum role { ROLE_NONE, ROLE_SUBSURFACE, ROLE_XDG, ROLE_CURSOR };

struct surface {
  struct server *server;
  struct wl_resource *resource;
  struct surface_state pending, cached, current;
  enum role role;
  struct subsurface *sub;
  struct xdg_surface *xdg;
  struct wl_list above, below; /* struct subsurface.link, bottom first */
  struct wl_list next_above, next_below; /* subsurface.next_link */
  bool restack;
  int height; /* levels of surfaces in it, at most. It only grows. */
  struct wl_signal destroyed;
  struct wl_resource *viewport;   /* or NULL */
  struct wl_resource *fractional; /* its wp_fractional_scale_v1, or NULL */
  bool color_managed;             /* at most one color surface per wl_surface */
  struct constraint *constraint;  /* a pointer lock or confinement, or NULL */
  uint64_t tablet_cursor_owner;   /* a tool's unique cursor role, or zero */
};

struct subsurface {
  struct surface *surface, *parent;
  struct wl_listener parent_destroyed;
  struct wl_list link, next_link;
  int x, y, next_x, next_y;
  bool sync, has_cached;
};

struct xdg_surface {
  struct server *server;
  struct surface *surface;             /* NULL once the client destroyed it */
  struct wl_resource *resource, *role; /* role: the xdg_toplevel or xdg_popup */
  struct wl_list all_link;
  bool is_popup, configured, mapped, grabbed;
  bool active;                /* windows only: nothing is above it */
  struct xdg_surface *parent; /* popups only */
  int height; /* levels of popups on it, at most. It only grows. */
  struct wl_listener parent_destroyed;
  struct wl_list link;
  struct rect
      geometry; /* the visible part of the surface, empty when not set */
  int x, y;     /* popup: place relative to the parent's geometry */
  int scale;    /* windows only: what its size was last told in */
};

/* One surface with its place on the panel. A client counts in its own units,
 * and scale is how many of the panel's pixels one of them is. */
struct placed {
  struct surface *surface;
  int x, y, scale;
};

/* Places come from the client. Nothing real is a million units away, and so
 * their sums fit in an int. */
static inline int to_panel(int units, int scale) {
  const int far = 1 << 20;
  return (units < -far ? -far : units > far ? far : units) * scale;
}

/* The cursor is placed at its own scale. A viewport can make it a million units
 * wide, so its scale has a window's limit, or to_panel() would overflow. */
static inline int cursor_scale(const struct surface *cursor) {
  return cursor->current.scale < MAX_SCALE ? cursor->current.scale : MAX_SCALE;
}

static inline bool rect_empty(struct rect r) {
  return r.x1 >= r.x2 || r.y1 >= r.y2;
}

/* util.c */
void destroy_resource(struct wl_client *client, struct wl_resource *resource);
void unlink_resource(struct wl_resource *resource);
struct rect rect_union(struct rect a, struct rect b);
struct rect rect_intersect(struct rect a, struct rect b);
int64_t now_ms(void);

/* server.c */
void server_damage(struct server *server, struct rect area);
void server_damage_all(struct server *server);
void server_schedule_frame(struct server *server);
void server_mapped_changed(struct server *server);

/* surface.c */
void compositor_init(struct server *server);
int surface_width(const struct surface *surface);
int surface_height(const struct surface *surface);
/* Its viewport crops or stretches it. */
bool surface_viewed(const struct surface *surface);
bool surface_takes_input(const struct surface *surface, double x, double y);
/* Everything visible, bottom first. After the windows comes the cursor. The
 * array is valid until the next call. */
const struct placed *scene(struct server *server, int *count, int *windows);
void buffer_drop(struct buffer *buffer); /* ends a hold, NULL is fine */
/* The topmost that takes input there, or NULL. */
const struct placed *placed_at(struct server *server, double x, double y);

/* shell.c */
void shell_init(struct server *server);
void shell_resized(struct server *server); /* tells each window the new size */
void xdg_surface_committed(struct xdg_surface *xdg);
void xdg_surface_gone(
    struct xdg_surface *xdg); /* its wl_surface was destroyed */
void xdg_surface_place(const struct xdg_surface *xdg, int *x, int *y);
int xdg_surface_scale(const struct xdg_surface *xdg);
void popups_dismiss(struct server *server, struct wl_client *except);

/* dmabuf.c */
void dmabuf_init(struct server *server);
void dmabuf_finish(struct server *server);
/* NULL if that wl_buffer is another kind. */
struct dmabuf *dmabuf_get(struct wl_resource *buffer);
void dmabuf_unref(struct dmabuf *dmabuf);
bool dmabuf_ready(struct buffer *buffer);
int dmabuf_prepare_scene(struct server *server, struct rect damage);
void dmabuf_cancel_wait(struct server *server);
bool dmabuf_sync_read(int fd, bool end);
struct dmabuf_view {
  const uint8_t *pixels;
  int stride;
  struct gbm_bo *bo;
  void *transfer;
};
bool dmabuf_begin_read(const struct dmabuf *dmabuf, struct dmabuf_view *view);
bool dmabuf_end_read(const struct dmabuf *dmabuf, struct dmabuf_view *view);

/* presentation.c */
void presentation_init(struct server *server);
/* Sends each its answer and ends it. */
void feedbacks_presented(struct server *server, struct wl_list *feedbacks);
void feedbacks_discarded(struct wl_list *feedbacks);
/* Answers those of every surface that is on the panel now. */
void scene_submitted(struct server *server);

/* viewporter.c */
void viewporter_init(struct server *server);
/* At a commit, with the buffer it will show. False when it ended the client. */
bool viewport_check(const struct surface *surface, const struct buffer *buffer);

/* fractional.c */
void fractional_init(struct server *server);
/* Before the windows hear their new size: a nested KWin takes the two as one
 * when the size comes. */
void fractional_resized(struct server *server);

/* single_pixel.c */
void single_pixel_init(struct server *server);
/* False if that wl_buffer is another kind. */
bool single_pixel_get(struct wl_resource *buffer, uint32_t *pixel);

#ifdef AW_COLOR_MANAGEMENT
/* color.c */
bool color_init(struct server *server);
#endif

/* constraints.c */
void constraints_init(struct server *server);

/* gestures.c: deliver each gesture to the client that received its begin. */
void gestures_init(struct server *server);
void gestures_begin(struct server *server, enum gesture gesture, int fingers);
/* In panel pixels, the scale since the begin, and degrees since the last. */
void gestures_update(struct server *server, double dx, double dy, double scale,
                     double turned);
void gestures_end(struct server *server, bool cancelled);

/* data.c */
void data_init(struct server *server);
void data_disconnected(struct server *server);
void data_focus(struct server *server);
void data_from_android(struct server *server, const char *text, size_t size);
void aw_send_clipboard(struct server *server, const char *text, size_t size);
/* To the client with the keyboard. */
void data_send_selection(struct server *server);

/* text.c */
void text_init(struct server *server);
void text_focus(struct server *server);
bool text_valid(const char *text, size_t size);
void text_commit_android(struct server *server, char *text, size_t size);
size_t text_chunk(const char *text, size_t size);
bool text_relay_init(struct server *server, const char *program);
bool text_relay_commit(struct server *server, char *text, size_t size);

/* render.c */
struct rect surface_box(const struct placed *p, const struct panel *panel);
int black_below(const struct placed *placed, int count);
/* One-based index of the topmost layer covering the physical clip opaquely,
 * or zero when we must clear the background first. */
int first_seen(const struct placed *placed, int count, int black,
               const struct panel *panel, struct rect clip);
/* Writes opaque RGBA in memory order, stride in pixels, damage in logical
 * coordinates. Never present a partial frame on an input sync failure. */
bool render(struct server *server, uint32_t *pixels, int stride,
            struct rect damage);
/* pointer.c */
void pointer_init(struct server *server);
void pointer_get(struct wl_client *client, struct wl_resource *seat,
                 uint32_t id);
void pointer_motion(struct server *server, double dx, double dy);
void pointer_absolute(struct server *server, double x, double y, double dx,
                      double dy);
void pointer_warp(struct server *server, double x, double y);
void pointer_refocus(struct server *server);
void pointer_button(struct server *server, enum pointer_source source,
                    uint32_t button, bool down);
void pointer_wheel(struct server *server, enum wl_pointer_axis axis,
                   double value, int steps);
/* By fingers. 0, 0 when they lift. */
void pointer_scroll(struct server *server, double x, double y);
void pointer_frame(struct server *server);
void pointer_release_all(struct server *server);
void pointer_hide(struct server *server);

/* keyboard.c */
bool keyboard_init(struct server *server);
void keyboard_finish(struct server *server);
void keyboard_get(struct wl_client *client, struct wl_resource *seat,
                  uint32_t id);
void keyboard_focus(struct server *server, struct surface *surface);
void keyboard_key(struct server *server, uint32_t key, bool down);
void keyboard_release_all(struct server *server);
/* For committed Android text when the focused client has no text-input-v3. */
bool keyboard_commit_text(struct server *server, const char *text, size_t size);

/* seat.c, output.c */
void seat_release_all(struct server *server);
void seat_cancel_touches(struct server *server);
/* The picture has another size. */
void seat_resized(struct server *server);

/* touchpad.c */
bool touchpad_init(struct pad *pad, struct server *server);
void touchpad_destroy(struct pad *pad);
/* Each finger that landed, moved or lifted, in panel pixels, and then the end
 * of the packet. In plain touch too. */
void touchpad_finger(struct pad *pad, int slot, bool down, double x, double y);
void touchpad_packet(struct pad *pad);
/* The fingers were taken away: no tap, and nothing stays pressed. */
void touchpad_cancel(struct pad *pad);
bool seat_init(struct server *server);
void seat_finish(struct server *server);
void output_init(struct server *server);

#endif
