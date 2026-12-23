/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The default test mocks EGL imports and native fences on surfaceless GLES.
 * --dmabuf and --ubwc check linear and compressed GBM inputs, respectively. */
#include <GLES2/gl2.h>

/* Count allocated texels both for contiguous uploads and the row fallback.
 * The mock EGL import below calls the real GL entry point directly. */
static unsigned int uploaded;
static void track_upload(GLenum type, GLint level, GLint format, GLsizei width,
                         GLsizei height, GLint border, GLenum pixel_format,
                         GLenum data_type, const void *src) {
  uploaded += (unsigned int)width * height;
  glTexImage2D(type, level, format, width, height, border, pixel_format,
               data_type, src);
}
#define glTexImage2D track_upload
#include "../gl_renderer.c"
#undef glTexImage2D

#include <linux/dma-buf.h>
#include <poll.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>

#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                  \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static struct placed layers[3];
static int layer_count, access_count;
static int expected_format, input_fd, signal_fd;
static int target_imports;
static struct server server;
static struct panel panel;
static struct aw_gl *renderer;
static anland_device_fb_t target;
static struct wl_client *client;
static int peer;

/* Exercise actual resource destruction and listener removal without an
 * external Wayland socket. Each wl_buffer can outlive many attaches. */
static void open_client(void) {
  int pair[2];
  CHECK(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair));
  peer = pair[1];
  server.display = wl_display_create();
  CHECK(server.display);
  server.loop = wl_display_get_event_loop(server.display);
  client = wl_client_create(server.display, pair[0]);
  CHECK(server.loop && client);
}

static struct wl_resource *new_buffer(void) {
  struct wl_resource *r =
      wl_resource_create(client, &wl_buffer_interface, 1, 0);
  CHECK(r);
  return r;
}

static void close_client(void) {
  wl_client_destroy(client);
  close(peer);
  wl_display_destroy(server.display);
}

static struct rect full(void) {
  return (struct rect){0, 0, panel.width, panel.height};
}

struct wl_shm_buffer {
  int stride;
  void *pixels;
};
void wl_shm_buffer_begin_access(struct wl_shm_buffer *b) {
  CHECK(b && !access_count);
  access_count++;
}
void wl_shm_buffer_end_access(struct wl_shm_buffer *b) {
  CHECK(b && access_count == 1);
  access_count--;
}
void *wl_shm_buffer_get_data(struct wl_shm_buffer *b) {
  CHECK(access_count);
  return b->pixels;
}
int32_t wl_shm_buffer_get_stride(const struct wl_shm_buffer *b) {
  return b->stride;
}

const struct placed *scene(struct server *s, int *count, int *windows) {
  CHECK(s == &server && !windows);
  *count = layer_count;
  return layers;
}
int surface_width(const struct surface *s) { return s->current.view.to_width; }
int surface_height(const struct surface *s) {
  return s->current.view.to_height;
}
void buffer_drop(struct buffer *b) {
  CHECK(b->holds > 0);
  b->holds--;
}

struct image {
  int width, height;
  const uint8_t *data;
};
static int live_images;
static bool fail_bind;
static uint8_t rgb[] = {25, 56, 183, 255};
static EGLImageKHR make_image(EGLDisplay dpy, EGLContext context, EGLenum type,
                              EGLClientBuffer data, const EGLint *attrs) {
  CHECK(dpy == renderer->display && context == EGL_NO_CONTEXT &&
        type == EGL_LINUX_DMA_BUF_EXT && !data);
  struct image image = {0};
  int fd = -1, format = 0, pitch = 0, offset = -1;
  for (int i = 0; attrs[i] != EGL_NONE; i += 2) {
    int value = attrs[i + 1];
    switch (attrs[i]) {
    case EGL_WIDTH:
      image.width = value;
      break;
    case EGL_HEIGHT:
      image.height = value;
      break;
    case EGL_LINUX_DRM_FOURCC_EXT:
      format = value;
      break;
    case EGL_DMA_BUF_PLANE0_FD_EXT:
      fd = value;
      break;
    case EGL_DMA_BUF_PLANE0_PITCH_EXT:
      pitch = value;
      break;
    case EGL_DMA_BUF_PLANE0_OFFSET_EXT:
      offset = value;
      break;
    case EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT:
    case EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT:
      CHECK(!value);
      break;
    default:
      CHECK(false);
    }
  }
  if (fd == input_fd) {
    CHECK(format == DRM_FORMAT_XRGB8888 && offset == 4 && pitch == 8);
    CHECK(image.width == 1 && image.height == 1);
    image.data = rgb;
  } else {
    target_imports++;
    CHECK(fd == target.fd && format == expected_format &&
          pitch == (int)target.stride && offset == (int)target.offset);
    image.data = NULL;
  }
  struct image *result = malloc(sizeof(*result));
  CHECK(result);
  *result = image;
  live_images++;
  return result;
}
static void bind_image(GLenum type, GLeglImageOES data) {
  const struct image *image = data;
  CHECK(image && type == GL_TEXTURE_2D);
  if (fail_bind) {
    glEnable(
        GL_TEXTURE_2D); /* Invalid GLES capability, simulating a GL error. */
    return;
  }
  glTexImage2D(type, 0, GL_RGBA, image->width, image->height, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, image->data);
}
static EGLBoolean destroy_image(EGLDisplay dpy, EGLImageKHR data) {
  CHECK(dpy == renderer->display && data && live_images > 0);
  live_images--;
  free(data);
  return EGL_TRUE;
}
static EGLSyncKHR make_sync(EGLDisplay dpy, EGLenum type, const EGLint *attrs) {
  CHECK(dpy == renderer->display && type == EGL_SYNC_NATIVE_FENCE_ANDROID &&
        !attrs);
  return &signal_fd;
}
static EGLBoolean destroy_sync(EGLDisplay dpy, EGLSyncKHR sync) {
  CHECK(dpy == renderer->display && sync == &signal_fd);
  return EGL_TRUE;
}
static int dup_fence(EGLDisplay dpy, EGLSyncKHR sync) {
  CHECK(dpy == renderer->display && sync == &signal_fd);
  return dup(signal_fd);
}

static EGLint reject_wait(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags) {
  CHECK(dpy == renderer->display && sync != EGL_NO_SYNC_KHR && !flags);
  return EGL_FALSE;
}

