/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "pointer-gestures-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "tablet-v2-client-protocol.h"
#include "test.h"

#include <linux/input-event-codes.h>
#include <string.h>
#include <unistd.h>

static struct wl_touch *touch;
static struct wl_pointer *mouse;
static struct wl_keyboard *keyboard;
static struct zwp_tablet_seat_v2 *tablet_seat;
static struct zwp_tablet_v2 *tablet;
static struct zwp_tablet_tool_v2 *pen;
static struct zwp_relative_pointer_v1 *relative;
static struct zwp_locked_pointer_v1 *lock;
static struct zwp_confined_pointer_v1 *confine;
static int motions, deltas, locks, confined, unconfined;
static struct zwp_pointer_gesture_swipe_v1 *swipe;
static struct zwp_pointer_gesture_pinch_v1 *pinch;
static struct zwp_pointer_gesture_hold_v1 *hold;
static bool pad_test;
static uint32_t tap_button;
static bool tap_pressed;
static unsigned contacts, mt_down, mt_up, mt_frames;
static unsigned swipes, pinches, hold_began, hold_cancelled;
static wl_fixed_t swipe_x, pinch_scale;
static int finger_id, downs, moves, ups, frames, cancels;
static int buttons, button_ups, wheel, presses, releases;
static int pen_down, pen_up, pen_frames, pen_out;
static unsigned legacy_down, legacy_up, pen_buttons, pen_released;
static uint32_t pressure, distance;
static wl_fixed_t tilt_x, tilt_y, pen_x, pen_y, pointer_x, pointer_y;

/* Observe just the events under test, leaving unrelated metadata (key repeat,
 * tool serials, seat names, etc.) independent of the server's defaults. */
