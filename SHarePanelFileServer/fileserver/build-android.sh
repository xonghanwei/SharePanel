#!/usr/bin/env bash
#
# Android 构建脚本：交叉编译 FileServer 为 APK（有界面 / 无界面两套工程）。
#
# 前置条件（本机需已安装）：
#   - Qt 5.15.x for Android（含 android 套件，如 ~/Qt/5.15.2/android）
#   - Android NDK r21+（环境变量 ANDROID_NDK_ROOT 或 ANDROID_NDK）
#   - Android SDK（环境变量 ANDROID_HOME 或 ANDROID_SDK_ROOT）
#   - JDK 11+（环境变量 JAVA_HOME）
#
# 用法：
#   ./build-android.sh                      # 默认 ui 版本 + arm64-v8a
#   ./build-android.sh --variant headless   # 无界面版本
#   ./build-android.sh armeabi-v7a          # 指定 ABI
#   ./build-android.sh --variant ui --abi x86_64 --qt ~/Qt/5.15.2/android
#   ./build-android.sh --variant headless --clean
#
# 产物：../bin/<variant>/FileServer-<abi>-debug.apk，例如 bin/headless/FileServer-arm64-v8a-debug.apk
#
set -euo pipefail

# set -e 下任何一步失败都会中断；打印出错行与退出码，便于定位偶发失败。
trap 'rc=$?; echo "构建失败：第 $LINENO 行，退出码 $rc" >&2' ERR

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PRO_FILE="$SCRIPT_DIR/fileserver.pro"
BIN_DIR="$SCRIPT_DIR/../bin"

ABI="arm64-v8a"
VARIANT="ui"
QT_ROOT=""
CLEAN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --abi) ABI="$2"; shift 2 ;;
        --variant) VARIANT="$2"; shift 2 ;;
        --qt) QT_ROOT="$2"; shift 2 ;;
        --clean) CLEAN=1; shift ;;
        -h|--help)
            sed -n '2,21p' "$0"
            exit 0
            ;;
        arm64-v8a|armeabi-v7a|x86|x86_64) ABI="$1"; shift ;;
        ui|headless) VARIANT="$1"; shift ;;
        *) echo "未知参数: $1" >&2; exit 1 ;;
    esac
done

if [[ "$VARIANT" != "ui" && "$VARIANT" != "headless" ]]; then
    echo "未知版本: $VARIANT（可选 ui / headless）" >&2
    exit 1
fi

# 有界面与无界面是两套独立的 Android 工程目录，各自持有 manifest/res/src。
PACKAGE_SRC="$SCRIPT_DIR/android/$VARIANT"
if [[ ! -f "$PACKAGE_SRC/AndroidManifest.xml" ]]; then
    echo "缺少 Android 工程目录：$PACKAGE_SRC" >&2
    exit 1
fi
# qmake 是 Windows 程序，传 MSYS 风格路径会解析失败，这里转成 D:/... 形式。
PKG_SRC_NATIVE="$(cygpath -m "$PACKAGE_SRC" 2>/dev/null || echo "$PACKAGE_SRC")"

# 构建目录按「版本 + ABI」隔离：切换版本或 ABI 时不会复用上一份目标文件。
BUILD_DIR="$SCRIPT_DIR/../build/android-$VARIANT-$ABI"

# ---- 平台识别 ----
IS_WIN=0
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) IS_WIN=1 ;;
esac
if [[ $IS_WIN -eq 1 ]]; then
    echo "[平台] Windows (MSYS/Git Bash) 模式"
fi

# ---- 检测 Qt for Android ----
if [[ -z "$QT_ROOT" ]]; then
    # Linux / macOS 候选
    QT_CANDS=(
        "$HOME/Qt/5.15.2/android"
        "$HOME/Qt/5.15.0/android"
        "$HOME/Qt/6.6.0/android"
        "$HOME/Qt/6.5.0/android"
        "/opt/Qt/5.15.2/android"
    )
    if [[ $IS_WIN -eq 1 ]]; then
        # Windows Git Bash 候选（C:\Qt\5.15.2\android → /c/Qt/5.15.2/android）
        QT_CANDS+=(
            "/c/Qt/5.15.2/android"
            "/c/Qt/6.6.0/android"
            "/d/Qt/5.15.2/android"
        )
    fi
    for cand in "${QT_CANDS[@]}"; do
        [[ -d "$cand" ]] || continue
        if [[ -x "$cand/bin/qmake" ]] || [[ -x "$cand/bin/qmake.exe" ]]; then
            QT_ROOT="$cand"
            break
        fi
    done
