#ifndef RECORD_DEVICE_APP_NODES_STAGE_PROFILER_HPP
#define RECORD_DEVICE_APP_NODES_STAGE_PROFILER_HPP

#include <cstdint>

namespace nodes {

class StageProfiler {
public:
    void openFromEnv();
    void beginFrame();
    void recordStage(const char *name, std::int64_t start_ms, std::int64_t end_ms);
    void endFrame();

    bool enabled() const { return enabled_; }
    static std::int64_t nowMs();

private:
    bool enabled_ = false;
    std::uint64_t frame_count_ = 0;
    std::int64_t frame_start_ms_ = 0;
    std::int64_t window_start_ms_ = 0;
};

}  // namespace nodes

#endif
