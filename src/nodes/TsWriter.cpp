#include "nodes/TsWriter.hpp"

#include <algorithm>

namespace nodes {

namespace {

using Bytes = TsWriter::Bytes;

constexpr std::uint16_t kProgramPid = 0x0000;  // 标准规定的 PAT 位置
constexpr std::uint16_t kStreamPid = 0x1000;
constexpr std::uint16_t kVideoPid = 0x0100;
constexpr std::uint16_t kAudioPid = 0x0101;

constexpr std::uint8_t kTypeH264 = 0x1B;
constexpr std::uint8_t kTypeH265 = 0x24;
constexpr std::uint8_t kTypeAac = 0x0F;
constexpr std::uint8_t kVideoStreamId = 0xE0;
constexpr std::uint8_t kAudioStreamId = 0xC0;

constexpr std::size_t kHeaderSize = 4;
constexpr std::size_t kPesHeaderSize = 14;
// 参考时钟要早于画面的时间，所以整体后移 1 秒，参考时钟再提前半秒
constexpr std::int64_t kStartUs = 1000000;
constexpr std::int64_t kClockLeadUs = 500000;

std::uint64_t toClock(std::int64_t time_us)
{
    return static_cast<std::uint64_t>(time_us) * 9U / 100U;  // 90 kHz
}

std::uint32_t crc32(const Bytes &data)
{
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const std::uint8_t byte : data) {
        crc ^= static_cast<std::uint32_t>(byte) << 24U;
        for (int i = 0; i < 8; ++i) {
            crc = (crc & 0x80000000U) != 0U ? (crc << 1U) ^ 0x04C11DB7U : crc << 1U;
        }
    }
    return crc;
}

// 加上表头和校验。body 是节目号、版本等公共部分之后的内容
Bytes makeSection(std::uint8_t table_id, const Bytes &body)
{
    const std::size_t length = body.size() + 9U;  // 从长度字段之后算起，包含 4 字节校验
    Bytes section = {table_id, static_cast<std::uint8_t>(0xB0U | (length >> 8U)), static_cast<std::uint8_t>(length),
                     0x00, 0x01, 0xC1, 0x00, 0x00};
    section.insert(section.end(), body.begin(), body.end());
    const std::uint32_t crc = crc32(section);
    for (int shift = 24; shift >= 0; shift -= 8) {
        section.push_back(static_cast<std::uint8_t>(crc >> static_cast<unsigned>(shift)));
    }
    return section;
}

void addPid(Bytes &out, std::uint16_t pid)
{
    out.push_back(static_cast<std::uint8_t>(0xE0U | (pid >> 8U)));
    out.push_back(static_cast<std::uint8_t>(pid));
}

void addHeader(Bytes &out, std::uint16_t pid, std::uint8_t &counter, bool first, bool adaptation)
{
    out.push_back(0x47);
    out.push_back(static_cast<std::uint8_t>((first ? 0x40U : 0U) | (pid >> 8U)));
    out.push_back(static_cast<std::uint8_t>(pid));
    out.push_back(static_cast<std::uint8_t>((adaptation ? 0x30U : 0x10U) | counter));
    counter = (counter + 1U) & 0x0FU;
}

}  // namespace

TsWriter::TsWriter(media::VideoCodec codec, bool audio)
    : program_track_{kProgramPid, 0}, stream_track_{kStreamPid, 0}, video_track_{kVideoPid, 0}, audio_track_{kAudioPid, 0}
{
    Bytes program = {0x00, 0x01};  // 1 号节目
    addPid(program, kStreamPid);
    program_table_ = makeSection(0x00, program);

    Bytes streams;
    addPid(streams, kVideoPid);  // 参考时钟放在画面里
    streams.insert(streams.end(), {0xF0, 0x00});
    streams.push_back(codec == media::VideoCodec::H265 ? kTypeH265 : kTypeH264);
    addPid(streams, kVideoPid);
    streams.insert(streams.end(), {0xF0, 0x00});
    if (audio) {
        streams.push_back(kTypeAac);
        addPid(streams, kAudioPid);
        streams.insert(streams.end(), {0xF0, 0x00});
    }
    stream_table_ = makeSection(0x02, streams);
}

