/* SPDX-License-Identifier: GPL-3.0-or-later */
/* GLES compositor for the consumer's single-plane Android output buffers. */
#include "gl_renderer.h"
#include "server/internal.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <limits.h>
#include <linux/sync_file.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* An especially deep stack, or a full queue, takes the synchronous path. */
struct read_batch {
  struct aw_gl *gl;
  struct wl_event_source *watch;
  int fd, count;
  struct buffer *buffers[16];
};

/* The wl_buffer names immutable storage across attaches. Its lifetime is
 * independent of the per-attach GPU reads held by read_batch. */
struct input_image {
  struct aw_gl *gl;
  struct wl_resource *resource;
  struct wl_listener destroyed;
  EGLImageKHR image;
  uint64_t used;
};

struct output_slot {
  const anland_device_fb_t *target;
  anland_device_fb_t layout;
  int logical_width, logical_height; /* Zero until a complete frame succeeds. */
  GLuint texture;
};

struct aw_gl {
  int fd;
  struct gbm_device *gbm;
  EGLDisplay display;
  EGLContext context;
  PFNEGLCREATEIMAGEKHRPROC create_image;
  PFNEGLDESTROYIMAGEKHRPROC destroy_image;
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind_image;
  PFNEGLCREATESYNCKHRPROC create_sync;
  PFNEGLDESTROYSYNCKHRPROC destroy_sync;
  PFNEGLWAITSYNCKHRPROC wait_sync;
  PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence;
  bool modifiers, row_length, es3;
  GLuint fbo, input;
  struct output_slot slots[ANLAND_DEVICE_MAX_BUFS];
  struct input_image images[16];
  uint64_t image_clock;
  struct aw_gl_stats stats;
  GLint source, destination, inverse, remainder, swizzle, opaque, max_size;
  struct read_batch pending[3];
};

/* Both the exported Android buffer and Wayland inputs start at memory row 0.
 * Use that row for the top of the picture. Sample the left/top edge of each
 * output pixel, as the software renderer does, even for a fractional crop. */
static const char vertex[] =
    "#if __VERSION__ >= 300\n"
    "in vec2 position;\n"
    "#else\n"
    "attribute vec2 position;\n"
    "#endif\n"
    "void main() { gl_Position = vec4(position, 0., 1.); }\n";
static const char fragment[] =
    "precision highp float;\n"
    "uniform highp sampler2D pixels;\n"
    "uniform bool swizzle, opaque;\n"
    "#if __VERSION__ >= 300\n"
    "precision highp int;\n"
    "uniform ivec4 source, destination;\n"
    "uniform ivec2 residual;\n"
    "uniform bool inverse;\n"
    "out vec4 color;\n"
    "void main() {\n"
    "  ivec2 at = ivec2(gl_FragCoord.xy) - destination.xy;\n"
    "  ivec2 from = source.xy + at * source.zw;\n"
    "  if (any(notEqual(residual, ivec2(0)))) {\n"
    "    if (all(lessThanEqual(destination.zw, ivec2(65536))))\n"
    "      from += ivec2(uvec2(at) * uvec2(residual) / "
    "uvec2(destination.zw));\n"
    "    else\n"
    "      from += ivec2(vec2(at) * vec2(residual) / vec2(destination.zw));\n"
    "  }\n"
    "  ivec2 size = textureSize(pixels, 0);\n"
    "  from = clamp(from >> 8, ivec2(0), size - 1);\n"
    "  if (inverse) from.y = size.y - 1 - from.y;\n"
    "  vec4 c = texelFetch(pixels, from, 0);\n"
    "#else\n"
    "#define color gl_FragColor\n"
    "uniform vec4 source;\n"
    "uniform vec2 destination;\n"
    "uniform vec4 inverse_size;\n"
    "void main() {\n"
    "  vec2 at = floor(gl_FragCoord.xy) - destination;\n"
    "  vec2 from = floor(source.xy + at * source.zw);\n"
    "  vec2 uv = (from - inverse_size.zw + 0.5) * inverse_size.xy;\n"
    "  if (inverse_size.y < 0.) uv.y += 1.;\n"
    "  vec4 c = texture2D(pixels, uv);\n"
    "#endif\n"
    "  if (swizzle) c = c.bgra;\n"
    "  if (opaque) c.a = 1.0;\n"
    "  color = c;\n"
    "}\n";

