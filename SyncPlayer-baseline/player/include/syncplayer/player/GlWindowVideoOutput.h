#pragma once

// [SYNCPLAYER v2-gpu] 新增文件：QOpenGLWindow 直绘视频输出。
// 目标：绕开 QOpenGLWidget 的 FBO 合成，直接渲染到窗口 surface，
// 降低 4K 场景下的系统合成开销（见 ANALYSIS-HARDWARE.md 方案矩阵）。

#include "syncplayer/player/IVideoOutput.h"

namespace syncplayer::player {

// 工厂函数：创建基于 QOpenGLWindow 的后端。
// 返回的 widget() 是通过 QWidget::createWindowContainer() 包装的容器。
std::unique_ptr<IVideoOutput> createGlWindowVideoOutput(QObject* context);

} // namespace syncplayer::player
