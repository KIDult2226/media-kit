// This file is a part of media_kit
// (https://github.com/media-kit/media-kit).
//
// Copyright © 2021 & onwards, Hitesh Kumar Saini <saini123hitesh@gmail.com>.
// All rights reserved.
// Use of this source code is governed by MIT license that can be found in the
// LICENSE file.

#include "include/media_kit_video/texture_gl.h"
#include "include/media_kit_video/egl_direct.h"

#include <epoxy/gl.h>
#include <epoxy/egl.h>
#include <mpv/client.h>

struct _TextureGL {
  FlTextureGL parent_instance;
  guint32 name;              // Flutter's texture name
  guint32 fbo;               // mpv's FBO (render target, never referred to by an EGLImage)
  guint32 export_texture;    // blit target the EGLImage refers to
  guint32 export_fbo;        // FBO of |export_texture|               // mpv's FBO
  guint32 mpv_texture;       // mpv's texture
  EGLImageKHR egl_image;     // EGLImage for sharing between contexts
  guint32 current_width;
  guint32 current_height;
  VideoOutput* video_output;
  gboolean invalidated;
  GMutex mutex;
};

G_DEFINE_TYPE(TextureGL, texture_gl, fl_texture_gl_get_type())

static void texture_gl_init(TextureGL* self) {
  self->name = 0;
  self->fbo = 0;
  self->export_texture = 0;
  self->export_fbo = 0;
  self->mpv_texture = 0;
  self->egl_image = EGL_NO_IMAGE_KHR;
  self->current_width = 1;
  self->current_height = 1;
  self->video_output = NULL;
  self->invalidated = FALSE;
  g_mutex_init(&self->mutex);
}

static void texture_gl_dispose(GObject* object) {
  TextureGL* self = TEXTURE_GL(object);
  VideoOutput* video_output = self->video_output;

  // Upstream #1288 (main) equivalent: delete GL objects only after making the
  // owning EGL context current. Flutter's |name| lives in the raster context,
  // so only the isolated-context mpv/export objects are deleted below.
  EGLDisplay previous_display = mk_egl_direct()->get_current_display();
  EGLContext previous_context = mk_egl_direct()->get_current_context();
  EGLSurface previous_draw = mk_egl_direct()->get_current_surface(EGL_DRAW);
  EGLSurface previous_read = mk_egl_direct()->get_current_surface(EGL_READ);
  EGLint previous_api = mk_egl_direct()->query_api();

  if (video_output != NULL) {
    EGLDisplay egl_display = video_output_get_egl_display(video_output);
    EGLContext egl_context = video_output_get_egl_context(video_output);

    // The EGLImage aliases |export_texture|; destroy it first.
    if (self->egl_image != EGL_NO_IMAGE_KHR) {
      mk_egl_direct()->destroy_image(egl_display, self->egl_image);
      self->egl_image = EGL_NO_IMAGE_KHR;
    }

    // Delete mpv/export GL objects only with the isolated context current.
    if (egl_context != EGL_NO_CONTEXT) {
      mk_egl_direct()->bind_api(EGL_OPENGL_ES_API);
    }
    if (egl_context != EGL_NO_CONTEXT &&
        mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE,
                                      EGL_NO_SURFACE, egl_context)) {
      if (self->mpv_texture != 0) {
        glDeleteTextures(1, &self->mpv_texture);
        self->mpv_texture = 0;
      }
      if (self->export_texture != 0) {
        glDeleteTextures(1, &self->export_texture);
        self->export_texture = 0;
      }
      if (self->fbo != 0) {
        glDeleteFramebuffers(1, &self->fbo);
        self->fbo = 0;
      }
      if (self->export_fbo != 0) {
        glDeleteFramebuffers(1, &self->export_fbo);
        self->export_fbo = 0;
      }
    } else {
      g_printerr(
          "media_kit: TextureGL: no isolated context at dispose; leaking GL "
          "objects.\n");
    }
  }

  // |self->name| belongs to Flutter's raster context. dispose() normally runs
  // on the GTK/platform thread with no Flutter context current, so deleting it
  // here would touch GL without a current context (and used to corrupt the
  // process-wide epoxy pointers). Let the Flutter texture registrar release it.
  self->name = 0;

  if (video_output != NULL) {
    mk_egl_direct()->make_current(video_output_get_egl_display(video_output),
                                  EGL_NO_SURFACE, EGL_NO_SURFACE,
                                  EGL_NO_CONTEXT);
  }
  mk_egl_direct()->bind_api(previous_api);
  if (previous_display != EGL_NO_DISPLAY &&
      previous_context != EGL_NO_CONTEXT) {
    mk_egl_direct()->make_current(previous_display, previous_draw,
                                  previous_read, previous_context);
  }

  self->current_width = 1;
  self->current_height = 1;
  self->video_output = NULL;
  g_mutex_clear(&self->mutex);
  G_OBJECT_CLASS(texture_gl_parent_class)->dispose(object);
}