static bool extension(const char *list, const char *name) {
  size_t n = strlen(name);
  const char *p = list;
  while (p && (p = strstr(p, name))) {
    if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' '))
      return true;
    p += n;
  }
  return false;
}

static bool attach(GLuint program, GLenum type, const char *source, bool es3) {
  GLuint shader = glCreateShader(type);
  if (!shader)
    return false;
  const char *parts[] = {es3 ? "#version 300 es\n" : "#version 100\n", source};
  glShaderSource(shader, 2, parts, NULL);
  glCompileShader(shader);
  GLint compiled = 0;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
  if (compiled)
    glAttachShader(program, shader);
  else {
    char why[256] = {0};
    glGetShaderInfoLog(shader, sizeof(why), NULL, why);
    server_log("GLES shader compilation failed: %s", why);
  }
  glDeleteShader(shader);
  return compiled != 0;
}

static void texture(GLuint *id) {
  glGenTextures(1, id);
  glBindTexture(GL_TEXTURE_2D, *id);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

/* The private context owns all GL objects, including the quad. */
static bool init_draw(struct aw_gl *gl) {
  const char *version = (const char *)glGetString(GL_VERSION);
  gl->es3 = version && strstr(version, "OpenGL ES 3.");
  GLuint program = glCreateProgram();
  if (!program || !attach(program, GL_VERTEX_SHADER, vertex, gl->es3) ||
      !attach(program, GL_FRAGMENT_SHADER, fragment, gl->es3))
    return false;
  glBindAttribLocation(program, 0, "position");
  glLinkProgram(program);
  GLint linked = 0;
  glGetProgramiv(program, GL_LINK_STATUS, &linked);
  if (!linked) {
    char why[256] = {0};
    glGetProgramInfoLog(program, sizeof(why), NULL, why);
    server_log("GLES link failed: %s", why);
    return false;
  }
  glUseProgram(program);
  glUniform1i(glGetUniformLocation(program, "pixels"), 0);
  gl->source = glGetUniformLocation(program, "source");
  gl->destination = glGetUniformLocation(program, "destination");
  gl->inverse =
      glGetUniformLocation(program, gl->es3 ? "inverse" : "inverse_size");
  gl->remainder = glGetUniformLocation(program, "residual");
  gl->swizzle = glGetUniformLocation(program, "swizzle");
  gl->opaque = glGetUniformLocation(program, "opaque");
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &gl->max_size);
  const char *extensions = (const char *)glGetString(GL_EXTENSIONS);
  gl->row_length = gl->es3 || extension(extensions, "GL_EXT_unpack_subimage");
  static const GLfloat quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
  glEnableVertexAttribArray(0);
  glDisable(GL_DITHER);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glClearColor(0, 0, 0, 1);
  glGenFramebuffers(1, &gl->fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, gl->fbo);
  return glGetError() == GL_NO_ERROR;
}

static bool init_context(struct aw_gl *gl) {
  const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                          EGL_SURFACE_TYPE, 0, EGL_NONE};
  const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  EGLConfig config;
  EGLint count;
  if (gl->display == EGL_NO_DISPLAY ||
      !eglInitialize(gl->display, NULL, NULL) ||
      !eglBindAPI(EGL_OPENGL_ES_API) ||
      !eglChooseConfig(gl->display, attrs, &config, 1, &count) || !count)
    return false;
  gl->context = eglCreateContext(gl->display, config, EGL_NO_CONTEXT, version);
  return gl->context != EGL_NO_CONTEXT &&
         eglMakeCurrent(gl->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                        gl->context);
}

