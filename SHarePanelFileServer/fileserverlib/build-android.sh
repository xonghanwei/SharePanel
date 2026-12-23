#!/usr/bin/env bash
#
# Android 构建脚本：把 FileServerLib 交叉编译成共享库（纯 C++，无 JNI/Java 封装）。
#
# 前置条件（本机需已安装）：
#   - Qt 5.15.x for Android（含 android 套件，如 C:/Qt/5.15.2/android）
#   - Android NDK r21+（环境变量 ANDROID_NDK_ROOT 或 ANDROID_NDK）
#
# 用法：
#   ./build-android.sh                        # 默认构建四种 ABI
#   ./build-android.sh --abi arm64-v8a        # 只构建一个 ABI
#   ./build-android.sh --abis "arm64-v8a x86_64"
#   ./build-android.sh --qt /c/Qt/5.15.2/android
#   ./build-android.sh --clean                # 清理后重建
#
set -euo pipefail

# set -e 下任何一步失败都会中断；打印出错行与退出码，便于定位偶发失败。
trap 'rc=$?; echo "构建失败：第 $LINENO 行，退出码 $rc" >&2' ERR

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PRO_FILE="$SCRIPT_DIR/fileserverlib.pro"
BUILD_ROOT="$SCRIPT_DIR/../build/library-android"
BIN_ROOT="$SCRIPT_DIR/../bin/android"

ALL_ABIS="arm64-v8a armeabi-v7a x86 x86_64"
ABIS="$ALL_ABIS"
QT_ROOT=""
CLEAN=0

while [[ $# -gt 0 ]]; do
    case "$1" in
        --abi|--abis) ABIS="$2"; shift 2 ;;
        --qt) QT_ROOT="$2"; shift 2 ;;
        --clean) CLEAN=1; shift ;;
        -h|--help)
            sed -n '2,14p' "$0"
            exit 0
            ;;
        arm64-v8a|armeabi-v7a|x86|x86_64) ABIS="$1"; shift ;;
        *) echo "未知参数: $1" >&2; exit 1 ;;
    esac
done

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
    QT_CANDS=(
        "$HOME/Qt/5.15.2/android"
        "$HOME/Qt/5.15.0/android"
        "/opt/Qt/5.15.2/android"
    )
    if [[ $IS_WIN -eq 1 ]]; then
        QT_CANDS+=(
            "/c/Qt/5.15.2/android"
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

QMAKE_BIN="$QT_ROOT/bin/qmake"
[[ $IS_WIN -eq 1 && ! -x "$QMAKE_BIN" ]] && QMAKE_BIN="$QMAKE_BIN.exe"

# ---- 检测 NDK ----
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
    NDK_CANDS=(
        "$HOME/Android/Sdk/ndk"
        "$HOME/Android/android-ndk"
        "/opt/android-ndk"
    )
    if [[ $IS_WIN -eq 1 ]]; then
        NDK_CANDS+=(
            "${LOCALAPPDATA:-}/Android/Sdk/ndk"
            "/c/Users/${USERNAME:-}/AppData/Local/Android/Sdk/ndk"
        )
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

export ANDROID_NDK_ROOT="$NDK_ROOT"

echo "================ 环境 ================"
echo "Qt:      $QT_ROOT"
echo "NDK:     $NDK_ROOT"
echo "ABI:     $ABIS"
echo "======================================"

JOBS="$(nproc 2>/dev/null || echo 2)"
mkdir -p "$BUILD_ROOT" "$BIN_ROOT"

FAILED=""
for ABI in $ABIS; do
    echo
    echo "---- 构建 $ABI ----"
    BUILD_DIR="$BUILD_ROOT/$ABI"
    mkdir -p "$BUILD_DIR"
    cd "$BUILD_DIR"

    if [[ $CLEAN -eq 1 ]]; then
        make distclean >/dev/null 2>&1 || true
        rm -rf "$BIN_ROOT/$ABI"
    fi

    "$QMAKE_BIN" -spec android-clang \
        "ANDROID_ABIS=$ABI" \
        "ANDROID_NDK_ROOT=$NDK_ROOT" \
        "$PRO_FILE"

    if ! make -j"$JOBS"; then
        echo "错误：$ABI 编译失败" >&2
        FAILED="$FAILED $ABI"
        continue
    fi

    SO="$(find "$BIN_ROOT/$ABI" -maxdepth 1 -name 'libFileServerLib*.so' -print -quit 2>/dev/null || true)"
    if [[ -z "$SO" ]]; then
        echo "错误：$ABI 未找到产物 libFileServerLib*.so" >&2
        FAILED="$FAILED $ABI"
        continue
    fi
    ls -lh "$SO"
done

echo
if [[ -n "$FAILED" ]]; then
    echo "以下 ABI 构建失败:$FAILED" >&2
    exit 1
fi

echo "构建完成，产物位于 $BIN_ROOT/<abi>/："
find "$BIN_ROOT" -name 'libFileServerLib*.so' -type f | sort
