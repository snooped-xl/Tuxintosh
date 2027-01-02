// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuPanel.h"

#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QtMath>
#include "PanelImports.h"
#include "PanelView.h"
#include "PanelUpload.h"

namespace {
// Old launcher overrides remain valid until explicitly replaced, even by 0.
bool rendererOption(const char* name, const char* previous) {
  return qEnvironmentVariableIntValue(qEnvironmentVariableIsSet(name) ? name : previous) != 0;
}

constexpr auto vertex = R"(#version 330 core
out vec2 uv;
void main() {
  vec2 v = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  uv = vec2(v.x, 1.0 - v.y);
  gl_Position = vec4(v * 2.0 - 1.0, 0.0, 1.0);
})";
constexpr auto fragment = R"(#version 330 core
in vec2 uv;
out vec4 color;
uniform sampler2D picture;
uniform int bgrx;
void main() {
  vec3 s = texture(picture, uv).rgb;
  color = vec4(bgrx != 0 ? s.bgr : s, 1.0);
})";

constexpr auto directFragment = R"(#version 330 core
uniform samplerBuffer picture;
uniform int base;
uniform int width;
uniform int height;
out vec4 color;
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy);
  color = vec4(texelFetch(picture, base + (height - 1 - p.y)*width + p.x).bgr, 1.0);
})";
QSurfaceFormat panelFormat(bool unpaced) {
  QSurfaceFormat format;
  format.setRenderableType(QSurfaceFormat::OpenGL);
  format.setVersion(3, 3);
  format.setProfile(QSurfaceFormat::CoreProfile);
  format.setSwapInterval(panel::swapInterval(unpaced));
  return format;
}

QByteArray rendererName(const QSurfaceFormat& format, bool requireEgl) {
  QOpenGLContext probe;
  probe.setFormat(format);
  if (!probe.create() || probe.isOpenGLES() || probe.format().version() < qMakePair(3, 3)) return {};
#if QT_CONFIG(egl)
  if (requireEgl && !probe.nativeInterface<QNativeInterface::QEGLContext>()) return {};
#else
  if (requireEgl) return {};
#endif
  QOffscreenSurface surface;
  surface.setFormat(probe.format());
  surface.create();
  if (!surface.isValid() || !probe.makeCurrent(&surface)) return {};
  const QByteArray name(reinterpret_cast<const char*>(probe.functions()->glGetString(GL_RENDERER)));
  probe.doneCurrent();
  return name;
}
}

bool GpuPanel::supportsNvidiaEgl() {
  return QGuiApplication::platformName() == "xcb" &&
         rendererName(panelFormat(false), true).startsWith("NVIDIA ");
}

GpuPanel* GpuPanel::create(PanelView* view) {
  if (rendererOption("TUXINTOSH_SOFTWARE", "APFELKERN_SOFTWARE") ||
      QGuiApplication::platformName() == "offscreen" || QGuiApplication::platformName() == "minimal")
    return nullptr;
  const QSurfaceFormat format = panelFormat(view->unpaced_);
  const QByteArray name = rendererName(format, false);
  const bool software = name.contains("llvmpipe") || name.contains("softpipe") ||
                        name.contains("Software Rasterizer");
  if (name.isEmpty() || (software && !rendererOption("TUXINTOSH_ALLOW_SOFTWARE_GL", "APFELKERN_ALLOW_SOFTWARE_GL")))
    return nullptr;
  return new GpuPanel(view, format);
}

GpuPanel::GpuPanel(PanelView* view, const QSurfaceFormat& format)
    : QOpenGLWidget(view), view_(view) {
  setFormat(format);
  // Keep the previous framebuffer between swaps. The guest often changes
  // just a small rectangle, e.g. a caret or the cursor.
  setUpdateBehavior(QOpenGLWidget::PartialUpdate);
  setAttribute(Qt::WA_TransparentForMouseEvents);
  setFocusPolicy(Qt::NoFocus);
  fencePoll_.setSingleShot(true);
  fencePoll_.setTimerType(Qt::PreciseTimer);
  connect(&fencePoll_, &QTimer::timeout, this, &GpuPanel::retireGpu);
  hide();
}