static int observe(const void *data, void *obj, uint32_t opcode,
                   const struct wl_message *msg, union wl_argument *args) {
  (void)data;
  (void)opcode;
#define EVENT(name_) (!strcmp(msg->name, name_))
  if (obj == touch && pad_test) {
    if (EVENT("down")) {
      unsigned id = args[3].u;
      CHECK(id < 32 && !(contacts & (1u << id)));
      contacts |= 1u << id;
      ++mt_down;
    } else if (EVENT("up")) {
      unsigned id = args[2].u;
      CHECK(id < 32 && (contacts & (1u << id)));
      contacts &= ~(1u << id);
      ++mt_up;
    } else if (EVENT("frame")) {
      ++mt_frames;
    } else {
      CHECK(false);
    }
  } else if (obj == swipe || obj == pinch || obj == hold) {
    if (EVENT("begin")) {
      CHECK(args[3].u == (obj == pinch ? 2u : 3u));
      if (obj == hold)
        ++hold_began;
    } else if (EVENT("update")) {
      if (obj == swipe)
        swipe_x += args[1].f;
      if (obj == pinch)
        pinch_scale = args[3].f;
    } else if (EVENT("end")) {
      CHECK(args[2].i == (obj == hold));
      if (obj == swipe)
        ++swipes;
      if (obj == pinch)
        ++pinches;
      if (obj == hold)
        ++hold_cancelled;
    }
  } else if (obj == touch) {
    if (EVENT("down")) {
      ++downs;
      finger_id = args[3].i;
      CHECK(args[4].f == wl_fixed_from_int(20) &&
            args[5].f == wl_fixed_from_int(30));
    } else if (EVENT("motion")) {
      ++moves;
      CHECK(args[1].i == finger_id);
      CHECK(args[2].f == wl_fixed_from_int(28) &&
            args[3].f == wl_fixed_from_int(42));
    } else if (EVENT("up")) {
      ++ups;
      CHECK(args[2].i == finger_id);
    } else if (EVENT("frame")) {
      ++frames;
    } else if (EVENT("cancel")) {
      ++cancels;
    }
  } else if (obj == mouse) {
    if (EVENT("motion")) {
      ++motions;
      pointer_x = args[1].f;
      pointer_y = args[2].f;
    } else if (EVENT("button") && pad_test) {
      CHECK(tap_button && args[2].u == tap_button);
      CHECK((args[3].u == WL_POINTER_BUTTON_STATE_PRESSED) != tap_pressed);
      tap_pressed = !tap_pressed;
      if (!tap_pressed)
        tap_button = 0;
    } else if (EVENT("button") && !tablet_seat) {
      uint32_t button = args[2].u;
      CHECK(button == BTN_LEFT || button == BTN_RIGHT || button == BTN_MIDDLE);
      unsigned bit = 1u << (button - BTN_LEFT);
      if (args[3].u == WL_POINTER_BUTTON_STATE_PRESSED) {
        CHECK(!(legacy_down & bit));
        legacy_down |= bit;
      } else {
        CHECK((legacy_down & bit) && !(legacy_up & bit));
        legacy_up |= bit;
      }
    } else if (EVENT("button")) {
      CHECK(args[2].u == BTN_LEFT);
      if (args[3].u == WL_POINTER_BUTTON_STATE_PRESSED)
        ++buttons;
      else
        ++button_ups;
    } else if (EVENT("axis")) {
      CHECK(args[1].u == WL_POINTER_AXIS_VERTICAL_SCROLL);
      CHECK(args[2].f == wl_fixed_from_int(15));
      ++wheel;
    }
  } else if (obj == lock) {
    CHECK(EVENT("locked"));
    ++locks;
  } else if (obj == confine) {
    if (EVENT("confined"))
      ++confined;
    if (EVENT("unconfined"))
      ++unconfined;
  } else if (obj == relative) {
    CHECK(EVENT("relative_motion"));
    CHECK(args[2].f == wl_fixed_from_int(2) &&
          args[3].f == wl_fixed_from_int(4));
    CHECK(args[4].f == args[2].f && args[5].f == args[3].f);
    ++deltas;
  } else if (obj == keyboard) {
    if (EVENT("keymap")) {
      close(args[1].h);
    } else if (EVENT("key")) {
      CHECK(args[2].u == KEY_A);
      if (args[3].u == WL_KEYBOARD_KEY_STATE_PRESSED)
        ++presses;
      else
        ++releases;
    }
  } else if (obj == pen) {
    if (EVENT("motion")) {
      pen_x = args[0].f;
      pen_y = args[1].f;
    } else if (EVENT("tilt")) {
      tilt_x = args[0].f;
      tilt_y = args[1].f;
    } else if (EVENT("button")) {
      CHECK(args[1].u == BTN_STYLUS || args[1].u == BTN_STYLUS2);
      unsigned bit = args[1].u == BTN_STYLUS ? TABLET_BUTTON_PRIMARY
                                             : TABLET_BUTTON_SECONDARY;
      if (args[2].u == ZWP_TABLET_TOOL_V2_BUTTON_STATE_PRESSED)
        pen_buttons |= bit;
      else
        pen_released |= bit;
    } else if (EVENT("pressure"))
      pressure = args[0].u;
    else if (EVENT("distance"))
      distance = args[0].u;
    else if (EVENT("down"))
      ++pen_down;
    else if (EVENT("up"))
      ++pen_up;
    else if (EVENT("proximity_out")) {
      CHECK(pen_up == 1 && pen_buttons == pen_released);
      ++pen_out;
    } else if (EVENT("frame"))
      ++pen_frames;
  }
#undef EVENT
  return 0;
}

static void listen_to(void *obj) {
  CHECK(obj && !wl_proxy_add_dispatcher(obj, observe, NULL, NULL));
}

static void add_tool(void *data, struct zwp_tablet_seat_v2 *s,
                     struct zwp_tablet_tool_v2 *tool) {
  (void)data;
  (void)s;
  CHECK(!pen);
  pen = tool;
  listen_to(pen);
}

static void add_tablet(void *data, struct zwp_tablet_seat_v2 *s,
                       struct zwp_tablet_v2 *device) {
  (void)data;
  (void)s;
  CHECK(!tablet);
  tablet = device;
}

static void send_inputs(display_ctx *ctx, const struct InputEvent *events,
                        size_t count) {
  for (size_t i = 0; i < count; ++i)
    CHECK(!push_input_event(ctx, &events[i]));
}