static struct aw_gl *create_renderer(const char *node, bool gbm) {
  struct aw_gl *gl = calloc(1, sizeof(*gl));
  if (!gl)
    return NULL;
  gl->fd = node ? open(node, O_RDWR | O_CLOEXEC) : -1;
  if (node && gl->fd < 0)
    goto fail;
  if (gbm) {
    gl->gbm = gbm_create_device(gl->fd);
    if (!gl->gbm)
      goto fail;
    gl->display = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gl->gbm, NULL);
  } else {
    gl->display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                        EGL_DEFAULT_DISPLAY, NULL);
  }
  if (!init_context(gl))
    goto fail;
  const char *extensions = eglQueryString(gl->display, EGL_EXTENSIONS);
  if (!extension(extensions, "EGL_EXT_image_dma_buf_import") ||
      !extension((const char *)glGetString(GL_EXTENSIONS), "GL_OES_EGL_image"))
    goto fail;
  gl->modifiers =
      extension(extensions, "EGL_EXT_image_dma_buf_import_modifiers");
  gl->create_image =
      (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
  gl->destroy_image =
      (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
  gl->bind_image = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress(
      "glEGLImageTargetTexture2DOES");
  if (!gl->create_image || !gl->destroy_image || !gl->bind_image ||
      !init_draw(gl))
    goto fail;
  if (extension(extensions, "EGL_ANDROID_native_fence_sync")) {
    gl->create_sync =
        (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    gl->destroy_sync =
        (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    gl->dup_fence = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress(
        "eglDupNativeFenceFDANDROID");
    if (extension(extensions, "EGL_KHR_wait_sync"))
      gl->wait_sync =
          (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
  }
  server_log("GLES renderer: %s (%s)", glGetString(GL_RENDERER),
             gbm ? node : "Mesa surfaceless");
  return gl;
fail:
  aw_gl_destroy(gl);
  return NULL;
}

struct aw_gl *aw_gl_create(const char *render_node) {
  const char *node =
      render_node && *render_node ? render_node : "/dev/dri/renderD128";
  struct aw_gl *gl = create_renderer(node, true);
  /* Some KGSL builds expose dma-buf import through surfaceless EGL alone. */
  if (!gl && extension(eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS),
                       "EGL_MESA_platform_surfaceless"))
    gl = create_renderer(render_node && *render_node ? node : NULL, false);
  return gl;
}

uint64_t aw_gl_device(struct aw_gl *gl) {
  if (!gl)
    return 0;
  struct stat st;
  if (gl->gbm)
    return !fstat(gl->fd, &st) && S_ISCHR(st.st_mode) ? st.st_rdev : 0;
  /* Surfaceless Mesa chooses its own GPU. Never guess a render node for
   * linux-dmabuf clients, notably on systems with more than one GPU. */
  PFNEGLQUERYDISPLAYATTRIBEXTPROC query =
      (PFNEGLQUERYDISPLAYATTRIBEXTPROC)eglGetProcAddress(
          "eglQueryDisplayAttribEXT");
  PFNEGLQUERYDEVICESTRINGEXTPROC string =
      (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress(
          "eglQueryDeviceStringEXT");
  EGLAttrib device;
  if (!query || !string || !query(gl->display, EGL_DEVICE_EXT, &device))
    return 0;
  const char *path = string((EGLDeviceEXT)device, EGL_DRM_RENDER_NODE_FILE_EXT);
  return path && !stat(path, &st) && S_ISCHR(st.st_mode) ? st.st_rdev : 0;
}

struct aw_gl_stats aw_gl_get_stats(const struct aw_gl *gl) {
  return gl ? gl->stats : (struct aw_gl_stats){0};
}

struct gbm_device *aw_gl_ubwc_device(struct aw_gl *gl) {
  if (!gl || !gl->modifiers || !gl->gbm)
    return NULL;
  PFNEGLQUERYDMABUFMODIFIERSEXTPROC query =
      (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
  const uint32_t formats[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888};
  for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); i++) {
    EGLuint64KHR mods[64];
    EGLBoolean external[64];
    EGLint count = 0;
    if (!query || !query(gl->display, formats[i], 64, mods, external, &count) ||
        gbm_device_get_format_modifier_plane_count(gl->gbm, formats[i],
                                                  DRM_FORMAT_MOD_QCOM_COMPRESSED) != 1)
      return NULL;
    bool supported = false;
    for (int j = 0; j < count && j < 64; j++)
      supported |= mods[j] == DRM_FORMAT_MOD_QCOM_COMPRESSED && !external[j];
    if (!supported)
      return NULL;
  }
  return gl->gbm;
}

void aw_gl_reset_stats(struct aw_gl *gl) {
  if (gl)
    gl->stats = (struct aw_gl_stats){0};
}

static uint32_t target_format(uint32_t hal) {
  switch (hal) {
  case 1:
    return DRM_FORMAT_ABGR8888;
  case 2:
    return DRM_FORMAT_XBGR8888;
  case 5:
    return DRM_FORMAT_ARGB8888;
  default:
    return DRM_FORMAT_INVALID;
  }
}

static EGLImageKHR import_image(struct aw_gl *gl, int fd, uint32_t format,
                                uint32_t width, uint32_t height,
                                uint32_t stride, uint32_t offset,
                                uint64_t modifier) {
  if (fd < 0 || format == DRM_FORMAT_INVALID || !width || !height ||
      width > (uint32_t)gl->max_size || height > (uint32_t)gl->max_size ||
      stride < width * 4 || stride > INT_MAX || offset > INT_MAX ||
      stride % 4 || offset % 4 ||
      (modifier != DRM_FORMAT_MOD_LINEAR && modifier != DRM_FORMAT_MOD_INVALID &&
       (!gl->modifiers || modifier != DRM_FORMAT_MOD_QCOM_COMPRESSED)))
    return EGL_NO_IMAGE_KHR;
  const bool layout = gl->modifiers && modifier != DRM_FORMAT_MOD_INVALID;
  const EGLint attrs[] = {EGL_WIDTH,
                          (EGLint)width,
                          EGL_HEIGHT,
                          (EGLint)height,
                          EGL_LINUX_DRM_FOURCC_EXT,
                          (EGLint)format,
                          EGL_DMA_BUF_PLANE0_FD_EXT,
                          fd,
                          EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                          (EGLint)offset,
                          EGL_DMA_BUF_PLANE0_PITCH_EXT,
                          (EGLint)stride,
                          layout ? EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT
                                 : EGL_NONE,
                          (EGLint)(modifier & UINT32_MAX),
                          EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                          (EGLint)(modifier >> 32),
                          EGL_NONE};
  return gl->create_image(gl->display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                          NULL, attrs);
}

static bool bind_import(struct aw_gl *gl, EGLImageKHR image) {
  gl->bind_image(GL_TEXTURE_2D, image);
  return glGetError() == GL_NO_ERROR;
}

/* EGL image siblings and submitted draws retain storage after destruction.
 * Only the completion fence releases a pending GPU read of a client buffer. */
static void forget_image(struct input_image *entry) {
  if (!entry->resource)
    return;
  wl_list_remove(&entry->destroyed.link);
  entry->gl->destroy_image(entry->gl->display, entry->image);
  *entry = (struct input_image){0};
}

static void input_destroyed(struct wl_listener *listener, void *data) {
  (void)data;
  struct input_image *entry = wl_container_of(listener, entry, destroyed);
  forget_image(entry);
}

static bool import_input(struct aw_gl *gl, const struct buffer *b) {
  struct input_image *oldest = gl->images;
  if (b->resource) {
    for (size_t i = 0; i < sizeof(gl->images) / sizeof(*gl->images); ++i) {
      struct input_image *entry = &gl->images[i];
      if (entry->resource == b->resource) {
        /* Rebind after the writer handoff even on a hit. The same storage
         * can have entirely new contents, and the texture is shared. */
        if (!bind_import(gl, entry->image)) {
          forget_image(entry);
          return false;
        }
        entry->used = ++gl->image_clock;
        gl->stats.input_reuses++;
        return true;
      }
      if (entry->used < oldest->used)
        oldest = entry;
    }
  }
  const struct dmabuf *d = b->dmabuf;
  EGLImageKHR image = import_image(
      gl, d->fd, d->opaque ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888,
      b->width, b->height, d->stride, d->offset, d->modifier);
  if (image == EGL_NO_IMAGE_KHR)
    return false;
  gl->stats.input_imports++;
  bool ok = bind_import(gl, image);
  /* A client may destroy the resource while an attach is still visible. */
  if (!ok || !b->resource) {
    gl->destroy_image(gl->display, image);
    return ok;
  }
  forget_image(oldest);
  *oldest = (struct input_image){.gl = gl,
                                 .resource = b->resource,
                                 .image = image,
                                 .used = ++gl->image_clock,
                                 .destroyed.notify = input_destroyed};
  wl_resource_add_destroy_listener(b->resource, &oldest->destroyed);
  return true;
}

/* A slot is the host's persistent framebuffer object for this connection.
 * An fd number or inode alone cannot distinguish two successive pools. */
static struct output_slot *bind_target(struct aw_gl *gl,
                                       const anland_device_fb_t *target) {
  struct output_slot *slot = gl->slots;
  for (int i = 0; i < ANLAND_DEVICE_MAX_BUFS; ++i, ++slot) {
    if (slot->target && slot->target != target)
      continue;
    const anland_device_fb_t *old = &slot->layout;
    if (!slot->target || old->fd != target->fd || old->width != target->width ||
        old->height != target->height || old->format != target->format ||
        old->stride != target->stride || old->offset != target->offset ||
        old->modifier != target->modifier) {
      if (slot->texture)
        glDeleteTextures(1, &slot->texture);
      *slot = (struct output_slot){.target = target};
      texture(&slot->texture);
      EGLImageKHR image = import_image(
          gl, target->fd, target_format(target->format), target->width,
          target->height, target->stride, target->offset, target->modifier);
      bool bound = image != EGL_NO_IMAGE_KHR && bind_import(gl, image);
      if (image != EGL_NO_IMAGE_KHR)
        gl->destroy_image(gl->display, image);
      if (!bound) {
        glDeleteTextures(1, &slot->texture);
        slot->texture = 0;
        return NULL;
      }
      slot->layout = *target;
    }
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           slot->texture, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (glGetError() == GL_NO_ERROR && status == GL_FRAMEBUFFER_COMPLETE)
      return slot;
    slot->logical_width = 0;
    return NULL;
  }
  return NULL;
}

static bool upload(struct aw_gl *gl, const struct buffer *b, struct rect from,
                   const uint8_t *src, int stride) {
  if (!src || stride < b->width * 4 || rect_empty(from) || from.x1 < 0 ||
      from.y1 < 0 || from.x2 > b->width || from.y2 > b->height)
    return false;
  const int w = from.x2 - from.x1, h = from.y2 - from.y1;
  const int row =
      b->dmabuf && b->dmabuf->y_invert ? b->height - from.y2 : from.y1;
  src += (size_t)row * stride + (size_t)from.x1 * 4;
  if (stride == w * 4 || (gl->row_length && stride % 4 == 0)) {
    if (stride != w * 4)
      glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, stride / 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 src);
    if (stride != w * 4)
      glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
  } else {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 NULL);
    if (glGetError() != GL_NO_ERROR)
      return false;
    for (int y = 0; y < h; y++)
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y, w, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                      src + (size_t)y * stride);
  }
  return glGetError() == GL_NO_ERROR;
}