GpuPanel::~GpuPanel() {
  if (context()) disconnect(context(), nullptr, this, nullptr);
  releaseGL();
}

void GpuPanel::releaseGL() {
  stopGpu();
  if (!context()) return;
  makeCurrent();
  if (imports_) {
    imports_->release(QOpenGLContext::currentContext() == context() ? context()->extraFunctions() : nullptr);
    imports_.reset();
  }
  if (texture_) glDeleteTextures(1, &texture_);
  if (spare_) glDeleteTextures(1, &spare_);
  texture_ = spare_ = 0;
  allocated_ = {};
  redraw_ = true;
  ready_ = false;
  vao_.destroy();
  program_.reset();
  texel_.reset();
  directPicture_ = savedDirect_ = false;
  doneCurrent();
}

void GpuPanel::stopGpu() {
  fencePoll_.stop();
  if (auto owner = gpuOwner_.lock()) owner->disableGpu();
  if (incoming_) incoming_->owner->disableGpu();
  incoming_.reset();
}

void GpuPanel::retireGpu() {
  if (!imports_) return;
  if (isValid()) makeCurrent();
  if (!isValid() || QOpenGLContext::currentContext() != context()) {
    stopGpu();
    imports_->release(nullptr);
    imports_.reset();
    return;
  }
  if (imports_->poll(context()->extraFunctions())) fencePoll_.start(2);
  doneCurrent();
}

void GpuPanel::receiveGpu(const std::shared_ptr<PanelGpuFrame>& frame) {
  // Keep the CPU image only for geometry. The next CPU packet must replace
  // it in full. A skipped GPU packet has no submitted read to wait for.
  if (!ready_ || !isValid() || !isVisible() || !view_->on_ ||
      view_->image_.size() != QSize(int(frame->width), int(frame->height))) {
    // Skipping a frame is not a transport failure: release its slot normally
    // so a startup paint or hidden window never permanently disables imports.
    frame->skipped = true;
    return;
  }
  frame->accepted = true;
  incoming_ = frame;
  dirty_ = view_->image_.rect();
  view_->timing_.received();
  if (view_->sampleTimer_.isActive()) ++view_->delivered_;
  update();
}

void GpuPanel::changed(const QRect& area) {
  incoming_.reset();
  gpuOwner_.reset();
  gpuPicture_ = directPicture_ = savedDirect_ = false;
  // Separate small updates can be far apart. Bound the number of driver
  // calls if many packets arrive before Qt gets to paint.
  if (area == view_->image_.rect()) dirty_ = area;
  else {
    dirty_ += area;
    if (dirty_.rectCount() > 8) dirty_ = dirty_.boundingRect();
  }
  update();
  // The host can service a complete image immediately without unpacing
  // the guest. Keep ordinary damage coalesced, especially cursor motion.
  static const bool eager = qEnvironmentVariableIntValue("TUX_PANEL_EAGER") == 1;
  if ((view_->unpaced_ || (eager && area == view_->image_.rect())) &&
      ready_ && isVisible()) {
    // Limit this to the existing top-level paint request. Never pump
    // unrelated input or process other windows' events recursively.
    QCoreApplication::sendPostedEvents(window(), QEvent::UpdateRequest);
  }
}

void GpuPanel::initializeGL() {
  initializeOpenGLFunctions();
  connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, &GpuPanel::releaseGL,
          Qt::DirectConnection);
  program_ = std::make_unique<QOpenGLShaderProgram>();
  if (!program_->addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
      !program_->addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) ||
      !program_->link() || !vao_.create()) {
    qWarning() << "Tuxintosh display shader failed" << program_->log();
    emit failed();
    return;
  }
  GLint limit = 0;
  glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &limit);
  if (limit >= 64 * 1024 * 1024 / 4 && qEnvironmentVariableIntValue("TUX_PANEL_GPU") == 1 &&
      !qEnvironmentVariableIntValue("TUX_PANEL_SKIP_TEXEL")) {
    texel_ = std::make_unique<QOpenGLShaderProgram>();
    if (!texel_->addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
        !texel_->addShaderFromSourceCode(QOpenGLShader::Fragment, directFragment) ||
        !texel_->link()) texel_.reset();
    else {
      texelOffset_ = texel_->uniformLocation("base");
      texelWidth_ = texel_->uniformLocation("width");
      texelHeight_ = texel_->uniformLocation("height");
    }
  }
  texture_ = createTexture();
  bgrxLocation_ = program_->uniformLocation("bgrx");
  // The sampler's default texture unit is zero.
  redraw_ = true;
  ready_ = true;
}

