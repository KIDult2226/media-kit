// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/video_output.h"
#include "include/media_kit_video/texture_gl.h"
#include "include/media_kit_video/egl_direct.h"
#include "include/media_kit_video/texture_sw.h"

#include <epoxy/egl.h>
#include <epoxy/glx.h>
#include <gdk/gdkwayland.h>
#include <gdk/gdkx.h>

struct _VideoOutput {
  GObject parent_instance;
  TextureGL* texture_gl;
  EGLDisplay egl_display; /* EGL display for mpv rendering (shared with flutter). */
  EGLContext egl_context; /* Isolated EGL context (non-shared). */
  EGLSurface egl_surface; /* Place holder surface for activating egl context */
  guint8* pixel_buffer;
  TextureSW* texture_sw;
  GMutex mutex; /* Only used in S/W rendering. */
  mpv_handle* handle;
  mpv_render_context* render_context;
  gint64 width;
  gint64 height;
  VideoOutputConfiguration configuration;
  TextureUpdateCallback texture_update_callback;
  gpointer texture_update_callback_context;
  FlTextureRegistrar* texture_registrar;
  gboolean destroyed;
  guint info_timer;
  gchar* info_codec;
  gchar* info_pixfmt;
  gchar* info_hwdec;
  gint64 info_width;
  gint64 info_height;
};

G_DEFINE_TYPE(VideoOutput, video_output, G_TYPE_OBJECT)

static void video_output_dispose(GObject* object) {
  VideoOutput* self = VIDEO_OUTPUT(object);
  self->destroyed = TRUE;
  if (self->info_timer != 0) {
    g_source_remove(self->info_timer);
    self->info_timer = 0;
  }
  g_print("media_kit: VideoOutput: dispose self=%p display=%p context=%p thread=%p\n",
          (void*)self, (void*)self->egl_display, (void*)self->egl_context,
          (void*)g_thread_self());
  
  // Upstream #1288/#1292 (main) equivalent: detach mpv's update callback before
  // teardown and only free its GL resources while the owning EGL context is
  // current. This branch owns a separate isolated EGL context, so the checks
  // are done against |self->egl_context| rather than a GdkGLContext.
  if (self->render_context) {
    mpv_render_context_set_update_callback(self->render_context, NULL, NULL);
  }

  // H/W
  if (self->texture_gl) {
    // Prevent an in-flight Flutter populate from using this VideoOutput or its
    // EGL context once teardown starts.
    texture_gl_invalidate(self->texture_gl);
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_gl));
    
    // Save Flutter's current context/API before cleanup
    EGLDisplay current_display = mk_egl_direct()->get_current_display();
    EGLContext flutter_context = mk_egl_direct()->get_current_context();
    EGLSurface flutter_draw_surface = mk_egl_direct()->get_current_surface(EGL_DRAW);
    EGLSurface flutter_read_surface = mk_egl_direct()->get_current_surface(EGL_READ);
    EGLint previous_api = mk_egl_direct()->query_api();
    
    // Free mpv_render_context with our own isolated EGL context current. If
    // the context cannot be made current, leaking the mpv context is safer
    // than freeing GL objects without the context that owns them.
    if (self->render_context != NULL) {
      gboolean isolated_current = FALSE;
      if (self->egl_context != EGL_NO_CONTEXT) {
        mk_egl_direct()->bind_api(EGL_OPENGL_ES_API);
        isolated_current = mk_egl_direct()->make_current(
            self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
            self->egl_context);
      }
      if (isolated_current) {
        mpv_render_context_free(self->render_context);
        self->render_context = NULL;
      } else {
        g_printerr(
            "media_kit: VideoOutput: cannot make isolated EGL context current; "
            "leaking mpv render context instead of freeing it without GL.\n");
      }

      // Unbind ours, restore previous API, then the previous context.
      mk_egl_direct()->make_current(self->egl_display, EGL_NO_SURFACE,
                                    EGL_NO_SURFACE, EGL_NO_CONTEXT);
      mk_egl_direct()->bind_api(previous_api);
      if (current_display != EGL_NO_DISPLAY &&
          flutter_context != EGL_NO_CONTEXT) {
        mk_egl_direct()->make_current(current_display, flutter_draw_surface,
                                      flutter_read_surface, flutter_context);
      }
    }

    // TextureGL's dispose needs the isolated context to still be alive.
    g_object_unref(self->texture_gl);
    self->texture_gl = NULL;
  }
  // S/W
  if (self->texture_sw) {
    fl_texture_registrar_unregister_texture(self->texture_registrar,
                                            FL_TEXTURE(self->texture_sw));
    g_free(self->pixel_buffer);
    g_object_unref(self->texture_sw);
    if (self->render_context != NULL) {
      mpv_render_context_free(self->render_context);
      self->render_context = NULL;
    }
  }

  // Clean up EGL resources even when H/W texture registration failed before
  // |texture_gl| was kept (upstream #1288 resource-lifetime rule).
  if (self->egl_context != EGL_NO_CONTEXT) {
    mk_egl_direct()->destroy_context(self->egl_display, self->egl_context);
    self->egl_context = EGL_NO_CONTEXT;
  }
  if (self->egl_surface != EGL_NO_SURFACE) {
    mk_egl_direct()->destroy_surface(self->egl_display, self->egl_surface);
    self->egl_surface = EGL_NO_SURFACE;
  }
  
  g_clear_pointer(&self->info_codec, g_free);
  g_clear_pointer(&self->info_pixfmt, g_free);
  g_clear_pointer(&self->info_hwdec, g_free);
  g_mutex_clear(&self->mutex);
  G_OBJECT_CLASS(video_output_parent_class)->dispose(object);
}

