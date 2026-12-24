// levelmeter.h —— 频谱电平表核心分析器（纯算法，无 Qt 依赖）
//
// 把一段 PCM 样本变成"每根柱子多高、什么颜色"以及"左右声道总电平"。
//
// 完整链路：
//   PCM 帧 --> 加窗 --> FFT --> 幅度谱 --> 对数频带合并 --> 转 dB
//         --> 归一化到 0..1 --> 非对称包络平滑 --> 峰值保持
//
// 设计原则：
//   - 和 UI 解耦：只产出 BandBar[] + ChannelLevel 数据，不管怎么画
//   - 零堆分配：FFT 位反转表/旋转因子/窗函数/频带边界全部构造时算好
//   - 参数全可调：fftSize / bandCount / attack / release / peakDecay / dbFloor

#pragma once

#include "fft.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <vector>

// 一根频谱柱的显示状态
struct BandBar {
    double level = 0.0;       // 当前电平 0..1（已平滑）
    double peak  = 0.0;       // 峰值保持线 0..1
    double freqLo = 0.0;      // 该频带下边界（Hz）
    double freqHi = 0.0;      // 该频带上边界（Hz）
};

// 单个声道的总电平
struct ChannelLevel {
    double rms   = 0.0;   // 均方根，接近人耳感知响度（线性幅度 0..1）
    double peak  = 0.0;   // 峰值，反映会不会削波（线性幅度 0..1）
    double rmsSmoothed  = 0.0;  // 平滑后的 RMS，0..1
    double peakHeld     = 0.0;  // 峰值保持线，0..1
};

class LevelMeter {
public:
    // 构造参数：
    //   fftSize      FFT 帧长，2 的幂，常见 1024 / 2048 / 4096。
    //                越大频率分辨率越高，但柱子反应越迟钝。
    //   sampleRate   采样率，如 44100。
    //   bandCount    频谱柱数量，如 32。
    //   fMin, fMax   频率轴范围，如 20Hz ~ 16000Hz。
    //   attack      上升平滑系数（0..1），越大上升越快。
    //   release     下降平滑系数（0..1），越大下降越快。通常 attack > release。
    //   peakDecay   峰值保持线每帧的衰减量。
    //   dbFloor     分贝下限，低于它的信号视作 0。
    LevelMeter(std::size_t fftSize = 1024,
               double sampleRate = 44100.0,
               std::size_t bandCount = 32,
               double fMin = 20.0,
               double fMax = 16000.0,
               double attack = 0.55,
               double release = 0.18,
               double peakDecay = 0.012,
               double dbFloor = -60.0)
        : fft_(fftSize),
          fftSize_(fftSize),
          sampleRate_(sampleRate),
          bandCount_(bandCount),
          fMin_(fMin),
          fMax_(std::min(fMax, sampleRate * 0.5)),
          attack_(attack),
          release_(release),
          peakDecay_(peakDecay),
          dbFloor_(dbFloor),
          window_(hannWindow(fftSize)),
          mag_(fftSize / 2 + 1),
          bars_(bandCount) {
        if (bandCount_ == 0) throw std::invalid_argument("bandCount must be > 0");
        if (fMin_ <= 0 || fMax_ <= fMin_) throw std::invalid_argument("bad freq range");
        if ((fftSize & (fftSize - 1)) != 0) throw std::invalid_argument("fftSize must be power of two");
        buildBands();
    }

    // 送入一帧样本（长度必须等于 fftSize），更新所有柱子和电平状态。
    // 传入的是单声道混音后的样本即可；左右声道分别调用两次以得到双通道电平。
    void pushFrame(const std::vector<double>& samples) {
        if (samples.size() != fftSize_) {
            throw std::invalid_argument("pushFrame: frame size mismatch");
        }

        // --- 1) 加窗 + FFT，得到幅度谱 ---
        std::vector<double> re(fftSize_);
        std::vector<double> im(fftSize_, 0.0);
        for (std::size_t i = 0; i < fftSize_; ++i) re[i] = samples[i] * window_[i];
        fft_.forward(re, im);

        // 归一化：除 N/2 让正弦幅度 ≈ 1（单边谱）
        const double norm = 2.0 / double(fftSize_);
        for (std::size_t k = 0; k < mag_.size(); ++k) {
            mag_[k] = std::sqrt(re[k] * re[k] + im[k] * im[k]) * norm;
        }

        // --- 2) 对数频带合并 ---
        updateBars();

        // --- 3) 总电平：RMS 与峰值 ---
        updateChannelLevel(samples);
    }

