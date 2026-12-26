# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.22)
project(apfelkern LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# The kernel side (kernel/CMakeLists.txt) is its own project, built with the Android NDK
# by scripts/build-kernel.sh: static programs with all their code below 4 GiB.

# The stand-in for ikernel until the x86_64 port runs guest code (PLAN.md, phase 2).
add_executable(ikernel-stub kernel/stub/ikernel_stub.cpp)
target_include_directories(ikernel-stub PRIVATE link)

# The desktop window.
set(CMAKE_AUTOMOC ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets Network OpenGLWidgets OpenGL)
add_executable(apfelkern
  shell/main.cpp
  shell/MainWindow.cpp
  shell/ClipboardShare.cpp
  shell/Configuration.cpp
  shell/ConfigurationDialog.cpp
  shell/PanelLink.cpp
  shell/PanelView.cpp
  shell/HostCapture.cpp
  shell/RelativeInput.cpp
  shell/GpuPanel.cpp
  shell/SetupAssistant.cpp
)
target_include_directories(apfelkern PRIVATE link)
target_link_libraries(apfelkern PRIVATE Qt6::Widgets Qt6::Network Qt6::OpenGLWidgets Qt6::OpenGL xcb xcb-xinput)