static void video_output_class_init(VideoOutputClass* klass) {
  G_OBJECT_CLASS(klass)->dispose = video_output_dispose;
}

static void video_output_init(VideoOutput* self) {
  self->texture_gl = NULL;
  self->egl_display = EGL_NO_DISPLAY;
  self->egl_context = EGL_NO_CONTEXT;
  self->egl_surface = EGL_NO_SURFACE;
  self->texture_sw = NULL;
  self->pixel_buffer = NULL;
  self->handle = NULL;
  self->render_context = NULL;
  self->width = 0;
  self->height = 0;
  self->configuration = VideoOutputConfiguration{};
  self->texture_update_callback = NULL;
  self->texture_update_callback_context = NULL;
  self->texture_registrar = NULL;
  self->destroyed = FALSE;
  self->info_timer = 0;
  self->info_codec = NULL;
  self->info_pixfmt = NULL;
  self->info_hwdec = NULL;
  self->info_width = 0;
  self->info_height = 0;
  g_mutex_init(&self->mutex);
}

// Polls decoder properties on the GTK/platform thread. mpv client API calls
// are thread-safe, but render.h forbids calling them from the raster thread
// that runs the texture populate callback.
static gboolean video_output_log_info(gpointer data) {
  VideoOutput* self = VIDEO_OUTPUT(data);
  if (self->destroyed || self->handle == NULL) {
    return G_SOURCE_REMOVE;
  }
  gchar* codec = mpv_get_property_string(self->handle, "video-codec");
  gchar* pixfmt = mpv_get_property_string(self->handle, "video-params/pixelformat");
  gchar* hwdec = mpv_get_property_string(self->handle, "hwdec-current");
  gchar* hwdec_req = mpv_get_property_string(self->handle, "hwdec");
  gint64 width = 0;
  gint64 height = 0;
  mpv_get_property(self->handle, "video-params/w", MPV_FORMAT_INT64, &width);
  mpv_get_property(self->handle, "video-params/h", MPV_FORMAT_INT64, &height);
  gboolean changed =
      g_strcmp0(codec, self->info_codec) != 0 ||
      g_strcmp0(pixfmt, self->info_pixfmt) != 0 ||
      g_strcmp0(hwdec, self->info_hwdec) != 0 || width != self->info_width ||
      height != self->info_height;
  if (changed && (codec != NULL || pixfmt != NULL || width > 0)) {
    g_print(
        "media_kit: VideoOutput: stream codec=%s pixfmt=%s size=%lldx%lld "
        "hwdec-current=%s hwdec-req=%s\n",
        codec != NULL ? codec : "(null)",
        pixfmt != NULL ? pixfmt : "(null)", (long long)width,
        (long long)height, hwdec != NULL ? hwdec : "(null)",
        hwdec_req != NULL ? hwdec_req : "(null)");
    g_free(self->info_codec);
    self->info_codec = g_strdup(codec);
    g_free(self->info_pixfmt);
    self->info_pixfmt = g_strdup(pixfmt);
    g_free(self->info_hwdec);
    self->info_hwdec = g_strdup(hwdec);
    self->info_width = width;
    self->info_height = height;
  }
  mpv_free(codec);
  mpv_free(pixfmt);
  mpv_free(hwdec);
  mpv_free(hwdec_req);
  return G_SOURCE_CONTINUE;
}

