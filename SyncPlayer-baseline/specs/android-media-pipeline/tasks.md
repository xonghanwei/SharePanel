# Tasks：多平台硬件解码/渲染迁移（Android）

## 阶段 0：分支与基线

- [x] 0.1 `git switch -c feature/multiplatform-media`（保留当前两处未提交构建修复）
- [x] 0.2 基线自检：Windows 三目标构建通过；`ctest` 通过；记录改动前 RK3576 720p/4K 指标

## 阶段 1：视频输出抽象

- [x] 1.1 迁入 `player/include/syncplayer/player/IVideoOutput.h`（`VideoOutputStrategy`/`VideoOutputConfig`/工厂声明）
- [x] 1.2 迁入 `player/src/VideoOutput.cpp`
  - `GrabVideoOutput` 承接现有 `FrameGrabSurface` 行为（限帧、FBO 读回、镜像、R/B 交换）
  - `createVideoOutput()`：`Grab`/`GlWidget`/`GlWindow` 分流；`Auto` 非 Android 取 `Grab`
- [x] 1.3 迁入 `GlVideoWidget.h/.cpp`、`GlWindowVideoOutput.h/.cpp`
- [x] 1.4 `QtMultimediaPlayerPort` 改造：
  - 配置增加 `videoStrategy`/`gpuVideoOutput`
  - `videoWidget()`/`setFrameCallback()` 改由 `IVideoOutput` 提供
  - `strategy=NativeSurface` 时委托 `NativeSurfacePlayerPort`
  - 委托失败回退 `Grab` 并打日志

## 阶段 2：Android 解码

- [x] 2.1 迁入 `NativeSurfacePlayerPort.h/.cpp`（非 Android 空实现 + `Q_OS_ANDROID` 真实实现）
- [x] 2.2 迁入 `android/AndroidMain.cpp` 的策略解析：
  - `gpuVideoOutput`（`SP_GPU_VIDEO`）
  - `videoStrategy`（`SP_VIDEO_STRATEGY`：auto/glwidget/glwindow/native-surface/grab）
  - `selftest-native` 分支（透明窗口 + NativeSurface）
- [x] 2.3 合并 `android/AndroidPlayerWindow.*` 的最小差异（视频控件挂载、透明背景）

## 阶段 3：构建

- [x] 3.1 `player/CMakeLists.txt` 追加 4 个实现源文件与 4 个头文件
- [x] 3.2 `if(ANDROID)`：`Qt5::AndroidExtras` + `mediandk android log EGL GLESv2`
- [x] 3.3 Windows/Linux 构建验证：`sp_server_ui/sp_host_ui/sp_replica_ui` 无新增警告/错误；默认仍走 Grab
- [x] 3.4 Android kit 构建 APK（记录 Qt/NDK 版本与产物路径）

## 阶段 4：荣耀平板测试

- [x] 4.1 `adb devices` 确认 `AGM3-W09HN`；未连接则请用户接入后继续
- [x] 4.2 `adb install -r` 安装 APK
- [x] 4.3 推送 720p/1080p/2K/4K 素材并分别跑 `selftest-native`
  - 验收：≥29.5 fps、无花屏/黑屏、首帧 ≤1 s
- [x] 4.4 对照跑 `glwidget` 与 `grab`，记录 fps 差异（预期 GL 21–27 fps）
- [x] 4.5 联调：平板已验证可入房（`enter-room/bind=ok`），但客户端 `resync` 循环导致无法稳定播放；
  已定位为既有 Android 客户端流程问题并记录（见 `e2e-rk3576/Android-renderer-record-20261202.md` §5）

## 阶段 5：记录与收尾

- [x] 5.1 新增 `e2e-rk3576/Android-renderer-record-<date>.md`（设备、APK、四档指标、策略对比、命令）
- [x] 5.2 `git add` 迁移文件 + CMake + 记录（不含构建目录与临时素材）
- [x] 5.3 汇总 Windows/Linux/Android 三端构建与测试结论

## 阶段 7：Linux dmabuf → EGLImage → GL YUV（扩展）

- [x] 7.1 M1 可行性探针（RK3576 720p）：EGL 扩展、`DRM_PRIME` descriptor、Y/UV 导入与 YUV 着色器出画
- [x] 7.2 M2 管线接入：`DmabufGl` 渲染器 + `DRM_PRIME` 直送，720p/1080p/4K 各 90 s
- [x] 7.3 M3 同步对齐：计划轴 ≤33 ms，`presentAge ≤45 ms`，`dropped` 稳定段不增长
- [x] 7.4 M4 默认策略与回退：Linux `auto` 优先 `DmabufGl`，失败回退 RGA，记录 `dmabuf-gl fallback`

## 完成定义

- 新分支上 Windows 与 RK3576 行为零回归；
- 荣耀平板以 NativeSurface 策略稳定播放 4K ≥29.5 fps，并能作为分播完成 90 s 同步播放；
- 迁移记录可供后续接入更多平台（Linux dmabuf/EGL）复用。
