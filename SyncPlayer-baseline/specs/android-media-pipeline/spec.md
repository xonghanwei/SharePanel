# Spec：多平台硬件解码/渲染迁移（Android 解码器 + 渲染器）

## 1. 目标

把 `D:\TraeCode\SyncPlayer-v2-gpu` 中已验证的 **Android MediaCodec 解码** 与 **GPU/Surface 渲染**
迁入本仓库，形成独立的“多平台媒体管线”分支，使 Windows / RK3576 / Android 共用同一套
`IPlayerPort` + 视频输出抽象；**不改变 Windows 与 RK3576 现有播放路径的行为**。

参考结论（`v2-gpu/ANALYSIS-HARDWARE.md`）：Android 4K 流畅的前提是
`MediaCodec → Surface` 直出（30.00 fps）；`QVideoFrame::GLTextureHandle` 的 GL 纹理路径受
GPU 合成限制只有 21–27 fps。因此 Android 必须有两条输出路径：
NativeSurface（正式）与 GL/Grab（兼容/诊断）。

## 2. 分支与边界

- 新建分支：`feature/multiplatform-media`（从当前 `feature/room-manager-p0` HEAD 切出）。
- 保留本地未提交的两处构建修复（全局 PIC、`server/CMakeLists.txt` 的 `if(WIN32)` 链接参数），
  迁移提交中不含这两处以外的无关改动。
- 不修改：`sdk/`、`protocol/`、`server/` 的协议与调度逻辑。
- 不替换：桌面/RK3576 继续走 `SuperPlayerAdapter + PlayerPlaybackCore + FrameGrabSurface`。

## 3. 目标结构

```
player/
  include/syncplayer/player/
    IVideoOutput.h                # 新增：输出抽象（策略枚举 + 工厂）
    GlVideoWidget.h               # 新增：QOpenGLWidget 纹理直绘
    GlWindowVideoOutput.h         # 新增：QOpenGLWindow 直绘（4K 候选）
    NativeSurfacePlayerPort.h     # 新增：MediaCodec→Surface 端口
  src/
    VideoOutput.cpp               # 新增：Grab / Gpu 两后端 + createVideoOutput
    GlVideoWidget.cpp             # 迁入
    GlWindowVideoOutput.cpp       # 迁入
    NativeSurfacePlayerPort.cpp   # 迁入（非 Android 编译为空操作）
    QtMultimediaPlayerPort.cpp    # 改造：按 VideoOutputStrategy 选择输出
  android/
    AndroidMain.cpp               # 迁入策略解析（gpuVideoOutput/videoStrategy/selftest-native）
    AndroidPlayerWindow.*         # 与基线差异仅做最小合并
```

### 3.1 输出抽象（新）

`IVideoOutput`（逐字沿用 v2-gpu 接口，去注释中的 v2-gpu 标记）：

```cpp
enum class VideoOutputStrategy { Auto, GlWidget, GlWindow, NativeSurface, Grab };
struct VideoOutputConfig {
    VideoOutputStrategy strategy = VideoOutputStrategy::GlWindow;
    bool preferGpu = true;
    int grabMaxWidth = 1280;
    int maxFps = 60;
};
class IVideoOutput {
public:
    virtual QString name() const = 0;
    virtual bool isGpu() const = 0;
    virtual void attach(QMediaPlayer*, QObject*) = 0;
    virtual void detach(QMediaPlayer*) = 0;
    virtual QWidget* widget() const = 0;
    virtual void setFrameHandler(FrameHandler) = 0;
    virtual void setFramePresentHandler(FramePresentHandler) = 0;
};
std::unique_ptr<IVideoOutput> createVideoOutput(const VideoOutputConfig&, QObject*);
```

工厂分流规则（`VideoOutput.cpp`）：
- `Grab` → 现有 `FrameGrabSurface` 逻辑抽成 `GrabVideoOutput`（行为不变：FBO 读回、R/B 交换、垂直镜像、限帧）；
- `GlWidget`/`GlWindow`/`Auto` → Windows/Android 均使用 GPU 直绘；Linux 桌面保持 `Grab`（本轮不引入 dmabuf/EGL）；
- `NativeSurface` → 由 `QtMultimediaPlayerPort` 委托给 `NativeSurfacePlayerPort`，不走 `IVideoOutput`。

