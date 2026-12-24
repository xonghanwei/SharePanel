#include "audiomonitor.h"
#include "audiovumeter.h"
#include "audioinfopanel.h"
#include "spectrumanalyzer.h"

#include <QHBoxLayout>

AudioMonitor::AudioMonitor(QWidget* parent)
    : QWidget(parent)
{
    setMinimumHeight(180);
    // 垂直可伸展：宿主给多少高度就画多高，内部文字/电平按高度等比缩放
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);

    auto* root = new QHBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(6);

    m_spectrum = new SpectrumAnalyzer(/*fftSize=*/1024, /*bandCount=*/32,
                                       /*fMin=*/20.0, /*fMax=*/16000.0, this);
    m_spectrum->setMinimumHeight(180);
    root->addWidget(m_spectrum, 6);

    m_info = new AudioInfoPanel(this);
    root->addWidget(m_info, 0);

    m_vu = new AudioVuMeter(this);
    m_vu->setMinimumHeight(180);
    root->addWidget(m_vu, 0);
}

QSize AudioMonitor::minimumSizeHint() const
{
    return QSize(360, 180);
}

void AudioMonitor::writePcm(const QByteArray& data, int channels, int sampleRate)
{
    if (data.isEmpty() || channels < 1) return;

    if (m_spectrum) m_spectrum->writePcm(data, channels, sampleRate);
    if (m_vu)       m_vu->writePcm(data, channels);

    // AudioInfoPanel 不处理 PCM，只接收当前状态
    if (m_info && m_vu)
        m_info->setAudioInfo(sampleRate, channels,
                             m_vu->channelL(), m_vu->channelR());
}

void AudioMonitor::clear()
{
    if (m_spectrum) m_spectrum->clear();
    if (m_vu)       m_vu->clear();
    if (m_info)     m_info->setAudioInfo(0, 0, ChannelLevel{}, ChannelLevel{});
}
