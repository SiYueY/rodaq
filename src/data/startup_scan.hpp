#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include <rodaq/result.hpp>

#include "data_catalog.hpp"
#include "catalog_state.hpp"

namespace rodaq::data {

struct StartupScanReport {
    std::vector<std::shared_ptr<CatalogEntry>> entries;
    std::uint64_t total_physical_bytes{0};
    std::uint32_t cleaned_tmp{0};
    std::uint32_t cleaned_deleting{0};
    std::uint32_t corrupt_count{0};
    StatusCode health{StatusCode::Ok};
};

// Synchronous, bounded startup scan of <volume>/.rodaq/data/:
// 1. Verifies volume marker and mount identity.
// 2. Enumerates .rodaq/data/ (fail-closed if > options.max_data).
// 3. Pre-checks final Manifest versions before any cleanup.
// 4. Removes stale *.tmp and *.deleting trees with bounded depth/entry caps.
// 5. Parses each final <id>/manifest.json and verifies flat regular-file set
//    and exact physical sizes. Invalid/corrupt final data remain in place
//    for operator diagnostics and are excluded from the normal Catalog.
Result<void> preflight_volume(const CatalogOptions& options);
Result<StartupScanReport> scan_volume(const CatalogOptions& options);

}  // namespace rodaq::data