static void expect(int x, int y, int r, int g, int b) {
  unsigned char rgba[4];
  glReadPixels(x, y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  CHECK(glGetError() == GL_NO_ERROR);
  if (rgba[0] != r || rgba[1] != g || rgba[2] != b || rgba[3] != 255) {
    fprintf(stderr, "at %d,%d got %d,%d,%d,%d want %d,%d,%d,255\n", x, y,
            rgba[0], rgba[1], rgba[2], rgba[3], r, g, b);
    exit(1);
  }
}

static void pixels(void) {
  uint32_t source[2][4] = {{0x00112233, 0x00ff0000, 0x0000ff00, 0x00fefefe},
                           {0x000000ff, 0x00ffffff, 0x00010203, 0x00aabbcc}};
  struct wl_shm_buffer shm = {sizeof(source[0]), source};
  struct buffer base = {.shm = &shm, .width = 3, .height = 2, .opaque = true};
  struct surface surface = {
      .current = {.buffer = &base,
                  .scale = 1,
                  .view = {.to_width = 3, .to_height = 2}}};
  struct buffer overlay = {.pixel = 0x80800000, .width = 1, .height = 1};
  struct surface popup = {.current = {.buffer = &overlay,
                                      .scale = 1,
                                      .view = {.to_width = 2, .to_height = 1}}};
  layers[0] = (struct placed){&surface, 0, 0, 1};
  layers[1] = (struct placed){&popup, -1, 1, 1};
  layer_count = 2;
  panel = (struct panel){.width = 3, .height = 2};
  target = (anland_device_fb_t){.fd = 42,
                                .width = 6,
                                .height = 4,
                                .stride = 32,
                                .offset = 64,
                                .format = 1};
  expected_format = DRM_FORMAT_ABGR8888;
  int fence = 0;
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1 && !access_count);
  expect(0, 0, 17, 34, 51);
  expect(3, 1, 255, 0, 0);
  expect(4, 0, 0, 255, 0);
  expect(1, 3, 128, 0, 127);
  expect(2, 2, 255, 255, 255);
  expect(5, 3, 1, 2, 3);

  renderer->row_length = false;
  target.format = 2;
  expected_format = DRM_FORMAT_XBGR8888;
  layer_count = 1;
  surface.current.scale = 2;
  surface.current.view = (struct view){.x = 128,
                                       .y = 0,
                                       .width = 256,
                                       .height = 256,
                                       .to_width = 3,
                                       .to_height = 2};
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1 && !access_count);
  expect(0, 0, 255, 0, 0);
  expect(2, 0, 255, 0, 0);
  expect(3, 0, 0, 255, 0);
  expect(5, 3, 1, 2, 3);
  target.format = 5;
  expected_format = DRM_FORMAT_ARGB8888;
  target.width = 2;
  target.height = 1;
  layers[0].x = 2;
  surface.current.view = (struct view){.to_width = 1, .to_height = 2};
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence) &&
        !access_count);
  expect(0, 0, 0, 0, 0);
  expect(1, 0, 17, 34, 51);
  uint32_t saved[] = {0x00998877, 0x00aabbcc, 0x00ddeeff,
                      0x00000000, 0x00112233, 0x00445566};
  base.shm = NULL;
  base.snapshot = (uint8_t *)saved;
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
  expect(1, 0, 153, 136, 119);
  layer_count = 0;
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
  expect(1, 0, 0, 0, 0);
  layer_count = 1;
  target.format = 43;
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1);
  target.format = 5;
  target.stride = 7;
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1);
  target.stride = 9;
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1);
  target.stride = 8;
  ++target.offset;
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1);
  --target.offset;
  target.modifier = 1;
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1);
  target.modifier = 0;
}

static void scaled_pixels(void) {
  /* The first row includes the 205 -> 720 ratio that rounds down one
   * pixel at x=432 if the shader approximates the source step with float. */
  static const struct {
    int width, height, zoom;
  } cases[] = {{720, 61, 350},
               {191, 143, 75},
               {223, 91, 125},
               {4432, 31, 175},
               {513, 55, 300}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
    const int w = cases[i].width, h = cases[i].height;
    if (w > renderer->max_size)
      continue;
    const int sw = w * 100 / cases[i].zoom, sh = h * 100 / cases[i].zoom;
    panel = (struct panel){.width = sw, .height = sh, .glass = {w, h}};
    target = (anland_device_fb_t){
        .fd = 42, .width = w, .height = h, .stride = w * 4, .format = 1};
    expected_format = DRM_FORMAT_ABGR8888;
    const int pitch = sw * 4 + 3;
    uint8_t *src = malloc(pitch * sh + 1);
    uint32_t *cpu = malloc(w * h * 4), *gpu = malloc(w * h * 4);
    CHECK(src && cpu && gpu);
    for (int y = 0; y < sh; ++y)
      for (int x = 0; x < sw; ++x) {
        uint32_t p = 0xff000000u | ((uint32_t)y << 16) | x;
        memcpy(src + 1 + pitch * y + x * 4, &p, 4);
      }
    struct wl_shm_buffer shm = {pitch, src + 1};
    struct buffer b = {.width = sw, .height = sh, .shm = &shm, .opaque = true};
    struct surface s = {.current = {.buffer = &b,
                                    .scale = 1,
                                    .view = {.to_width = sw, .to_height = sh}}};
    layer_count = 1;
    layers[0] = (struct placed){&s, 0, 0, 1};
    for (int crop = 0; crop <= 1; crop++) {
      if (crop)
        s.current.view = (struct view){.x = 127,
                                       .y = 68,
                                       .width = sw * 256 - 314,
                                       .height = sh * 256 - 233,
                                       .to_width = sw,
                                       .to_height = sh};
      int fence;
      CHECK(aw_gl_render(renderer, &server, &target, full(), &fence) &&
            fence == -1);
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, gpu);
      CHECK(glGetError() == GL_NO_ERROR && !access_count);
      if (renderer->es3) {
        CHECK(render(&server, cpu, w, full()));
        CHECK(!memcmp(cpu, gpu, w * h * 4));
      } else {
        /* GLES2 can round the floating-point step differently from the CPU.
         * Partial draws must sample the same texels as the full draw. */
        memcpy(cpu, gpu, w * h * 4);
      }
      const struct rect part = {sw / 3, sh / 3, sw * 2 / 3, sh * 2 / 3};
      const struct rect clip = picture_rect(&panel, part);
      for (int j = 1; j <= pitch * sh; ++j)
        src[j] ^= 255;
      for (int y = clip.y1; y < clip.y2; ++y)
        for (int x = clip.x1; x < clip.x2; ++x)
          cpu[y * w + x] ^= 0x00ffffff;
      uploaded = 0;
      CHECK(aw_gl_render(renderer, &server, &target, part, &fence) &&
            fence == -1 && uploaded > 0 && uploaded < (unsigned)(sw * sh));
      glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, gpu);
      CHECK(glGetError() == GL_NO_ERROR && !access_count);
      CHECK(!memcmp(cpu, gpu, w * h * 4));
    }
    free(cpu);
    free(gpu);
    free(src);
  }
}

