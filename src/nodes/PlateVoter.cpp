#include "nodes/PlateVoter.hpp"

#include <algorithm>
#include <cstddef>
#include <map>

namespace nodes {

namespace {

// 相同，或者只有一个字不同、多一个字、少一个字
bool isSimilar(const std::string &a, const std::string &b)
{
    std::vector<std::string> shorter = splitCharacters(a);
    std::vector<std::string> longer = splitCharacters(b);
    if (shorter.size() > longer.size()) {
        shorter.swap(longer);
    }
    if (longer.size() - shorter.size() > 1U) {
        return false;
    }
    const auto different = std::mismatch(shorter.begin(), shorter.end(), longer.begin());
    if (different.first == shorter.end()) {
        return true;
    }
    // 跳过不同的那个字，剩下的必须完全一样
    return std::equal(different.first + (shorter.size() == longer.size() ? 1 : 0), shorter.end(), different.second + 1,
                      longer.end());
}

}  // namespace

std::vector<std::string> splitCharacters(const std::string &text)
{
    std::vector<std::string> characters;
    for (const char byte : text) {
        const bool continues = (static_cast<unsigned char>(byte) & 0xC0U) == 0x80U;
        if (continues && !characters.empty()) {
            characters.back() += byte;
        } else {
            characters.emplace_back(1U, byte);
        }
    }
    return characters;
}

bool isCompletePlate(const std::string &text)
{
    const std::size_t length = splitCharacters(text).size();
    return length == 7U || length == 8U;
}

std::vector<PlateVoter::Sighting> PlateVoter::update(std::int64_t time_ms, const std::vector<AiDetection> &detections)
{
    expire(time_ms);

    // 同一个车牌号在一帧里出现两次是重复检测，只算一次
    std::map<std::string, const PlateInfo *> plates;
    for (const AiDetection &item : detections) {
        if (item.plate && item.plate->confidence >= config_.min_score && isCompletePlate(item.plate->text)) {
            const PlateInfo *&best = plates[item.plate->text];
            if (!best || item.plate->confidence > best->confidence) {
                best = &*item.plate;
            }
        }
    }

    std::vector<Sighting> sightings;
    // 先归入车牌号完全相同的，再归入差一个字的。这样两辆车牌相近的车同时出现时不会混在一起
    for (const bool exact : {true, false}) {
        for (auto item = plates.begin(); item != plates.end();) {
            Group *group = findGroup(time_ms, item->first, exact);
            if (!group && exact) {
                ++item;
                continue;
            }
            if (!group) {
                groups_.emplace_back();
                group = &groups_.back();
                group->vehicle.first_seen_ms = time_ms;
            }
            addVote(*group, time_ms, *item->second);
            const bool first = !group->confirmed && elect(*group);
            if (group->confirmed || first) {
                group->confirmed = true;
                sightings.push_back({&group->vehicle, first});
            }
            item = plates.erase(item);
        }
    }
    return sightings;
}

void PlateVoter::expire(std::int64_t time_ms)
{
    groups_.remove_if([&](const Group &group) {
        return time_ms - group.vehicle.last_seen_ms > (group.confirmed ? config_.repeat_ms : config_.window_ms);
    });
}

PlateVoter::Group *PlateVoter::findGroup(std::int64_t time_ms, const std::string &text, bool exact)
{
    Group *found = nullptr;
    for (Group &group : groups_) {
        if (group.updated_ms == time_ms) {
            continue;  // 这一帧里已经有它了，不可能是同一辆车
        }
        // 隔了较久才出现、又差一个字的，更可能是另一辆车
        const bool same = exact ? group.vehicle.text == text
                                : time_ms - group.vehicle.last_seen_ms <= config_.window_ms &&
                                      isSimilar(group.vehicle.text, text);
        if (same && (!found || group.votes.size() > found->votes.size())) {
            found = &group;
        }
    }
    return found;
}

void PlateVoter::addVote(Group &group, std::int64_t time_ms, const PlateInfo &plate)
{
    group.updated_ms = time_ms;
    group.vehicle.last_seen_ms = time_ms;
    if (group.confirmed) {
        return;  // 车牌号已经定下来，不再投票
    }
    group.votes.push_back({time_ms, plate});
    while (time_ms - group.votes.front().time_ms > config_.window_ms) {
        group.votes.pop_front();
    }
}

// 更新得票最多的车牌号，返回是否可以确认
bool PlateVoter::elect(Group &group) const
{
    std::map<std::string, std::uint32_t> counts;
    for (const Vote &vote : group.votes) {
        ++counts[vote.plate.text];
    }
    std::uint32_t most = 0;
    std::uint32_t second = 0;
    float best_score = 0.0F;
    for (const auto &[text, count] : counts) {
        const Vote *best = nullptr;
        for (const Vote &vote : group.votes) {
            if (vote.plate.text == text && (!best || vote.plate.confidence > best->plate.confidence)) {
                best = &vote;
            }
        }
        // 票数相同时先用概率高的，但不能确认
        const bool wins = count > most || (count == most && best->plate.confidence > best_score);
        second = std::max(second, wins ? most : count);
        if (wins) {
            most = count;
            best_score = best->plate.confidence;
            group.vehicle.text = text;
            group.vehicle.color = best->plate.color;
            group.vehicle.double_line = best->plate.double_line;
            group.vehicle.score = best_score;
        }
    }
    return most >= config_.min_votes && most > second;
}

}  // namespace nodes
