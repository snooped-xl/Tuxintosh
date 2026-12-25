// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QRegion>
#include <memory>

class PanelView;

// The Linux end of the link. Keep a persistent texture and apply damage before drawing.
// Input coordinates come from the same widget rectangle as the OpenGL viewport.
class GpuPanel final : public QOpenGLWidget, protected QOpenGLFunctions {
  Q_OBJECT
 public:
  static GpuPanel* create(PanelView* view);
  ~GpuPanel() override;
  void changed(const QRect& area);

 signals:
  void failed();
  void renderer(const QString& name);
 protected:
  void initializeGL() override;
  void resizeGL(int, int) override { redraw_ = true; }
  void paintGL() override;

 private:
  GpuPanel(PanelView* view, const QSurfaceFormat& format);
  void releaseGL();
  PanelView* view_;
  std::unique_ptr<QOpenGLShaderProgram> program_;
  QOpenGLVertexArrayObject vao_;
  GLuint texture_ = 0;
  QSize allocated_;
  QRegion dirty_;
  QRect viewport_;
  int bgrxLocation_ = -1;
  bool redraw_ = true;
  bool ready_ = false;
  bool reported_ = false;
};