static bool source_texture(struct aw_gl *gl, struct buffer *b,
                           struct rect *from, bool *imported) {
  *imported = false;
  if (b->dmabuf) {
    const struct dmabuf *d = b->dmabuf;
    if (!dmabuf_ready(b))
      return false;
    if (import_input(gl, b)) {
      *imported = true;
      *from = (struct rect){0, 0, b->width, b->height};
      return true;
    }
    /* Android's output may only be writable through EGL even when a client's
     * linear buffer is CPU-readable and the driver refuses to import it. */
    struct dmabuf_view view;
    if (!dmabuf_begin_read(d, &view))
      return false;
    bool ok = upload(gl, b, *from, view.pixels, view.stride);
    if (!dmabuf_end_read(d, &view) || !ok)
      return false;
    gl->stats.dmabuf_uploads++;
    return true;
  }
  bool ok;
  if (b->snapshot) {
    ok = upload(gl, b, *from, b->snapshot, b->width * 4);
  } else if (b->shm) {
    wl_shm_buffer_begin_access(b->shm);
    ok = upload(gl, b, *from, wl_shm_buffer_get_data(b->shm),
                wl_shm_buffer_get_stride(b->shm));
    wl_shm_buffer_end_access(b->shm);
  } else {
    return b->width == 1 && b->height == 1 &&
           upload(gl, b, *from, (const uint8_t *)&b->pixel, 4);
  }
  if (ok)
    gl->stats.shm_uploads++;
  return ok;
}