Bytes TsWriter::video(const void *data, std::size_t size, bool keyframe, std::int64_t time_us)
{
    Bytes out;
    out.reserve((size / (kPacketSize - kHeaderSize) + 4U) * kPacketSize);
    if (keyframe) {
        addSection(out, program_track_, program_table_);
        addSection(out, stream_track_, stream_table_);
    }
    addFrame(out, video_track_, kVideoStreamId, data, size, time_us, true, keyframe);
    return out;
}

Bytes TsWriter::audio(const void *data, std::size_t size, std::int64_t time_us)
{
    Bytes out;
    addFrame(out, audio_track_, kAudioStreamId, data, size, time_us, false, false);
    return out;
}

void TsWriter::addSection(Bytes &out, Track &track, const Bytes &section)
{
    const std::size_t end = out.size() + kPacketSize;
    addHeader(out, track.pid, track.counter, true, false);
    out.push_back(0x00);  // 表从下一个字节开始
    out.insert(out.end(), section.begin(), section.end());
    out.resize(end, 0xFF);
}

void TsWriter::addFrame(Bytes &out, Track &track, std::uint8_t stream_id, const void *data, std::size_t size,
                        std::int64_t time_us, bool is_video, bool keyframe)
{
    // PES 头：起始码、流编号、长度、时间戳。画面可能超过长度字段的上限，标准允许写 0
    const std::uint64_t pts = toClock(time_us + kStartUs);
    const std::size_t length = is_video ? 0U : size + kPesHeaderSize - 6U;
    Bytes pes = {0x00, 0x00, 0x01, stream_id, static_cast<std::uint8_t>(length >> 8U), static_cast<std::uint8_t>(length),
                 0x80, 0x80, 0x05,
                 static_cast<std::uint8_t>(0x21U | ((pts >> 29U) & 0x0EU)), static_cast<std::uint8_t>(pts >> 22U),
                 static_cast<std::uint8_t>(0x01U | ((pts >> 14U) & 0xFEU)), static_cast<std::uint8_t>(pts >> 7U),
                 static_cast<std::uint8_t>(0x01U | ((pts << 1U) & 0xFEU))};
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    const std::size_t total = pes.size() + size;

    for (std::size_t pos = 0; pos < total;) {
        const bool first = pos == 0U;
        // 适配字段：第一个包放参考时钟和关键帧标志，最后一个包用它补满 188 字节
        Bytes adaptation;
        if (first && is_video) {
            const std::uint64_t clock = toClock(time_us + kStartUs - kClockLeadUs) & 0x1FFFFFFFFULL;
            const std::uint64_t field = (clock << 15U) | 0x7E00U;
            adaptation = {0x00, static_cast<std::uint8_t>(keyframe ? 0x50 : 0x10)};
            for (int shift = 40; shift >= 0; shift -= 8) {
                adaptation.push_back(static_cast<std::uint8_t>(field >> static_cast<unsigned>(shift)));
            }
        }
        const std::size_t room = kPacketSize - kHeaderSize;
        const std::size_t count = std::min(total - pos, room - adaptation.size());
        const std::size_t padding = room - adaptation.size() - count;
        if (padding > 0U && adaptation.empty()) {
            adaptation.push_back(0x00);
            if (padding > 1U) {
                adaptation.push_back(0x00);
            }
        }
        adaptation.resize(room - count, 0xFF);
        if (!adaptation.empty()) {
            adaptation[0] = static_cast<std::uint8_t>(adaptation.size() - 1U);
        }

        addHeader(out, track.pid, track.counter, first, !adaptation.empty());
        out.insert(out.end(), adaptation.begin(), adaptation.end());
        const std::size_t end = pos + count;
        if (pos < pes.size()) {
            const std::size_t part = std::min(end, pes.size());
            out.insert(out.end(), pes.begin() + static_cast<std::ptrdiff_t>(pos), pes.begin() + static_cast<std::ptrdiff_t>(part));
            pos = part;
        }
        out.insert(out.end(), bytes + (pos - pes.size()), bytes + (end - pes.size()));
        pos = end;
    }
}

}  // namespace nodes
