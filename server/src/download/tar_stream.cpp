#include "tar_stream.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <utility>
#include <string>
#include <string_view>

namespace rodaq::server {
namespace {

constexpr std::size_t kTarBlockSize = 512;
constexpr std::uint64_t kMaxUstarOctalSize = 077777777777ULL;  // 8 GiB - 1

std::size_t pad_to_block(std::size_t size) noexcept {
    const std::size_t rem = size % kTarBlockSize;
    return rem == 0 ? 0 : (kTarBlockSize - rem);
}

std::uint64_t pad_to_block_u64(std::uint64_t size) noexcept {
    const std::uint64_t rem = size % kTarBlockSize;
    return rem == 0 ? 0 : (kTarBlockSize - rem);
}

bool needs_pax_path(std::string_view path) noexcept {
    if (path.size() > 100) {
        return true;
    }
    return std::any_of(
        path.begin(), path.end(), [](unsigned char ch) { return ch < 0x20 || ch >= 0x7f; });
}

std::string make_pax_record(std::string_view key, std::string_view value) {
    // Format: "<len> <key>=<value>\n"
    const std::size_t body_len = 1 + key.size() + 1 + value.size() + 1;
    std::size_t total_len = body_len + 1;
    for (;;) {
        const std::string digits = std::to_string(total_len);
        const std::size_t next_len = digits.size() + body_len;
        if (next_len == total_len) {
            std::string record;
            record.reserve(total_len);
            record.append(digits);
            record.push_back(' ');
            record.append(key);
            record.push_back('=');
            record.append(value);
            record.push_back('\n');
            return record;
        }
        total_len = next_len;
    }
}

void write_octal(char* dst, std::size_t width, std::uint64_t value) noexcept {
    if (width == 0) {
        return;
    }
    dst[width - 1] = '\0';
    for (std::size_t i = width - 1; i > 0; --i) {
        dst[i - 1] = static_cast<char>('0' + (value & 7U));
        value >>= 3U;
    }
}

std::array<std::byte, kTarBlockSize> make_ustar_header(
    std::string_view name, std::uint64_t size, std::uint64_t mtime_seconds, char typeflag) {
    std::array<std::byte, kTarBlockSize> block{};
    auto* raw = reinterpret_cast<char*>(block.data());

    // For a PAX path override the legacy header contains a fixed safe placeholder.
    const std::string_view short_name = needs_pax_path(name) ? "entry" : name;
    std::memcpy(raw + 0, short_name.data(), short_name.size());

    // Mode (offset 100, 8 bytes): 0000644
    write_octal(raw + 100, 8, 0644U);
    // UID (offset 108, 8 bytes): 0000000
    write_octal(raw + 108, 8, 0U);
    // GID (offset 116, 8 bytes): 0000000
    write_octal(raw + 116, 8, 0U);
    // Size (offset 124, 12 bytes): octal size (0 if >8GiB; PAX 'size' overrides)
    write_octal(raw + 124, 12, size <= kMaxUstarOctalSize ? size : 0U);
    // Mtime (offset 136, 12 bytes)
    write_octal(raw + 136, 12, mtime_seconds <= kMaxUstarOctalSize ? mtime_seconds : 0U);
    // Checksum placeholder (offset 148, 8 spaces)
    std::memset(raw + 148, ' ', 8);
    // Typeflag (offset 156, 1 byte)
    raw[156] = typeflag;
    // Magic (offset 257, 6 bytes): "ustar\0"
    std::memcpy(raw + 257, "ustar", 6);
    // Version (offset 263, 2 bytes): "00"
    raw[263] = '0';
    raw[264] = '0';

    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < kTarBlockSize; ++i) {
        sum += static_cast<unsigned char>(block[i]);
    }
    write_octal(raw + 148, 7, sum);
    raw[155] = ' ';
    return block;
}

}  // namespace

std::string TarArchiveStream::build_pax_payload(const DataFileInfo& file) {
    std::string pax;
    if (needs_pax_path(file.relative_path)) {
        pax += make_pax_record("path", file.relative_path);
    }
    if (file.size > kMaxUstarOctalSize) {
        pax += make_pax_record("size", std::to_string(file.size));
    }
    return pax;
}

TarArchiveStream::TarArchiveStream(DataTreeReadHandle tree, std::uint64_t mtime_seconds)
: tree_(std::move(tree)), mtime_seconds_(mtime_seconds) {}

void TarArchiveStream::request_cancel() noexcept {
    cancelled_.store(true);
    // The tree's shared cancellation state propagates to every child. Only
    // the worker may access current_file_ or advance the archive cursor.
    tree_.request_cancel();
}