static void texture_gl_class_init(TextureGLClass* klass) {
  FL_TEXTURE_GL_CLASS(klass)->populate = texture_gl_populate_texture;
  G_OBJECT_CLASS(klass)->dispose = texture_gl_dispose;
}


// Reuse the last valid Flutter texture for transient conditions (context
// switch in progress, teardown, no frame yet). If there is no valid texture,
// set the GError the Flutter engine expects and fail; never return FALSE with
// a NULL error and never fabricate a placeholder image.
static gboolean texture_gl_reuse_or_fail(TextureGL* self, guint32* target,
                                         guint32* name, guint32* width,
                                         guint32* height, GError** error,
                                         const gchar* message) {
  if (self->name != 0 && self->current_width > 0 &&
      self->current_height > 0) {
    *target = GL_TEXTURE_2D;
    *name = self->name;
    *width = self->current_width;
    *height = self->current_height;
    return TRUE;
  }
  if (error != NULL) {
    g_set_error_literal(error,
                        g_quark_from_static_string("media-kit-video"), 0,
                        message);
  }
  return FALSE;
}

void texture_gl_invalidate(TextureGL* self) {
  if (self == NULL) {
    return;
  }
  // Wait for an in-flight raster-thread populate to finish before the caller
  // releases the EGL context or VideoOutput.
  g_mutex_lock(&self->mutex);
  if (self->invalidated) {
    g_mutex_unlock(&self->mutex);
    return;
  }
  self->invalidated = TRUE;

  // Release our own EGLImage / mpv / export resources while the owner and its
  // isolated context are still alive. Repeated enter/leave otherwise leaks
  // them because video_output is cleared before texture dispose runs.
  VideoOutput* video_output = self->video_output;
  if (video_output != NULL) {
    EGLDisplay egl_display = video_output_get_egl_display(video_output);
    EGLContext egl_context = video_output_get_egl_context(video_output);
    if (self->egl_image != EGL_NO_IMAGE_KHR) {
      mk_egl_direct()->destroy_image(egl_display, self->egl_image);
      self->egl_image = EGL_NO_IMAGE_KHR;
    }
    if (egl_context != EGL_NO_CONTEXT) {
      EGLint previous_api = mk_egl_direct()->query_api();
      mk_egl_direct()->bind_api(EGL_OPENGL_ES_API);
      if (mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE,
                                        EGL_NO_SURFACE, egl_context)) {
        if (self->mpv_texture != 0) {
          glDeleteTextures(1, &self->mpv_texture);
          self->mpv_texture = 0;
        }
        if (self->export_texture != 0) {
          glDeleteTextures(1, &self->export_texture);
          self->export_texture = 0;
        }
        if (self->fbo != 0) {
          glDeleteFramebuffers(1, &self->fbo);
          self->fbo = 0;
        }
        if (self->export_fbo != 0) {
          glDeleteFramebuffers(1, &self->export_fbo);
          self->export_fbo = 0;
        }
        mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE,
                                      EGL_NO_SURFACE, EGL_NO_CONTEXT);
      }
      mk_egl_direct()->bind_api(previous_api);
    }
  }
  self->video_output = NULL;
  g_mutex_unlock(&self->mutex);
}

TextureGL* texture_gl_new(VideoOutput* video_output) {
  TextureGL* self = TEXTURE_GL(g_object_new(texture_gl_get_type(), NULL));
  self->video_output = video_output;
  return self;
}

static gboolean texture_gl_populate_body(TextureGL* self, guint32* target,
                                         guint32* name, guint32* width,
                                         guint32* height, GError** error);

gboolean texture_gl_populate_texture(FlTextureGL* texture, guint32* target,
                                     guint32* name, guint32* width,
                                     guint32* height, GError** error) {
  TextureGL* self = TEXTURE_GL(texture);
  g_mutex_lock(&self->mutex);
  gboolean ok;
  if (self->invalidated || self->video_output == NULL) {
    ok = texture_gl_reuse_or_fail(self, target, name, width, height, error,
                                  "VideoOutput is being torn down");
  } else {
    ok = texture_gl_populate_body(self, target, name, width, height, error);
  }
  g_mutex_unlock(&self->mutex);
  return ok;
}

