#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdio>
#include <functional>

/**
 * 线程安全日志：
 *   stdout —— 状态、关键节点、结果、汇总
 *   stderr —— 错误、警告、--verbose 调试
 *
 * 每条日志整行原子输出，默认文本格式：
 *   [HH:mm:ss.mmm] [L] 文本
 *   [HH:mm:ss.mmm] [S:xxxxxxxx] 文本
 *   [HH:mm:ss.mmm] [T:01] 文本
 *
 * --log-json 时改为每行一个 JSON 对象（NDJSON）：
 *   {"level":"info","msg":"...","scope":"L","ts":"2026-11-09T12:34:56.789"}
 *   {"event":"file_done","level":"info","scope":"S:7ea0fd2d","sid":"7ea0fd2d",...}
 */
namespace Log {

enum class Level { Info, Warn, Error, Debug };

/** Windows 控制台切换 UTF-8 代码页；其它平台为空实现 */
void setupConsole();

void setVerbose(bool enabled);
bool verbose();

/** 切换 JSON 行模式（默认关闭，文本格式与 P1~P10 完全一致） */
void setJson(bool enabled);
bool json();

/**
 * 把日志追加写入文件；失败返回 false 并给出 error。空路径表示恢复控制台输出。
 * maxSize > 0 时按行轮转为 path.1 … path.(maxFiles-1)，maxFiles 为含当前文件的总份数。
 */
bool setLogFile(const QString &path, qint64 maxSize, int maxFiles, QString *error);
QString logFile();
/** 实际生效的单文件上限（0 表示不轮转） */
qint64 logMaxSize();
/** 实际生效的份数（含当前文件） */
int logMaxFiles();

/** JSON 事件字段白名单；空表示不裁剪。event/ts/level/scope 始终保留 */
void setFieldFilter(const QStringList &fields);
QStringList fieldFilter();

/** 进程级作用域 */
QString listenerScope();
/** 入站会话作用域，传入 Protocol::newId() 产生的会话号 */
QString sessionScope(const QString &sessionId);
/** 出站任务作用域，index 从 1 开始 */
QString taskScope(int index);

void write(Level level, const QString &scope, const QString &text);

/**
 * 自定义日志接收器：DLL 宿主可用它把日志接到自己的日志系统。
 * 设置后不再写 stdout/stderr（文件 sink 仍按 setLogFile 的配置生效）。
 * 传空函数恢复默认输出。
 */
using Sink = std::function<void(Level level, const QString &scope, const QString &text)>;
void setSink(Sink sink);

void info(const QString &scope, const QString &text);
void warn(const QString &scope, const QString &text);
void error(const QString &scope, const QString &text);
void debug(const QString &scope, const QString &text);

/**
 * 进程内日志环形缓冲（供 Web 控制台的日志面板读取）：
 *   - 最多保留 capacity 条（默认 2000），超出后丢弃最旧的；
 *   - 每条带自增 seq，前端用 since=seq 做增量拉取，避免重复。
 */
struct Entry {
    qint64 seq = 0;
    QString ts;      ///< HH:mm:ss.mmm
    QString level;   ///< info / warn / error / debug
    QString scope;
    QString text;
};

void setRingCapacity(int capacity);
/** 取 seq > since 的最近日志（旧的在前），limit <= 0 表示不限 */
QVector<Entry> recent(qint64 since, int limit = 0);
qint64 lastSeq();

/**
 * 结构化事件：文本模式原样输出 text；JSON 模式额外输出 event 名与 fields。
 * 保留字段 ts/level/scope/event 优先于 fields 中的同名键。
 */
void event(const QString &scope, const QString &name, const QJsonObject &fields,
           const QString &text);

/** 进度行：\r 覆盖刷新，调用方在结束时调用 progressEnd；JSON/文件模式下自动忽略 */
void progress(const QString &scope, const QString &text);
void progressEnd();

} // namespace Log