    // 计算整帧的 RMS 和峰值（不做 FFT），用于 L/R 主电平表
    static void computeChannel(const std::vector<double>& samples,
                               double& rmsOut, double& peakOut) {
        double sumSq = 0.0;
        double peak = 0.0;
        for (double s : samples) {
            sumSq += s * s;
            peak = std::max(peak, std::fabs(s));
        }
        rmsOut = (samples.empty() ? 0.0
                                  : std::sqrt(sumSq / double(samples.size())));
        peakOut = peak;
    }

    const std::vector<BandBar>& bars() const { return bars_; }
    const ChannelLevel& channel() const { return channel_; }
    std::size_t bandCount() const { return bandCount_; }
    std::size_t fftSize() const { return fftSize_; }
    double sampleRate() const { return sampleRate_; }
    double dbFloor() const { return dbFloor_; }

    // 一阶非对称平滑：y += (x - y) * coeff，上升与下降系数不同
    static void smooth(double& y, double target, double atk, double rel) {
        const double coeff = (target > y) ? atk : rel;
        y += (target - y) * coeff;
        y = std::clamp(y, 0.0, 1.0);
    }

    // 峰值保持：目标更高就直接跟，否则按固定速率衰减
    static void holdPeak(double& peak, double level, double peakDecay) {
        if (level >= peak) {
            peak = level;
        } else {
            peak -= peakDecay;
            if (peak < level) peak = level;
            peak = std::clamp(peak, 0.0, 1.0);
        }
    }

private:
    // 按对数（等比）划分频带边界。
    // 人耳对频率的感知接近对数，等宽划分会让低频段挤成一根、高频段空一大片，
    // 所以用 f_k = fMin * (fMax/fMin)^(k/bandCount) 做等比切分。
    void buildBands() {
        const double ratio = fMax_ / fMin_;
        for (std::size_t b = 0; b < bandCount_; ++b) {
            double lo = fMin_ * std::pow(ratio, double(b) / double(bandCount_));
            double hi = fMin_ * std::pow(ratio, double(b + 1) / double(bandCount_));
            bars_[b].freqLo = lo;
            bars_[b].freqHi = hi;
        }
    }

    // 频带内取最大幅度，转 dB，归一到 0..1，再做包络平滑与峰值保持
    void updateBars() {
        const double binHz = sampleRate_ / double(fftSize_);

        for (std::size_t b = 0; b < bandCount_; ++b) {
            int kLo = int(std::floor(bars_[b].freqLo / binHz));
            int kHi = int(std::ceil(bars_[b].freqHi / binHz));
            kLo = std::clamp(kLo, 0, int(mag_.size()) - 1);
            kHi = std::clamp(kHi, 0, int(mag_.size()) - 1);

            double maxMag = 0.0;
            for (int k = kLo; k <= kHi; ++k) maxMag = std::max(maxMag, mag_[k]);

            // 线性幅度 -> dB -> 归一化 0..1
            double db = (maxMag > 1e-12) ? 20.0 * std::log10(maxMag) : dbFloor_;
            double target = (db - dbFloor_) / (0.0 - dbFloor_);
            target = std::clamp(target, 0.0, 1.0);

            // 非对称包络：上升/下降用不同系数，避免数字跳变造成的闪烁
            smooth(bars_[b].level, target, attack_, release_);
            holdPeak(bars_[b].peak, bars_[b].level, peakDecay_);
        }
    }

    void updateChannelLevel(const std::vector<double>& samples) {
        double rms = 0.0, peak = 0.0;
        computeChannel(samples, rms, peak);

        double rmsDb = (rms > 1e-12) ? 20.0 * std::log10(rms) : dbFloor_;
        double pkDb  = (peak > 1e-12) ? 20.0 * std::log10(peak) : dbFloor_;
        double rmsT = std::clamp((rmsDb - dbFloor_) / (0.0 - dbFloor_), 0.0, 1.0);
        double pkT  = std::clamp((pkDb  - dbFloor_) / (0.0 - dbFloor_), 0.0, 1.0);

        smooth(channel_.rmsSmoothed, rmsT, attack_, release_);
        holdPeak(channel_.peakHeld, pkT, peakDecay_);
        channel_.rms = rms;
        channel_.peak = peak;
    }

    FFT fft_;
    std::size_t fftSize_;
    double sampleRate_;
    std::size_t bandCount_;
    double fMin_, fMax_;
    double attack_, release_, peakDecay_, dbFloor_;
    std::vector<double> window_;
    std::vector<double> mag_;
    std::vector<BandBar> bars_;
    ChannelLevel channel_;
};
