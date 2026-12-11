#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <rodaq/data/data_service.hpp>
#include <rodaq/result.hpp>

namespace rodaq::server {

// Minimal uncompressed POSIX PAX/USTAR streaming archive adapter directly over
// DataTreeReadHandle. Emits plugin-generated files verbatim at their safe
// relative_path (no outer DataId prefix, no manifest.json), opens at most one
// leaf file at a time, creates no temp files, and uses O(1) bounded memory.
class TarArchiveStream {
public:
    explicit TarArchiveStream(DataTreeReadHandle tree, std::uint64_t mtime_seconds = 0);
    TarArchiveStream(const TarArchiveStream&) = delete;
    TarArchiveStream& operator=(const TarArchiveStream&) = delete;
    TarArchiveStream(TarArchiveStream&&) = delete;
    TarArchiveStream& operator=(TarArchiveStream&&) = delete;
    ~TarArchiveStream() noexcept = default;

    // Pulls up to output.size bytes into output. Returns 0 on clean EOF.
    // Blocking read execution (invokes DataTreeReadHandle::open_file and
    // DataReadHandle::read_at); call on read/download worker capacity only.
    Result<std::size_t> read_next(MutableBytes output);

    // May be called concurrently with read_next; the caller retains this owner
    // and its output buffer until the actual read returns.
    void request_cancel() noexcept;

private:
    enum class Stage { NextFile, EmitBuffer, StreamFile, EmitPadding, EmitTrailer, Done, Failed };

    void prepare_file_headers(const DataFileInfo& file);
    static std::string build_pax_payload(const DataFileInfo& file);
    Result<std::size_t> read_next_impl(MutableBytes output);

    DataTreeReadHandle tree_;
    std::uint64_t mtime_seconds_{0};
    std::atomic<bool> cancelled_{false};
    std::size_t file_index_{0};
    Stage stage_{Stage::NextFile};
    std::vector<std::byte> header_buf_;
    std::size_t header_offset_{0};
    std::optional<DataReadHandle> current_file_;
    std::uint64_t current_file_size_{0};
    std::uint64_t current_file_offset_{0};
    std::size_t padding_remaining_{0};
    std::size_t trailer_remaining_{1024};
};

}  // namespace rodaq::server