fi

if [[ -z "$QT_ROOT" || (! -x "$QT_ROOT/bin/qmake" && ! -x "$QT_ROOT/bin/qmake.exe") ]]; then
    echo "错误：未找到 Qt for Android。请用 --qt 指定路径，例如：" >&2
    echo "  $0 --qt ~/Qt/5.15.2/android" >&2
    echo "  $0 --qt /c/Qt/5.15.2/android  (Windows Git Bash)" >&2
    exit 1
fi

# qmake / androiddeployqt 在 Windows 上带 .exe 后缀
QMAKE_BIN="$QT_ROOT/bin/qmake"
[[ $IS_WIN -eq 1 && ! -x "$QMAKE_BIN" ]] && QMAKE_BIN="$QMAKE_BIN.exe"
ANDROID_DEPLOY_QT="$QT_ROOT/bin/androiddeployqt"
[[ $IS_WIN -eq 1 && ! -x "$ANDROID_DEPLOY_QT" ]] && ANDROID_DEPLOY_QT="$ANDROID_DEPLOY_QT.exe"

if [[ ! -x "$ANDROID_DEPLOY_QT" ]]; then
    echo "错误：未找到 androiddeployqt（$ANDROID_DEPLOY_QT）" >&2
    exit 1
fi

# ---- 检测 NDK ----
# NDK 的 toolchains/llvm/prebuilt 目录名因宿主机而异：
#   Linux:   linux-x86_64
#   Windows: windows-x86_64
#   macOS:   darwin-x86_64 / darwin-arm64
PREBUILT_HOST="linux-x86_64"
case "$(uname -s)" in
    Darwin)
        if [[ "$(uname -m)" == "arm64" ]]; then
            PREBUILT_HOST="darwin-arm64"
        else
            PREBUILT_HOST="darwin-x86_64"
        fi
        ;;
    MINGW*|MSYS*|CYGWIN*)
        PREBUILT_HOST="windows-x86_64"
        ;;
esac