static gboolean texture_gl_populate_body(TextureGL* self,
                                         guint32* target, guint32* name,
                                         guint32* width, guint32* height,
                                         GError** error) {
  VideoOutput* video_output = self->video_output;
  EGLint previous_api = mk_egl_direct()->query_api();
  
  gint32 required_width = (guint32)video_output_get_width(video_output);
  gint32 required_height = (guint32)video_output_get_height(video_output);
  
  if (required_width > 0 && required_height > 0) {
    gboolean first_frame = self->name == 0 || self->fbo == 0 || self->mpv_texture == 0;
    gboolean resize = self->current_width != required_width ||
                      self->current_height != required_height;
    
    if (first_frame || resize) {
      // Save Flutter's current EGL context
      EGLDisplay flutter_display = mk_egl_direct()->get_current_display();
      EGLContext flutter_context = mk_egl_direct()->get_current_context();
      EGLSurface flutter_draw = mk_egl_direct()->get_current_surface(EGL_DRAW);
      EGLSurface flutter_read = mk_egl_direct()->get_current_surface(EGL_READ);
      
      EGLDisplay egl_display = video_output_get_egl_display(video_output);
      EGLContext egl_context = video_output_get_egl_context(video_output);
      
      // Switch to mpv's isolated context to create/resize mpv's texture and FBO
      mk_egl_direct()->bind_api(EGL_OPENGL_ES_API);
      if (mk_egl_direct()->get_current_context() != egl_context &&
          !mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE,
                                         EGL_NO_SURFACE, egl_context)) {
        g_printerr(
            "media_kit: TextureGL: make_current(isolated) failed: 0x%x "
            "texture=%p output=%p display=%p context=%p current_display=%p "
            "current_context=%p thread=%p\n",
            mk_egl_direct()->get_error(), (void*)self, (void*)video_output,
            (void*)egl_display, (void*)egl_context,
            (void*)mk_egl_direct()->get_current_display(),
            (void*)mk_egl_direct()->get_current_context(),
            (void*)g_thread_self());
        mk_egl_direct()->bind_api(previous_api);
        return texture_gl_reuse_or_fail(self, target, name, width, height, error,
                                   "isolated EGL context is not current");
      }
      
      // Free previous resources in mpv's context. Destroy the EGLImage before
      // the export texture it aliases, and free the export FBO/texture too
      // (the previous code leaked both on every resize).
      if (!first_frame) {
        if (self->egl_image != EGL_NO_IMAGE_KHR) {
          mk_egl_direct()->destroy_image(egl_display, self->egl_image);
          self->egl_image = EGL_NO_IMAGE_KHR;
        }
        if (self->mpv_texture != 0) {
          glDeleteTextures(1, &self->mpv_texture);
          self->mpv_texture = 0;
        }
        if (self->export_texture != 0) {
          glDeleteTextures(1, &self->export_texture);
          self->export_texture = 0;
        }
        if (self->fbo != 0) {
          glDeleteFramebuffers(1, &self->fbo);
          self->fbo = 0;
        }
        if (self->export_fbo != 0) {
          glDeleteFramebuffers(1, &self->export_fbo);
          self->export_fbo = 0;
        }
      }
      
      // Create mpv's FBO and texture
      glGenFramebuffers(1, &self->fbo);
      glBindFramebuffer(GL_FRAMEBUFFER, self->fbo);
      
      glGenTextures(1, &self->mpv_texture);
      glBindTexture(GL_TEXTURE_2D, self->mpv_texture);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, required_width, required_height,
                   0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      
      // Attach mpv's texture to FBO
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, self->mpv_texture, 0);
      
      // Create a separate export texture: the EGLImage must NOT refer to mpv's render
      // target. On Mesa (tested 25.0.7, Intel Xe2) creating an EGLImageKHR from a
      // texture makes that texture stop receiving renders, so mpv's
      // mpv_render_context_render() only leaves the FBO cleared (uniform black, no GL
      // or mpv error). Every frame is blitted into this export texture instead.
      glGenTextures(1, &self->export_texture);
      glBindTexture(GL_TEXTURE_2D, self->export_texture);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, required_width, required_height,
                   0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      glGenFramebuffers(1, &self->export_fbo);
      glBindFramebuffer(GL_FRAMEBUFFER, self->export_fbo);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, self->export_texture, 0);
      glFinish();
      
      // Create EGLImage from the export texture
      EGLint egl_image_attribs[] = { EGL_NONE };
      self->egl_image = mk_egl_direct()->create_image(
          egl_display,
          egl_context,
          EGL_GL_TEXTURE_2D_KHR,
          (EGLClientBuffer)(guintptr)self->export_texture,
          egl_image_attribs);
      if (self->egl_image == EGL_NO_IMAGE_KHR ||
          mk_egl_direct()->image_target_texture == nullptr) {
        g_printerr(
            "media_kit: TextureGL: EGLImage sharing unavailable (image=%p, "
            "func=%p, err=0x%x)\n",
            (void*)self->egl_image,
            (void*)mk_egl_direct()->image_target_texture,
            mk_egl_direct()->get_error());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE,
                                      EGL_NO_SURFACE, EGL_NO_CONTEXT);
        mk_egl_direct()->bind_api(previous_api);
        if (flutter_display != EGL_NO_DISPLAY &&
            flutter_context != EGL_NO_CONTEXT) {
          mk_egl_direct()->make_current(flutter_display, flutter_draw,
                                        flutter_read, flutter_context);
        }
        return texture_gl_reuse_or_fail(self, target, name, width, height, error,
                                   "EGLImage export is unavailable");
      }
      
      glBindFramebuffer(GL_FRAMEBUFFER, 0);
      glBindTexture(GL_TEXTURE_2D, 0);
      
      // Flush to ensure mpv's texture is ready
      glFinish();
      
      // Switch back to Flutter's context to create/update Flutter's texture
      mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE,
                                    EGL_NO_SURFACE, EGL_NO_CONTEXT);
      mk_egl_direct()->bind_api(previous_api);
      if (flutter_display != EGL_NO_DISPLAY &&
          flutter_context != EGL_NO_CONTEXT) {
        mk_egl_direct()->make_current(flutter_display, flutter_draw, flutter_read,
                                      flutter_context);
      }
      
      // Free previous Flutter texture
      if (!first_frame && self->name != 0) {
        glDeleteTextures(1, &self->name);
      }
      
      // Create Flutter's texture from EGLImage
      glGenTextures(1, &self->name);
      glBindTexture(GL_TEXTURE_2D, self->name);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      mk_egl_direct()->image_target_texture(GL_TEXTURE_2D, self->egl_image);
      glBindTexture(GL_TEXTURE_2D, 0);
      
      self->current_width = required_width;
      self->current_height = required_height;
      
      // Notify Flutter about dimension change
      video_output_notify_texture_update(video_output);
      
      // Flutter's context is already current, so we're ready to render
    }
    
    // Upstream #1292 (main) equivalent: keep Flutter's raster EGL context safe
    // while rendering in the isolated context, unbind our FBO before returning,
    // and restore Flutter's context/API afterwards.
    // Save Flutter's current context
    EGLDisplay flutter_display = mk_egl_direct()->get_current_display();
    EGLContext flutter_context = mk_egl_direct()->get_current_context();
    EGLSurface flutter_draw = mk_egl_direct()->get_current_surface(EGL_DRAW);
    EGLSurface flutter_read = mk_egl_direct()->get_current_surface(EGL_READ);
    
    EGLDisplay egl_display = video_output_get_egl_display(video_output);
    EGLContext egl_context = video_output_get_egl_context(video_output);
    mpv_render_context* render_context = video_output_get_render_context(video_output);
    
    // Switch to mpv's isolated context for rendering
    mk_egl_direct()->bind_api(EGL_OPENGL_ES_API);
    if (!mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE,
                                       EGL_NO_SURFACE, egl_context)) {
      g_printerr("media_kit: TextureGL: render make_current failed: 0x%x\n",
                 mk_egl_direct()->get_error());
      mk_egl_direct()->bind_api(previous_api);
      if (flutter_display != EGL_NO_DISPLAY &&
          flutter_context != EGL_NO_CONTEXT) {
        mk_egl_direct()->make_current(flutter_display, flutter_draw,
                                      flutter_read, flutter_context);
      }
      return texture_gl_reuse_or_fail(self, target, name, width, height, error,
                                      "render context is not current");
    }
    
    // Bind mpv's FBO
    glBindFramebuffer(GL_FRAMEBUFFER, self->fbo);
    
    // Render mpv frame to mpv's texture
    mpv_opengl_fbo fbo{(gint32)self->fbo, required_width, required_height, 0};
    int flip_y = 0;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
        {MPV_RENDER_PARAM_INVALID, NULL},
    };
    mpv_render_context_render(render_context, params);
    
    // Copy the rendered frame into the texture the EGLImage refers to.
    glBindFramebuffer(GL_READ_FRAMEBUFFER, self->fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, self->export_fbo);
    glBlitFramebuffer(0, 0, required_width, required_height,
                      0, 0, required_width, required_height,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
    
    // Unbind FBO
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    
    // Flush to ensure rendering is complete
    glFinish();
    
    // Restore Flutter's context
    mk_egl_direct()->make_current(egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                                  EGL_NO_CONTEXT);
    mk_egl_direct()->bind_api(previous_api);
    if (flutter_display != EGL_NO_DISPLAY &&
        flutter_context != EGL_NO_CONTEXT) {
      mk_egl_direct()->make_current(flutter_display, flutter_draw, flutter_read,
                                    flutter_context);
    }
  }
  
  *target = GL_TEXTURE_2D;
  *name = self->name;
  *width = self->current_width;
  *height = self->current_height;
  
  if (self->name == 0) {
    return texture_gl_reuse_or_fail(self, target, name, width, height, error,
                                    "no decoded frame or valid texture yet");
  }
  return TRUE;
}