static void partial_pixels(void) {
  enum { W = 8, H = 6 };
  panel = (struct panel){.width = W, .height = H, .glass = {W, H}};
  target = (anland_device_fb_t){
      .fd = 42, .width = W, .height = H, .stride = W * 4, .format = 1};
  expected_format = DRM_FORMAT_ABGR8888;
  anland_device_fb_t other = target;
  uint32_t src[H * (W + 1)];
  struct wl_shm_buffer shm = {(W + 1) * 4, src};
  struct buffer base = {.shm = &shm, .width = W, .height = H, .opaque = true};
  struct surface s = {.current = {.buffer = &base,
                                  .scale = 1,
                                  .view = {.to_width = W, .to_height = H}}};
  struct buffer overlay = {.width = 1, .height = 1, .pixel = 0x80800000};
  struct surface popup = {.current = {.buffer = &overlay,
                                      .scale = 1,
                                      .view = {.to_width = 3, .to_height = 2}}};
  layers[0] = (struct placed){&s, 0, 0, 1};
  layers[1] = (struct placed){&popup, 2, 1, 1};
  layer_count = 1;
  const struct rect part = {2, 1, 5, 3};
  int fence;
  aw_gl_disconnect(renderer);
  aw_gl_reset_stats(renderer);
  /* Each slot needs a full first draw, even if both have the same layout. */
  for (int i = 0; i < H * (W + 1); ++i)
    src[i] = 0x000000ff;
  uploaded = 0;
  CHECK(aw_gl_render(renderer, &server, &target, part, &fence));
  CHECK(uploaded == W * H && fence == -1);
  CHECK(aw_gl_get_stats(renderer).shm_uploads == 1 &&
        aw_gl_get_stats(renderer).finishes == 1);
  expect(0, 0, 0, 0, 255);
  for (int i = 0; i < H * (W + 1); ++i)
    src[i] = 0x0000ff00;
  CHECK(aw_gl_render(renderer, &server, &other, part, &fence));
  expect(W - 1, H - 1, 0, 255, 0);

  /* A translucent popup must blend with the new base, exactly once. */
  layer_count = 2;
  for (int i = 0; i < 2; ++i) {
    uploaded = 0;
    CHECK(aw_gl_render(renderer, &server, &target, part, &fence));
    CHECK(uploaded == 3 * 2 + 1 && !access_count);
    expect(1, 1, 0, 0, 255);
    expect(2, 1, 128, 127, 0);
    expect(4, 2, 128, 127, 0);
    expect(5, 2, 0, 0, 255);
    expect(2, 3, 0, 0, 255);
  }
  layer_count = 0;
  CHECK(aw_gl_render(renderer, &server, &other,
                     (struct rect){6, 4, INT_MAX, INT_MAX}, &fence));
  expect(2, 1, 0, 255, 0);
  expect(5, 4, 0, 255, 0);
  expect(6, 4, 0, 0, 0);

  /* Neither a covered input nor a layer outside the damage may be read. */
  shm.pixels = NULL;
  overlay.opaque = true;
  overlay.pixel = 0xffff0000;
  layers[2] = (struct placed){&s, 5, 0, 1};
  layer_count = 3;
  uploaded = 0;
  CHECK(aw_gl_render(renderer, &server, &target, part, &fence));
  CHECK(uploaded == 1 && !access_count);
  CHECK(aw_gl_get_stats(renderer).shm_uploads == 4);
  expect(4, 2, 255, 0, 0);
  expect(5, 2, 0, 0, 255);
  layer_count = 1;
  CHECK(aw_gl_render(renderer, &server, &target, (struct rect){-2, -2, 0, 0},
                     &fence) &&
        fence == -1);
  CHECK(!aw_gl_render(renderer, &server, &target, part, &fence) &&
        fence == -1 && !access_count);
  /* Retry, layout changes and a logical resize all invalidate the slot. */
  shm.pixels = src;
  CHECK(aw_gl_render(renderer, &server, &target, part, &fence));
  expect(0, 0, 0, 255, 0);
  target.offset += 4;
  CHECK(aw_gl_render(renderer, &server, &target, part, &fence));
  expect(W - 1, H - 1, 0, 255, 0);
  panel.width = s.current.view.to_width = 5;
  layer_count = 0;
  CHECK(aw_gl_render(renderer, &server, &target, (struct rect){0}, &fence));
  expect(W - 1, H - 1, 0, 0, 0);

  /* At 8/5 scale the damage also covers one texel left of the opaque popup
   * and that border must come from the base layer. */
  layer_count = 2;
  CHECK(aw_gl_render(renderer, &server, &target, part, &fence));
  expect(1, 1, 0, 0, 0);
  expect(2, 1, 0, 255, 0);
  expect(3, 1, 255, 0, 0);
  uint32_t cpu[W * H] = {0};
  CHECK(render(&server, cpu, W, part));
  CHECK(cpu[W + 2] == 0xff00ff00 && cpu[W + 3] == 0xff0000ff);

  /* The popup hides an unfinished DMA-BUF for interior damage. Expanding
   * the clip to include its left edge must wait for the base again. */
  struct dmabuf pending = {.fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
  CHECK(pending.fd >= 0);
  base.shm = NULL;
  base.dmabuf = &pending;
  base.fence = -1;
  const struct rect inside = {3, 1, 4, 3};
  overlay.pixel = 0xff0000ff;
  CHECK(dmabuf_prepare_scene(&server, inside) == 1 && !base.ready);
  CHECK(render(&server, cpu, W, inside) && cpu[W + 4] == 0xffff0000);
  CHECK(aw_gl_render(renderer, &server, &target, inside, &fence));
  expect(4, 1, 0, 0, 255);
  CHECK(dmabuf_prepare_scene(&server, part) == 0 && base.waiter == &server);
  dmabuf_cancel_wait(&server);
  close(pending.fd);
  aw_gl_disconnect(renderer);
}

static void pool_lifetime(void) {
  layer_count = 0;
  anland_device_fb_t slots[ANLAND_DEVICE_MAX_BUFS + 1];
  int fence;
  aw_gl_disconnect(NULL);
  aw_gl_disconnect(renderer);
  target_imports = 0;
  for (int i = 0; i <= ANLAND_DEVICE_MAX_BUFS; ++i)
    slots[i] = target;
  /* The fake slots have identical metadata, including the fd number. */
  for (int i = 0; i < ANLAND_DEVICE_MAX_BUFS * 3; ++i)
    CHECK(aw_gl_render(renderer, &server, &slots[i % ANLAND_DEVICE_MAX_BUFS],
                       full(), &fence));
  CHECK(target_imports == ANLAND_DEVICE_MAX_BUFS);
  CHECK(!aw_gl_render(renderer, &server, &slots[ANLAND_DEVICE_MAX_BUFS], full(),
                      &fence));
  GLuint previous = renderer->slots[0].texture;
  CHECK(glIsTexture(previous));
  aw_gl_disconnect(renderer);
  CHECK(!glIsTexture(previous));
  /* The next connection may recycle all addresses and fd numbers. */
  CHECK(aw_gl_render(renderer, &server, &slots[0], full(), &fence));
  CHECK(target_imports == ANLAND_DEVICE_MAX_BUFS + 1);
  aw_gl_disconnect(renderer);
}

static void image_lifetime(struct buffer *b) {
  enum { N = sizeof(renderer->images) / sizeof(*renderer->images) };
  struct wl_resource *resources[N + 1];
  aw_gl_reset_stats(renderer);
  int fence;
  /* All entries deliberately have identical fd and geometry. */
  for (int i = 0; i < N; ++i) {
    b->resource = resources[i] = new_buffer();
    b->ready = false;
    CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
    CHECK(fence == -1 && live_images == i + 1);
  }
  /* A fresh attach of the same object must still wait for the new writer. */
  b->resource = resources[0];
  b->ready = false;
  b->fence = dup(input_fd);
  CHECK(b->fence >= 0);
  close(b->fence);
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence));
  CHECK(!b->ready && !aw_gl_get_stats(renderer).input_reuses);
  b->fence = dup(input_fd);
  CHECK(b->fence >= 0);
  rgb[0] = 141;
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
  CHECK(b->fence == -1 && b->ready);
  expect(0, 0, 141, 56, 183);
  rgb[0] = 25;
  b->resource = resources[N] = new_buffer();
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
  CHECK(live_images == N);
  CHECK(wl_resource_get_destroy_listener(resources[0], input_destroyed));
  CHECK(!wl_resource_get_destroy_listener(resources[1], input_destroyed));
  CHECK(aw_gl_get_stats(renderer).input_imports == N + 1 &&
        aw_gl_get_stats(renderer).input_reuses == 1);
  wl_resource_destroy(resources[N]);
  b->resource = NULL;
  CHECK(live_images == N - 1);
  /* An already destroyed wl_buffer may remain attached until replaced. */
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
  expect(0, 0, 25, 56, 183);
  CHECK(live_images == N - 1 &&
        aw_gl_get_stats(renderer).input_imports == N + 2);
  /* A driver refusing to rebind an image must not leave a stale hit. There
   * is no CPU fallback for our mock DMA-BUF (an eventfd). */
  b->resource = resources[0];
  fail_bind = true;
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence));
  CHECK(!wl_resource_get_destroy_listener(b->resource, input_destroyed) &&
        live_images == N - 2 && aw_gl_get_stats(renderer).input_reuses == 1);
  fail_bind = false;
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
  CHECK(live_images == N - 1 &&
        aw_gl_get_stats(renderer).input_imports == N + 3);
  aw_gl_disconnect(renderer);
  CHECK(!live_images && aw_gl_get_stats(renderer).input_imports == N + 3);
  for (int i = 0; i < N; ++i) {
    CHECK(!wl_resource_get_destroy_listener(resources[i], input_destroyed));
    wl_resource_destroy(resources[i]);
  }
  b->resource = NULL;
  aw_gl_reset_stats(renderer);
  CHECK(!aw_gl_get_stats(renderer).input_imports &&
        !aw_gl_get_stats(renderer).input_reuses &&
        !aw_gl_get_stats(renderer).finishes);
  b->ready = false;
}