### 3.2 端口选择（改）

`QtMultimediaPlayerPort`：
- `QtMultimediaPlayerConfig` 增加 `VideoOutputStrategy videoStrategy` 与 `bool gpuVideoOutput`（与环境变量
  `SP_VIDEO_STRATEGY`、`SP_GPU_VIDEO` 的解析放在 `AndroidMain.cpp`，与 v2-gpu 一致）；
- 构造时：`strategy == NativeSurface` ⇒ 内部创建 `NativeSurfacePlayerPort` 并把
  `prepare/start/pause/resume/seek/seekExact/nudgeClock/stop/setMuted/setVolume/status/tick`
  全部委托；`NativeSurface` 初始化失败时回退到 `Grab`（日志 `native-surface fallback`）；
- 其余策略走 `createVideoOutput()`，`videoWidget()` 返回输出的 `widget()`。

### 3.3 Android 解码（迁入）

`NativeSurfacePlayerPort`：
- JNI 创建 `SurfaceView` + `setZOrderOnTop(true)`，加入 Activity decor；
- NDK `AMediaExtractor` 解复用、`AMediaCodec` 硬解 NV12，`releaseOutputBuffer(render=true)` 直送 Surface；
- 自带 A/V 时钟：`localNow` 驱动帧节奏，`hostNow` 按 `startAtHostMonoUs` 定点起播，`nudgeClock` 帧级纠偏；
- 仅 `Q_OS_ANDROID` 编译真实实现，其他平台保留空实现（避免桌面链接失败）。

### 3.4 构建集成（`player/CMakeLists.txt`）

在 `if(SP_WITH_QT_MULTIMEDIA_PLAYER)` 内：

```cmake
target_sources(sp_qtmultimedia_player PRIVATE
    src/VideoOutput.cpp
    src/GlVideoWidget.cpp
    src/GlWindowVideoOutput.cpp
    src/NativeSurfacePlayerPort.cpp
    include/syncplayer/player/IVideoOutput.h
    include/syncplayer/player/GlVideoWidget.h
    include/syncplayer/player/GlWindowVideoOutput.h
    include/syncplayer/player/NativeSurfacePlayerPort.h)
```

`if(ANDROID)`：
- `find_package(Qt5 REQUIRED COMPONENTS AndroidExtras)`
- `target_link_libraries(sp_qtmultimedia_player PUBLIC mediandk android log EGL GLESv2 Qt5::AndroidExtras)`
- `sp_android_player` 继续使用 `android/AndroidMain.cpp`，同步迁入策略解析与 `selftest-native` 分支。

## 4. 迁移清单（源 → 目标）

| v2-gpu 文件 | 本仓库目标 | 处理 |
|---|---|---|
| `player/include/syncplayer/player/IVideoOutput.h` | 同名 | 原样，去掉 v2-gpu 注释头 |
| `player/src/VideoOutput.cpp` | `player/src/` | 原样（含 `GrabVideoOutput`） |
| `player/include/.../GlVideoWidget.h` + `player/src/GlVideoWidget.cpp` | 同名 | 原样 |
| `player/include/.../GlWindowVideoOutput.h` + `player/src/GlWindowVideoOutput.cpp` | 同名 | 原样 |
| `player/include/.../NativeSurfacePlayerPort.h` + `player/src/NativeSurfacePlayerPort.cpp` | 同名 | 原样 |
| `player/src/QtMultimediaPlayerPort.cpp/.h` | 已有 | 合并策略字段 + 输出工厂 + NativeSurface 委托 |
| `player/android/AndroidMain.cpp` | 已有 | 合并策略解析与 selftest-native |
| `player/android/AndroidPlayerWindow.*` | 已有 | 仅合并 v2-gpu 差异（视频控件挂载/透明窗口） |
| `player/CMakeLists.txt` | 已有 | 追加 3.4 源文件与 ANDROID 链接 |

## 5. 验证

### 5.1 回归（必须不变）

1. Windows 构建：`cmake --build build --target sp_server_ui sp_host_ui sp_replica_ui -j 8`
2. `ctest --test-dir build --output-on-failure` 全绿。
3. RK3576：`sh /root/sp-rk3576/scripts/build_rk3576.sh` 成功；抽 720p/4K 各 30 s，
   `dropped=0`、`presentAge ≤45 ms` 与 `RK3576-renderer-record-20261202.md` 一致。
