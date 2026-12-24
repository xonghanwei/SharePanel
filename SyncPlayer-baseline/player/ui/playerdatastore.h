#pragma once

#include <QList>
#include <QString>
#include <QVariant>

#include "mediasource.h"

namespace sp {
namespace playerdb {

// 控件使能：服务端不再控制工具栏使能，所有控件始终启用。
// ToolPermissions 保留为全开默认值，供协议兼容使用。
struct ToolPermissions
{
    // 终端侧历史字段（03 §3.2 控制键）：快照 / 文件工具
    bool snapshot = true;
    bool file = true;
    bool network = true;
    bool secondary = true;
    bool settings = true;
    bool midi = true;
    bool msg = true;
    bool playlist = true;
    bool schedule = true;
    bool volume = true;
    bool mute = true;
    bool speed = true;
    bool fullscreen = true;
    bool loop = true;
};

// 定时任务条目（tasklist_app → tasklist_item_view，按时间先后排序）
struct ScheduleTaskRow
{
    QString taskTime;        // HH:mm:ss
    QString materialName;
    int durationMs = 0;      // material_library.duration，单位毫秒
    bool materialEnabled = true;
    bool midiEnabled = true; // MIDI 开关
    QString lightName;       // 灯光文件（未绑定为空）
    QString msgTasklistName; // 消息（msg_json）任务列表（未绑定为空）
};

// MIDI 端口配置（player_midiport 表一行）
struct MidiPortConfig
{
    QString midiName;
    int midiPort = -1;
    bool enabled = false;
};

// 播放器宿主数据端口：播放组件不直接依赖数据库或配置存储，
// 由宿主（SuperPlayer / ClientPlayer）实现并在启动时注册。
class PlayerDataProvider
{
public:
    virtual ~PlayerDataProvider() = default;

    virtual int playerIdForSlot(int slot) const;
    virtual QString playerName(int playerId) const;

    // 播放列表：每个播放器一条播放列表，条目按顺序读取
    virtual bool loadPlaylist(int playerId, QList<MediaSource>& sources,
                              int& currentIndex, bool& found) const;

    // 定时任务模式与条目
    virtual bool scheduleModeEnabled(int playerId) const;
    virtual bool loadScheduleTasks(int playerId, QList<ScheduleTaskRow>& rows) const;

    // 素材时长（秒）；未知返回 -1，由播放列表异步探测补齐
    virtual double materialDurationSeconds(const QString& path) const;

    // 播放器音量 / 静音持久化
    virtual int audioVolume() const;
    virtual bool audioMuted() const;
    virtual void setAudioVolume(int percent);
    virtual void setAudioMuted(bool muted);

    // MIDI 时间码端口配置（后台数据库表 player_midiport）
    virtual bool midiPortConfig(int playerId, MidiPortConfig& config) const;

    // 宿主配置项读取（灯光控制插件路径 / ArtNet 目标等）
    virtual QVariant option(const QString& key, const QVariant& defaultValue) const;

    // 宿主配置项写入
    virtual void setOption(const QString& key, const QVariant& value);
};

// 注册宿主实现（不接管所有权）；传 nullptr 恢复默认空实现
void setPlayerDataProvider(PlayerDataProvider* provider);
PlayerDataProvider* playerDataProvider();

// 组件内部使用的统一入口，全部转发到当前注册的 Provider
int playerIdForSlot(int slot);
QString playerName(int playerId);
bool loadPlaylist(int playerId, QList<MediaSource>& sources, int& currentIndex, bool& found);
bool scheduleModeEnabled(int playerId);
bool loadScheduleTasks(int playerId, QList<ScheduleTaskRow>& rows);
double materialDurationSeconds(const QString& path);
int audioVolume();
bool audioMuted();
void setAudioVolume(int percent);
void setAudioMuted(bool muted);
bool midiPortConfig(int playerId, MidiPortConfig& config);
QVariant option(const QString& key, const QVariant& defaultValue = QVariant());
void setOption(const QString& key, const QVariant& value);

} // namespace playerdb
} // namespace sp
