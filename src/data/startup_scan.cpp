#include "startup_scan.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <rodaq/logging.hpp>

#include "../persistence/atomic_file.hpp"
#include "../persistence/decimal.hpp"
#include "../persistence/file_descriptor.hpp"
#include "../persistence/json.hpp"
#include "../persistence/safe_tree.hpp"

namespace rodaq::data {
namespace {

using persistence::FileDescriptor;

constexpr std::string_view kExpectedManifestVersion = "4.0";

std::string media_type_for(std::string_view relative_path) {
    if (relative_path.size() >= 5 && relative_path.substr(relative_path.size() - 5) == ".json") {
        return "application/json";
    }
    if (relative_path.size() >= 8 && relative_path.substr(relative_path.size() - 8) == ".parquet") {
        return "application/vnd.apache.parquet";
    }
    if (relative_path.size() >= 4 && relative_path.substr(relative_path.size() - 4) == ".mp4") {
        return "video/mp4";
    }
    return "application/octet-stream";
}

std::string display_name_for(std::string_view relative_path) {
    const auto slash = relative_path.rfind('/');
    if (slash == std::string_view::npos) {
        return std::string(relative_path);
    }
    return std::string(relative_path.substr(slash + 1));
}

std::string make_etag(
    std::uint64_t segment_id, std::uint32_t file_id, std::uint64_t physical_size) {
    return "v1-" + std::to_string(segment_id) + "-" + std::to_string(file_id) + "-" +
           std::to_string(physical_size);
}

bool ends_with(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

bool parse_segment_name(std::string_view stem, std::uint64_t& segment_id) {
    auto parsed = persistence::unsigned_decimal(stem);
    if (!parsed.ok() || parsed.value() == 0) {
        return false;
    }
    segment_id = parsed.value();
    return true;
}

Result<std::string> read_regular_fd_bounded(
    int fd, std::size_t expected_size, std::size_t max_bytes) {
    if (expected_size == 0 || expected_size > max_bytes) {
        return Status(StatusCode::DataLoss, {});
    }
    std::string buffer;
    buffer.resize(expected_size);
    std::size_t offset = 0;
    while (offset < expected_size) {
        ssize_t got = 0;
        do {
            got = pread(
                fd, buffer.data() + offset, expected_size - offset, static_cast<off_t>(offset));
        } while (got < 0 && errno == EINTR);
        if (got < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        if (got == 0) {
            return Status(StatusCode::DataLoss, {});
        }
        offset += static_cast<std::size_t>(got);
    }
    // Check for unexpected trailing growth.
    char extra = 0;
    ssize_t tail = 0;
    do {
        tail = pread(fd, &extra, 1, static_cast<off_t>(expected_size));
    } while (tail < 0 && errno == EINTR);
    if (tail != 0) {
        return Status(StatusCode::DataLoss, {});
    }
    return buffer;
}

}  // namespace

bool same_regular_file(const struct stat& expected, const struct stat& actual) noexcept {
    return S_ISREG(actual.st_mode) && actual.st_nlink == 1 && expected.st_dev == actual.st_dev &&
           expected.st_ino == actual.st_ino && expected.st_size == actual.st_size &&
           expected.st_mtim.tv_sec == actual.st_mtim.tv_sec &&
           expected.st_mtim.tv_nsec == actual.st_mtim.tv_nsec;
}

bool same_segment_directory(const struct stat& expected, const struct stat& actual) noexcept {
    return S_ISDIR(actual.st_mode) && expected.st_dev == actual.st_dev &&
           expected.st_ino == actual.st_ino;
}

Result<FileDescriptor> open_final_directory(
    const std::shared_ptr<ManagedVolume>& volume, std::uint64_t segment) {
    auto valid = volume->verify();
    if (!valid.ok()) {
        return valid.status();
    }
    auto parent = volume->open_data_directory();
    if (!parent.ok()) {
        return parent.status();
    }
    const auto name = std::to_string(segment);
    return persistence::open_beneath_dir(parent.value().get(), name, 1);
}

Result<std::shared_ptr<CatalogEntry>> verify_final_data(
    const CatalogOptions& options, std::uint64_t segment_id) {
    try {
        auto directory = open_final_directory(options.volume, segment_id);
        if (!directory.ok()) {
            return directory.status();
        }
        struct stat dir_stat {};
        if (fstat(directory.value().get(), &dir_stat) != 0 || !S_ISDIR(dir_stat.st_mode)) {
            return Status(StatusCode::DataLoss, {});
        }
        struct stat manifest_stat {};
        auto manifest_fd = persistence::open_beneath_regular(
            directory.value().get(), "manifest.json", 1, &manifest_stat);
        if (!manifest_fd.ok()) {
            return manifest_fd.status();
        }
        if (manifest_stat.st_size <= 0 ||
            static_cast<std::uint64_t>(manifest_stat.st_size) > options.manifest.max_bytes) {
            return Status(StatusCode::DataLoss, {});
        }
        auto bytes = read_regular_fd_bounded(
            manifest_fd.value().get(), static_cast<std::size_t>(manifest_stat.st_size),
            options.manifest.max_bytes);
        if (!bytes.ok()) {
            return bytes.status();
        }
        auto manifest = decode_manifest(bytes.value(), options.manifest);
        if (!manifest.ok()) {
            return manifest.status();
        }
        const auto& m = manifest.value();
        if (m.identity.segment_id != segment_id ||
            !(m.identity.volume_id == options.volume->identity()) ||
            m.output_summary.output_units == 0 || m.output_summary.output_failures != 0 ||
            std::any_of(m.input_coverage.begin(), m.input_coverage.end(), [](const auto& item) {
                return item.accepted == 0 || item.consumed != item.accepted ||
                       item.known_unconsumed != 0 || item.unknown != 0;
            })) {
            return Status(StatusCode::DataLoss, {});
        }

        // Bounded safe-tree reverse completeness scan via openat2.
        const auto tree_limits = safe_tree_limits_from(options.manifest);
        auto scanned = persistence::scan_safe_tree(
            directory.value().get(), tree_limits, /*allow_root_manifest=*/true);
        if (!scanned.ok()) {
            return scanned.status();
        }
        const auto& tree = scanned.value();
        if (!tree.root_manifest || !same_regular_file(manifest_stat, *tree.root_manifest) ||
            tree.files.size() != m.files.size()) {
            return Status(StatusCode::DataLoss, {});
        }

        auto entry = std::make_shared<CatalogEntry>();
        entry->directory = dir_stat;
        entry->manifest = manifest_stat;
        entry->config_version = m.identity.config_version;

        // m.files and tree.files are both bytewise-sorted; verify exact 1-to-1 match.
        std::uint64_t total_physical = static_cast<std::uint64_t>(manifest_stat.st_size);
        entry->files.reserve(m.files.size());
        entry->info.files.reserve(m.files.size());

        for (std::size_t i = 0; i < m.files.size(); ++i) {
            const auto& declared = m.files[i];
            const auto& actual = tree.files[i];
            if (actual.relative_path != declared.relative_path || actual.identity.st_size < 0 ||
                static_cast<std::uint64_t>(actual.identity.st_size) != declared.physical_size) {
                return Status(StatusCode::DataLoss, {});
            }
            if (declared.physical_size >
                std::numeric_limits<std::uint64_t>::max() - total_physical) {
                return Status(StatusCode::DataLoss, {});
            }
            total_physical += declared.physical_size;
            entry->files.push_back(CatalogFile{declared.relative_path, actual.identity});
            const auto file_id = static_cast<std::uint32_t>(i + 1);
            entry->info.files.push_back(DataFileInfo{
                DataFileId{file_id},
                declared.relative_path,
                display_name_for(declared.relative_path),
                declared.physical_size,
                media_type_for(declared.relative_path),
                make_etag(segment_id, file_id, declared.physical_size),
            });
        }

        auto& summary = entry->info.summary;
        summary.data_id = DataId{segment_id};
        summary.task_id = m.identity.task_id;
        summary.pipeline_id = m.identity.pipeline_id;
        summary.segment_id = segment_id;
        summary.committed_at = m.identity.committed_at;
        summary.recording_range = {m.recording_begin_ns, m.recording_end_ns};
        summary.receive_wall_time_range = {
            WallTime{std::chrono::nanoseconds{m.min_receive_realtime}},
            WallTime{std::chrono::nanoseconds{m.max_receive_realtime}},
        };
        summary.format = m.identity.format;
        summary.logical_bytes = m.logical_bytes;
        summary.physical_bytes = total_physical;
        summary.data_impact = DataImpact::None;
        entry->info.output_summary = m.output_summary;

        // Single projection (§6.3): join Manifest descriptors with input_coverage by stream_id.
        if (m.descriptors.size() != m.input_coverage.size()) {
            return Status(StatusCode::DataLoss, {});
        }
        entry->info.coverage.reserve(m.input_coverage.size());
        for (const auto& cov : m.input_coverage) {
            const auto desc = std::find_if(
                m.descriptors.begin(), m.descriptors.end(),
                [&](const auto& item) { return item.stream_id == cov.stream_id; });
            if (desc == m.descriptors.end()) {
                return Status(StatusCode::DataLoss, {});
            }
            entry->info.coverage.push_back(DataStreamCoverage{
                cov.stream_id,
                desc->channel_name,
                desc->schema_name,
                cov.accepted,
                cov.consumed,
                cov.known_unconsumed,
                cov.unknown,
                cov.first_sequence,
                cov.last_sequence,
            });
        }
        return entry;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

namespace {

enum class ScanMode { Preflight, Recover };

Result<StartupScanReport> scan_volume_impl(const CatalogOptions& options, ScanMode mode) {
    if (!options.volume || !validate_manifest_limits(options.manifest).ok() ||
        options.max_data == 0 || options.max_data > 65536) {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto verified = options.volume->verify();
    if (!verified.ok()) {
        return verified.status();
    }
    try {
        auto opened_parent = options.volume->open_data_directory();
        if (!opened_parent.ok()) {
            return opened_parent.status();
        }
        auto parent = std::move(opened_parent.value());
        FileDescriptor dup_fd(openat(parent.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dup_fd.get() < 0) {
            return Status(StatusCode::Unavailable, {});
        }
        const auto close_dir = [](DIR* value) noexcept { (void)closedir(value); };
        std::unique_ptr<DIR, decltype(close_dir)> entries(fdopendir(dup_fd.get()), close_dir);
        if (!entries) {
            return Status(StatusCode::Unavailable, {});
        }
        (void)dup_fd.release();

        std::vector<std::string> names;
        errno = 0;
        while (const auto* item = readdir(entries.get())) {
            const std::string_view name(item->d_name);
            if (name == "." || name == "..") {
                continue;
            }
            if (names.size() >= options.max_data) {
                return Status(
                    StatusCode::ResourceExhausted, "Data directory exceeds max_data_per_volume");
            }
            names.emplace_back(name);
            errno = 0;
        }
        if (errno != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        entries.reset();
        std::sort(names.begin(), names.end());

        StartupScanReport report;
        bool modified_parent = false;
        const auto tree_limits = safe_tree_limits_from(options.manifest);

        // Pre-check format_version on existing final data BEFORE performing any
        // .tmp / .deleting cleanup so an incompatible legacy volume is never mutated on disk.
        for (const auto& name : names) {
            std::uint64_t segment_id = 0;
            if (!parse_segment_name(name, segment_id)) {
                continue;
            }
            auto dir_fd = persistence::open_beneath_dir(parent.get(), name, 1);
            if (!dir_fd.ok()) {
                return Status(StatusCode::DataLoss, "Cannot verify final Manifest directory");
            }
            struct stat mstat {};
            auto mfd =
                persistence::open_beneath_regular(dir_fd.value().get(), "manifest.json", 1, &mstat);
            if (!mfd.ok() || mstat.st_size <= 0 ||
                static_cast<std::uint64_t>(mstat.st_size) > options.manifest.max_bytes) {
                return Status(StatusCode::DataLoss, "Cannot verify final Manifest version");
            }
            auto bytes = read_regular_fd_bounded(
                mfd.value().get(), static_cast<std::size_t>(mstat.st_size),
                options.manifest.max_bytes);
            if (!bytes.ok()) {
                return bytes.status();
            }
            const std::size_t max_nodes =
                std::max<std::size_t>(65536, options.manifest.max_bytes / 2);
            auto parsed =
                persistence::parse_json(bytes.value(), {options.manifest.max_bytes, 48, max_nodes});
            if (!parsed.ok() || !parsed.value().is_object() ||
                !parsed.value().contains("format_version") ||
                !parsed.value().at("format_version").is_string()) {
                return Status(StatusCode::DataLoss, "Final Manifest version is unprovable");
            }
            const auto& version = parsed.value().at("format_version").get_ref<const std::string&>();
            if (version != kExpectedManifestVersion) {
                std::string safe_version;
                safe_version.reserve(std::min<std::size_t>(version.size(), 64));
                for (const unsigned char ch : version) {
                    if (safe_version.size() == 64) {
                        break;
                    }
                    safe_version.push_back(ch >= 0x20 && ch <= 0x7e ? static_cast<char>(ch) : '?');
                }
                const std::string msg =
                    "Startup scan aborted: incompatible Data manifest format_version '" +
                    safe_version + "' in segment " + name +
                    " (expected '4.0'); existing volume data left untouched. Select a new volume "
                    "or back up and re-initialize.";
                logging::write(logging::Level::Error, {}, msg);
                return Status(StatusCode::Unavailable, msg);
            }
        }

        if (mode == ScanMode::Preflight) {
            auto current = options.volume->verify();
            if (!current.ok()) {
                return current.status();
            }
            return report;
        }

        for (const auto& name : names) {
            std::uint64_t segment_id = 0;
            if (ends_with(name, ".tmp") &&
                parse_segment_name(std::string_view(name).substr(0, name.size() - 4), segment_id)) {
                auto removed = persistence::remove_safe_tree_bounded(
                    parent.get(), name.c_str(), tree_limits, persistence::CleanupTreeKind::Staging,
                    options.manifest.max_bytes);
                if (!removed.ok()) {
                    logging::write(
                        logging::Level::Error, {},
                        "Startup scan failed to remove stale staging directory: " + name);
                    return removed.status();
                }
                ++report.cleaned_tmp;
                modified_parent = true;
                continue;
            }
            if (ends_with(name, ".deleting") &&
                parse_segment_name(std::string_view(name).substr(0, name.size() - 9), segment_id)) {
                auto removed = persistence::remove_safe_tree_bounded(
                    parent.get(), name.c_str(), tree_limits, persistence::CleanupTreeKind::Deleting,
                    options.manifest.max_bytes);
                if (!removed.ok()) {
                    logging::write(
                        logging::Level::Error, {},
                        "Startup scan failed to remove deleting directory: " + name);
                    return removed.status();
                }
                ++report.cleaned_deleting;
                modified_parent = true;
                continue;
            }
            if (!parse_segment_name(name, segment_id)) {
                ++report.corrupt_count;
                logging::write(
                    logging::Level::Warning, {},
                    "Startup scan ignored unexpected data entry: " + name);
                continue;
            }
            auto entry = verify_final_data(options, segment_id);
            if (!entry.ok()) {
                if (entry.status().code() == StatusCode::DataLoss) {
                    ++report.corrupt_count;
                    logging::write(
                        logging::Level::Warning, {},
                        "Startup scan skipped corrupt final data: " + name);
                    continue;
                }
                return entry.status();
            }
            const auto bytes = entry.value()->info.summary.physical_bytes;
            if (bytes > std::numeric_limits<std::uint64_t>::max() - report.total_physical_bytes) {
                return Status(StatusCode::ResourceExhausted, {});
            }
            report.total_physical_bytes += bytes;
            report.entries.push_back(std::move(entry.value()));
        }

        if (modified_parent && fsync(parent.get()) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        verified = options.volume->verify();
        if (!verified.ok()) {
            return verified.status();
        }
        return report;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

}  // namespace

Result<void> preflight_volume(const CatalogOptions& options) {
    auto result = scan_volume_impl(options, ScanMode::Preflight);
    return result.ok() ? Result<void>{} : Result<void>(result.status());
}

Result<StartupScanReport> scan_volume(const CatalogOptions& options) {
    return scan_volume_impl(options, ScanMode::Recover);
}

}  // namespace rodaq::data