4. 桌面默认策略仍为 `Grab`（`videoStrategy=auto` + 非 Android ⇒ Grab），画面与日志与改动前一致。

### 5.2 Android（荣耀平板）

1. 确认设备：`adb devices` 出现 `AGM3-W09HN`（Android 10 / Helio P65）；未连接则暂停并请用户接入。
2. 构建 APK（Qt5.15 android kit），产物 `sp_android_player.apk`。
3. `adb install -r`；`adb push` 720p/1080p/2K/4K 素材到应用缓存目录。
4. 三种策略各跑一次：
   - `selftest-native`（MediaCodec→Surface）：4 档 ≥29.5 fps、无花屏；
   - `gpuVideoOutput=true videoStrategy=glwidget`：记录 21–27 fps 上限作为对照；
   - `grab`：功能可用即可。
5. 房间联调：作为分播加入 `192.168.1.23:19100`，跑 90 s，记录 `[frame] pts/presentAge/dropped`
   与同帧签名比对（按 `follow-start-phase` 的“计划轴”口径，不依赖平板 OS 时钟）。

### 5.3 记录

新增 `e2e-rk3576/Android-renderer-record-<date>.md`：设备型号、APK 版本、四档 fps/dropped/首帧、
策略对比、联调同步结果与复现命令。

## 6. 风险

- Qt 5.15 AndroidExtras 在部分 Qt 版本被标记弃用：仅 Android 条件编译，桌面不受影响。
- NDK 版本需与 Qt Android kit 一致（`AMediaCodec` 需 API 21+；平板 Android 10 满足）。
- 荣耀平板若未开启 USB 调试/未授权，`adb install` 会失败；此时停在 5.2 第 1 步并请用户操作。
- 迁移只新增文件与合并两个已有文件，回滚粒度清晰（`git revert` 或切回原分支）。

## 7. 扩展计划

### 7.1 Linux 零拷贝纹理直绘：dmabuf → EGLImage → GL YUV 着色器

**目标**：RK3576 上用 GPU 纹理直绘替代“RGA 转 RGBX → QImage → CPU 绘制”，
消除 NV12→RGBX 与 QImage 上传的额外拷贝，为 4K/多窗口/更高帧率预留带宽，
同时保持现有 RGA 路径作为回退。

**现状**：
- 解码：FFmpeg `h264_rkmpp` 输出 `AV_PIX_FMT_DRM_PRIME`（NV12，双/单 plane，含 `AVDRMFrameDescriptor`）。
- 呈现：`rgaFrameToImage()` 用 RGA 缩放并转 RGBX 写入 `QImage`，Qt offscreen 绘制；
  4K 转换 7.2–8.9 ms/帧，30 fps 达标。
- 缺口：RGBX 目标仍是 CPU 可见内存；若直接以 dmabuf 作为 GL 纹理，可省掉 RGA 转换。

**架构**：

```
MPP 硬解 NV12
   │  AVFrame(DRM_PRIME): objects[0].fd + layers[0].planes[0..1] {fd,offset,pitch}
   ▼
EGLImageKHR = eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT)
   │  多 plane 时分别导入（Y / UV），或单 buffer 双 plane 的 NV12 布局
   ▼
glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES|GL_TEXTURE_2D)
   ▼
片元着色器 YUV→RGB（BT.709 / BT.601，按 AVFrame colorspace 选择矩阵与 range）
   ▼
QOpenGLWidget/QOpenGLWindow 合成（或 EGLFS 直接 present）
```

**接口与接入**：
- `IVideoOutput` 新增 `VideoOutputStrategy::DmabufGl`，仅 `Q_OS_LINUX` 编译；
- 新增 `DmabufGlVideoOutput`（实现 `IVideoOutput`），内部持有 EGLDisplay/EGLContext、纹理与着色器；
- `PlayerPlaybackCore`/`SuperPlayerAdapter` 增加“帧直送输出”回调：检测到 `DRM_PRIME` 且输出支持时，
  绕过 `av_hwframe_transfer_data`/RGA，直接把 `AVFrame` 的 fd/pitch/format 交给输出；