GLuint GpuPanel::createTexture() {
  GLuint texture = 0;
  glGenTextures(1, &texture);
  glBindTexture(GL_TEXTURE_2D, texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  return texture;
}

void GpuPanel::saveDirect() {
  // Save the current opaque widget only on a transition that destroys its FBO.
  // Normal direct draws retain the widget's real framebuffer for Qt capture.
  if (!directPicture_ || !isValid() || !defaultFramebufferObject()) return;
  makeCurrent();
  if (QOpenGLContext::currentContext() != context()) return;
  auto* gl = context()->extraFunctions();
  const GLuint src = defaultFramebufferObject();
  GLuint dst = 0;
  glGenFramebuffers(1, &dst);
  if (dst) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, src);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dst);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture_, 0);
    if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
      glDisable(GL_SCISSOR_TEST);
      const int w = allocated_.width(), h = allocated_.height();
      gl->glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
      if (glGetError() == GL_NO_ERROR) {
        directPicture_ = false;
        savedDirect_ = true;
      }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, src);
    glDeleteFramebuffers(1, &dst);
  }
  doneCurrent();
}
void GpuPanel::resizeEvent(QResizeEvent* event) {
  saveDirect();
  QOpenGLWidget::resizeEvent(event);
}

void GpuPanel::paintGL() {
  view_->timing_.beginPaint();
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  const QImage& image = view_->image_;
  if (!ready_ || !view_->on_ || image.isNull()) {
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    redraw_ = true;
    return;
  }
  const QRectF r = view_->pictureRect();
  const qreal dpr = devicePixelRatioF();
  const int x = qRound(r.left()*dpr), y = qRound((height()-r.bottom())*dpr);
  const QRect viewport(x, y, qRound(r.right()*dpr)-x, qRound((height()-r.top())*dpr)-y);
  const bool reset = redraw_ || viewport != viewport_ || allocated_ != image.size();
  if (!reset && dirty_.isEmpty()) return;
  if (reset) {
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  glActiveTexture(GL_TEXTURE0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  view_->timing_.beginUpload();
  const bool resized = allocated_ != image.size();
  if (resized && spare_) {
    glDeleteTextures(1, &spare_);
    spare_ = 0;
  }
  bool rotated = !incoming_ && panel::canRotate(rotate_, allocated_, image.size(), dirty_);
  bool initialized = false;
  if (rotated && !spare_) {
    spare_ = createTexture();
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width(), image.height(), 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, image.constBits());
    // If optional storage is unavailable, update the original as usual.
    if (glGetError() != GL_NO_ERROR) {
      if (spare_) glDeleteTextures(1, &spare_);
      spare_ = 0;
      rotate_ = rotated = false;
    } else {
      initialized = true;
    }
  }
  if (rotated) std::swap(texture_, spare_);
  glBindTexture(GL_TEXTURE_2D, texture_);
  std::shared_ptr<PanelGpuFrame> direct;
  if (incoming_) {
    auto packet = std::move(incoming_);
    bool exact = texel_ && viewport == QRect(0, 0, image.width(), image.height()) && dpr == 1 && size() == image.size();
    if (resized)
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width(), image.height(), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    if (!imports_) imports_ = std::make_unique<PanelImports>();
    if (!imports_->upload(packet, context(), exact)) {
      qWarning() << "Tuxintosh display GPU import unavailable, requesting full CPU picture";
      packet->owner->disableGpu();
      glBindTexture(GL_TEXTURE_2D, 0);
      dirty_ = {};
      view_->timing_.clear();
      return;
    }
    if (exact) direct = packet;
    directPicture_ = exact;
    savedDirect_ = false;
    if (!importLogged_) {
      importLogged_ = true;
      qInfo() << "Tuxintosh display GPU import active" << image.size();
    }
    gpuOwner_ = packet->owner;
    gpuPicture_ = true;
    allocated_ = image.size();
    if (!fencePoll_.isActive()) fencePoll_.start(7);
  } else if (directPicture_ && reset) {
    // Unexpected surface loss. The CPU baseline is obsolete.
    if (auto owner = gpuOwner_.lock()) owner->disableGpu();
    glBindTexture(GL_TEXTURE_2D, 0);
    return;
  } else if (gpuPicture_ && resized) {
    // The context was lost. Never substitute the earlier CPU picture.
    glBindTexture(GL_TEXTURE_2D, 0);
    return;
  } else if (resized) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width(), image.height(), 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, image.constBits());
    allocated_ = image.size();
  } else if (!gpuPicture_ && !initialized && !dirty_.isEmpty()) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(image.bytesPerLine() / 4));
    for (const QRect& area : std::as_const(dirty_))
      glTexSubImage2D(GL_TEXTURE_2D, 0, area.x(), area.y(), area.width(), area.height(),
                      GL_RGBA, GL_UNSIGNED_BYTE, image.constScanLine(area.y()) + 4 * area.x());
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  }
  const bool full = dirty_.rectCount() == 1 && dirty_.boundingRect() == image.rect();
  view_->timing_.endUpload(resized || full, rotated);
  glViewport(x, y, viewport.width(), viewport.height());
  QOpenGLVertexArrayObject::Binder binding(&vao_);
  auto* shader = direct ? texel_.get() : program_.get();
  shader->bind();
  if (direct) {
    shader->setUniformValue(texelOffset_, int(direct->info.offset / 4));
    shader->setUniformValue(texelWidth_, image.width());
    shader->setUniformValue(texelHeight_, image.height());
  } else {
    shader->setUniformValue(bgrxLocation_, !savedDirect_ && (gpuPicture_ || image.format() == QImage::Format_RGB32) ? 1 : 0);
  }
  if (reset || full) {
    glDrawArrays(GL_TRIANGLES, 0, 3);
  } else {
    // Expand by one source texel for GL_LINEAR, round outwards in physical
    // pixels and flip the top-down panel coordinates to GL's bottom origin.
    const qreal sx = qreal(viewport.width()) / image.width();
    const qreal sy = qreal(viewport.height()) / image.height();
    glEnable(GL_SCISSOR_TEST);
    for (QRect area : std::as_const(dirty_)) {
      area = area.adjusted(-1, -1, 1, 1).intersected(image.rect());
      const int left = qFloor(area.x()*sx), top = qFloor(area.y()*sy);
      const int right = qCeil((area.x()+area.width())*sx);
      const int bottom = qCeil((area.y()+area.height())*sy);
      glScissor(x+left, y+viewport.height()-bottom, right-left, bottom-top);
      glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    glDisable(GL_SCISSOR_TEST);
  }
  if (direct) {
    glBindTexture(GL_TEXTURE_BUFFER, 0);
    if (!imports_->finish(direct,context()->extraFunctions())) {
      direct->owner->disableGpu();
      qWarning() << "Tuxintosh texel fetch fence unavailable";
    } else if (!directLogged_) {
      qInfo() << "Tuxintosh direct texel fetch active";
      directLogged_ = true;
    }
  }
  if (flush_) glFlush();
  dirty_ = QRegion();
  redraw_ = false;
  viewport_ = viewport;
  shader->release();
  glBindTexture(GL_TEXTURE_2D, 0);
  if (glGetError() != GL_NO_ERROR) {
    stopGpu();
    ready_ = false;
    emit failed();
    return;
  }
  view_->framePainted();
  if (!reported_) {
    reported_ = true;
    const auto name = QString::fromLatin1(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    qInfo().noquote() << "Tuxintosh OpenGL display" << name << image.size();
    qInfo() << "Tuxintosh swap interval requested" << panel::swapInterval(view_->unpaced_)
            << "context" << context()->format().swapInterval()
            << "Qt default" << QSurfaceFormat::defaultFormat().swapInterval();
    emit renderer(name);
  }
}