static void count_wake(void *data) { ++*(int *)data; }

static void async_writer(struct buffer *b) {
  int wakes = 0;
  server.schedule = count_wake;
  server.host = &wakes;
  b->fence = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  CHECK(b->fence >= 0);
  layers[0].x = panel.width;
  CHECK(dmabuf_prepare_scene(&server, full()) == 1 && !b->ready);
  layers[0].x = 0;
  CHECK(dmabuf_prepare_scene(&server, full()) == 0 && b->waiter == &server);
  CHECK(dmabuf_prepare_scene(&server, full()) == 0 && !b->ready);
  CHECK(!wl_event_loop_dispatch(server.loop, 0) && !wakes);
  /* Disconnect or replacement must forget the old watch without consuming
   * its fence. The same attach can still be needed after a reconnect. */
  dmabuf_cancel_wait(&server);
  CHECK(!b->waiter && !server.writer_watch && !server.writer);
  CHECK(dmabuf_prepare_scene(&server, full()) == 0);
  CHECK(!eventfd_write(b->fence, 1));
  CHECK(!wl_event_loop_dispatch(server.loop, 100) && wakes == 1);
  CHECK(!b->waiter && !server.writer_watch && !server.writer);
  CHECK(dmabuf_prepare_scene(&server, full()) == 1 && b->ready);
  CHECK(b->fence == -1);
  b->ready = false;
  server.schedule = NULL;
  server.host = NULL;
}

