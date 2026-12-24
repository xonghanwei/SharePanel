#include "syncplayer/player/timecode/TimecodeOutput.h"

#include <utility>

namespace syncplayer::player {

UnavailableTimecodeOutput::UnavailableTimecodeOutput(std::string name, std::string message)
    : name_(std::move(name))
    , message_(std::move(message))
{
}

bool UnavailableTimecodeOutput::start(const std::string& role, std::string* error)
{
    (void)role;
    if (error != nullptr) {
        *error = name_ + "：" + message_;
    }
    return false;
}

void TimecodeOutputHub::add(std::unique_ptr<ITimecodeOutput> output)
{
    if (output != nullptr) {
        outputs_.push_back(std::move(output));
    }
}

bool TimecodeOutputHub::start(const std::string& role, std::vector<std::string>* errors)
{
    bool any = false;
    for (const auto& output : outputs_) {
        std::string error;
        if (output->start(role, &error)) {
            any = true;
        } else if (errors != nullptr) {
            errors->push_back(error.empty() ? output->name() + " 启动失败" : error);
        }
    }
    return any;
}

void TimecodeOutputHub::stop()
{
    for (const auto& output : outputs_) {
        output->stop();
    }
}

bool TimecodeOutputHub::running() const
{
    for (const auto& output : outputs_) {
        if (output->running()) {
            return true;
        }
    }
    return false;
}

void TimecodeOutputHub::submit(const TimecodeSample& sample)
{
    for (const auto& output : outputs_) {
        if (output->running()) {
            output->submit(sample);
        }
    }
}

void TimecodeOutputHub::notifyTransport(int state, std::int64_t ptsUs)
{
    for (const auto& output : outputs_) {
        if (output->running()) {
            output->notifyTransport(state, ptsUs);
        }
    }
}

} // namespace syncplayer::player
