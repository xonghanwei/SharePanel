#pragma once

#include <QImage>
#include <QMetaType>

#include <memory>

// 统一画面载体：RGBX8888（4 字节对齐，便于 QWidget 绘制与 OpenGL 纹理上传），pts 单位秒
struct VideoFrame {
    QImage image;
    double pts = 0.0;
    double duration = 0.0;
    // 源分辨率帧（目前只给快照用）：包装 AVFrame 的引用，不拷贝像素。
    // 跟随显示帧一起入队/呈现，保证快照取到的是“已经呈现的那一帧”而不是解码器提前解出的未来帧。
    std::shared_ptr<void> sourceFrame;
    qint64 sourceBytes = 0;  // 源帧占用字节，用于呈现队列的内存预算
    // GPU 直绘数据：NV12 平面的 AVFrame 引用（与 sourceFrame 是同一份引用）。
    // 非空表示该帧由界面线程上传纹理、着色器做 YUV→RGB，此时 image 为空。
    std::shared_ptr<void> yuvFrame;
    // GPU 直绘的色彩参数：有效像素尺寸、亮度范围、转换矩阵（0=BT.601 1=BT.709 2=BT.2020）。
    QSize yuvSize;
    bool yuvFullRange = false;
    int yuvMatrix = 1;

    bool valid() const { return !image.isNull() || yuvFrame != nullptr; }
};

Q_DECLARE_METATYPE(VideoFrame)