static void fingers(display_ctx *ctx, int count, int action, int dx,
                    int spread) {
  for (int i = 0; i < count; ++i) {
    int x = 60 + i * 21 + dx + (i ? spread : -spread);
    const struct InputEvent e = {.type = INPUT_TYPE_TOUCH,
                                 .touch = {action, x, 66, 50 + i}};
    send_inputs(ctx, &e, 1);
  }
  const struct InputEvent frame = {.type = INPUT_TYPE_TOUCH_FRAME};
  send_inputs(ctx, &frame, 1);
}

static void check_gestures(display_ctx *ctx, const struct test_client *client) {
  swipe = zwp_pointer_gestures_v1_get_swipe_gesture(client->gestures, mouse);
  pinch = zwp_pointer_gestures_v1_get_pinch_gesture(client->gestures, mouse);
  hold = zwp_pointer_gestures_v1_get_hold_gesture(client->gestures, mouse);
  listen_to(swipe);
  listen_to(pinch);
  listen_to(hold);
  dispatch();
  pad_test = true;
  /* Four contacts share one frame. On lift, switch to touchpad mode. */
  fingers(ctx, 4, INPUT_ACTION_DOWN, 0, 0);
  fingers(ctx, 4, INPUT_ACTION_UP, 0, 0);
  fingers(ctx, 3, INPUT_ACTION_DOWN, 0, 0);
  WAIT(hold_began == 1);
  fingers(ctx, 3, INPUT_ACTION_MOVE, 30, 0);
  fingers(ctx, 3, INPUT_ACTION_UP, 30, 0);
  WAIT(swipes == 1);
  CHECK(hold_cancelled == 1 && swipe_x == wl_fixed_from_int(20));
  zwp_pointer_gesture_hold_v1_destroy(hold);
  hold = NULL;
  dispatch();
  fingers(ctx, 2, INPUT_ACTION_DOWN, 0, 0);
  fingers(ctx, 2, INPUT_ACTION_MOVE, 0, 15);
  fingers(ctx, 2, INPUT_ACTION_MOVE, 0, 33);
  fingers(ctx, 2, INPUT_ACTION_UP, 0, 33);
  WAIT(pinches == 1);
  CHECK(pinch_scale > wl_fixed_from_int(1));
  /* The touchscreen supplies contacts only. Each tap must generate a single
   * press and release even without a hardware click. */
  const uint32_t taps[] = {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE};
  for (int n = 1; n <= 3; ++n) {
    tap_button = taps[n - 1];
    fingers(ctx, n, INPUT_ACTION_DOWN, 0, 0);
    fingers(ctx, n, INPUT_ACTION_UP, 0, 0);
    WAIT(!tap_button);
  }
  /* Four-finger toggle back. No touch events during touchpad mode. */
  fingers(ctx, 4, INPUT_ACTION_DOWN, 0, 0);
  fingers(ctx, 4, INPUT_ACTION_UP, 0, 0);
  CHECK(mt_down == 4 && mt_up == 4 && mt_frames == 2 && !contacts);
  pad_test = false;
  zwp_pointer_gesture_swipe_v1_destroy(swipe);
  zwp_pointer_gesture_pinch_v1_destroy(pinch);
  swipe = NULL;
  pinch = NULL;
}

static void check_capture(display_ctx *ctx, bool active) {
  int64_t until = now_ms() + 2000;
  for (;;) {
    struct OutputEvent event;
    int rc = poll_output_event(ctx, &event, 20);
    CHECK(rc >= 0 && now_ms() < until);
    if (rc == 1 && event.type == OUTPUT_TYPE_SET_CONSUMER_VAR &&
        event.set_consumer_var.var == CONSUMER_VAR_CAPTURE_MOUSE) {
      CHECK(event.set_consumer_var.value == active);
      return;
    }
    if (rc == 1)
      handle_unhandled_event(ctx, &event);
    dispatch();
  }
}