VideoOutput* video_output_new(FlTextureRegistrar* texture_registrar,
                              FlView* view,
                              gint64 handle,
                              VideoOutputConfiguration configuration) {
  VideoOutput* self = VIDEO_OUTPUT(g_object_new(video_output_get_type(), NULL));
  g_print("media_kit: VideoOutput: new self=%p handle=%ld thread=%p\n",
          (void*)self, (long)handle, (void*)g_thread_self());
  self->texture_registrar = texture_registrar;
  self->handle = (mpv_handle*)handle;
  self->width = configuration.width;
  self->height = configuration.height;
  self->configuration = configuration;
#ifndef MPV_RENDER_API_TYPE_SW
  // MPV_RENDER_API_TYPE_SW must be available for S/W rendering.
  if (!self->configuration.enable_hardware_acceleration) {
    g_printerr("media_kit: VideoOutput: S/W rendering is not supported.\n");
  }
  self->configuration.enable_hardware_acceleration = TRUE;
#endif
  mpv_set_option_string(self->handle, "video-sync", "audio");
  // Causes frame drops with `pulse` audio output. (SlotSun/dart_simple_live#42)
  // mpv_set_option_string(self->handle, "video-timing-offset", "0");
  gboolean hardware_acceleration_supported = FALSE;
  if (self->configuration.enable_hardware_acceleration) {
    g_print("media_kit: VideoOutput: bootstrap self=%p display=%p context=%p thread=%p\n",
            (void*)self, (void*)self->egl_display, (void*)self->egl_context,
            (void*)g_thread_self());
    // video_output_new() runs on the GTK/platform thread, where Flutter's
    // raster EGL context is NOT current: mk_egl_direct()->get_current_display() therefore
    // returns EGL_NO_DISPLAY and the old implementation silently fell back to
    // S/W rendering (or attempted GL initialization without make_current).
    // Derive the EGL display from the native GDK display instead.
    EGLDisplay flutter_display = mk_egl_direct()->get_current_display();
    EGLContext flutter_context = mk_egl_direct()->get_current_context();
    EGLSurface flutter_draw_surface = mk_egl_direct()->get_current_surface(EGL_DRAW);
    EGLSurface flutter_read_surface = mk_egl_direct()->get_current_surface(EGL_READ);
    EGLint previous_api = mk_egl_direct()->query_api();

    GdkDisplay* gdk_display = gdk_display_get_default();
    EGLDisplay display = EGL_NO_DISPLAY;
    if (gdk_display != nullptr && GDK_IS_WAYLAND_DISPLAY(gdk_display)) {
      display = mk_egl_direct()->get_platform_display(
          EGL_PLATFORM_WAYLAND_EXT,
          gdk_wayland_display_get_wl_display(gdk_display), nullptr);
    } else if (gdk_display != nullptr && GDK_IS_X11_DISPLAY(gdk_display)) {
      display = mk_egl_direct()->get_platform_display(
          EGL_PLATFORM_X11_EXT, gdk_x11_display_get_xdisplay(gdk_display),
          nullptr);
    }

    if (display != EGL_NO_DISPLAY && mk_egl_direct()->initialize(display, nullptr, nullptr)) {
      self->egl_display = display;
      g_print("media_kit: VideoOutput: EGL display ready self=%p display=%p\n",
              (void*)self, (void*)display);

      // Bind OpenGL ES API (Flutter uses OpenGL ES on Linux)
      mk_egl_direct()->bind_api(EGL_OPENGL_ES_API);

      // Pick an ES2 config; sharing with Flutter's context happens through
      // EGLImage, not through a shared EGLContext.
      EGLConfig config = nullptr;
      EGLint num_configs = 0;
      const EGLint config_attribs[] = {
          EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
          EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
          EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
          EGL_NONE,
      };
      if (!mk_egl_direct()->choose_config(display, config_attribs, &config, 1, &num_configs) ||
          num_configs < 1) {
        g_printerr("media_kit: VideoOutput: no ES2 EGL config: 0x%x\n",
                   mk_egl_direct()->get_error());
        config = nullptr;
      }

      if (config != NULL) {        
        // Create an isolated EGL context (NOT shared with Flutter)
        // This prevents OpenGL state pollution and resource contention
        EGLint context_attribs[] = {
            EGL_CONTEXT_CLIENT_VERSION, 2,
            EGL_NONE,
        };
        
        self->egl_context = mk_egl_direct()->create_context(self->egl_display, config, 
                                             EGL_NO_CONTEXT, context_attribs);
        
        if (self->egl_context != EGL_NO_CONTEXT) {
          g_print("media_kit: VideoOutput: context ready self=%p context=%p\n",
                  (void*)self, (void*)self->egl_context);
          // Make the isolated context current so mpv's GL initialization has a
          // current context (the make_current the previous code was missing).
          gboolean made_current = mk_egl_direct()->make_current(
              self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
              self->egl_context);
          if (!made_current) {
            const EGLint pbuffer_attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1,
                                              EGL_NONE};
            self->egl_surface = mk_egl_direct()->create_pbuffer_surface(
                self->egl_display, config, pbuffer_attribs);
            if (self->egl_surface != EGL_NO_SURFACE) {
              made_current = mk_egl_direct()->make_current(self->egl_display, self->egl_surface,
                                            self->egl_surface,
                                            self->egl_context);
            }
          }
          if (made_current) {
            // Upstream #1290 (main) equivalent: the GL context must be current
            // before mpv_render_context_create(). Here it is our isolated EGL
            // context made current above, not Flutter's GdkGLContext.
            // Create the texture object, but do NOT publish it to Flutter and
            // do NOT install mpv's update callback until after this thread has
            // unbound the EGL context (below). mpv may invoke the callback
            // synchronously; Flutter would then grab the same context from the
            // raster thread while it is still current here (EGL_BAD_ACCESS).
            self->texture_gl = texture_gl_new(self);

            mpv_opengl_init_params gl_init_params{
                [](auto, auto name) {
                  return (void*)mk_egl_direct()->get_proc_address(name);
                },
                NULL,
            };

            mpv_render_param params[] = {
                {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_OPENGL},
                {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, (void*)&gl_init_params},
                {MPV_RENDER_PARAM_INVALID, (void*)0},
                {MPV_RENDER_PARAM_INVALID, (void*)0},
            };

            // VAAPI acceleration requires passing X11/Wayland display
            GdkDisplay* gdk_display_mpv = gdk_display_get_default();
            if (GDK_IS_WAYLAND_DISPLAY(gdk_display_mpv)) {
              params[2].type = MPV_RENDER_PARAM_WL_DISPLAY;
              params[2].data =
                  gdk_wayland_display_get_wl_display(gdk_display_mpv);
            } else if (GDK_IS_X11_DISPLAY(gdk_display_mpv)) {
              params[2].type = MPV_RENDER_PARAM_X11_DISPLAY;
              params[2].data = gdk_x11_display_get_xdisplay(gdk_display_mpv);
            }

            if (mpv_render_context_create(&self->render_context, self->handle,
                                          params) == 0) {
              hardware_acceleration_supported = TRUE;
            } else {
              g_printerr(
                  "media_kit: VideoOutput: Failed to create "
                  "mpv_render_context.\n");
            }

            // Unbind our ES context first, then restore the previous API and
            // context. Only afterwards expose the texture and callback.
            mk_egl_direct()->make_current(self->egl_display, EGL_NO_SURFACE,
                                          EGL_NO_SURFACE, EGL_NO_CONTEXT);
            mk_egl_direct()->bind_api(previous_api);
            if (flutter_display != EGL_NO_DISPLAY &&
                flutter_context != EGL_NO_CONTEXT) {
              mk_egl_direct()->make_current(flutter_display, flutter_draw_surface,
                                            flutter_read_surface,
                                            flutter_context);
            }

            if (hardware_acceleration_supported) {
              if (fl_texture_registrar_register_texture(
                      texture_registrar, FL_TEXTURE(self->texture_gl))) {
                mpv_render_context_set_update_callback(
                    self->render_context,
                    [](void* data) {
                      VideoOutput* self = (VideoOutput*)data;
                      if (self->destroyed) {
                        return;
                      }
                      fl_texture_registrar_mark_texture_frame_available(
                          self->texture_registrar,
                          FL_TEXTURE(self->texture_gl));
                    },
                    self);
                g_print(
                    "media_kit: VideoOutput: H/W rendering with isolated EGL "
                    "context.\n");
              } else {
                g_printerr(
                    "media_kit: VideoOutput: Failed to register texture.\n");
                // The isolated context was unbound above; make it current
                // again before freeing mpv's GL render context (#1288/#1292).
                gboolean isolated_current = FALSE;
                if (self->egl_context != EGL_NO_CONTEXT) {
                  mk_egl_direct()->bind_api(EGL_OPENGL_ES_API);
                  isolated_current = mk_egl_direct()->make_current(
                      self->egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                      self->egl_context);
                }
                if (isolated_current) {
                  mpv_render_context_free(self->render_context);
                  self->render_context = NULL;
                } else {
                  g_printerr(
                      "media_kit: VideoOutput: cannot make isolated EGL "
                      "context current; leaking mpv render context.\n");
                }
                mk_egl_direct()->make_current(self->egl_display, EGL_NO_SURFACE,
                                              EGL_NO_SURFACE, EGL_NO_CONTEXT);
                mk_egl_direct()->bind_api(previous_api);
                if (flutter_display != EGL_NO_DISPLAY &&
                    flutter_context != EGL_NO_CONTEXT) {
                  mk_egl_direct()->make_current(
                      flutter_display, flutter_draw_surface,
                      flutter_read_surface, flutter_context);
                }
                g_clear_object(&self->texture_gl);
                hardware_acceleration_supported = FALSE;
              }
            } else if (self->texture_gl != NULL) {
              g_clear_object(&self->texture_gl);
            }
          } else {
            g_printerr("media_kit: VideoOutput: Failed to make isolated EGL context current. Error: 0x%x\n", mk_egl_direct()->get_error());
          }
        } else {
          g_printerr("media_kit: VideoOutput: Failed to create isolated EGL context. Error: 0x%x\n", mk_egl_direct()->get_error());
        }
      } else {
        g_printerr("media_kit: VideoOutput: Could not obtain Flutter's EGL config.\n");
      }
    } else {
      g_printerr("media_kit: VideoOutput: EGL display or context is invalid.\n");
    }
  }