NDK_ROOT="${ANDROID_NDK_ROOT:-${ANDROID_NDK:-}}"
if [[ -z "$NDK_ROOT" ]]; then

    # NDK 通常在 SDK 根目录下的 ndk/ 子目录（如 SDK/ndk/25.2.9519653）
    NDK_CANDS=(
        "$HOME/Android/Sdk/ndk"
        "$HOME/Android/android-ndk"
        "$HOME/Android/android-ndk-r"
        "/opt/android-ndk"
        "/opt/android-ndk-r"
        "${SDK_ROOT:-}/ndk"
    )
    if [[ $IS_WIN -eq 1 ]]; then
        NDK_CANDS+=("${LOCALAPPDATA:-}/Android/Sdk/ndk")
        NDK_CANDS+=("/c/Users/${USERNAME:-}/AppData/Local/Android/Sdk/ndk")
    fi

    for base in "${NDK_CANDS[@]}"; do
        [[ -d "$base" ]] || continue
        for d in "$base"/*; do
            [[ -d "$d" ]] || continue
            if [[ -x "$d/toolchains/llvm/prebuilt/$PREBUILT_HOST/bin/clang" ]] || \
               [[ -x "$d/toolchains/llvm/prebuilt/$PREBUILT_HOST/bin/clang.exe" ]]; then
                NDK_ROOT="$d"
                break 2
            fi
        done
    done
fi

if [[ -z "$NDK_ROOT" ]]; then
    echo "错误：未找到 Android NDK。请设置环境变量 ANDROID_NDK_ROOT。" >&2
    exit 1
fi

# ---- 检测 SDK ----
SDK_ROOT="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
if [[ -z "$SDK_ROOT" ]]; then
    SDK_CANDS=(
        "$HOME/Android/Sdk"
        "/opt/android-sdk"
    )
    if [[ $IS_WIN -eq 1 ]]; then
        SDK_CANDS+=(
            "${LOCALAPPDATA:-}/Android/Sdk"
            "/c/Users/${USERNAME:-}/AppData/Local/Android/Sdk"
        )
    fi
    for cand in "${SDK_CANDS[@]}"; do
        [[ -d "$cand" ]] || continue
        SDK_ROOT="$cand"
        break
    done
fi

if [[ -z "$SDK_ROOT" ]]; then
    echo "警告：未检测到 Android SDK。设置环境变量 ANDROID_HOME。" >&2
fi

# ---- 检测 JDK ----
# 注意：Windows 系统环境变量 JAVA_HOME 可能已经被 winget/Android Studio 设成了
# 最新 JDK（我们这里是 25），但 Qt 5.15.2 的 androiddeployqt 需要 JDK 11。
# 所以先 unset 让检测逻辑重新选正确版本，除非用户显式通过 $JAVA_HOME=xxx 传进来。
if [[ -n "${JAVA_HOME:-}" ]]; then
    firstline=$("$JAVA_HOME/bin/java" -version 2>&1 | head -1)
    if [[ "$firstline" == *"version \"11"* || "$firstline" == *"version 11"* ]]; then
        : # 已是 JDK 11，复用
    else
        echo "忽略已有 JAVA_HOME=$JAVA_HOME（非 JDK 11），重新检测"
        unset JAVA_HOME
    fi
fi

if [[ -z "${JAVA_HOME:-}" ]]; then
    JDK_CANDS=(
        "/usr/lib/jvm/java-11-openjdk-amd64"
        "/usr/lib/jvm/java-17-openjdk-amd64"
    )
    if [[ $IS_WIN -eq 1 ]]; then
        # Windows: 优先 Temurin JDK 11 (Qt 5.15.2 兼容)，回退 Android Studio 自带 JDK
        # 注意：glob 需要 unquoted 展开才能匹配目录
        for g in "/c/Program Files/Eclipse Adoptium/jdk-11"*"-hotspot"; do
            [[ -d "$g" ]] && JDK_CANDS+=("$g")
        done
        JDK_CANDS+=("/c/Program Files/Android/Android Studio/jbr")
        # 再加上系统 PATH 里自带的 (通常是较新的 JDK，作为最后回退)
        if command -v javac >/dev/null 2>&1; then
            JDK_FROM_PATH="$(dirname "$(command -v javac)")"
            JDK_CANDS+=("$(dirname "$JDK_FROM_PATH")")
        fi
    fi
    for cand in "${JDK_CANDS[@]}"; do
        [[ -d "$cand" ]] || continue
        if [[ -x "$cand/bin/javac" ]] || [[ -x "$cand/bin/javac.exe" ]]; then
            export JAVA_HOME="$cand"
            break
        fi
    done
fi

if [[ -z "${JAVA_HOME:-}" || ! -x "$JAVA_HOME/bin/javac" ]]; then
    echo "警告：未检测到 JDK。设置环境变量 JAVA_HOME（需要 JDK 11+）。" >&2
fi

export ANDROID_NDK_ROOT="$NDK_ROOT"
if [[ -n "${SDK_ROOT:-}" ]]; then
    export ANDROID_HOME="$SDK_ROOT"
    export ANDROID_SDK_ROOT="$SDK_ROOT"
fi

echo "================ 环境 ================"
echo "Qt:      $QT_ROOT"
echo "NDK:     $NDK_ROOT"
echo "SDK:     ${SDK_ROOT:-(未设置)}"
echo "Java:    ${JAVA_HOME:-(未设置)}"
echo "ABI:     $ABI"
echo "======================================"

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

if [[ $CLEAN -eq 1 ]]; then
    echo "清理旧构建产物..."
    make distclean >/dev/null 2>&1 || true
    rm -rf "$BUILD_DIR/android-build"
fi

echo "运行 qmake（mkspec=android-clang, ABI=$ABI, variant=$VARIANT）..."
"$QMAKE_BIN" -spec android-clang \
    "ANDROID_ABIS=$ABI" \
    "ABI_TAG=$ABI" \
    "VARIANT_TAG=$VARIANT" \
    "ANDROID_PACKAGE_SOURCE_DIR=$PKG_SRC_NATIVE" \
    "ANDROID_NDK_ROOT=$NDK_ROOT" \
    "ANDROID_SDK_ROOT=${SDK_ROOT:-}" \
    "$PRO_FILE"

echo "编译..."
JOBS="$(nproc 2>/dev/null || echo 2)"
make -j"$JOBS"

# androiddeployqt 生成的部署设置文件名基于 TARGET
SETTINGS="android-FileServer-deployment-settings.json"
if [[ ! -f "$SETTINGS" ]]; then
    echo "错误：未找到 $SETTINGS，构建可能失败。" >&2
    exit 1
fi

# ---- strip 兼容入口 ----
# NDK r23 起只提供 llvm-strip，而 Qt 5.15.2 配套的 AGP 3.6 仍按 <triple>-strip
# 去 NDK bin 目录里找。缺这个文件时 stripDebugDebugSymbols 失败；若改为禁用该
# task，APK 里将不含任何 .so（能装上但 native 层根本没起来）。
ensure_strip_shims() {
    local bin_dir="$NDK_ROOT/toolchains/llvm/prebuilt/$PREBUILT_HOST/bin"
    local src="$bin_dir/llvm-strip"
    [[ -x "$src" ]] || src="$bin_dir/llvm-strip.exe"
    [[ -x "$src" ]] || return 0

    local suffix=""
    [[ $IS_WIN -eq 1 ]] && suffix=".exe"

    local triple
    for triple in aarch64-linux-android armv7a-linux-androideabi \
                  i686-linux-android x86_64-linux-android; do
        # 已存在就跳过：MSYS 下 -x 对个别 .exe 可能为假，重复 cp 会因权限报错并中断构建。
        [[ -e "$bin_dir/$triple-strip$suffix" ]] && continue
        cp "$src" "$bin_dir/$triple-strip$suffix" 2>/dev/null || {
            echo "  警告：无法创建 strip 兼容入口 $triple-strip$suffix（可忽略）" >&2
        }
        echo "  创建 strip 兼容入口：$triple-strip$suffix"
    done
}
ensure_strip_shims

echo "打包 APK（androiddeployqt + gradle）..."
# androiddeployqt 会先在输出目录校验应用 .so 是否就位，必须先拷进 libs/<abi>/。
mkdir -p "$BUILD_DIR/android-build/libs/$ABI"
cp "$BUILD_DIR/libFileServer_${ABI}.so" "$BUILD_DIR/android-build/libs/$ABI/"

# androiddeployqt 负责复制 Qt 依赖与 assets，并调用 gradle 生成 APK；
# 失败必须暴露出来，否则会得到"没有 native 库"的半成品 APK。
"$ANDROID_DEPLOY_QT" \
    --input "$SETTINGS" \
    --output "$BUILD_DIR/android-build" \
    --android-platform android-30 \
    --jdk "${JAVA_HOME:-}"

# 用 -print -quit 取第一个 APK：find | head 会触发 SIGPIPE，pipefail 下会误判失败。
APK="$(find "$BUILD_DIR/android-build/build/outputs/apk" -name "*.apk" -type f \
        -print -quit 2>/dev/null || true)"
echo
if [[ -n "$APK" ]]; then
    mkdir -p "$BIN_DIR/$VARIANT"
    cp "$APK" "$BIN_DIR/$VARIANT/FileServer-${ABI}-debug.apk"
    echo "构建完成：$APK"
    echo "（已复制到 $BIN_DIR/$VARIANT/FileServer-${ABI}-debug.apk）"
else
    echo "未找到 APK，请检查上方 androiddeployqt/gradle 输出。" >&2
    exit 1
fi

exit 0