static void fence_lifetime(void) {
  panel = (struct panel){.width = 3, .height = 2, .glass = {3, 2}};
  target = (anland_device_fb_t){
      .fd = 42, .width = 3, .height = 2, .stride = 12, .format = 1};
  expected_format = DRM_FORMAT_ABGR8888;
  uint8_t memory[8];
  struct dmabuf d = {.fd = input_fd,
                     .opaque = true,
                     .width = 1,
                     .height = 1,
                     .offset = 4,
                     .map = memory,
                     .stride = 8};
  struct buffer b = {
      .dmabuf = &d, .opaque = true, .width = 1, .height = 1, .fence = -1};
  struct surface surface = {
      .current = {
          .buffer = &b, .scale = 1, .view = {.to_width = 3, .to_height = 2}}};
  layers[0] = (struct placed){&surface, 0, 0, 1};
  layer_count = 1;
  async_writer(&b);
  image_lifetime(&b);
  b.resource = new_buffer();
  renderer->create_sync = make_sync;
  renderer->destroy_sync = destroy_sync;
  renderer->dup_fence = dup_fence;
  CHECK(!aw_gl_wait_acquire(NULL, input_fd));
  CHECK(!aw_gl_wait_acquire(renderer, input_fd)); /* Missing wait extension. */
  renderer->wait_sync = reject_wait;
  /* make_sync rejects import attributes. None of these may reach it. */
  CHECK(!aw_gl_wait_acquire(renderer, -1));
  CHECK(!aw_gl_wait_acquire(renderer, input_fd)); /* Readable eventfd. */
  CHECK(fcntl(input_fd, F_GETFD) >= 0);
  signal_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  int fence;
  b.fence = dup(signal_fd);
  CHECK(b.fence >= 0);
  close(b.fence);
  CHECK(!aw_gl_render(renderer, &server, &target, full(), &fence) &&
        fence == -1 && b.holds == 0);
  b.fence = -1;
  CHECK(signal_fd >= 0 &&
        aw_gl_render(renderer, &server, &target, full(), &fence));
  CHECK(fence >= 0 && b.holds == 1);
  close(fence);
  CHECK(!wl_event_loop_dispatch(server.loop, 0) && b.holds == 1);
  expect(0, 0, 25, 56, 183);
  /* Destroying an image handle must not release an in-flight GPU read. */
  CHECK(live_images == 1);
  wl_resource_destroy(b.resource);
  b.resource = NULL;
  CHECK(!live_images && b.holds == 1);
  CHECK(!eventfd_write(signal_fd, 1));
  CHECK(!wl_event_loop_dispatch(server.loop, 500) && b.holds == 0);
  eventfd_t signalled;
  CHECK(!eventfd_read(signal_fd, &signalled));
  /* A layer to the right of the damage has an invalid acquire fence. It must
   * neither stall the frame nor consume a read hold. */
  struct buffer miss = b;
  miss.ready = false;
  miss.fence = dup(signal_fd);
  CHECK(miss.fence >= 0);
  close(miss.fence);
  struct surface right = surface;
  right.current.buffer = &miss;
  layers[1] = (struct placed){&right, 1, 0, 1};
  layer_count = 2;
  CHECK(aw_gl_render(renderer, &server, &target, (struct rect){0, 0, 1, 1},
                     &fence) &&
        fence >= 0 && b.holds == 1 && !miss.holds && !miss.ready);
  close(fence);
  CHECK(!eventfd_write(signal_fd, 1));
  CHECK(!wl_event_loop_dispatch(server.loop, 500) && !b.holds);
  CHECK(!eventfd_read(signal_fd, &signalled));
  layer_count = 1;
  b.resource = new_buffer();
  aw_gl_reset_stats(renderer);
  for (int i = 1; i <= 3; i++) {
    CHECK(aw_gl_render(renderer, &server, &target, full(), &fence) &&
          b.holds == i && fence >= 0);
    close(fence);
  }
  /* If there are no more asynchronous read slots, the GPU must finish now. */
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence) &&
        b.holds == 3 && fence == -1);
  CHECK(aw_gl_get_stats(renderer).input_imports == 1 &&
        aw_gl_get_stats(renderer).input_reuses == 3 &&
        aw_gl_get_stats(renderer).finishes == 1);
  aw_gl_disconnect(renderer);
  CHECK(!b.holds && !live_images && aw_gl_get_stats(renderer).finishes == 1);
  CHECK(aw_gl_render(renderer, &server, &target, full(), &fence) &&
        b.holds == 1 && fence >= 0);
  close(fence);
  close(signal_fd);
  aw_gl_destroy(renderer);
  CHECK(!b.holds && !live_images &&
        !wl_resource_get_destroy_listener(b.resource, input_destroyed));
  wl_resource_destroy(b.resource);
}

static PFNEGLCREATEIMAGEKHRPROC real_import;
static bool force_upload;
static int input_imports;

static EGLImageKHR try_image(EGLDisplay dpy, EGLContext context, EGLenum type,
                             EGLClientBuffer data, const EGLint *attrs) {
  bool source = false;
  for (int i = 0; attrs[i] != EGL_NONE; i += 2)
    if (attrs[i] == EGL_DMA_BUF_PLANE0_FD_EXT)
      source = attrs[i + 1] == input_fd;
  if (source && force_upload)
    return EGL_NO_IMAGE_KHR;
  EGLImageKHR imported = real_import(dpy, context, type, data, attrs);
  if (imported != EGL_NO_IMAGE_KHR) {
    if (source)
      ++input_imports;
    else
      ++target_imports;
  }
  return imported;
}

/* Reject a valid fence after checking EGL receives an independent copy. */
static int original_fence;
static EGLSyncKHR reject_import(EGLDisplay dpy, EGLenum type,
                                const EGLint *attrs) {
  CHECK(dpy == renderer->display && type == EGL_SYNC_NATIVE_FENCE_ANDROID &&
        attrs && attrs[0] == EGL_SYNC_NATIVE_FENCE_FD_ANDROID &&
        attrs[1] != original_fence && attrs[2] == EGL_NONE);
  CHECK(fcntl(attrs[1], F_GETFD) == FD_CLOEXEC && !close(attrs[1]));
  return EGL_NO_SYNC_KHR;
}

static void native_acquire(void) {
  if (!renderer->wait_sync || !renderer->create_sync ||
      !renderer->destroy_sync || !renderer->dup_fence) {
    fprintf(stderr, "EGL native acquire wait unavailable on this renderer\n");
    return;
  }
  int acquire;
  layer_count = 0;
  CHECK(aw_gl_render(renderer, &server, &target, full(), &acquire));
  CHECK(acquire >= 0);
  /* Both failed import and failed wait must leave the caller's fd valid. */
  original_fence = acquire;
  PFNEGLCREATESYNCKHRPROC create = renderer->create_sync;
  renderer->create_sync = reject_import;
  CHECK(!aw_gl_wait_acquire(renderer, acquire));
  renderer->create_sync = create;
  PFNEGLWAITSYNCKHRPROC wait = renderer->wait_sync;
  renderer->wait_sync = reject_wait;
  CHECK(!aw_gl_wait_acquire(renderer, acquire));
  renderer->wait_sync = wait;
  CHECK(aw_gl_wait_acquire(renderer, acquire));
  CHECK(aw_gl_wait_acquire(renderer, acquire));
  CHECK(fcntl(acquire, F_GETFD) >= 0);

  /* Fail a layer after drawing has started. Software must wait on the
   * original fd and repaint the entire slot, including undamaged pixels. */
  struct buffer solid = {
      .width = 1, .height = 1, .pixel = 0xff00ff00, .opaque = true};
  struct buffer bad = {.width = 2, .height = 2};
  struct surface base = {.current = {.buffer = &solid,
                                     .scale = 1,
                                     .view = {.to_width = panel.width,
                                              .to_height = panel.height}}};
  struct surface overlay = base;
  overlay.current.buffer = &bad;
  layers[0] = (struct placed){&base, 0, 0, 1};
  layers[1] = (struct placed){&overlay, 0, 0, 1};
  layer_count = 2;
  int fence;
  const uint64_t finishes = aw_gl_get_stats(renderer).finishes;
  CHECK(!aw_gl_render(renderer, &server, &target, (struct rect){0, 0, 2, 2},
                      &fence));
  CHECK(fence == -1 && aw_gl_get_stats(renderer).finishes == finishes + 1);
  struct pollfd ready = {.fd = acquire, .events = POLLIN};
  CHECK(poll(&ready, 1, FENCE_MS) == 1 && ready.revents == POLLIN);
  CHECK(!close(acquire));
  aw_gl_disconnect(renderer);
  const size_t size = (size_t)target.stride * target.height;
  uint32_t *dst =
      mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, target.fd, 0);
  CHECK(dst != MAP_FAILED);
  struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_RW | DMA_BUF_SYNC_START};
  CHECK(!ioctl(target.fd, DMA_BUF_IOCTL_SYNC, &sync));
  layer_count = 1;
  solid.pixel = 0xffff0000;
  CHECK(render(&server, dst, target.stride / 4, full()));
  for (unsigned y = 0; y < target.height; ++y)
    for (unsigned x = 0; x < target.width; ++x)
      CHECK(dst[y * (target.stride / 4) + x] == 0xff0000ff);
  sync.flags = DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END;
  CHECK(!ioctl(target.fd, DMA_BUF_IOCTL_SYNC, &sync));
  CHECK(!munmap(dst, size));
  fprintf(stderr, "EGL native acquire reuse and software fallback passed\n");
}

