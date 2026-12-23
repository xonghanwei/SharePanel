#!/usr/bin/env bash
#
# Linux 构建脚本：用本机 Qt 5.15（core + network）编译 FileServer。
# 产物输出到 ../bin/FileServer（无 .exe 后缀）。
#
# 用法：
#   ./build-linux.sh                 # 自动检测 qmake（$PATH 或 ~/Qt）
#   ./build-linux.sh /path/to/qt     # 指定 Qt 安装根目录（含 bin/qmake）
#   ./build-linux.sh --clean         # 清理后构建
#   QMAKE=/path/to/qmake ./build-linux.sh
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PRO_FILE="$SCRIPT_DIR/fileserver.pro"
BUILD_DIR="$SCRIPT_DIR/../build/linux"
BIN_DIR="$SCRIPT_DIR/../bin"

CLEAN=0
QT_ROOT=""

for arg in "$@"; do
    case "$arg" in
        --clean) CLEAN=1 ;;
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

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

if [[ $CLEAN -eq 1 ]]; then
    echo "清理旧构建产物..."
    make distclean >/dev/null 2>&1 || true
    rm -f "$BIN_DIR/FileServer"
fi

echo "运行 qmake..."
"$QMAKE_BIN" "$PRO_FILE"

echo "编译（$(nproc) 线程）..."
make -j"$(nproc)"

echo
echo "构建完成：$BIN_DIR/FileServer"
ls -l "$BIN_DIR/FileServer" 2>/dev/null || true