#ifdef MPV_RENDER_API_TYPE_SW
  if (!hardware_acceleration_supported) {
    g_printerr("media_kit: VideoOutput: S/W rendering.\n");
    // H/W rendering failed. Fallback to S/W rendering.
    self->pixel_buffer = g_new0(guint8, SW_RENDERING_PIXEL_BUFFER_SIZE);
    self->texture_gl = NULL;
    self->texture_sw = texture_sw_new(self);
    if (fl_texture_registrar_register_texture(texture_registrar,
                                              FL_TEXTURE(self->texture_sw))) {
      mpv_render_param params[] = {
          {MPV_RENDER_PARAM_API_TYPE, (void*)MPV_RENDER_API_TYPE_SW},
          {MPV_RENDER_PARAM_INVALID, (void*)0},
      };
      if (mpv_render_context_create(&self->render_context, self->handle,
                                    params) == 0) {
        mpv_render_context_set_update_callback(
            self->render_context,
            [](void* data) {
              gdk_threads_add_idle(
                  [](gpointer data) -> gboolean {
                    VideoOutput* self = (VideoOutput*)data;
                    if (self->destroyed) {
                      return FALSE;
                    }
                    g_mutex_lock(&self->mutex);
                    gint64 width = video_output_get_width(self);
                    gint64 height = video_output_get_height(self);
                    if (width > 0 && height > 0) {
                      gint32 size[]{(gint32)width, (gint32)height};
                      gint32 pitch = 4 * (gint32)width;
                      mpv_render_param params[]{
                          {MPV_RENDER_PARAM_SW_SIZE, size},
                          {MPV_RENDER_PARAM_SW_FORMAT, (void*)"rgb0"},
                          {MPV_RENDER_PARAM_SW_STRIDE, &pitch},
                          {MPV_RENDER_PARAM_SW_POINTER, self->pixel_buffer},
                          {MPV_RENDER_PARAM_INVALID, (void*)0},
                      };
                      mpv_render_context_render(self->render_context, params);
                      fl_texture_registrar_mark_texture_frame_available(
                          self->texture_registrar,
                          FL_TEXTURE(self->texture_sw));
                    }
                    g_mutex_unlock(&self->mutex);
                    return FALSE;
                  },
                  data);
            },
            self);
      }
    }
  }
