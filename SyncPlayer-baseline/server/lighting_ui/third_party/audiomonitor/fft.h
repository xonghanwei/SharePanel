// fft.h —— 迭代式原地 Cooley-Tukey 基-2 FFT
//
// 迭代原地版 vs 递归版：
//   递归版每帧要开新数组、函数调用开销大，实时电平表每个音频帧都要跑一次 FFT。
//   这里预计算位反转表和旋转因子表，之后每帧零分配。
//
// 用法：
//   FFT fft(1024);                       // 帧长必须是 2 的幂
//   fft.forward(re, im);                 // 原地变换，re/im 长度 = 帧长
//   fft.forwardMagnitude(input, mag);     // 直接得到幅度谱（长度 = N/2+1）

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

class FFT {
public:
    // n 必须是 2 的正整数次幂
    explicit FFT(std::size_t n) : n_(n) {
        if (n == 0 || (n & (n - 1)) != 0) {
            throw std::invalid_argument("FFT: size must be a power of two");
        }

        // 预计算位反转表：rev[i] 是 i 的二进制位反转结果。
        // 迭代 FFT 要求输入按位反转顺序排列，先把这层索引算好，之后每帧直接查表。
        rev_.resize(n_);
        std::size_t bits = 0;
        while ((std::size_t(1) << bits) < n_) ++bits;
        for (std::size_t i = 0; i < n_; ++i) {
            std::size_t r = 0;
            for (std::size_t b = 0; b < bits; ++b) {
                if (i & (std::size_t(1) << b)) r |= std::size_t(1) << (bits - 1 - b);
            }
            rev_[i] = r;
        }

        // 预计算旋转因子 W_N^k = e^{-j2πk/N}，用 cos/sin 一次算好存起来。
        cosTable_.resize(n_ / 2);
        sinTable_.resize(n_ / 2);
        for (std::size_t k = 0; k < n_ / 2; ++k) {
            const double angle = -2.0 * M_PI * double(k) / double(n_);
            cosTable_[k] = std::cos(angle);
            sinTable_[k] = std::sin(angle);
        }
    }

    std::size_t size() const { return n_; }

    // 原地 FFT。re/im 为实部/虚部，长度必须等于 size()。
    // 输入是实信号时，调用前把 im 全部填 0 即可。
    void forward(std::vector<double>& re, std::vector<double>& im) const {
        if (re.size() != n_ || im.size() != n_) {
            throw std::invalid_argument("FFT::forward: buffer size mismatch");
        }

        // 1) 位反转重排
        for (std::size_t i = 0; i < n_; ++i) {
            std::size_t j = rev_[i];
            if (i < j) {
                std::swap(re[i], re[j]);
                std::swap(im[i], im[j]);
            }
        }

        // 2) 蝶形运算，逐级合并：len = 2, 4, 8, ... n_
        for (std::size_t len = 2; len <= n_; len <<= 1) {
            const std::size_t half = len >> 1;
            const std::size_t step = n_ / len;  // 旋转因子表步长
            for (std::size_t i = 0; i < n_; i += len) {
                for (std::size_t k = 0; k < half; ++k) {
                    const double wr = cosTable_[k * step];
                    const double wi = sinTable_[k * step];
                    const std::size_t a = i + k;
                    const std::size_t b = a + half;
                    // 复数乘法：(re[b]+j*im[b]) * (wr + j*wi)
                    const double tr = re[b] * wr - im[b] * wi;
                    const double ti = re[b] * wi + im[b] * wr;
                    re[b] = re[a] - tr;
                    im[b] = im[a] - ti;
                    re[a] += tr;
                    im[a] += ti;
                }
            }
        }
    }

    // 便捷函数：对实信号做 FFT 并输出幅度谱，长度 = N/2+1。
    // 实信号的频谱共轭对称，只看前一半就够，正好对应 0 ~ 采样率/2 的频率。
    void forwardMagnitude(const std::vector<double>& input,
                          std::vector<double>& mag) const {
        if (input.size() != n_) {
            throw std::invalid_argument("FFT::forwardMagnitude: input size mismatch");
        }
        std::vector<double> re(input);
        std::vector<double> im(n_, 0.0);
        forward(re, im);

        const std::size_t half = n_ / 2 + 1;
        mag.resize(half);
        for (std::size_t k = 0; k < half; ++k) {
            mag[k] = std::sqrt(re[k] * re[k] + im[k] * im[k]);
        }
    }

private:
    std::size_t n_;
    std::vector<std::size_t> rev_;
    std::vector<double> cosTable_;  // W_N^k 的实部
    std::vector<double> sinTable_;  // W_N^k 的虚部
};

// 汉宁窗：w(n) = 0.5 - 0.5*cos(2πn/(N-1))
//
// 为什么必须加窗：音频被切成有限长的一帧，相当于乘了一个矩形窗，
// 矩形窗的频谱旁瓣很高，会让本来干净的正弦在频域"漏水"到邻近频点，
// 低频段尤其明显，表现为柱子乱跳。汉宁窗旁瓣衰减快，能把泄漏压下去。
inline std::vector<double> hannWindow(std::size_t n) {
    std::vector<double> w(n);
    if (n == 1) { w[0] = 1.0; return w; }
    for (std::size_t i = 0; i < n; ++i) {
        w[i] = 0.5 - 0.5 * std::cos(2.0 * M_PI * double(i) / double(n - 1));
    }
    return w;
}
