// This file is a part of media_kit (local arm64 fork).
//
// libepoxy's egl* wrappers pick an EGL/GLX provider via eglGetCurrentDisplay().
// On the GTK platform thread there is no current EGL display/context, so
// epoxy_eglGetPlatformDisplay() aborts with:
//   "No known providers. This is likely a bug in libepoxy code generation"
// (seen as SIGABRT from video_output_new on the Y900). Resolve the real libEGL
// entry points with dlopen/dlsym and use them for all EGL bootstrap and
// EGLImage calls; GL calls may still go through epoxy once a context is
// current.

#ifndef MEDIA_KIT_VIDEO_EGL_DIRECT_H_
#define MEDIA_KIT_VIDEO_EGL_DIRECT_H_

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <dlfcn.h>

typedef EGLDisplay (*MkEglGetPlatformDisplay)(EGLenum, void*, const EGLint*);
typedef EGLBoolean (*MkEglInitialize)(EGLDisplay, EGLint*, EGLint*);
typedef EGLBoolean (*MkEglBindAPI)(EGLenum);
typedef EGLint (*MkEglQueryAPI)(void);
typedef EGLBoolean (*MkEglChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*,
                                        EGLint, EGLint*);
typedef EGLContext (*MkEglCreateContext)(EGLDisplay, EGLConfig, EGLContext,
                                         const EGLint*);
typedef EGLBoolean (*MkEglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface,
                                       EGLContext);
typedef EGLSurface (*MkEglCreatePbufferSurface)(EGLDisplay, EGLConfig,
                                                const EGLint*);
typedef EGLint (*MkEglGetError)(void);
typedef EGLDisplay (*MkEglGetCurrentDisplay)(void);
typedef EGLContext (*MkEglGetCurrentContext)(void);
typedef EGLSurface (*MkEglGetCurrentSurface)(EGLint);
typedef EGLBoolean (*MkEglDestroyContext)(EGLDisplay, EGLContext);
typedef EGLBoolean (*MkEglDestroySurface)(EGLDisplay, EGLSurface);
typedef __eglMustCastToProperFunctionPointerType (*MkEglGetProcAddress)(
    const char*);
typedef EGLImageKHR (*MkEglCreateImageKHR)(EGLDisplay, EGLContext, EGLenum,
                                           EGLClientBuffer, const EGLint*);
typedef EGLBoolean (*MkEglDestroyImageKHR)(EGLDisplay, EGLImageKHR);
typedef void (*MkGlEGLImageTargetTexture2DOES)(unsigned int, void*);

typedef struct {
  void* handle;
  MkEglGetPlatformDisplay get_platform_display;
  MkEglInitialize initialize;
  MkEglBindAPI bind_api;
  MkEglQueryAPI query_api;
  MkEglChooseConfig choose_config;
  MkEglCreateContext create_context;
  MkEglMakeCurrent make_current;
  MkEglCreatePbufferSurface create_pbuffer_surface;
  MkEglGetError get_error;
  MkEglGetCurrentDisplay get_current_display;
  MkEglGetCurrentContext get_current_context;
  MkEglGetCurrentSurface get_current_surface;
  MkEglDestroyContext destroy_context;
  MkEglDestroySurface destroy_surface;
  MkEglGetProcAddress get_proc_address;
  MkEglCreateImageKHR create_image;
  MkEglDestroyImageKHR destroy_image;
  MkGlEGLImageTargetTexture2DOES image_target_texture;
} MkEglDirect;

static MkEglDirect* mk_egl_direct(void) {
  static MkEglDirect direct;
  static int initialized = 0;
  if (!initialized) {
    direct.handle = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (direct.handle != nullptr) {
      direct.get_platform_display =
          (MkEglGetPlatformDisplay)dlsym(direct.handle,
                                         "eglGetPlatformDisplay");
      if (direct.get_platform_display == nullptr) {
        direct.get_platform_display =
            (MkEglGetPlatformDisplay)dlsym(direct.handle,
                                           "eglGetPlatformDisplayEXT");
      }
      direct.initialize =
          (MkEglInitialize)dlsym(direct.handle, "eglInitialize");
      direct.bind_api = (MkEglBindAPI)dlsym(direct.handle, "eglBindAPI");
      direct.query_api = (MkEglQueryAPI)dlsym(direct.handle, "eglQueryAPI");
      direct.choose_config =
          (MkEglChooseConfig)dlsym(direct.handle, "eglChooseConfig");
      direct.create_context =
          (MkEglCreateContext)dlsym(direct.handle, "eglCreateContext");
      direct.make_current =
          (MkEglMakeCurrent)dlsym(direct.handle, "eglMakeCurrent");
      direct.create_pbuffer_surface = (MkEglCreatePbufferSurface)dlsym(
          direct.handle, "eglCreatePbufferSurface");
      direct.get_error = (MkEglGetError)dlsym(direct.handle, "eglGetError");
      direct.get_current_display = (MkEglGetCurrentDisplay)dlsym(
          direct.handle, "eglGetCurrentDisplay");
      direct.get_current_context = (MkEglGetCurrentContext)dlsym(
          direct.handle, "eglGetCurrentContext");
      direct.get_current_surface = (MkEglGetCurrentSurface)dlsym(
          direct.handle, "eglGetCurrentSurface");
      direct.destroy_context =
          (MkEglDestroyContext)dlsym(direct.handle, "eglDestroyContext");
      direct.destroy_surface =
          (MkEglDestroySurface)dlsym(direct.handle, "eglDestroySurface");
      direct.get_proc_address =
          (MkEglGetProcAddress)dlsym(direct.handle, "eglGetProcAddress");
      if (direct.get_proc_address != nullptr) {
        direct.create_image = (MkEglCreateImageKHR)direct.get_proc_address(
            "eglCreateImageKHR");
        direct.destroy_image = (MkEglDestroyImageKHR)direct.get_proc_address(
            "eglDestroyImageKHR");
        direct.image_target_texture =
            (MkGlEGLImageTargetTexture2DOES)direct.get_proc_address(
                "glEGLImageTargetTexture2DOES");
      }
      if (direct.create_image == nullptr) {
        direct.create_image = (MkEglCreateImageKHR)dlsym(
            direct.handle, "eglCreateImageKHR");
      }
      if (direct.destroy_image == nullptr) {
        direct.destroy_image = (MkEglDestroyImageKHR)dlsym(
            direct.handle, "eglDestroyImageKHR");
      }
      if (direct.image_target_texture == nullptr) {
        direct.image_target_texture = (MkGlEGLImageTargetTexture2DOES)dlsym(
            RTLD_DEFAULT, "glEGLImageTargetTexture2DOES");
      }
#undef MK_EGL_LOAD
    }
    initialized = 1;
  }
  return &direct;
}

#endif  // MEDIA_KIT_VIDEO_EGL_DIRECT_H_