/* The left/top sample of a destination pixel, in the full source image. */
static int sample_at(int start, int span, int at, int extent) {
  return (int)((start + (int64_t)at * span / extent) / 256);
}

static bool draw(struct aw_gl *gl, const struct placed *p, bool over_black,
                 struct rect box, struct rect clip, struct read_batch *reads) {
  const struct rect area = rect_intersect(clip, box);
  if (rect_empty(area))
    return true;
  const struct surface *s = p->surface;
  struct buffer *b = s->current.buffer;
  if (b->width < 1 || b->height < 1 || b->width > gl->max_size ||
      b->height > gl->max_size)
    return false;
  const int dw = box.x2 - box.x1, dh = box.y2 - box.y1;
  const struct view *v = &s->current.view;
  const int scale = s->current.scale;
  const int x = v->width > 0 ? v->x * scale : 0;
  const int y = v->width > 0 ? v->y * scale : 0;
  const int sw = v->width > 0 ? v->width * scale : b->width * 256;
  const int sh = v->width > 0 ? v->height * scale : b->height * 256;
  const bool invert = b->dmabuf && b->dmabuf->y_invert;
  /* Keep the original destination and sample step when clipping. Only copy
   * texels reached by this draw. A successful import uses the whole image. */
  struct rect from = {sample_at(x, sw, area.x1 - box.x1, dw),
                      sample_at(y, sh, area.y1 - box.y1, dh),
                      sample_at(x, sw, area.x2 - 1 - box.x1, dw) + 1,
                      sample_at(y, sh, area.y2 - 1 - box.y1, dh) + 1};
  /* Include adjacent texels where a floating-point step can round at an edge.
   */
  if (!gl->es3 || dw > 65536 || dh > 65536) {
    if (sw % dw) {
      from.x1 -= from.x1 > 0;
      from.x2 += from.x2 < b->width;
    }
    if (sh % dh) {
      from.y1 -= from.y1 > 0;
      from.y2 += from.y2 < b->height;
    }
  }
  bool imported;
  if (!source_texture(gl, b, &from, &imported))
    return false;
  if (imported) {
    if (reads->count < (int)(sizeof(reads->buffers) / sizeof(*reads->buffers)))
      reads->buffers[reads->count] = b;
    reads->count++;
  }
  glScissor(area.x1, area.y1, area.x2 - area.x1, area.y2 - area.y1);
  if (gl->es3) {
    /* Split each 24.8 step into a quotient and remainder. At 1:1 the shader
     * avoids division, and even a 16K source fits in a 32-bit product. */
    glUniform4i(gl->destination, box.x1, box.y1, dw, dh);
    glUniform4i(gl->source, x - from.x1 * 256, y - from.y1 * 256, sw / dw,
                sh / dh);
    glUniform2i(gl->remainder, sw % dw, sh % dh);
    glUniform1i(gl->inverse, invert);
  } else {
    /* Keep a native-size step exact even when GLES2 uses approximate division.
     */
    glUniform2f(gl->destination, box.x1, box.y1);
    glUniform4f(gl->source, x / 256.f, y / 256.f, sw / (256.0 * dw),
                sh / (256.0 * dh));
    glUniform4f(gl->inverse, 1.f / (from.x2 - from.x1),
                (invert ? -1.f : 1.f) / (from.y2 - from.y1), from.x1, from.y1);
  }
  glUniform1i(gl->swizzle, !imported);
  bool opaque = b->opaque || over_black;
  glUniform1i(gl->opaque, opaque);
  if (opaque)
    glDisable(GL_BLEND);
  else
    glEnable(GL_BLEND);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  return glGetError() == GL_NO_ERROR;
}