void TarArchiveStream::prepare_file_headers(const DataFileInfo& file) {
    header_buf_.clear();
    header_offset_ = 0;

    const std::string pax = build_pax_payload(file);
    if (!pax.empty()) {
        const auto pax_hdr = make_ustar_header("PaxHeaders/entry", pax.size(), mtime_seconds_, 'x');
        header_buf_.insert(header_buf_.end(), pax_hdr.begin(), pax_hdr.end());
        const auto* pax_bytes = reinterpret_cast<const std::byte*>(pax.data());
        header_buf_.insert(header_buf_.end(), pax_bytes, pax_bytes + pax.size());
        header_buf_.insert(header_buf_.end(), pad_to_block(pax.size()), std::byte{0});
    }

    const auto file_hdr = make_ustar_header(file.relative_path, file.size, mtime_seconds_, '0');
    header_buf_.insert(header_buf_.end(), file_hdr.begin(), file_hdr.end());
}

Result<std::size_t> TarArchiveStream::read_next(MutableBytes output) {
    if (cancelled_.load() || stage_ == Stage::Failed) {
        return Status(StatusCode::InvalidState, {});
    }
    try {
        auto result = read_next_impl(output);
        if (!result.ok()) {
            stage_ = Stage::Failed;
        }
        return result;
    } catch (const std::bad_alloc&) {
        stage_ = Stage::Failed;
        return Status(StatusCode::ResourceExhausted, {});
    } catch (...) {
        stage_ = Stage::Failed;
        return Status(StatusCode::Internal, {});
    }
}

Result<std::size_t> TarArchiveStream::read_next_impl(MutableBytes output) {
    if (!output.data && output.size != 0) {
        return Status(StatusCode::InvalidArgument, {});
    }
    if (output.size == 0 || stage_ == Stage::Done) {
        return std::size_t{0};
    }

    std::size_t written = 0;
    while (written < output.size && stage_ != Stage::Done) {
        if (cancelled_.load()) {
            return Status(StatusCode::InvalidState, {});
        }
        const std::size_t remaining_out = output.size - written;
        switch (stage_) {
            case Stage::NextFile: {
                const auto& files = tree_.files();
                if (file_index_ >= files.size()) {
                    stage_ = Stage::EmitTrailer;
                    break;
                }
                const auto& file = files[file_index_];
                auto opened = tree_.open_file(file.file_id);
                if (!opened.ok()) {
                    return opened.status();
                }
                current_file_.emplace(std::move(opened.value()));
                current_file_size_ = file.size;
                current_file_offset_ = 0;
                padding_remaining_ = static_cast<std::size_t>(pad_to_block_u64(file.size));
                prepare_file_headers(file);
                ++file_index_;
                stage_ = Stage::EmitBuffer;
                break;
            }
            case Stage::EmitBuffer: {
                const std::size_t avail = header_buf_.size() - header_offset_;
                const std::size_t take = std::min(remaining_out, avail);
                std::memcpy(output.data + written, header_buf_.data() + header_offset_, take);
                header_offset_ += take;
                written += take;
                if (header_offset_ == header_buf_.size()) {
                    header_buf_.clear();
                    header_offset_ = 0;
                    if (current_file_size_ == 0) {
                        current_file_.reset();
                        stage_ = Stage::NextFile;
                    } else {
                        stage_ = Stage::StreamFile;
                    }
                }
                break;
            }
            case Stage::StreamFile: {
                const std::uint64_t left = current_file_size_ - current_file_offset_;
                const std::size_t want =
                    static_cast<std::size_t>(std::min<std::uint64_t>(remaining_out, left));
                auto got = current_file_->read_at(
                    current_file_offset_, MutableBytes{output.data + written, want});
                if (!got.ok()) {
                    return got.status();
                }
                if (got.value() == 0) {
                    return Status(StatusCode::DataLoss, "Unexpected EOF while streaming TAR entry");
                }
                current_file_offset_ += got.value();
                written += got.value();
                if (current_file_offset_ == current_file_size_) {
                    current_file_.reset();
                    stage_ = padding_remaining_ > 0 ? Stage::EmitPadding : Stage::NextFile;
                }
                break;
            }
            case Stage::EmitPadding: {
                const std::size_t take = std::min(remaining_out, padding_remaining_);
                std::memset(output.data + written, 0, take);
                padding_remaining_ -= take;
                written += take;
                if (padding_remaining_ == 0) {
                    stage_ = Stage::NextFile;
                }
                break;
            }
            case Stage::EmitTrailer: {
                const std::size_t take = std::min(remaining_out, trailer_remaining_);
                std::memset(output.data + written, 0, take);
                trailer_remaining_ -= take;
                written += take;
                if (trailer_remaining_ == 0) {
                    stage_ = Stage::Done;
                }
                break;
            }
            case Stage::Done:
                break;
            case Stage::Failed:
                return Status(StatusCode::InvalidState, {});
        }
    }
    if (cancelled_.load()) {
        return Status(StatusCode::InvalidState, {});
    }
    return written;
}

}  // namespace rodaq::server
