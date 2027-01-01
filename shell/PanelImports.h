// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "PanelLink.h"
#include <QDir>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QStringList>

// Drain stale GL errors without hanging the GUI thread on a lost context.
inline bool drainPanelGlErrors(QOpenGLExtraFunctions* gl) {
  constexpr GLenum kContextLost = 0x0507;
  for (int i = 0; i < 32; ++i) {
    const GLenum error = gl->glGetError();
    if (error == GL_NO_ERROR) return true;
    if (error == kContextLost) return false;
  }
  return false;
}

// Each dedicated Vulkan allocation has one GL pixel unpack buffer. The
// producer has already finished writing by the time the packet arrives.
// The reverse direction needs a GPU fence, even if a swap is skipped.
class PanelImports {
  struct Slot {
    std::weak_ptr<PanelMapping> source;
    quint64 serial = 0, bytes = 0;
    GLuint object = 0, buffer = 0, texel = 0;
    GLsync fence = nullptr;
    unsigned polls = 0;
    std::shared_ptr<PanelGpuFrame> lease;
  } pages_[2];
  PFNGLCREATEMEMORYOBJECTSEXTPROC create_ = nullptr;
  PFNGLDELETEMEMORYOBJECTSEXTPROC destroy_ = nullptr;
  PFNGLMEMORYOBJECTPARAMETERIVEXTPROC parameter_ = nullptr;
  PFNGLIMPORTMEMORYFDEXTPROC import_ = nullptr;
  PFNGLBUFFERSTORAGEMEMEXTPROC storage_ = nullptr;

