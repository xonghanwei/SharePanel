#!/usr/bin/env bash
#
# Android 构建依赖安装脚本（零 apt 依赖）。
# 直接用 curl 下载 tarball / zip，用 python3 解压（python3 是 Ubuntu 24.04 预装的）。
#
# 安装清单：
#   JDK 11 (Eclipse Temurin)
#   Android cmdline-tools + platform 30 + build-tools 30.0.3 + NDK r25.2
#
set -u
LOG=/tmp/android-install.log
: > "$LOG"
log()  { echo "[$(date +%H:%M:%S)] $*" | tee -a "$LOG"; }
die()  { log "FATAL: $*"; exit 1; }

SDK_ROOT="${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}"
NDK_VERSION="${NDK_VERSION:-25.2.9519653}"
PLATFORM="${ANDROID_PLATFORM:-android-30}"
BUILD_TOOLS="${ANDROID_BUILD_TOOLS:-30.0.3}"

have()  { command -v "$1" >/dev/null 2>&1; }
download() { local url="$1" out="$2";
    log "下载 $url → $out"
    curl -fL --retry 3 -o "$out" "$url" >> "$LOG" 2>&1 || die "下载失败: $url"
}
# python3 解压 zip（绕开系统 unzip）
unzip_py() { python3 -c "
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as z:
    z.extractall(sys.argv[2])
" "$1" "$2"; }

mkdir -p "$HOME/.local" "$SDK_ROOT" /tmp/android-build

# ========== 1. JDK 11 (Temurin) ==========
log "=== Phase 1: JDK 11 (Eclipse Temurin) ==="
JDK_DIR="$HOME/.local/jdk-11"
if [ ! -x "$JDK_DIR/bin/java" ]; then
    JDK_TGZ="/tmp/android-build/temurin11.tar.gz"
    download "https://github.com/adoptium/temurin11-binaries/releases/download/jdk-11.0.25%2B9/OpenJDK11U-jdk_x64_linux_hotspot_11.0.25_9.tar.gz" "$JDK_TGZ"
    log "解压 JDK"
    tar -xzf "$JDK_TGZ" -C /tmp/android-build/ >> "$LOG" 2>&1
    mkdir -p "$JDK_DIR"
    # 解压后顶层目录名类似 jdk-11.0.25+9
    SRC=$(ls -d /tmp/android-build/jdk-11*/)
    cp -a "$SRC"* "$JDK_DIR/"
    rm -rf /tmp/android-build/jdk-11*
fi
JAVA_HOME="$JDK_DIR"
log "JAVA_HOME=$JAVA_HOME ($($JAVA_HOME/bin/java -version 2>&1 | head -1))"

# ========== 2. Android cmdline-tools ==========
log "=== Phase 2: Android cmdline-tools ==="
CMDLINE_ZIP="/tmp/android-build/cmdline-tools.zip"
download "https://dl.google.com/android/repository/commandlinetools-linux-11076708_latest.zip" "$CMDLINE_ZIP"
rm -rf "$SDK_ROOT/cmdline-tools/latest"
unzip_py "$CMDLINE_ZIP" /tmp/android-build/
mkdir -p "$SDK_ROOT/cmdline-tools"
mv /tmp/android-build/cmdline-tools "$SDK_ROOT/cmdline-tools/latest"
SDKMANAGER="$SDK_ROOT/cmdline-tools/latest/bin/sdkmanager"
log "sdkmanager: $SDKMANAGER"
[ -x "$SDKMANAGER" ] || die "sdkmanager 不可执行"

# ========== 3. sdkmanager ==========
log "=== Phase 3: sdkmanager 接受 license + 安装 SDK/NDK ==="
export JAVA_HOME
export ANDROID_SDK_ROOT="$SDK_ROOT"
export ANDROID_HOME="$SDK_ROOT"
# sdkmanager 第一次运行时要接受全部 license
yes | "$SDKMANAGER" --licenses >> "$LOG" 2>&1 || log "license 可能已接受"
yes | "$SDKMANAGER" \
    "platforms;$PLATFORM" \
    "build-tools;$BUILD_TOOLS" \
    "platform-tools" \
    "ndk;$NDK_VERSION" \
    >> "$LOG" 2>&1 \
    || die "sdkmanager 安装失败，详见 $LOG"

ANDROID_NDK_ROOT="$SDK_ROOT/ndk/$NDK_VERSION"
[ -d "$ANDROID_NDK_ROOT" ] || die "NDK 未生成：$ANDROID_NDK_ROOT"
log "ANDROID_NDK_ROOT=$ANDROID_NDK_ROOT"

# ========== 4. 写 ~/.bashrc ==========
log "=== Phase 4: 写入 ~/.bashrc ==="
# 先去重，避免脚本多次运行时重复追加
sed -i '/# Android Build (Qt FileServer)/,/# END Android Build/d' "$HOME/.bashrc" 2>/dev/null || true
cat >> "$HOME/.bashrc" <<EOF

# Android Build (Qt FileServer)
export JAVA_HOME="$JAVA_HOME"
export ANDROID_SDK_ROOT="$SDK_ROOT"
export ANDROID_HOME="$SDK_ROOT"
export ANDROID_NDK_ROOT="$ANDROID_NDK_ROOT"
export PATH="\$JAVA_HOME/bin:\$ANDROID_SDK_ROOT/cmdline-tools/latest/bin:\$ANDROID_SDK_ROOT/platform-tools:\$PATH"
# END Android Build
EOF
log "已写入 ~/.bashrc"

# ========== 5. 验证 ==========
log "=== Phase 5: 验证 ==="
export JAVA_HOME ANDROID_SDK_ROOT ANDROID_HOME ANDROID_NDK_ROOT
export PATH="$JAVA_HOME/bin:$ANDROID_SDK_ROOT/cmdline-tools/latest/bin:$ANDROID_SDK_ROOT/platform-tools:$PATH"

log "java -version → $(java -version 2>&1 | head -1)"
log "javac -version → $(javac -version 2>&1)"
log "sdkmanager --version → $("$SDKMANAGER" --version 2>&1 | head -1)"
log "ls platform → $(ls "$SDK_ROOT/platforms/" | tr '\n' ' ')"
log "ls build-tools → $(ls "$SDK_ROOT/build-tools/" | tr '\n' ' ')"
log "ls ndk → $(ls "$SDK_ROOT/ndk/" | tr '\n' ' ')"
log "ls ndk clang → $(ls "$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin/clang" 2>&1)"

log ""
log "=========================================="
log "Android 基础依赖安装完成！"
log "=========================================="
log "下一步：安装 Qt 5.15.x for Android kit"
log "  下载 Qt Online Installer（开源版）："
log "  https://download.qt.io/archive/qt/5.15/5.15.2/"
log "  Linux 下运行：./qt-unified-linux-x64-online.run"
log "  安装时勾选：Android arm64-v8a、Android armeabi-v7a"
log "  安装后 ~/Qt/5.15.2/android/bin/qmake 和 androiddeployqt 必须存在"
log "=========================================="