bool aw_gl_wait_acquire(struct aw_gl *gl, int fd) {
  if (!gl || fd < 0 || !gl->create_sync || !gl->destroy_sync ||
      !gl->wait_sync || gl->context == EGL_NO_CONTEXT ||
      eglGetCurrentContext() != gl->context)
    return false;
  /* A pollable descriptor alone need not be a fence. In particular, never
   * hand an eventfd used by a software consumer to a GPU driver. */
  struct sync_file_info info = {0};
  int rc;
  do {
    rc = ioctl(fd, SYNC_IOC_FILE_INFO, &info);
  } while (rc < 0 && errno == EINTR);
  if (rc != 0 || info.status < 0)
    return false;
  int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (copy < 0)
    return false;
  const EGLint attrs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, copy, EGL_NONE};
  /* EGL_ANDROID_native_fence_sync transfers ownership at the call. The caller
   * keeps fd for software access even if a later draw fails. */
  EGLSyncKHR sync =
      gl->create_sync(gl->display, EGL_SYNC_NATIVE_FENCE_ANDROID, attrs);
  if (sync == EGL_NO_SYNC_KHR)
    return false;
  const bool queued = gl->wait_sync(gl->display, sync, 0) == EGL_TRUE;
  gl->destroy_sync(gl->display, sync);
  return queued;
}

