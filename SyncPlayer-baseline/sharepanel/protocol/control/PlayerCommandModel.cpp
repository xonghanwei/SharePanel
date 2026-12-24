#include "control/PlayerCommandModel.h"

namespace spgs::control {

const std::vector<CardActionSpec>& cardActionSpecs()
{
    static const std::vector<CardActionSpec> specs = {
        // 16 张 AV 卡片统一走房间仲裁的同步 ControlEvent：
        // 播放器通过 SharePanelClientSdk 接入，由 epoch/controlRev/startAt 保证同步，
        // 不使用 Prepare/Ready 屏障（该屏障会阻塞无 ready 握手的轻量播放器反复加载）。
        {kCardLoadFile, "load_media", SyncMode::Control},
        {kCardSeek, "seek", SyncMode::Control},
        {kCardPlay, "play", SyncMode::Control},
        {kCardPause, "pause", SyncMode::Control},
        {kCardPrevNext, "prevnext", SyncMode::Control},
        {kCardMute, "mute", SyncMode::Control},
        {kCardSecondary, "secondary_output", SyncMode::Control},
        {kCardFadeIn, "fade_in", SyncMode::Control},
        {kCardFadeOut, "fade_out", SyncMode::Control},
        {kCardMidi, "midi", SyncMode::Control},
        {kCardTimecode, "timecode", SyncMode::Timecode},
        {kCardFullscreen, "fullscreen", SyncMode::Control},
        {kCardSnapshot, "snapshot", SyncMode::Control},
        {kCardVolume, "volume", SyncMode::Control},
        {kCardSpeed, "rate", SyncMode::Control},
        {kCardListMode, "list_mode", SyncMode::Control},
    };
    return specs;
}

bool findCardAction(const std::string& cardId, CardActionSpec* out)
{
    for (const auto& spec : cardActionSpecs()) {
        if (cardId == spec.cardId) {
            if (out != nullptr) {
                *out = spec;
            }
            return true;
        }
    }
    return false;
}

bool validateParams(const std::string& action,
                    const QJsonObject& params,
                    std::string* error)
{
    auto reject = [error](const char* reason) {
        if (error != nullptr) {
            *error = reason;
        }
        return false;
    };

    if (action == "volume") {
        const double value = params.value(QStringLiteral("value")).toDouble(-1.0);
        if (value < 0.0 || value > 99.0) {
            return reject("volume value must be within 0..99");
        }
    } else if (action == "rate") {
        // AV 编解码器输出 rate（0.5..3.0）；原生 JSON 命令可直接使用 value。
        const QJsonValue rate = params.value(QStringLiteral("rate"));
        const double value = rate.isUndefined()
                                 ? params.value(QStringLiteral("value")).toDouble(-1.0)
                                 : rate.toDouble(-1.0);
        if (value < 0.5 || value > 3.0) {
            return reject("speed value must be within 0.5..3.0");
        }
    } else if (action == "seek") {
        const double value = params.value(QStringLiteral("positionUs")).toDouble(-1.0);
        if (value < 0.0) {
            return reject("seek positionUs must be non-negative");
        }
    } else if (action == "load_media") {
        const QString material = params.value(QStringLiteral("materialId")).toString();
        if (material.isEmpty()) {
            return reject("load_media requires materialId");
        }
    }
    return true;
}

} // namespace spgs::control
