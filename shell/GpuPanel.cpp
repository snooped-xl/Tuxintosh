// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuPanel.h"

#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QtMath>
#include "PanelView.h"

namespace {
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
}

GpuPanel* GpuPanel::create(PanelView* view) {
  if (qEnvironmentVariableIntValue("APFELKERN_SOFTWARE") ||
      QGuiApplication::platformName() == "offscreen" || QGuiApplication::platformName() == "minimal")
    return nullptr;
  QSurfaceFormat format;
  format.setRenderableType(QSurfaceFormat::OpenGL);
  format.setVersion(3, 3);
  format.setProfile(QSurfaceFormat::CoreProfile);
  format.setSwapInterval(view->unpaced_ ? 0 : 1);
  QOpenGLContext probe;
  probe.setFormat(format);
  if (!probe.create() || probe.isOpenGLES() || probe.format().version() < qMakePair(3, 3)) return nullptr;
  QOffscreenSurface surface;
  surface.setFormat(probe.format());
  surface.create();
  if (!surface.isValid() || !probe.makeCurrent(&surface)) return nullptr;
  const QByteArray name(reinterpret_cast<const char*>(probe.functions()->glGetString(GL_RENDERER)));
  probe.doneCurrent();
  const bool software = name.contains("llvmpipe") || name.contains("softpipe") ||
                        name.contains("Software Rasterizer");
  if (name.isEmpty() || (software && !qEnvironmentVariableIntValue("APFELKERN_ALLOW_SOFTWARE_GL")))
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
  hide();
}

GpuPanel::~GpuPanel() {
  if (context()) disconnect(context(), nullptr, this, nullptr);
  releaseGL();
}

void GpuPanel::releaseGL() {
  if (!context()) return;
  makeCurrent();
  if (texture_) glDeleteTextures(1, &texture_);
  texture_ = 0;
  allocated_ = {};
  redraw_ = true;
  ready_ = false;
  vao_.destroy();
  program_.reset();
  doneCurrent();
}

void GpuPanel::changed(const QRect& area) {
  // Separate small updates can be far apart. Bound the number of driver
  // calls if many packets arrive before Qt gets to paint.
  if (area == view_->image_.rect()) dirty_ = area;
  else {
    dirty_ += area;
    if (dirty_.rectCount() > 8) dirty_ = dirty_.boundingRect();
  }
  update();
  if (view_->unpaced_ && ready_ && isVisible()) {
    // QWidget::repaint may defer an OpenGL child's composition until the next
    // event-loop turn. Flush just this window's paint request in benchmark mode.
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
    qWarning() << "Apfelkern display shader failed" << program_->log();
    emit failed();
    return;
  }
  glGenTextures(1, &texture_);
  glBindTexture(GL_TEXTURE_2D, texture_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  bgrxLocation_ = program_->uniformLocation("bgrx");
  // The sampler's default texture unit is zero.
  redraw_ = true;
  ready_ = true;
}

void GpuPanel::paintGL() {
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
  glBindTexture(GL_TEXTURE_2D, texture_);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  if (allocated_ != image.size()) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width(), image.height(), 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, image.constBits());
    allocated_ = image.size();
  } else if (!dirty_.isEmpty()) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(image.bytesPerLine() / 4));
    for (const QRect& area : std::as_const(dirty_))
      glTexSubImage2D(GL_TEXTURE_2D, 0, area.x(), area.y(), area.width(), area.height(),
                      GL_RGBA, GL_UNSIGNED_BYTE, image.constScanLine(area.y()) + 4 * area.x());
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  }
  glViewport(x, y, viewport.width(), viewport.height());
  QOpenGLVertexArrayObject::Binder binding(&vao_);
  program_->bind();
  program_->setUniformValue(bgrxLocation_, image.format() == QImage::Format_RGB32 ? 1 : 0);
  if (reset || (dirty_.rectCount() == 1 && dirty_.boundingRect() == image.rect())) {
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
  dirty_ = QRegion();
  redraw_ = false;
  viewport_ = viewport;
  program_->release();
  glBindTexture(GL_TEXTURE_2D, 0);
  if (glGetError() != GL_NO_ERROR) {
    ready_ = false;
    emit failed();
    return;
  }
  view_->framePainted();
  if (!reported_) {
    reported_ = true;
    const auto name = QString::fromLatin1(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    qInfo().noquote() << "Apfelkern OpenGL display" << name << image.size();
    qInfo() << "Apfelkern swap interval requested" << (view_->unpaced_ ? 0 : 1)
            << "context" << context()->format().swapInterval()
            << "Qt default" << QSurfaceFormat::defaultFormat().swapInterval();
    emit renderer(name);
  }
}