static int export_fence(struct aw_gl *gl) {
  if (!gl->create_sync || !gl->destroy_sync || !gl->dup_fence)
    return -1;
  EGLSyncKHR sync =
      gl->create_sync(gl->display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
  if (sync == EGL_NO_SYNC_KHR)
    return -1;
  glFlush();
  int fd = gl->dup_fence(gl->display, sync);
  gl->destroy_sync(gl->display, sync);
  return fd;
}

static void drop(struct read_batch *batch) {
  if (!batch->watch)
    return;
  wl_event_source_remove(batch->watch);
  batch->watch = NULL;
  close(batch->fd);
  for (int i = 0; i < batch->count; i++)
    buffer_drop(batch->buffers[i]);
  batch->count = 0;
}

static void finish_render(struct aw_gl *gl) {
  gl->stats.finishes++;
  glFinish();
}

static int read_done(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct read_batch *batch = data;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP))
    finish_render(batch->gl);
  drop(batch);
  return 0;
}

/* GL reads the original DMA-BUF asynchronously. The wl_buffer may already
 * have been replaced on the surface by the time the GPU samples it. Hold only
 * the actual imports. Uploads, including DMA-BUF fallbacks, are copied. */
static bool hold_until_done(struct aw_gl *gl, struct server *server, int fence,
                            const struct read_batch *reads) {
  if (!reads->count)
    return true;
  struct read_batch *batch = NULL;
  for (size_t i = 0; i < sizeof(gl->pending) / sizeof(*gl->pending); i++)
    if (!gl->pending[i].watch) {
      batch = &gl->pending[i];
      break;
    }
  if (!batch ||
      reads->count > (int)(sizeof(batch->buffers) / sizeof(*batch->buffers)))
    return false;
  batch->gl = gl;
  batch->fd = fcntl(fence, F_DUPFD_CLOEXEC, 0);
  if (batch->fd < 0)
    return false;
  batch->watch = wl_event_loop_add_fd(server->loop, batch->fd,
                                      WL_EVENT_READABLE, read_done, batch);
  if (!batch->watch) {
    close(batch->fd);
    return false;
  }
  for (int i = 0; i < reads->count; i++) {
    struct buffer *b = reads->buffers[i];
    b->holds++;
    batch->buffers[batch->count++] = b;
  }
  return true;
}

