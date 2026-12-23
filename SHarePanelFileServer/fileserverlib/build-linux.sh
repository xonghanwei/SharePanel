#!/usr/bin/env bash
#
# Linux 构建脚本：把 FileServerLib 编译成共享库 libFileServerLib.so，
# 并可选编译示例宿主 FileServerLibDemo。产物统一输出到 ../bin。
#
# 用法：
#   ./build-linux.sh                 # 自动检测 qmake（$PATH 或 ~/Qt）
#   ./build-linux.sh /path/to/qt     # 指定 Qt 安装根目录（含 bin/qmake）
#   ./build-linux.sh --clean         # 清理后重新构建
#   ./build-linux.sh --no-demo       # 只构建共享库
#   QMAKE=/path/to/qmake ./build-linux.sh
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
LIB_PRO="$SCRIPT_DIR/fileserverlib.pro"
DEMO_PRO="$SCRIPT_DIR/example/example.pro"
LIB_BUILD="$SCRIPT_DIR/../build/library-linux"
DEMO_BUILD="$SCRIPT_DIR/../build/demo-linux"
BIN_DIR="$SCRIPT_DIR/../bin"

CLEAN=0
BUILD_DEMO=1
QT_ROOT=""

for arg in "$@"; do
    case "$arg" in
        --clean) CLEAN=1 ;;
        --no-demo) BUILD_DEMO=0 ;;
        -h|--help)
            sed -n '2,12p' "$0"
            exit 0
            ;;
        *) QT_ROOT="$arg" ;;
    esac
done

find_qmake() {
    if [[ -n "${QMAKE:-}" ]]; then
        echo "$QMAKE"
        return 0
    fi
    if [[ -n "$QT_ROOT" && -x "$QT_ROOT/bin/qmake" ]]; then
        echo "$QT_ROOT/bin/qmake"
        return 0
    fi
    if command -v qmake >/dev/null 2>&1; then
        command -v qmake
        return 0
    fi
    # 常见 Qt 安装路径
    for cand in \
        "$HOME/Qt/5.15.2/gcc_64/bin/qmake" \
        "$HOME/Qt/5.15.0/gcc_64/bin/qmake" \
        "/opt/Qt/5.15.2/gcc_64/bin/qmake" \
        "/usr/lib/qt5/bin/qmake"; do
        if [[ -x "$cand" ]]; then
            echo "$cand"
            return 0
        fi
    done
    return 1
}

QMAKE_BIN="$(find_qmake || true)"
if [[ -z "$QMAKE_BIN" ]]; then
    echo "错误：未找到 qmake。请通过以下任一方式指定：" >&2
    echo "  QMAKE=/path/to/qmake $0" >&2
    echo "  $0 /path/to/Qt" >&2
    exit 1
fi

echo "使用 qmake: $QMAKE_BIN"
"$QMAKE_BIN" -v

JOBS="$(nproc 2>/dev/null || echo 4)"
mkdir -p "$LIB_BUILD" "$BIN_DIR"

echo "构建共享库..."
cd "$LIB_BUILD"
if [[ $CLEAN -eq 1 ]]; then
    make distclean >/dev/null 2>&1 || true
    rm -f "$BIN_DIR"/libFileServerLib.so*
fi
"$QMAKE_BIN" "$LIB_PRO"
make -j"$JOBS"

if [[ $BUILD_DEMO -eq 1 ]]; then
    echo "构建示例宿主..."
    mkdir -p "$DEMO_BUILD"
    cd "$DEMO_BUILD"
    if [[ $CLEAN -eq 1 ]]; then
        make distclean >/dev/null 2>&1 || true
        rm -f "$BIN_DIR/FileServerLibDemo"
    fi
    "$QMAKE_BIN" "$DEMO_PRO"
    make -j"$JOBS"
fi

echo
echo "构建完成，产物位于 $BIN_DIR："
ls -l "$BIN_DIR"/libFileServerLib.so* 2>/dev/null || true
if [[ $BUILD_DEMO -eq 1 ]]; then
    ls -l "$BIN_DIR/FileServerLibDemo" 2>/dev/null || true
    echo
    echo "运行示例：$BIN_DIR/FileServerLibDemo /tmp/share 30 9600 9601"
fi