#endif
  self->info_timer = g_timeout_add_seconds(1, video_output_log_info, self);
  return self;
}

void video_output_set_texture_update_callback(
    VideoOutput* self,
    TextureUpdateCallback texture_update_callback,
    gpointer texture_update_callback_context) {
  self->texture_update_callback = texture_update_callback;
  self->texture_update_callback_context = texture_update_callback_context;
  // Notify initial dimensions as (1, 1) if |width| & |height| are 0 i.e.
  // texture & video frame size is based on playing file's resolution. This
  // will make sure that `Texture` widget on Flutter's widget tree is actually
  // mounted & |fl_texture_registrar_mark_texture_frame_available| actually
  // invokes the |TextureGL| or |TextureSW| callbacks. Otherwise it will be a
  // never ending deadlock where no video frames are ever rendered.
  gint64 texture_id = video_output_get_texture_id(self);
  if (self->width == 0 || self->height == 0) {
    self->texture_update_callback(texture_id, 1, 1,
                                  self->texture_update_callback_context);
  } else {
    self->texture_update_callback(texture_id, self->width, self->height,
                                  self->texture_update_callback_context);
  }
}

void video_output_set_size(VideoOutput* self, gint64 width, gint64 height) {
  // Ideally, a mutex should be used here & |video_output_get_width| +
  // |video_output_get_height|. However, that is throwing everything into a
  // deadlock. Flutter itself seems to have some synchronization mechanism in
  // rendering & platform channels AFAIK.

  // H/W
  if (self->texture_gl) {
    self->width = width;
    self->height = height;
  }
  // S/W
  if (self->texture_sw) {
    self->width = CLAMP(width, 0, SW_RENDERING_MAX_WIDTH);
    self->height = CLAMP(height, 0, SW_RENDERING_MAX_HEIGHT);
  }
}