bool aw_gl_render(struct aw_gl *gl, struct server *server,
                  const anland_device_fb_t *target, struct rect damage,
                  int *fence_fd) {
  if (!fence_fd)
    return false;
  *fence_fd = -1;
  if (!gl || !target || !server || !server->panel ||
      eglGetCurrentContext() != gl->context || server->panel->width <= 0 ||
      server->panel->height <= 0)
    return false;
  struct output_slot *slot = bind_target(gl, target);
  if (!slot)
    return false;
  const int w = (int)target->width, h = (int)target->height;
  const struct panel panel = {.width = server->panel->width,
                              .height = server->panel->height,
                              .glass = {w, h}};
  if (slot->logical_width != panel.width ||
      slot->logical_height != panel.height)
    damage = (struct rect){0, 0, panel.width, panel.height};
  const struct rect clip = picture_rect(&panel, damage);
  if (rect_empty(clip))
    return true;
  /* A failed draw may have left this slot only partially updated. */
  slot->logical_width = 0;
  int count;
  const struct placed *placed = scene(server, &count, NULL);
  const int black = black_below(placed, count);
  const int seen = first_seen(placed, count, black, &panel, clip);
  glViewport(0, 0, w, h);
  glEnable(GL_SCISSOR_TEST);
  if (!seen) {
    glScissor(clip.x1, clip.y1, clip.x2 - clip.x1, clip.y2 - clip.y1);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  if (count) {
    if (!gl->input)
      texture(&gl->input);
    else
      glBindTexture(GL_TEXTURE_2D, gl->input);
  }
  if (glGetError() != GL_NO_ERROR) {
    finish_render(gl);
    return false;
  }
  struct read_batch reads = {0};
  const int start = seen > 0 ? seen - 1 : 0;
  for (int i = start; i < count; i++) {
    if (!draw(gl, &placed[i], i <= black, surface_box(&placed[i], &panel), clip,
              &reads)) {
      finish_render(gl);
      return false;
    }
  }
  int fd = export_fence(gl);
  if (fd < 0 || !hold_until_done(gl, server, fd, &reads)) {
    finish_render(gl);
    if (fd >= 0)
      close(fd);
  } else {
    *fence_fd = fd;
  }
  slot->logical_width = panel.width;
  slot->logical_height = panel.height;
  return true;
}

void aw_gl_disconnect(struct aw_gl *gl) {
  if (!gl)
    return;
  for (size_t i = 0; i < sizeof(gl->images) / sizeof(*gl->images); ++i)
    forget_image(&gl->images[i]);
  gl->image_clock = 0;
  if (gl->context == EGL_NO_CONTEXT || eglGetCurrentContext() != gl->context)
    return;
  glFinish();
  for (size_t i = 0; i < sizeof(gl->pending) / sizeof(*gl->pending); i++)
    drop(&gl->pending[i]);
  for (int i = 0; i < ANLAND_DEVICE_MAX_BUFS; ++i)
    if (gl->slots[i].texture)
      glDeleteTextures(1, &gl->slots[i].texture);
  memset(gl->slots, 0, sizeof(gl->slots));
  glDeleteTextures(1, &gl->input);
  gl->input = 0;
}

void aw_gl_destroy(struct aw_gl *gl) {
  if (!gl)
    return;
  aw_gl_disconnect(gl);
  if (gl->context != EGL_NO_CONTEXT) {
    if (eglGetCurrentContext() == gl->context) {
      eglMakeCurrent(gl->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                     EGL_NO_CONTEXT);
    }
    eglDestroyContext(gl->display, gl->context);
    for (size_t i = 0; i < sizeof(gl->pending) / sizeof(*gl->pending); i++)
      drop(&gl->pending[i]);
  }
  if (gl->display != EGL_NO_DISPLAY)
    eglTerminate(gl->display);
  if (gl->gbm)
    gbm_device_destroy(gl->gbm);
  if (gl->fd >= 0)
    close(gl->fd);
  free(gl);
}