- 非 `DRM_PRIME`、EGL 扩展缺失、EGLImage 创建失败时回退现 RGA→QImage 路径，日志 `dmabuf-gl fallback`。

**依赖与约束**：
- `libEGL`、`libGLESv2`，扩展 `EGL_EXT_image_dma_buf_import`（必要时 `EGL_EXT_image_dma_buf_import_modifiers`）；
- EGL context 必须在渲染线程创建；纹理导入与 `glEGLImageTargetTexture2DOES` 同线程；
- 必须处理 plane pitch/offset、色彩空间与 full/limited range，避免偏色/绿边；
- 帧生命周期：GL 使用期间不能 `av_frame_unref`，用引用计数或“呈现完成后释放”回调。

**阶段划分**：
- M1 可行性探针：在现有 RK3576 Xorg/`renderD128` 上验证 EGLImage 导入与 YUV 着色器出画（单文件 720p）；
- M2 管线接入：`DmabufGlVideoOutput` + `DRM_PRIME` 直送，4K/1080p/720p 跑 90 s；
- M3 同步对齐：复用 `presentAge`/`开始播放`/`帧级纠偏` 指标，按计划轴验收 ≤33 ms；
- M4 默认策略与回退：`videoStrategy=auto` 在 Linux 优先 `DmabufGl`，失败回退 RGA。

**验收**：
- 4K 30.0 fps、`dropped` 稳定段不增长、`presentAge ≤45 ms`；
- 每帧 CPU 转换/回读 ≈0 ms（原 RGA 7–9 ms/帧）；
- 与主播同帧签名一致（沿用 `compare_sig.py`）；
- 回退路径可用：移除 `DmabufGl` 后指标与 `RK3576-renderer-record-20261202.md` 一致。

**风险**：
- Mali Bifrost 对多 plane dmabuf 导入/格式修饰符支持不一致；
- Xorg 与 EGLFS 的 context/present 路径不同，需分别验证；
- HDR10（P010）需 10-bit 纹理与 PQ 着色器，不在 M1–M4 范围；
- 与 Qt 合成器的 vsync/交换链耦合可能引入 1 帧延迟，需保留 `nudgeClock` 纠偏。

**M1 验证结果（2026-12-02，RK3576 / Mali-G52，720p）**：
- EGL 1.4，`EGL_EXT_image_dma_buf_import` 与 `_modifiers` 均可用；GLES 3.2。
- `h264_rkmpp` 输出 `AV_PIX_FMT_DRM_PRIME`；HW device 必须用自定义
  `AV_HWDEVICE_TYPE_RKMPP`（用 `AV_HWDEVICE_TYPE_DRM` 会因类型不匹配被拒）。
- descriptor 实测：1 object、NV12、2 planes；Y offset 0 / pitch 1472，
  UV offset 1059840 / pitch 1472（1280×720，pitch≠width）。
- 按 NV12 fourcc 分 plane 导入返回 `EGL_BAD_MATCH`；改用 Y=`DRM_FORMAT_R8`、
  UV=`DRM_FORMAT_GR88` 分别导入到 `GL_TEXTURE_2D` 成功（亦可整幅 NV12 单图 +
  `samplerExternalOES`）。YUV 着色器出画正确：截图亮度 128.25 对 Y 平面预期 128.01。
- 耗时：EGLImage 创建 0.9 ms、建纹 1.0 ms（首帧解码 24 ms 含初始化）。
- 注意：色彩标注为 unspecified/tv，矩阵需可配置；MPP 缓冲会复用，AVFrame 生命周期
  必须覆盖到绘制完成。

**M2 验证结果（2026-12-02，RK3576 / Mali-G52，`SYNC_RENDER_BACKEND=dmabuf`）**：
- 实现：`player/render/EglDmabufRenderer`（沿用 `IVideoRenderer` 抽象）+ `FrameDescriptor::Dmabuf`；
  `VideoFrameBridge` 解析 `AVDRMFrameDescriptor`，解码端 `DRM_PRIME` 直送，跳过
  `av_hwframe_transfer_data` 与 RGA。
- GL 入口统一经 `eglGetProcAddress` 解析：进程同时加载 libGL（Qt/GLX）与 libGLESv2，
  同名符号会串到非当前上下文的实现（表现为 `glCreateShader` 返回 0）。
