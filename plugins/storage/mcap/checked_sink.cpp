#include "checked_sink.hpp"

#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <unistd.h>
#include <utility>

namespace rodaq::mcap_storage {

CheckedSink::CheckedSink(std::uint64_t physical_limit, Write write, EndFault end_fault)
: physical_limit_(physical_limit), write_(std::move(write)), end_fault_(std::move(end_fault)) {
    if (!write_) {
        write_ = [](int fd, const void* bytes, std::size_t count) {
            return ::write(fd, bytes, count);
        };
    }
}

CheckedSink::~CheckedSink() noexcept {
    end();
    if (directory_ >= 0) {
        ::close(directory_);
    }
}

Result<void> CheckedSink::open(int directory, const char* name) {
    if (file_ >= 0 || logical_ != 0 || status_ != StatusCode::Ok) {
        return Status(StatusCode::InvalidState, {});
    }
    file_ = ::openat(directory, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (file_ < 0) {
        fail(errno == EEXIST ? StatusCode::Conflict : StatusCode::Unavailable);
        return Status(status_, {});
    }
    created_ = true;
    directory_ = fcntl(directory, F_DUPFD_CLOEXEC, 0);
    name_ = name;
    if (directory_ < 0 || fstat(file_, &identity_) != 0 || !S_ISREG(identity_.st_mode) ||
        identity_.st_nlink != 1) {
        fail(StatusCode::Unavailable);
        return Status(status_, {});
    }
    return {};
}

void CheckedSink::end() { (void)finish(); }

Result<void> CheckedSink::finish(bool keep_directory) {
    const auto release_directory = [&] {
        if (!keep_directory && directory_ >= 0) {
            ::close(std::exchange(directory_, -1));
        }
    };
    if (file_ < 0) {
        release_directory();
        return {};
    }
    struct stat actual {};
    struct stat named {};
    const bool valid = fstat(file_, &actual) == 0 && actual.st_size >= 0 &&
                       static_cast<std::uint64_t>(actual.st_size) == confirmed_ &&
                       directory_ >= 0 &&
                       fstatat(directory_, name_.c_str(), &named, AT_SYMLINK_NOFOLLOW) == 0 &&
                       S_ISREG(named.st_mode) && named.st_nlink == 1 &&
                       named.st_dev == actual.st_dev && named.st_ino == actual.st_ino;
    const auto file = std::exchange(file_, -1);
    bool closed = ::close(file) == 0;
    try {
        if (end_fault_ && end_fault_() != 0) {
            closed = false;
        }
    } catch (...) {
        closed = false;
    }
    release_directory();
    if (!valid || !closed) {
        const auto error = !valid ? StatusCode::DataLoss : StatusCode::Unavailable;
        fail(error);
        return Status(error, {});
    }
    return {};
}

Result<void> CheckedSink::remove_file() {
    auto removed = [&]() -> Result<void> {
        auto closed = finish(true);
        if (!closed.ok()) {
            return closed.status();
        }
        if (!created_) {
            return {};
        }
        struct stat actual {};
        if (directory_ < 0 ||
            fstatat(directory_, name_.c_str(), &actual, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(actual.st_mode) || actual.st_dev != identity_.st_dev ||
            actual.st_ino != identity_.st_ino || actual.st_nlink != 1) {
            return Status(StatusCode::DataLoss, {});
        }
        if (unlinkat(directory_, name_.c_str(), 0) != 0) {
            return Status(StatusCode::Unavailable, {});
        }
        created_ = false;
        return {};
    }();
    (void)finish();
    return removed;
}

std::uint64_t CheckedSink::size() const { return logical_; }

std::uint64_t CheckedSink::confirmed_bytes() const noexcept { return confirmed_; }

bool CheckedSink::file_created() const noexcept { return created_; }

StatusCode CheckedSink::status() const noexcept { return status_; }

void CheckedSink::fail(StatusCode error) noexcept {
    if (status_ == StatusCode::Ok) {
        status_ = error;
    }
}

void CheckedSink::handleWrite(const std::byte* data, std::uint64_t count) {
    if (count > std::numeric_limits<std::uint64_t>::max() - logical_) {
        logical_ = std::numeric_limits<std::uint64_t>::max();
        fail(StatusCode::ResourceExhausted);
        return;
    }
    logical_ += count;
    if (status_ != StatusCode::Ok || count == 0) {
        return;
    }
    if (file_ < 0 || data == nullptr ||
        count > static_cast<std::uint64_t>(std::numeric_limits<ssize_t>::max())) {
        fail(StatusCode::InvalidArgument);
        return;
    }
    // Reject the entire native write before any filesystem side effect.
    // The limit covers headers, messages and close-time framing alike.
    if (count > physical_limit_ - confirmed_) {
        fail(StatusCode::ResourceExhausted);
        return;
    }
    ssize_t written;
    do {
        written = write_(file_, data, static_cast<std::size_t>(count));
    } while (written < 0 && errno == EINTR);
    if (written < 0) {
        fail(errno == ENOSPC ? StatusCode::ResourceExhausted : StatusCode::Unavailable);
        return;
    }
    if (static_cast<std::uint64_t>(written) > count) {
        fail(StatusCode::DataLoss);
        return;
    }
    confirmed_ += static_cast<std::uint64_t>(written);
    if (static_cast<std::uint64_t>(written) != count) {
        fail(StatusCode::DataLoss);
    }
}

}  // namespace rodaq::mcap_storage