  bool initialize(QOpenGLContext* ctx) {
    auto* gl = ctx->extraFunctions();
    if (!drainPanelGlErrors(gl)) return false;
    // The launcher selects one GPU. NVIDIA uses a single device check; Intel
    // Mesa also supports GL_EXT_memory_object_fd and is matched by the render
    // node selected through DRI_PRIME.
    const QByteArray vendor(reinterpret_cast<const char*>(gl->glGetString(GL_VENDOR)));
    const bool nvidia = vendor.startsWith("NVIDIA");
    const bool intel = vendor.startsWith("Intel");
    if (!ctx->hasExtension("GL_EXT_memory_object") || !ctx->hasExtension("GL_EXT_memory_object_fd") ||
        (!nvidia && !intel) ||
        (nvidia && QDir("/proc/driver/nvidia/gpus").entryList(QDir::Dirs | QDir::NoDotAndDotDot).size() != 1))
      return false;
    if (intel) {
      const int nodes = QDir("/dev/dri").entryList(QStringList() << QStringLiteral("renderD*"),
                                                  QDir::Files | QDir::System).size();
      if (nodes > 1 && (qgetenv("TUXINTOSH_RENDER_NODE").isEmpty() ||
                        qgetenv("DRI_PRIME").isEmpty()))
        return false;
    }
    GLint count = 0;
    gl->glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &count);
    if (count != 1 || gl->glGetError() != GL_NO_ERROR) return false;
    create_ = reinterpret_cast<decltype(create_)>(ctx->getProcAddress("glCreateMemoryObjectsEXT"));
    destroy_ = reinterpret_cast<decltype(destroy_)>(ctx->getProcAddress("glDeleteMemoryObjectsEXT"));
    parameter_ = reinterpret_cast<decltype(parameter_)>(ctx->getProcAddress("glMemoryObjectParameterivEXT"));
    import_ = reinterpret_cast<decltype(import_)>(ctx->getProcAddress("glImportMemoryFdEXT"));
    storage_ = reinterpret_cast<decltype(storage_)>(ctx->getProcAddress("glBufferStorageMemEXT"));
    return create_ && destroy_ && parameter_ && import_ && storage_;
  }

  void clear(Slot& page, QOpenGLExtraFunctions* gl) {
    if (page.lease) page.lease->owner->disableGpu();
    if (gl) {
      if (page.fence) gl->glDeleteSync(page.fence);
      if (page.texel) gl->glDeleteTextures(1, &page.texel);
      if (page.buffer) gl->glDeleteBuffers(1, &page.buffer);
      if (page.object) destroy_(1, &page.object);
    }
    page = {};
  }

  bool bind(Slot& page, PanelGpuFrame& frame, QOpenGLExtraFunctions* gl) {
    const auto& info = frame.info;
    if (page.source.lock() == frame.owner && page.serial == info.serial) {
      if (page.bytes != info.size) return false;
      frame.fd.reset();
      gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, page.buffer);
      return gl->glGetError() == GL_NO_ERROR;
    }
    clear(page, gl);
    create_(1, &page.object);
    if (!page.object || gl->glGetError() != GL_NO_ERROR) return false;
    const GLint dedicated = GL_TRUE;
    parameter_(page.object, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
    if (gl->glGetError() != GL_NO_ERROR) return false;
    import_(page.object, info.size, GL_HANDLE_TYPE_OPAQUE_FD_EXT, frame.fd.value);
    if (gl->glGetError() != GL_NO_ERROR) return false;
    frame.fd.take(); // Successful import transferred ownership to GL.
    gl->glGenBuffers(1, &page.buffer);
    gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, page.buffer);
    if (!page.buffer || gl->glGetError() != GL_NO_ERROR) return false;
    storage_(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(info.size), page.object, 0);
    if (gl->glGetError() != GL_NO_ERROR) return false;
    page.source = frame.owner;
    page.serial = info.serial;
    page.bytes = info.size;
    return true;
  }

 public:
  void release(QOpenGLExtraFunctions* gl) {
    for (auto& page : pages_) clear(page, gl);
  }

  // Only test the fence. Never wait for the GPU in the event loop.
  bool poll(QOpenGLExtraFunctions* gl) {
    bool pending = false;
    for (auto& page : pages_) {
      if (!page.fence) continue;
      const auto status = gl->glClientWaitSync(page.fence, 0, 0);
      if (status == GL_TIMEOUT_EXPIRED && ++page.polls <= 128) {
        pending = true;
        continue;
      }
      if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
        page.lease->owner->disableGpu();
      gl->glDeleteSync(page.fence);
      page.fence = nullptr;
      page.lease.reset();
    }
    return pending;
  }

  bool upload(const std::shared_ptr<PanelGpuFrame>& frame, QOpenGLContext* ctx, bool& direct) {
    if (frame->owner->gpuDisabled) return false;
    if ((!create_ || !destroy_ || !parameter_ || !import_ || !storage_) && !initialize(ctx))
      return false;
    auto* gl = ctx->extraFunctions();
    if (!drainPanelGlErrors(gl)) return false;
    poll(gl);
    auto& page = pages_[frame->info.slot / 2];
    if (page.fence || frame->owner->gpuDisabled || gl->glGetError() != GL_NO_ERROR) return false;
    if (!bind(page, *frame, gl)) {
      gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      clear(page, gl);
      return false;
    }
    if (direct) {
      gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      if (!page.texel) {
        gl->glGenTextures(1, &page.texel);
        gl->glBindTexture(GL_TEXTURE_BUFFER, page.texel);
        gl->glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA8, page.buffer);
        if (!page.texel || gl->glGetError() != GL_NO_ERROR) {
          if (page.texel) gl->glDeleteTextures(1, &page.texel);
          page.texel = 0;
          gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, page.buffer);
          direct = false;
        }
      } else {
        gl->glBindTexture(GL_TEXTURE_BUFFER, page.texel);
      }
      if (direct) return gl->glGetError() == GL_NO_ERROR;
    }
    gl->glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    gl->glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(frame->width), GLsizei(frame->height),
                        GL_RGBA, GL_UNSIGNED_BYTE,
                        reinterpret_cast<const void*>(quintptr(frame->info.offset)));
    gl->glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    return finish(frame, gl);
  }
  bool finish(const std::shared_ptr<PanelGpuFrame>& frame, QOpenGLExtraFunctions* gl) {
    auto& page = pages_[frame->info.slot / 2];
    page.fence = gl->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (!page.fence || gl->glGetError() != GL_NO_ERROR) {
      clear(page, gl);
      return false;
    }
    page.polls = 0;
    page.lease = frame;
    return true;
  }
};
