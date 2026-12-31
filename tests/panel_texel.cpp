// SPDX-License-Identifier: GPL-3.0-or-later
// Run from the repository root with a desktop GL 3.3 EGL implementation.
// c++ -std=c++20 -O2 tests/panel_texel.cpp -lEGL -lGL -o build/host/check-texel
// Both shaders draw synthetic pixels into a private offscreen framebuffer.
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <GL/glcorearb.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
void require(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

GLuint compile(GLenum stage, const std::string& source, const std::string& name) {
  const std::string marker = "constexpr auto " + name + " = R\"(";
  auto start = source.find(marker);
  require(start != std::string::npos, "Missing panel shader");
  start += marker.size();
  auto end = source.find(")\";", start);
  require(end != std::string::npos, "Invalid panel shader");
  const char* text = source.data() + start;
  GLint len = GLint(end - start), ok = 0;
  auto id = glCreateShader(stage);
  glShaderSource(id, 1, &text, &len);
  glCompileShader(id);
  glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
  require(ok, "Panel shader compilation failed");
  return id;
}
}

int main() {
  std::ifstream input("shell/GpuPanel.cpp");
  require(input.good(), "Run from the repository root");
  std::string source(std::istreambuf_iterator<char>{input}, {});
  EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  require(eglInitialize(display, nullptr, nullptr) && eglBindAPI(EGL_OPENGL_API), "EGL desktop GL required");
  EGLint configAttrs[] = {EGL_SURFACE_TYPE,EGL_PBUFFER_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_BIT,EGL_NONE};
  EGLConfig config;
  EGLint count;
  require(eglChooseConfig(display, configAttrs, &config, 1, &count) && count == 1, "No EGL config");
  EGLint attrs[] = {EGL_WIDTH,1,EGL_HEIGHT,1,EGL_NONE};
  EGLSurface surface = eglCreatePbufferSurface(display, config, attrs);
  EGLint version[] = {EGL_CONTEXT_MAJOR_VERSION,3,EGL_CONTEXT_MINOR_VERSION,3,
                      EGL_CONTEXT_OPENGL_PROFILE_MASK,EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,EGL_NONE};
  auto ctx = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
  require(surface != EGL_NO_SURFACE && ctx != EGL_NO_CONTEXT &&
          eglMakeCurrent(display, surface, surface, ctx), "Cannot bind EGL context");
  std::printf("GL renderer %s\n", glGetString(GL_RENDERER));
  struct Mode { int w, h; };
  for (const Mode mode : {Mode{1920, 1080}, Mode{1920, 1200}, Mode{2560, 1440}}) {
  const int w = mode.w, h = mode.h, n = w * h;
  GLint limit = 0;
  glGetIntegerv(GL_MAX_TEXTURE_BUFFER_SIZE, &limit);
  require(limit >= n + 4096, "Texture buffer too small for this test");
  GLuint vao, fb, rgba, bgrx, texels, data;
  glGenVertexArrays(1, &vao);
  glBindVertexArray(vao);
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glGenTextures(1, &rgba);
  glBindTexture(GL_TEXTURE_2D, rgba);
  glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,nullptr);
  glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,rgba,0);
  require(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "Invalid private FBO");
  glViewport(0,0,w,h);
  glGenTextures(1, &bgrx);
  glBindTexture(GL_TEXTURE_2D, bgrx);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glGenTextures(1, &texels);
  glBindTexture(GL_TEXTURE_BUFFER, texels);
  glGenBuffers(1, &data);
  glBindBuffer(GL_TEXTURE_BUFFER, data);
  auto vertex = compile(GL_VERTEX_SHADER, source, "vertex");
  for (int base : {0, 4096}) {
    std::vector<uint32_t> pixels(n + base, 0x12345678), actual(n), expected(n);
    for (uint32_t i = 0; i < uint32_t(n); ++i) {
      uint32_t v = (i + base) * 2654435761u;
      pixels[base + i] = v;
      expected[(h-1-i/w)*w+i%w] = 0xff000000u | ((v & 255) << 16) | (v & 0xff00) | ((v >> 16) & 255);
    }
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels.data()+base);
    glBufferData(GL_TEXTURE_BUFFER, pixels.size()*4, pixels.data(), GL_STATIC_DRAW);
    glTexBuffer(GL_TEXTURE_BUFFER, GL_RGBA8, data);
    for (bool direct : {false,true}) {
      auto program = glCreateProgram();
      auto frag = compile(GL_FRAGMENT_SHADER, source, direct ? "directFragment" : "fragment");
      glAttachShader(program, vertex);
      glAttachShader(program, frag);
      glLinkProgram(program);
      GLint linked = 0;
      glGetProgramiv(program, GL_LINK_STATUS, &linked);
      require(linked, "Shader link failed");
      glUseProgram(program);
      glUniform1i(glGetUniformLocation(program, "picture"), 0);
      if (direct) {
        glUniform1i(glGetUniformLocation(program, "base"), base);
        glUniform1i(glGetUniformLocation(program, "width"), w);
        glUniform1i(glGetUniformLocation(program, "height"), h);
      } else {
        glUniform1i(glGetUniformLocation(program, "bgrx"), 1);
      }
      glClearColor(0,0,0,0);
      glClear(GL_COLOR_BUFFER_BIT);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glReadPixels(0,0,w,h,GL_RGBA,GL_UNSIGNED_BYTE,actual.data());
      require(glGetError() == GL_NO_ERROR && actual == expected, "Unexpected rendered pixels");
      std::printf("PASS %s %dx%d, base %d, %d pixels\n", direct ? "direct" : "texture", w, h, base, n);
      glUseProgram(0);
      glDeleteShader(frag);
      glDeleteProgram(program);
    }
  }
  glDeleteShader(vertex);
  glDeleteBuffers(1, &data);
  glDeleteTextures(1, &texels);
  glDeleteTextures(1, &bgrx);
  glDeleteTextures(1, &rgba);
  glDeleteFramebuffers(1, &fb);
  glDeleteVertexArrays(1, &vao);
  }
  eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT);
  eglDestroyContext(display,ctx);
  eglDestroySurface(display,surface);
  eglTerminate(display);
}
