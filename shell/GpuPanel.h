// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QOpenGLFunctions>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QRegion>
#include <QTimer>
#include <memory>

class PanelView;
class PanelMapping;
class PanelImports;
struct PanelGpuFrame;

// The Linux end of the link. Keep a persistent texture and apply damage before drawing.
// Input coordinates come from the same widget rectangle as the OpenGL viewport.
class GpuPanel final : public QOpenGLWidget, protected QOpenGLFunctions {
  Q_OBJECT
 public:
  static bool supportsNvidiaEgl();
  static GpuPanel* create(PanelView* view);
  ~GpuPanel() override;
  void changed(const QRect& area);
  void receiveGpu(const std::shared_ptr<PanelGpuFrame>& frame);
  void saveDirect();
  bool showingGpu() const { return gpuPicture_; }

 signals:
  void failed();
  void renderer(const QString& name);
 protected:
  void initializeGL() override;
  void resizeEvent(QResizeEvent*) override;
  void resizeGL(int, int) override { redraw_ = true; }
  void paintGL() override;

 private:
  GpuPanel(PanelView* view, const QSurfaceFormat& format);
  void releaseGL();
  void stopGpu();
  void retireGpu();
  GLuint createTexture();
  PanelView* view_;
  std::unique_ptr<QOpenGLShaderProgram> program_, texel_;
  bool directPicture_ = false, savedDirect_ = false, directLogged_ = false;
  int texelOffset_ = -1, texelWidth_ = -1, texelHeight_ = -1;
  QOpenGLVertexArrayObject vao_;
  GLuint texture_ = 0, spare_ = 0;
  std::unique_ptr<PanelImports> imports_;
  std::shared_ptr<PanelGpuFrame> incoming_;
  std::weak_ptr<PanelMapping> gpuOwner_;
  QTimer fencePoll_;
  bool gpuPicture_ = false, importLogged_ = false;
  bool rotate_ = qEnvironmentVariableIntValue("TUX_PANEL_TEXTURE_RING") == 1;
  // Mesa submits a GL fence only on a flush. Keep the NVIDIA/launcher default,
  // but make direct GPU import self-sufficient when TUX_PANEL_FLUSH is unset.
  const bool flush_ = qEnvironmentVariableIsSet("TUX_PANEL_FLUSH")
      ? qEnvironmentVariableIntValue("TUX_PANEL_FLUSH") == 1
      : qEnvironmentVariableIntValue("TUX_PANEL_GPU") == 1;
  QSize allocated_;
  QRegion dirty_;
  QRect viewport_;
  int bgrxLocation_ = -1;
  bool redraw_ = true;
  bool ready_ = false;
  bool reported_ = false;
};