static void check_constraints(display_ctx *ctx,
                              const struct test_client *client) {
  relative = zwp_relative_pointer_manager_v1_get_relative_pointer(
      client->relative, mouse);
  lock = zwp_pointer_constraints_v1_lock_pointer(
      client->constraints, client->surface, mouse, NULL,
      ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
  listen_to(relative);
  listen_to(lock);
  WAIT(locks == 1);
  check_capture(ctx, true);
  int before = motions;
  const struct InputEvent move[] = {
      {.type = INPUT_TYPE_POINTER_RELATIVE,
       .pointer_motion = {.dx = 3, .dy = 6}},
      /* The APK can also send deltas with clamped absolute coordinates. */
      {.type = INPUT_TYPE_POINTER_MOTION, .pointer_motion = {191, 143, 3, 6}},
  };
  send_inputs(ctx, move, 2);
  WAIT(deltas == 2);
  CHECK(motions == before);
  zwp_relative_pointer_v1_destroy(relative);
  relative = NULL;
  zwp_locked_pointer_v1_set_cursor_position_hint(lock, wl_fixed_from_int(26),
                                                 wl_fixed_from_int(14));
  wl_surface_commit(client->surface);
  zwp_locked_pointer_v1_destroy(lock);
  lock = NULL;
  WAIT(pointer_x == wl_fixed_from_int(26) &&
       pointer_y == wl_fixed_from_int(14));
  check_capture(ctx, false);

  struct wl_region *region = wl_compositor_create_region(client->compositor);
  wl_region_add(region, 20, 10, 20, 20);
  wl_region_subtract(region, 30, 10, 5, 20);
  confine = zwp_pointer_constraints_v1_confine_pointer(
      client->constraints, client->surface, mouse, region,
      ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
  wl_region_destroy(region);
  listen_to(confine);
  WAIT(confined == 1);
  /* Moving to x=36 should hit the gap at x=30. */
  const struct InputEvent far = {.type = INPUT_TYPE_POINTER_MOTION,
                                 .pointer_motion = {.x = 54, .y = 24}};
  send_inputs(ctx, &far, 1);
  WAIT(pointer_y == wl_fixed_from_int(16));
  CHECK(pointer_x >= wl_fixed_from_int(29) &&
        pointer_x < wl_fixed_from_int(30));
  region = wl_compositor_create_region(client->compositor);
  zwp_confined_pointer_v1_set_region(confine, region);
  wl_region_destroy(region);
  dispatch();
  CHECK(!unconfined); /* The empty region is pending until commit. */
  wl_surface_commit(client->surface);
  WAIT(unconfined == 1);
  zwp_confined_pointer_v1_set_region(confine, NULL);
  wl_surface_commit(client->surface);
  WAIT(confined == 2);
  zwp_confined_pointer_v1_destroy(confine);
  confine = NULL;
  dispatch();
  const struct InputEvent reset = {.type = INPUT_TYPE_POINTER_MOTION,
                                   .pointer_motion = {.x = 36, .y = 24}};
  send_inputs(ctx, &reset, 1);
  WAIT(pointer_x == wl_fixed_from_int(24));
}

void check_palm_rejection(display_ctx *ctx, const struct test_client *client) {
  touch = wl_seat_get_touch(client->seat);
  keyboard = wl_seat_get_keyboard(client->seat);
  listen_to(touch);
  listen_to(keyboard);
  dispatch();
  const struct InputEvent down = {.type = INPUT_TYPE_TOUCH,
                                  .touch = {INPUT_ACTION_DOWN, 30, 45, 43}};
  const struct InputEvent up = {.type = INPUT_TYPE_TOUCH,
                                .touch = {INPUT_ACTION_UP, 30, 45, 43}};
  const struct InputEvent frame = {.type = INPUT_TYPE_TOUCH_FRAME};
  const struct InputEvent near = {.type = INPUT_TYPE_TABLET_FRAME,
                                  .tablet_frame = {1, TABLET_FLAG_PROXIMITY, 0, 1}};
  const struct InputEvent events[] = {
      {.type = INPUT_TYPE_TABLET_TOOL, .tablet_tool = {1, TABLET_TOOL_PEN, 0, 1}},
      {.type = INPUT_TYPE_TABLET_POSITION, .tablet_position = {1, 45, 33, 0}},
      down, frame, near, /* Cancel a contact already resting on the screen. */
      up, frame, down, frame, up, frame,
      {.type = INPUT_TYPE_TABLET_FRAME, .tablet_frame = {1, 0, 0, 2}},
      down, frame, up, frame, near,
      /* Canceling a second tool must leave the first one's guard intact. */
      {.type = INPUT_TYPE_TABLET_TOOL, .tablet_tool = {2, TABLET_TOOL_ERASER, 0, 1}},
      {.type = INPUT_TYPE_TABLET_POSITION, .tablet_position = {2, 45, 33, 0}},
      {.type = INPUT_TYPE_TABLET_FRAME, .tablet_frame = {2, TABLET_FLAG_PROXIMITY, 0, 3}},
      {.type = INPUT_TYPE_TABLET_FRAME, .tablet_frame = {2, TABLET_FLAG_CANCELED, 0, 4}},
      down, frame, up, frame,
      {.type = INPUT_TYPE_KEY, .key = {INPUT_ACTION_DOWN, KEY_A}},
      {.type = INPUT_TYPE_KEY, .key = {INPUT_ACTION_UP, KEY_A}}};
  send_inputs(ctx, events, sizeof(events) / sizeof(*events));
  WAIT(releases == 1); /* All earlier inputs have been processed. */
  CHECK(downs == 2 && cancels == 1 && ups == 1 && frames == 3);
  /* No proximity-out this time. A fresh contact must work after timeout. */
  usleep(1100000);
  const struct InputEvent tap[] = {down, frame, up, frame};
  send_inputs(ctx, tap, 4);
  WAIT(ups == 2 && frames == 5);
  CHECK(downs == 3 && cancels == 1);
  wl_keyboard_release(keyboard);
  wl_touch_release(touch);
}

void check_input(display_ctx *ctx, const struct test_client *client) {
  struct wl_seat *seat = client->seat;
  touch = wl_seat_get_touch(seat);
  mouse = wl_seat_get_pointer(seat);
  keyboard = wl_seat_get_keyboard(seat);
  listen_to(touch);
  listen_to(mouse);
  listen_to(keyboard);
  dispatch();
  /* A client with no tablet seat receives a mouse stroke. Bind tablet-v2
   * afterwards and verify the same tool switches to native events. */
  const struct InputEvent legacy[] = {
      {.type = INPUT_TYPE_TABLET_TOOL,
       .tablet_tool = {1, TABLET_TOOL_PEN,
                       TABLET_CAP_PRESSURE | TABLET_CAP_TILT |
                           TABLET_CAP_DISTANCE,
                       1}},
      {.type = INPUT_TYPE_TABLET_POSITION, .tablet_position = {1, 45, 33, .5f}},
      {.type = INPUT_TYPE_TABLET_FRAME,
       .tablet_frame = {1, TABLET_FLAG_PROXIMITY | TABLET_FLAG_TIP_DOWN,
                        TABLET_BUTTON_PRIMARY | TABLET_BUTTON_SECONDARY, 1000}},
      {.type = INPUT_TYPE_TABLET_FRAME,
       .tablet_frame = {1, TABLET_FLAG_PROXIMITY, 0, 1001}},
      {.type = INPUT_TYPE_TABLET_FRAME, .tablet_frame = {1, 0, 0, 1002}},
  };
  send_inputs(ctx, legacy, sizeof(legacy) / sizeof(*legacy));
  WAIT(legacy_down == 7 && legacy_up == 7);
  CHECK(pointer_x == wl_fixed_from_int(30) &&
        pointer_y == wl_fixed_from_int(22));
  static const struct zwp_tablet_seat_v2_listener listener = {
      .tablet_added = add_tablet,
      .tool_added = add_tool,
  };
  tablet_seat = zwp_tablet_manager_v2_get_tablet_seat(client->tablets, seat);
  zwp_tablet_seat_v2_add_listener(tablet_seat, &listener, NULL);
  dispatch();

  /* The wire's pointer id need not fit into the server's contact array. */
  const struct InputEvent input[] = {
      {.type = INPUT_TYPE_TOUCH, .touch = {INPUT_ACTION_DOWN, 30, 45, 43}},
      {.type = INPUT_TYPE_TOUCH_FRAME},
      {.type = INPUT_TYPE_TOUCH, .touch = {INPUT_ACTION_MOVE, 42, 63, 43}},
      {.type = INPUT_TYPE_TOUCH_FRAME},
      {.type = INPUT_TYPE_TOUCH, .touch = {INPUT_ACTION_UP, 42, 63, 43}},
      {.type = INPUT_TYPE_TOUCH_FRAME},
      {.type = INPUT_TYPE_POINTER_MOTION, .pointer_motion = {.x = 36, .y = 24}},
      {.type = INPUT_TYPE_POINTER_BUTTON, .pointer_button = {BTN_LEFT, 1}},
      {.type = INPUT_TYPE_POINTER_BUTTON, .pointer_button = {BTN_LEFT, 0}},
      {.type = INPUT_TYPE_POINTER_AXIS, .pointer_axis = {0, 15, 1}},
      {.type = INPUT_TYPE_TABLET_TOOL,
       .tablet_tool = {1, TABLET_TOOL_PEN,
                       TABLET_CAP_PRESSURE | TABLET_CAP_TILT |
                           TABLET_CAP_DISTANCE,
                       1}},
      {.type = INPUT_TYPE_TABLET_POSITION, .tablet_position = {1, 72, 96, .5f}},
      {.type = INPUT_TYPE_TABLET_TILT, .tablet_tilt = {1, 12, -19, .25f}},
      /* After the A key arrives, the preceding pen axes must still be staged.
       */
      {.type = INPUT_TYPE_KEY, .key = {INPUT_ACTION_DOWN, KEY_A}},
      {.type = INPUT_TYPE_KEY, .key = {INPUT_ACTION_UP, KEY_A}},
  };
  send_inputs(ctx, input, sizeof(input) / sizeof(*input));
  WAIT(releases == 1);
  CHECK(presses == 1 && buttons == 1 && button_ups == 1 && wheel == 1);
  CHECK(pointer_x == wl_fixed_from_int(24) &&
        pointer_y == wl_fixed_from_int(16));
  CHECK(downs == 1 && moves == 1 && ups == 1 && frames == 3);
  CHECK(!pen_frames && !pressure && !distance && !pen_down);
  check_constraints(ctx, client);
  check_gestures(ctx, client);
  const struct InputEvent tip = {
      .type = INPUT_TYPE_TABLET_FRAME,
      .tablet_frame = {1, TABLET_FLAG_PROXIMITY | TABLET_FLAG_TIP_DOWN,
                       TABLET_BUTTON_PRIMARY | TABLET_BUTTON_SECONDARY, 1234}};
  send_inputs(ctx, &tip, 1);
  WAIT(pen_frames == 1);
  CHECK(tablet && pen && pen_down == 1 && !pen_up && !pen_out);
  CHECK(pen_buttons == (TABLET_BUTTON_PRIMARY | TABLET_BUTTON_SECONDARY) &&
        !pen_released);
  CHECK(pen_x == wl_fixed_from_int(48) && pen_y == wl_fixed_from_int(64));
  CHECK(pressure == 32768 && distance == 16384);
  CHECK(tilt_x == wl_fixed_from_int(12) && tilt_y == wl_fixed_from_int(-19));
  CHECK(buttons ==
        1); /* native tablet clients must not get an extra mouse press */
  const struct InputEvent held[] = {
      {.type = INPUT_TYPE_POINTER_RELATIVE,
       .pointer_motion = {.dx = 3, .dy = 6}},
      {.type = INPUT_TYPE_POINTER_BUTTON, .pointer_button = {BTN_LEFT, 1}},
      {.type = INPUT_TYPE_TOUCH, .touch = {INPUT_ACTION_DOWN, 30, 45, 43}},
      {.type = INPUT_TYPE_TOUCH_FRAME},
      {.type = INPUT_TYPE_KEY, .key = {INPUT_ACTION_DOWN, KEY_A}},
  };
  send_inputs(ctx, held, sizeof(held) / sizeof(*held));
  WAIT(presses == 2);
  CHECK(pointer_x == wl_fixed_from_int(26) &&
        pointer_y == wl_fixed_from_int(20));
  CHECK(buttons == 2 && downs == 2 && frames == 4);
}

void check_releases(void) {
  /* A replacement display starts with no held inputs. */
  WAIT(releases == 2 && pen_up == 1 && pen_out == 1 && cancels == 1 &&
       button_ups == 2);
  CHECK(pen_released == pen_buttons);
  zwp_tablet_tool_v2_destroy(pen);
  zwp_tablet_v2_destroy(tablet);
  zwp_tablet_seat_v2_destroy(tablet_seat);
  wl_touch_release(touch);
  wl_pointer_release(mouse);
  wl_keyboard_release(keyboard);
}