- EGL 显示用 `eglGetPlatformDisplayEXT(EGL_PLATFORM_X11_KHR, EGL_DEFAULT_DISPLAY)`，不引入 Xlib
  （Xlib 的 `None` 宏会与 `SurfaceType::None` 冲突）。
- 呈现目标为独立原生子窗口（`eglSurface_`：`WA_NativeWindow` + `WA_PaintOnScreen`）。实测无合成器
  （无 `_NET_WM_CM_S0`）时，ARGB 半透明顶层窗口会让子窗口 EGL 内容完全不可见（`glReadPixels` 有画面、
  屏幕全黑）；dmabuf 模式自动退化为不透明窗口后正常出画。离屏/回退时隐藏该原生面，露出窗口绘制的图像。
- 按 `AVFrame` 色彩标注（BT.601/709/2020、limited/full）做 YUV→RGB，并按源宽高比留黑边。
- 90 s 指标（窗口面 1168×584，等比后 1038×584）：

| 素材 | 呈现 fps | presentAge 均值/最大 | dropped | 转换/回读 | 直出尺寸 |
|---|---|---|---|---|---|
| 720p | 29.99 | 18.7 / 39 ms | 0 | 0.00 / 0.00 ms | 1280×720 |
| 1080p | 30.02 | 19.6 / 43 ms | 1（起播） | 0.00 / 0.00 ms | 1920×1080 |
| 4K | 29.97 | 19.6 / 46 ms | 6（起播 3 + 两次轮切换 1/2） | 0.00 / 0.00 ms | 3840×2160 |

- dropped 只在每轮 12 s 素材起播/切换瞬间增加，稳定段不增长；4K 单次 46 ms 出现在轮尾切换瞬间，
  稳态 ≤45 ms。与 RGA 基线“个别轮 3–5、起播追赶”一致。
- 回退：移除 `SYNC_RENDER_BACKEND` 标记后 `渲染后端：offscreen`，720p 转换 3.21 ms、回读 0、
  输出 1020×574，与 `RK3576-renderer-record-20261202.md` 一致。
- `画面签名`：原先在 GPU 直绘分支把 `AVDRMFrameDescriptor` 当像素采样（签名是描述符内存）；
  现改为 mmap dma-buf、按帧色彩参数把 Y/UV 采样点转 RGB 后取 qGray。因参考端签名取自缩放后的
  1020×574 呈现图，与源帧 8×8 采样网格不同，`compare_sig.py` 的逐 nibble 判据暂不适用于 dmabuf；
  M3 已改为取同一呈现面（离屏 8×8 FBO 渲染整幅）后再比对，见下。

**M3 验证结果（2026-12-02，RK3576 / Mali-G52，`SYNC_RENDER_BACKEND=dmabuf`）**：
- 诊断行改为按“画面 pts 每跨 2 s”触发（4 s 无新帧兜底），两台日志采样同一内容帧；
  `analyze_v2.py --compare` 的计划轴偏差（去每轮起播 2 个样本）：

| 素材 | 呈现 fps | presentAge 均值/最大 | dropped | 计划轴偏差 p95 / 稳态最大 |
|---|---|---|---|---|
| 720p | 30.0–30.1 | 12–20 / 39 ms | 0 | 25 / 30 ms（34 ms 仅末尾不完整轮） |
| 1080p | 30.1–30.2 | 15–24 / 42 ms | 0 | 17 / 12 ms（130 ms 仅末尾 2 样本） |
| 4K | 29.7–30.1 | 16–24 / 42 ms | 3（第 4 轮起播 2 s 内） | 21 / 25 ms |

- `dropped` 全部落在每轮起播/切换的 2 s 内，稳定段不增长；`presentAge` 全程 ≤42 ms。
- 同帧签名：`compare_sig.py` 同素材同 pts 5 对全部 `nibble-diff ≤2`（5/5，maxdiff=2）。
  前 5 行（静态彩条 40 nibble）逐 nibble 完全一致；差异只出现在移动彩线所在行，
  来自两端采样相差 0–1 帧的相位，不是渲染色差。
