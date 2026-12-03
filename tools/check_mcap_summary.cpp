#include <mcap/reader.hpp>
#include <mcap/crc32.hpp>
#include <mcap/internal.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void check(const char* path) {
    mcap::McapReader reader;
    const auto opened = reader.open(path);
    require(opened.ok(), opened.message);
    const auto summary = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
    require(summary.ok(), summary.message);
    require(
        reader.footer().has_value() && reader.statistics().has_value(),
        "Missing footer/statistics");
    const auto footer = reader.footer().value();
    const auto statistics = reader.statistics().value();
    const auto schemas = reader.schemas();
    const auto channels = reader.channels();
    auto& source = *reader.dataSource();
    const auto footer_start = source.size() - mcap::internal::FooterLength;
    require(
        footer.summaryStart >= 8 && footer.summaryStart < footer.summaryOffsetStart &&
            footer.summaryOffsetStart < footer_start,
        "Invalid Summary/Footer boundaries");

    // CRC covers Summary and SummaryOffset through both Footer offsets, excluding its CRC field.
    std::uint32_t crc = 0xffffffffU;
    for (auto offset = footer.summaryStart; offset < footer_start + 25;) {
        const auto size = std::min<std::uint64_t>(65536, footer_start + 25 - offset);
        std::byte* bytes = nullptr;
        require(source.read(&bytes, offset, size) == size, "Truncated summary CRC input");
        crc = mcap::internal::crc32Update(crc, bytes, static_cast<std::size_t>(size));
        offset += size;
    }
    require(mcap::internal::crc32Final(crc) == footer.summaryCrc, "Summary CRC mismatch");

    // Match each SummaryOffset against actual contiguous groups, not just its numeric bounds.
    using Group = std::pair<std::uint64_t, std::uint64_t>;
    std::map<mcap::OpCode, Group> groups;
    mcap::RecordReader records(source, footer.summaryStart, footer.summaryOffsetStart);
    while (auto record = records.next()) {
        auto found = groups.find(record->opcode);
        const auto size = 9 + record->dataSize;
        if (found == groups.end()) {
            groups.emplace(record->opcode, Group{records.curRecordOffset(), size});
        } else {
            require(
                found->second.first + found->second.second == records.curRecordOffset(),
                "Noncontiguous Summary group");
            found->second.second += size;
        }
    }
    require(records.status().ok(), records.status().message);
    std::size_t offset_count = 0;
    mcap::TypedRecordReader offsets(source, footer.summaryOffsetStart, footer_start);
    offsets.onSummaryOffset = [&](const mcap::SummaryOffset& offset, mcap::ByteOffset) {
        const auto group = groups.find(offset.groupOpCode);
        require(
            group != groups.end() && group->second.first == offset.groupStart &&
                group->second.second == offset.groupLength,
            "SummaryOffset does not match its record group");
        groups.erase(group);
        ++offset_count;
    };
    while (offsets.next()) {
    }
    require(
        offsets.status().ok() && groups.empty() && offset_count >= 2,
        "Incomplete SummaryOffset groups");

    std::uint64_t count = 0;
    std::uint64_t first = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t last = 0;
    std::unordered_map<mcap::ChannelId, std::uint64_t> counts;
    std::size_t schema_count = 0;
    std::size_t channel_count = 0;
    mcap::TypedRecordReader data(source, 8, footer.summaryStart);
    data.onSchema = [&](mcap::SchemaPtr schema, mcap::ByteOffset, std::optional<mcap::ByteOffset>) {
        const auto found = schemas.find(schema->id);
        require(
            found != schemas.end() && found->second->name == schema->name &&
                found->second->encoding == schema->encoding && found->second->data == schema->data,
            "Summary Schema differs from Data section");
        ++schema_count;
    };
    data.onChannel = [&](mcap::ChannelPtr channel, mcap::ByteOffset,
                         std::optional<mcap::ByteOffset>) {
        const auto found = channels.find(channel->id);
        require(
            found != channels.end() && found->second->topic == channel->topic &&
                found->second->schemaId == channel->schemaId &&
                found->second->messageEncoding == channel->messageEncoding &&
                found->second->metadata == channel->metadata,
            "Summary Channel differs from Data section");
        ++channel_count;
    };
    data.onMessage = [&](const mcap::Message& message, mcap::ByteOffset,
                         std::optional<mcap::ByteOffset>) {
        require(channels.count(message.channelId) == 1, "Message has no Summary Channel");
        ++counts[message.channelId];
        ++count;
        first = std::min(first, message.logTime);
        last = std::max(last, message.logTime);
    };
    while (data.next()) {
    }
    require(data.status().ok(), data.status().message);
    require(
        count > 0 && count == statistics.messageCount &&
            counts == statistics.channelMessageCounts && first == statistics.messageStartTime &&
            last == statistics.messageEndTime && schema_count == statistics.schemaCount &&
            schema_count == schemas.size() && channel_count == statistics.channelCount &&
            channel_count == channels.size(),
        "Summary statistics differ from actual Data records");
    std::cout << "{\"messages\":" << count << ",\"channels\":" << channel_count
              << ",\"schemas\":" << schema_count << ",\"summary_crc_verified\":true}\n";
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "Usage: check_mcap_summary file.mcap\n";
        return 2;
    }
    try {
        check(argv[1]);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "MCAP Summary validation failed: " << error.what() << '\n';
        return 1;
    }
}
