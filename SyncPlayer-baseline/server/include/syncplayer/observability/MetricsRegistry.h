#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace syncplayer::observability {

// 低基数指标注册表：线程安全，按 Prometheus 文本格式输出。
// label 取值必须来自有界集合（node/result/message_type 等），禁止放入 room/session/operationId。
class MetricsRegistry {
public:
    using Labels = std::vector<std::pair<std::string, std::string>>;

    void setGauge(const std::string& name, double value);
    void setGauge(const std::string& name, Labels labels, double value);
    void setCounter(const std::string& name, double value);
    void setCounter(const std::string& name, Labels labels, double value);
    void addCounter(const std::string& name, Labels labels, double delta = 1.0);
    // 删除某指标的全部序列（房间被移除时使用）。
    void remove(const std::string& name);

    std::string render() const;
    std::size_t size() const;

private:
    struct SeriesKey {
        std::string name;
        Labels labels;

        bool operator<(const SeriesKey& other) const;
    };

    struct Series {
        double value = 0.0;
        bool counter = false;
    };

    void setSeries(const SeriesKey& key, double value, bool counter);
    void addSeries(const SeriesKey& key, double delta);

    mutable std::mutex mutex_;
    std::map<SeriesKey, Series> series_;
};

} // namespace syncplayer::observability