- 签名口径三处修正：
  1. 流未标注色彩空间时按 swscale 默认用 BT.601（原先默认 709，饱和色块偏 1–3 nibble）；
  2. 8×8 签名改为离屏 FBO 渲染整幅后读回——窗口面 `glReadPixels` 在 libmali 交换链上可能读到
     非当前缓冲（实测与屏幕截图不符）；
  3. 亮度用点采样（NEAREST）、色度保持线性，对齐主播端 `QImage::scaled(8,8,FastTransformation)`
     的块中心口径。
- 逐帧开销：签名 FBO 为 8×8，每帧一次绘制+读回，`转换/回读` 仍为 0.00 ms，指标无退化。

**M4 验证结果（2026-12-02，RK3576 / Mali-G52，默认 `auto`）**：
- 默认策略：Linux 下 `allowGpu=true` 且未显式指定后端（或 `SYNC_RENDER_BACKEND=auto/dmabuf`）时，
  `RendererFactory` 直接创建 `EglDmabufRenderer`；`offscreen`/`rga`/`none` 显式退回离屏。
  `SYNC_DISABLE_GPU_RENDER=1`、副屏、已回退状态仍禁用 GPU 直绘。
- 回退：`configure`（EGL 表面/上下文/着色器）或 `present`（EGLImage 导入/绘制/交换）失败时，
  `PlayerWindow` 单向置 `rendererForceOffscreen_`，释放 dmabuf 渲染器并改走离屏+RGA，
  日志记录 `dmabuf-gl fallback：…` 与随后一行 `渲染后端：offscreen`，不再重试 dmabuf。
- 90 s 实测（默认 auto，无后端标记）：

| 素材 | 呈现 fps | presentAge 均值/最大 | dropped | 计划轴偏差 p95 / 稳态最大 |
|---|---|---|---|---|
| 720p | 30.0–30.1 | 15–20 / 37 ms | 0 | 35 ms（第 2–6 轮；第 1 轮为主播起播追赶） |
| 1080p | 30.1 | 17–22 / 40 ms | 0 | 42 / 42 ms（末尾切换单样本 89 ms） |
| 4K | 29.9–30.1 | 16–23 / 46 ms | 4（第 3 轮起播 2 s 内） | 46 / 46 ms（末尾切换单样本 123 ms） |

- 回退实测（`LD_PRELOAD` 让 `eglCreateWindowSurface` 恒失败，720p 60 s）：全程
  `offscreen`，转换 3.1–3.6 ms/帧、回读 0、dropped 0、fps 29.5–30.0、presentAge ≤40 ms，
  与 RGA 基线一致；日志含 `dmabuf-gl fallback`。
- 签名：静态彩条段同素材同 pts 10 对 `nibble-diff ≤2`（4K ≤4）；运动素材受两端 ±1 帧
  相位影响最大 14 nibble。呈现代码与 M3 相同，未回归。
- 首轮 4K 实测主播端第 2 轮自身 `pts` 卡 0、`dropped` 持续增长，计划轴对比失真，已弃用并重跑；
  重跑样本（上表）主播端正常。

### 7.2 Android 平板分播联调（当前阻塞项）

**现象**（2026-12-02，AGM3-W09HN）：adbd 与网络均正常（ping 192.168.1.23 8.8 ms），
客户端入房成功（服务端 `enter-room bind=ok members=2`），随后每 ~3 s 循环：
`Sync replica eos resync playbackId=1` → `resync send failed` → `恢复房间被拒绝` → 以新 sid 重连，直至房间满。

**定位方向**：
1. `QtMultimediaPlayerRuntime` 的 EOS/resync 分支：确认 `resync` 使用的通道与端口（控制口 19100 / 文件口 9700）
   是否与实际监听一致；
2. 服务端对 `Resume` 的拒绝原因（`refresh-reject playing=1`）是否应改为“接受并回 Snapshot”，
   或在客户端侧降级为“等待下一轮 Prepare”；
3. 入房时序：房间处于 Playing 时加入应稳定进入“等待下一轮”，不应触发 resync 失败重连。

**验收**：平板作为分播连续 90 s 不掉线，`[frame]`/`presentAge`/`dropped` 正常，画面签名与主播一致。

> 该阻塞与本次迁入的 `NativeSurfacePlayerPort`/`IVideoOutput` 无关（自测路径已稳定 4K30）；
> 修复属于 Android 客户端会话恢复流程，建议作为独立后续任务。