/* Draw directly into the compressed BO. The writer has its own program so the
 * expected colors are independent of the compositor's sampling and swizzle. */
static GLuint pattern_program(void) {
  const char pattern[] =
      "precision highp float;\n"
      "uniform float frame;\n"
      "void main() {\n"
      "  vec2 p = floor(gl_FragCoord.xy);\n"
      "  gl_FragColor = vec4(p.x + frame, p.y, p.x + p.y, 255.) / 255.;\n"
      "}\n";
  GLuint program = glCreateProgram();
  CHECK(program && attach(program, GL_VERTEX_SHADER, vertex, false) &&
        attach(program, GL_FRAGMENT_SHADER, pattern, false));
  glBindAttribLocation(program, 0, "position");
  glLinkProgram(program);
  GLint linked;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  CHECK(linked);
  return program;
}

static void draw_pattern(GLuint program, GLuint dst, int frame) {
  GLint previous;
  glGetIntegerv(GL_CURRENT_PROGRAM, &previous);
  glUseProgram(program);
  glUniform1f(glGetUniformLocation(program, "frame"), frame);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         dst, 0);
  CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  glViewport(0, 0, target.width, target.height);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_BLEND);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glFinish();
  glUseProgram(previous);
  CHECK(glGetError() == GL_NO_ERROR);
}

static struct gbm_bo *ubwc_bo(int width, int height, uint32_t format) {
  const uint64_t modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;
  struct gbm_bo *bo = gbm_bo_create_with_modifiers2(
      renderer->gbm, width, height, format, &modifier, 1, GBM_BO_USE_RENDERING);
  if (bo && (gbm_bo_get_modifier(bo) != modifier ||
             gbm_bo_get_plane_count(bo) != 1 || gbm_bo_get_offset(bo, 0))) {
    gbm_bo_destroy(bo);
    return NULL;
  }
  return bo;
}

static GLuint writer_texture(const struct dmabuf *d) {
  EGLImageKHR image = import_image(
      renderer, d->fd, d->opaque ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888,
      d->width, d->height, d->stride, d->offset, d->modifier);
  CHECK(image != EGL_NO_IMAGE_KHR);
  GLuint id;
  texture(&id);
  CHECK(bind_import(renderer, image));
  CHECK(renderer->destroy_image(renderer->display, image));
  return id;
}

/* Model a client writing an XR24 base and two overlapping AR24 subsurfaces.
 * The contexts share only the display and the exported storage, no GL objects.
 * Never finish the writer on the CPU before handing its buffers to the scene.
 */
