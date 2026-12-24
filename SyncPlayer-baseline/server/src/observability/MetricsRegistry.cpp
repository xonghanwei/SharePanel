#include "syncplayer/observability/MetricsRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace syncplayer::observability {
namespace {

std::string escapeLabelValue(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for (const char ch : value) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        default:
            out += ch;
            break;
        }
    }
    return out;
}

std::string formatValue(double value)
{
    if (!std::isfinite(value)) {
        return "0";
    }
    if (std::floor(value) == value && std::fabs(value) < 1e15) {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.0f", value);
        return buffer;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.6g", value);
    return buffer;
}

} // namespace

bool MetricsRegistry::SeriesKey::operator<(const SeriesKey& other) const
{
    if (name != other.name) {
        return name < other.name;
    }
    return labels < other.labels;
}

void MetricsRegistry::setSeries(const SeriesKey& key, double value, bool counter)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Series& series = series_[key];
    series.value = value;
    series.counter = counter;
}

void MetricsRegistry::addSeries(const SeriesKey& key, double delta)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Series& series = series_[key];
    series.value += delta;
    series.counter = true;
}

void MetricsRegistry::setGauge(const std::string& name, double value)
{
    setSeries(SeriesKey{name, {}}, value, false);
}

void MetricsRegistry::setGauge(const std::string& name, Labels labels, double value)
{
    std::sort(labels.begin(), labels.end());
    setSeries(SeriesKey{name, std::move(labels)}, value, false);
}

void MetricsRegistry::setCounter(const std::string& name, double value)
{
    setSeries(SeriesKey{name, {}}, value, true);
}

void MetricsRegistry::setCounter(const std::string& name, Labels labels, double value)
{
    std::sort(labels.begin(), labels.end());
    setSeries(SeriesKey{name, std::move(labels)}, value, true);
}

void MetricsRegistry::addCounter(const std::string& name, Labels labels, double delta)
{
    std::sort(labels.begin(), labels.end());
    addSeries(SeriesKey{name, std::move(labels)}, delta);
}

void MetricsRegistry::remove(const std::string& name)
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = series_.begin(); it != series_.end();) {
        if (it->first.name == name) {
            it = series_.erase(it);
        } else {
            ++it;
        }
    }
}

std::size_t MetricsRegistry::size() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return series_.size();
}

std::string MetricsRegistry::render() const
{
    std::lock_guard<std::mutex> lock(mutex_);

    std::string out;
    std::string lastTypeName;
    for (const auto& entry : series_) {
        if (entry.first.name != lastTypeName) {
            lastTypeName = entry.first.name;
            out += "# TYPE ";
            out += lastTypeName;
            out += entry.second.counter ? " counter\n" : " gauge\n";
        }
        out += entry.first.name;
        if (!entry.first.labels.empty()) {
            out += '{';
            bool first = true;
            for (const auto& label : entry.first.labels) {
                if (!first) {
                    out += ',';
                }
                first = false;
                out += label.first;
                out += "=\"";
                out += escapeLabelValue(label.second);
                out += '"';
            }
            out += '}';
        }
        out += ' ';
        out += formatValue(entry.second.value);
        out += '\n';
    }
    return out;
}

} // namespace syncplayer::observability
