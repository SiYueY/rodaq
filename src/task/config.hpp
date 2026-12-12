#pragma once

#include <rodaq/task/config.hpp>

#include "../persistence/json.hpp"

namespace rodaq::task {

Result<void> validate_task_config(
    const TaskConfig& config, const TaskConfigLimits& limits = {}, bool require_ids = false);
// ID-complete persistence/active-document encoding (require_ids=true). Distinct
// from the portable export_task_config, which strips all Core-assigned IDs.
Result<std::string> encode_id_complete_config(
    const TaskConfig& config, const TaskConfigLimits& limits = {});
bool equal_task_config(const TaskConfig& left, const TaskConfig& right) noexcept;

}  // namespace rodaq::task