static int ubwc_layers(const struct dmabuf *base, uint32_t *cpu,
                       const uint8_t *out) {
  enum { N = 3, FRAMES = 8 };
  const int w = base->width, h = base->height;
  struct gbm_bo *bo[N] = {0};
  for (int i = 1; i < N; ++i) {
    bo[i] = ubwc_bo(w, h, GBM_FORMAT_ARGB8888);
    if (!bo[i]) {
      for (int j = 1; j < i; ++j)
        gbm_bo_destroy(bo[j]);
      fprintf(stderr, "SKIP GBM cannot allocate UBWC AR24 overlays\n");
      return 77;
    }
  }
  aw_gl_disconnect(renderer);
  aw_gl_reset_stats(renderer);
  renderer->create_image = real_import;
  struct aw_gl writer = {.display = renderer->display};
  CHECK(init_context(&writer));
  GLuint fbo, tex[N];
  glGenFramebuffers(1, &fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glDisable(GL_DITHER);
  struct dmabuf d[N];
  struct buffer b[N];
  struct surface s[N];
  panel = (struct panel){.width = w, .height = h, .glass = {w, h}};
  layer_count = N;
  for (int i = 0; i < N; ++i) {
    d[i] = *base;
    d[i].y_invert = false;
    if (i) {
      d[i].fd = gbm_bo_get_fd(bo[i]);
      d[i].stride = (int)gbm_bo_get_stride(bo[i]);
      d[i].opaque = false;
    }
    CHECK(d[i].fd >= 0);
    tex[i] = writer_texture(&d[i]);
    b[i] = (struct buffer){.dmabuf = &d[i],
                           .opaque = d[i].opaque,
                           .width = w,
                           .height = h,
                           .fence = -1,
                           .resource = new_buffer()};
    s[i] =
        (struct surface){.current = {.buffer = &b[i],
                                     .scale = 1,
                                     .view = {.to_width = w, .to_height = h}}};
  }
  layers[0] = (struct placed){&s[0], 0, 0, 1};
  layers[1] = (struct placed){&s[1], 13, -7, 1};
  layers[2] = (struct placed){&s[2], -23, 11, 1};
  int wakes = 0;
  server.schedule = count_wake;
  server.host = &wakes;
  const bool native =
      renderer->create_sync && renderer->destroy_sync && renderer->dup_fence;
  uploaded = 0;
  for (int frame = 0; frame < FRAMES; ++frame) {
    /* Premultiplied alpha of 1/3 and 2/3. Multiples of nine in the base
     * and three in the first overlay keep both blend steps exact. */
    const int colors[N][4] = {{9 * (7 + frame), 99, 153, 255},
                              {69, 3 * (4 + frame), 27, 85},
                              {10, 25, 113 + frame, 170}};
    if (frame == FRAMES / 2) {
      /* Only the middle wl_buffer changes identity. Both neighbors stay hot. */
      wl_resource_destroy(b[1].resource);
      b[1].resource = new_buffer();
    }
    CHECK(eglMakeCurrent(writer.display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                         writer.context));
    for (int i = 0; i < N; ++i) {
      CHECK(!b[i].holds && b[i].fence == -1);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, tex[i], 0);
      CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) ==
            GL_FRAMEBUFFER_COMPLETE);
      const int *c = colors[i];
      glClearColor(c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, c[3] / 255.f);
      glClear(GL_COLOR_BUFFER_BIT);
      CHECK(glGetError() == GL_NO_ERROR);
      b[i].ready = false;
      if (native) {
        b[i].fence = export_fence(renderer);
        CHECK(b[i].fence >= 0);
      } else {
        glFlush(); /* dmabuf_prepare_scene polls the implicit writer. */
      }
    }
    CHECK(eglMakeCurrent(renderer->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                         renderer->context));
    int ready;
    while ((ready = dmabuf_prepare_scene(&server, full())) == 0) {
      const int before = wakes;
      CHECK(!wl_event_loop_dispatch(server.loop, FENCE_MS) &&
            wakes == before + 1);
    }
    CHECK(ready == 1 && !server.writer_watch && !server.writer);
    for (int i = 0; i < N; ++i)
      CHECK(b[i].ready && b[i].fence == -1 && !b[i].waiter);
    int fence;
    CHECK(aw_gl_render(renderer, &server, &target, full(), &fence));
    if (fence >= 0) {
      for (int i = 0; i < N; ++i)
        CHECK(b[i].holds == 1);
      CHECK(!wl_event_loop_dispatch(server.loop, FENCE_MS));
      close(fence);
    }
    for (int i = 0; i < N; ++i)
      CHECK(!b[i].holds);
    CHECK(render(&server, cpu, w, full()));
    CHECK(dmabuf_sync_read(target.fd, false));
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) {
        uint8_t want[4] = {0, 0, 0, 255};
        for (int i = 0; i < N; ++i) {
          const int u = x - layers[i].x, v = y - layers[i].y;
          if (u < 0 || u >= w || v < 0 || v >= h)
            continue;
          for (int c = 0; c < 3; ++c)
            want[c] = colors[i][c] + want[c] * (255 - colors[i][3]) / 255;
        }
        const uint8_t *gpu = out + y * target.stride + x * 4;
        const uint8_t *sw = (const uint8_t *)(cpu + y * w + x);
        if (memcmp(gpu, want, 4) || memcmp(sw, want, 4)) {
          fprintf(stderr,
                  "UBWC layers frame %d at %d,%d GPU %d,%d,%d,%d "
                  "CPU %d,%d,%d,%d want %d,%d,%d,255\n",
                  frame, x, y, gpu[0], gpu[1], gpu[2], gpu[3], sw[0], sw[1],
                  sw[2], sw[3], want[0], want[1], want[2]);
          exit(1);
        }
      }
    CHECK(dmabuf_sync_read(target.fd, true));
  }
  struct aw_gl_stats stats = aw_gl_get_stats(renderer);
  CHECK(stats.input_imports == N + 1 &&
        stats.input_reuses == N * FRAMES - N - 1 && !stats.dmabuf_uploads &&
        !stats.shm_uploads && !uploaded);
  server.schedule = NULL;
  server.host = NULL;
  free(server.blend);
  server.blend = NULL;
  server.blend_size = 0;
  CHECK(eglDestroyContext(writer.display, writer.context));
  for (int i = 0; i < N; ++i) {
    wl_resource_destroy(b[i].resource);
    if (i) {
      close(d[i].fd);
      gbm_bo_destroy(bo[i]);
    }
  }
  fprintf(stderr, "UBWC XR24 + two AR24 layers passed (%s, %d writer wakes)\n",
          native ? "native fences" : "implicit sync", wakes);
  return 0;
}