mpv_render_context* video_output_get_render_context(VideoOutput* self) {
  return self->render_context;
}

mpv_handle* video_output_get_handle(VideoOutput* self) {
  return self->handle;
}

EGLDisplay video_output_get_egl_display(VideoOutput* self) {
  return self->egl_display;
}

EGLContext video_output_get_egl_context(VideoOutput* self) {
  return self->egl_context;
}

EGLSurface video_output_get_egl_surface(VideoOutput* self) {
  return self->egl_surface;
}

guint8* video_output_get_pixel_buffer(VideoOutput* self) {
  return self->pixel_buffer;
}

gint64 video_output_get_width(VideoOutput* self) {
  // Fixed width.
  if (self->width) {
    return self->width;
  }

  // Video resolution dependent width.
  gint64 width = 0;
  gint64 height = 0;

  mpv_node params = {};
  if (mpv_get_property(self->handle, "video-out-params", MPV_FORMAT_NODE,
                       &params) < 0) {
    return 0;
  }

  int64_t dw = 0, dh = 0, rotate = 0;
  if (params.format == MPV_FORMAT_NODE_MAP && params.u.list != NULL) {
    for (int32_t i = 0; i < params.u.list->num; i++) {
      char* key = params.u.list->keys[i];
      auto value = params.u.list->values[i];
      if (value.format == MPV_FORMAT_INT64) {
        if (strcmp(key, "dw") == 0) {
          dw = value.u.int64;
        }
        if (strcmp(key, "dh") == 0) {
          dh = value.u.int64;
        }
        if (strcmp(key, "rotate") == 0) {
          rotate = value.u.int64;
        }
      }
    }
  }
  mpv_free_node_contents(&params);

  width = rotate == 0 || rotate == 180 ? dw : dh;
  height = rotate == 0 || rotate == 180 ? dh : dw;

  if (self->texture_sw != NULL) {
    // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
    // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect ratio.
    if (width >= SW_RENDERING_MAX_WIDTH) {
      return SW_RENDERING_MAX_WIDTH;
    }
    if (height >= SW_RENDERING_MAX_HEIGHT) {
      return width / height * SW_RENDERING_MAX_HEIGHT;
    }
  }

  return width;
}

