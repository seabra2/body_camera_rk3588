#ifndef RECORD_DEVICE_APP_TESTS_TS_READER_HPP
#define RECORD_DEVICE_APP_TESTS_TS_READER_HPP

// 测试用的 MPEG-TS 解析：独立于 TsWriter，按标准检查包的结构，取出画面、声音和时间戳。

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct TsFrame {
    std::vector<std::uint8_t> data;
    double seconds = 0.0;
    bool keyframe = false;
};

struct TsContent {
    std::vector<TsFrame> video;
    std::vector<TsFrame> audio;
    std::string error;  // 第一个结构错误，没有时为空
    int video_type = 0;
    int audio_type = 0;  // 节目信息中没有声音时为 0

    static std::vector<std::uint8_t> join(const std::vector<TsFrame> &frames)
    {
        std::vector<std::uint8_t> all;
        for (const TsFrame &frame : frames) {
            all.insert(all.end(), frame.data.begin(), frame.data.end());
        }
        return all;
    }
};

inline TsContent parseTs(const std::vector<std::uint8_t> &ts)
{
    TsContent content;
    std::map<int, int> counters;
    int stream_pid = -1;
    int video_pid = -1;
    int audio_pid = -1;
    const auto fail = [&content](const std::string &text, std::size_t at) {
        if (content.error.empty()) {
            content.error = text + " at " + std::to_string(at);
        }
    };
    if (ts.size() % 188U != 0U) {
        fail("size is not a multiple of 188", ts.size());
    }
    for (std::size_t at = 0; at + 188U <= ts.size(); at += 188U) {
        const std::uint8_t *p = ts.data() + at;
        const int pid = (p[1] & 0x1F) << 8 | p[2];
        const bool first = (p[1] & 0x40) != 0;
        std::size_t pos = 4;
        bool keyframe = false;
        if (p[0] != 0x47 || (p[3] & 0x10) == 0) {
            fail("bad packet header", at);
            return content;
        }
        if (counters.count(pid) != 0U && (counters[pid] + 1) % 16 != (p[3] & 0x0F)) {
            fail("lost packet", at);
        }
        counters[pid] = p[3] & 0x0F;
        if ((p[3] & 0x20) != 0) {
            if (p[4] > 183) {
                fail("bad adaptation field", at);
                return content;
            }
            keyframe = p[4] > 0 && (p[5] & 0x40) != 0;
            pos += 1U + p[4];
        }

        if (pid == 0 || pid == stream_pid) {
            const std::uint8_t *s = p + pos + 1 + p[pos];
            const int length = (s[1] & 0x0F) << 8 | s[2];
            std::uint32_t crc = 0xFFFFFFFFU;  // 连同校验值一起计算，正确时结果为 0
            for (int i = 0; i < length + 3; ++i) {
                crc ^= static_cast<std::uint32_t>(s[i]) << 24U;
                for (int bit = 0; bit < 8; ++bit) {
                    crc = (crc & 0x80000000U) != 0U ? (crc << 1U) ^ 0x04C11DB7U : crc << 1U;
                }
            }
            if (crc != 0U) {
                fail("bad table checksum", at);
            }
            if (pid == 0) {
                stream_pid = (s[10] & 0x1F) << 8 | s[11];
            } else {
                for (int i = 12; i + 5 <= length - 1; i += 5) {
                    const int track = (s[i + 1] & 0x1F) << 8 | s[i + 2];
                    if (s[i] == 0x0F) {
                        content.audio_type = s[i];
                        audio_pid = track;
                    } else {
                        content.video_type = s[i];
                        video_pid = track;
                    }
                }
            }
            continue;
        }

        if (pid != video_pid && pid != audio_pid) {
            fail("data before program tables", at);
            continue;
        }
        std::vector<TsFrame> &frames = pid == video_pid ? content.video : content.audio;
        if (first) {
            const std::uint8_t *h = p + pos;
            if (pos + 14U > 188U || h[0] != 0 || h[1] != 0 || h[2] != 1 || h[7] != 0x80 || h[8] != 5) {
                fail("bad frame header", at);
                return content;
            }
            const std::uint64_t pts = static_cast<std::uint64_t>(h[9] >> 1 & 7) << 30U | static_cast<std::uint64_t>(h[10]) << 22U |
                                      static_cast<std::uint64_t>(h[11] >> 1) << 15U | static_cast<std::uint64_t>(h[12]) << 7U |
                                      static_cast<std::uint64_t>(h[13] >> 1);
            frames.push_back({{}, static_cast<double>(pts) / 90000.0, keyframe});
            pos += 14U;
        } else if (frames.empty()) {
            fail("frame without start", at);
            continue;
        }
        frames.back().data.insert(frames.back().data.end(), p + pos, p + 188);
    }
    return content;
}

#endif