static int native_buffers(bool ubwc) {
  enum { W = 127, H = 61 };
  renderer = aw_gl_create(NULL);
  if (!renderer || !renderer->gbm) {
    aw_gl_destroy(renderer);
    fprintf(stderr, "SKIP no GBM renderer with DMA-BUF import\n");
    return 77;
  }
  struct stat st;
  CHECK(!fstat(renderer->fd, &st) && aw_gl_device(renderer) == st.st_rdev);
  if (ubwc && !aw_gl_ubwc_device(renderer)) {
    aw_gl_destroy(renderer);
    fprintf(stderr, "SKIP no single-plane UBWC import on this renderer\n");
    return 77;
  }
  const uint32_t usage = GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR;
  struct gbm_bo *src =
      ubwc ? ubwc_bo(W, H, GBM_FORMAT_XRGB8888)
           : gbm_bo_create(renderer->gbm, W, H, GBM_FORMAT_XRGB8888, usage);
  struct gbm_bo *dst =
      gbm_bo_create(renderer->gbm, W, H, GBM_FORMAT_ABGR8888, usage);
  if (!src || !dst) {
    if (src)
      gbm_bo_destroy(src);
    if (dst)
      gbm_bo_destroy(dst);
    aw_gl_destroy(renderer);
    fprintf(stderr, "SKIP GBM cannot allocate %s input and linear output\n",
            ubwc ? "UBWC" : "linear");
    return 77;
  }
  input_fd = gbm_bo_get_fd(src);
  struct dmabuf d = {.fd = input_fd,
                     .modifier = ubwc ? DRM_FORMAT_MOD_QCOM_COMPRESSED
                                      : DRM_FORMAT_MOD_LINEAR,
                     .gbm = ubwc ? renderer->gbm : NULL,
                     .stride = (int)gbm_bo_get_stride(src),
                     .width = W,
                     .height = H,
                     .opaque = true};
  target = (anland_device_fb_t){.fd = gbm_bo_get_fd(dst),
                                .width = W,
                                .height = H,
                                .stride = gbm_bo_get_stride(dst),
                                .format = 1};
  CHECK(input_fd >= 0 && target.fd >= 0);
  GLuint writer = 0, compressed = 0;
  if (ubwc) {
    compressed = writer_texture(&d);
    writer = pattern_program();
  } else {
    d.size = (size_t)d.stride * H;
    d.map = mmap(NULL, d.size, PROT_READ | PROT_WRITE, MAP_SHARED, d.fd, 0);
    CHECK(d.map != MAP_FAILED);
  }
  const uint8_t *out =
      mmap(NULL, target.stride * H, PROT_READ, MAP_SHARED, target.fd, 0);
  CHECK(out != MAP_FAILED);
  struct buffer b = {
      .dmabuf = &d, .opaque = true, .width = W, .height = H, .fence = -1};
  panel = (struct panel){
      .width = W * 100 / 175, .height = H * 100 / 175, .glass = {W, H}};
  struct surface surface = {.current = {.buffer = &b,
                                        .scale = 1,
                                        .view = {.to_width = panel.width,
                                                 .to_height = panel.height}}};
  layers[0] = (struct placed){&surface, 0, 0, 1};
  layer_count = 1;
  server.panel = &panel;
  open_client();
  real_import = renderer->create_image;
  renderer->create_image = try_image;
  uint32_t cpu[W * H];
  struct wl_resource *resources[2] = {new_buffer(), new_buffer()};
  for (int i = 0; i < 16; ++i) {
    /* Rewrite the same BO after its read fence. Each orientation has one
     * wl_buffer, and each attach has a fresh readiness check. */
    if (ubwc) {
      draw_pattern(writer, compressed, i);
    } else {
      struct dma_buf_sync sync = {.flags =
                                      DMA_BUF_SYNC_WRITE | DMA_BUF_SYNC_START};
      CHECK(!ioctl(d.fd, DMA_BUF_IOCTL_SYNC, &sync));
      for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
          uint8_t *p = (uint8_t *)d.map + y * d.stride + x * 4;
          p[0] = x + y;
          p[1] = y;
          p[2] = x + i;
          p[3] = 0;
        }
      sync.flags = DMA_BUF_SYNC_WRITE | DMA_BUF_SYNC_END;
      CHECK(!ioctl(d.fd, DMA_BUF_IOCTL_SYNC, &sync));
    }
    if (i == 8) {
      /* Force new import attempts on the fallback path. */
      force_upload = true;
      for (int j = 0; j < 2; ++j) {
        wl_resource_destroy(resources[j]);
        resources[j] = new_buffer();
      }
    }
    const bool partial = i & 1;
    const bool previous_invert = i & 2;
    d.y_invert = previous_invert != partial;
    b.resource = resources[d.y_invert];
    b.ready = false;
    const struct rect damage = partial ? (struct rect){13, 3, 31, 12} : full();
    const struct rect clip = picture_rect(&panel, damage);
    uploaded = 0;
    int fence = -1;
    CHECK(aw_gl_render(renderer, &server, &target, damage, &fence));
    CHECK(b.ready);
    CHECK(uploaded == (force_upload
                           ? (unsigned)(clip.x2 - clip.x1) * (clip.y2 - clip.y1)
                           : 0));
    if (fence >= 0) {
      CHECK(b.holds == !force_upload);
      struct pollfd done = {.fd = fence, .events = POLLIN};
      CHECK(poll(&done, 1, FENCE_MS) == 1 && done.revents == POLLIN);
      if (b.holds)
        CHECK(!wl_event_loop_dispatch(server.loop, FENCE_MS));
      close(fence);
    }
    CHECK(!b.holds);
    CHECK(render(&server, cpu, W, damage));
    CHECK(dmabuf_sync_read(target.fd, false));
    for (int y = 0; y < H; ++y)
      for (int x = 0; x < W; ++x) {
        const bool changed =
            x >= clip.x1 && x < clip.x2 && y >= clip.y1 && y < clip.y2;
        const int row =
            (changed ? d.y_invert : previous_invert) ? H - 1 - y : y;
        const int red = x + (changed ? i : i - 1);
        const uint8_t *p = out + y * target.stride + x * 4;
        const uint8_t *q = (const uint8_t *)(cpu + y * W + x);
        if (p[0] != red || p[1] != row || p[2] != x + row || p[3] != 255 ||
            memcmp(p, q, 4)) {
          fprintf(stderr,
                  "frame %d at %d,%d GPU %d,%d,%d,%d CPU %d,%d,%d,%d "
                  "want %d,%d,%d,255\n",
                  i, x, y, p[0], p[1], p[2], p[3], q[0], q[1], q[2], q[3], red,
                  row, x + row);
          exit(1);
        }
      }
    CHECK(dmabuf_sync_read(target.fd, true));
  }
  CHECK(input_imports == 2 && target_imports == 1);
  struct aw_gl_stats stats = aw_gl_get_stats(renderer);
  CHECK(stats.input_imports == 2 && stats.input_reuses == 6 &&
        stats.dmabuf_uploads == 8 && !stats.shm_uploads);
  int result = 0;
  if (ubwc) {
    CHECK(!d.map);
    glDeleteTextures(1, &compressed);
    glDeleteProgram(writer);
    fprintf(stderr, "UBWC import, reuse, upload and CPU readback passed\n");
    result = ubwc_layers(&d, cpu, out);
  } else {
    native_acquire();
  }
  aw_gl_disconnect(renderer);
  munmap((void *)out, target.stride * H);
  if (d.map)
    munmap(d.map, d.size);
  close(input_fd);
  close(target.fd);
  gbm_bo_destroy(src);
  gbm_bo_destroy(dst);
  aw_gl_destroy(renderer);
  close_client();
  return result;
}

int main(int argc, char **argv) {
  if (argc == 2 && !strcmp(argv[1], "--dmabuf"))
    return native_buffers(false);
  if (argc == 2 && !strcmp(argv[1], "--ubwc"))
    return native_buffers(true);
  CHECK(argc == 1);
  CHECK(!aw_gl_create("/nonexistent/anland-wayland-test"));
  renderer = calloc(1, sizeof(*renderer));
  CHECK(renderer);
  renderer->fd = -1;
  renderer->display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                            EGL_DEFAULT_DISPLAY, NULL);
  if (!init_context(renderer)) {
    aw_gl_destroy(renderer);
    fprintf(stderr, "SKIP no surfaceless EGL context\n");
    return 77;
  }
  CHECK(init_draw(renderer));
  renderer->create_image = make_image;
  renderer->destroy_image = destroy_image;
  renderer->bind_image = bind_image;
  renderer->modifiers = true;
  server.panel = &panel;
  open_client();
  input_fd = eventfd(1, EFD_CLOEXEC);
  CHECK(input_fd >= 0);
  scaled_pixels();
  partial_pixels();
  pixels();
  pool_lifetime();
  fence_lifetime();
  close(input_fd);
  close_client();
  return 0;
}