gint64 video_output_get_height(VideoOutput* self) {
  // Fixed height.
  if (self->width) {
    return self->height;
  }

  // Video resolution dependent height.
  gint64 width = 0;
  gint64 height = 0;

  mpv_node params = {};
  if (mpv_get_property(self->handle, "video-out-params", MPV_FORMAT_NODE,
                       &params) < 0) {
    return 0;
  }

  int64_t dw = 0, dh = 0, rotate = 0;
  if (params.format == MPV_FORMAT_NODE_MAP && params.u.list != NULL) {
    for (int32_t i = 0; i < params.u.list->num; i++) {
      char* key = params.u.list->keys[i];
      auto value = params.u.list->values[i];
      if (value.format == MPV_FORMAT_INT64) {
        if (strcmp(key, "dw") == 0) {
          dw = value.u.int64;
        }
        if (strcmp(key, "dh") == 0) {
          dh = value.u.int64;
        }
        if (strcmp(key, "rotate") == 0) {
          rotate = value.u.int64;
        }
      }
    }
  }
  mpv_free_node_contents(&params);

  width = rotate == 0 || rotate == 180 ? dw : dh;
  height = rotate == 0 || rotate == 180 ? dh : dw;

  if (self->texture_sw != NULL) {
    // Make sure |width| & |height| fit between |SW_RENDERING_MAX_WIDTH| &
    // |SW_RENDERING_MAX_HEIGHT| while maintaining aspect ratio.
    if (height >= SW_RENDERING_MAX_HEIGHT) {
      return SW_RENDERING_MAX_HEIGHT;
    }
    if (width >= SW_RENDERING_MAX_WIDTH) {
      return height / width * SW_RENDERING_MAX_WIDTH;
    }
  }

  return height;
}

gint64 video_output_get_texture_id(VideoOutput* self) {
  // H/W
  if (self->texture_gl) {
    return (gint64)self->texture_gl;
  }
  // S/W
  if (self->texture_sw) {
    return (gint64)self->texture_sw;
  }
  g_assert_not_reached();
  return -1;
}

void video_output_notify_texture_update(VideoOutput* self) {
  gint64 id = video_output_get_texture_id(self);
  gint64 width = video_output_get_width(self);
  gint64 height = video_output_get_height(self);
  gpointer context = self->texture_update_callback_context;
  if (self->texture_update_callback != NULL) {
    self->texture_update_callback(id, width, height, context);
  }
}
