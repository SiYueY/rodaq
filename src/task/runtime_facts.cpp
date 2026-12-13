#include <rodaq/task/runtime.hpp>

#include <cassert>
#include <cmath>
#include <utility>

namespace rodaq {

CurrentSegmentOutput CurrentSegmentOutput::not_observed() noexcept {
    CurrentSegmentOutput value;
    value.state_ = CurrentOutputState::NotObserved;
    return value;
}

CurrentSegmentOutput CurrentSegmentOutput::unknown() noexcept {
    CurrentSegmentOutput value;
    value.state_ = CurrentOutputState::Unknown;
    return value;
}

CurrentSegmentOutput CurrentSegmentOutput::observed(SegmentOutputSnapshot snapshot) {
    CurrentSegmentOutput value;
    value.state_ = CurrentOutputState::Known;
    value.snapshot_ = std::move(snapshot);
    return value;
}

CurrentOutputState CurrentSegmentOutput::state() const noexcept { return state_; }

const SegmentOutputSnapshot* CurrentSegmentOutput::known_snapshot() const noexcept {
    return state_ == CurrentOutputState::Known ? &snapshot_ : nullptr;
}

EndedSegmentOutput EndedSegmentOutput::unknown() noexcept {
    EndedSegmentOutput value;
    value.state_ = EndedOutputState::Unknown;
    return value;
}

EndedSegmentOutput EndedSegmentOutput::observed(OutputSummary summary) {
    EndedSegmentOutput value;
    value.state_ = EndedOutputState::Known;
    value.summary_ = std::move(summary);
    return value;
}

EndedOutputState EndedSegmentOutput::state() const noexcept { return state_; }

const OutputSummary* EndedSegmentOutput::known_summary() const noexcept {
    return state_ == EndedOutputState::Known ? &summary_ : nullptr;
}

StreamReceiveWindow StreamReceiveWindow::from_delta(
    std::uint64_t records, std::uint64_t bytes, std::chrono::nanoseconds elapsed) noexcept {
    StreamReceiveWindow value;
    if (elapsed <= std::chrono::nanoseconds::zero() || (records == 0 && bytes != 0)) {
        return value;
    }
    const auto seconds = std::chrono::duration<long double>(elapsed).count();
    value.state_ = records == 0 ? ReceivingState::Inactive : ReceivingState::Active;
    value.records_per_second_ = static_cast<double>(records / seconds);
    value.logical_bytes_per_second_ = static_cast<double>(bytes / seconds);
    return value;
}

ReceivingState StreamReceiveWindow::state() const noexcept { return state_; }

double StreamReceiveWindow::records_per_second() const noexcept {
    assert(state_ != ReceivingState::NotObserved);
    return records_per_second_;
}

double StreamReceiveWindow::logical_bytes_per_second() const noexcept {
    assert(state_ != ReceivingState::NotObserved);
    return logical_bytes_per_second_;
}

RateFacts RateFacts::unknown() noexcept {
    RateFacts value;
    value.state_ = RateState::Unknown;
    return value;
}

RateFacts RateFacts::from_sample(double per_second) noexcept {
    if (!std::isfinite(per_second) || per_second < 0.0) {
        return unknown();
    }
    RateFacts value;
    value.state_ = RateState::Known;
    value.per_second_ = per_second;
    return value;
}

RateState RateFacts::state() const noexcept { return state_; }

double RateFacts::per_second() const noexcept {
    assert(state_ == RateState::Known);
    return per_second_;
}

}  // namespace rodaq
