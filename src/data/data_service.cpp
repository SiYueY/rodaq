#include <rodaq/data/data_service.hpp>

#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

#include "data_catalog.hpp"
#include "../persistence/decimal.hpp"

namespace rodaq {

Result<DataId> parse_data_id(std::string_view text) {
    if (text.size() > 22 || text.substr(0, 2) != "d.") {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto value = persistence::unsigned_decimal(text.substr(2));
    return value.ok() && value.value() != 0
               ? Result<DataId>(DataId{value.value()})
               : Result<DataId>(Status(StatusCode::InvalidArgument, {}));
}

Result<DataFileId> parse_data_file_id(std::string_view text) {
    if (text.size() > 12 || text.substr(0, 2) != "f.") {
        return Status(StatusCode::InvalidArgument, {});
    }
    auto value = persistence::unsigned_decimal(text.substr(2));
    if (!value.ok() || value.value() == 0 ||
        value.value() > std::numeric_limits<std::uint32_t>::max()) {
        return Status(StatusCode::InvalidArgument, {});
    }
    return DataFileId{static_cast<std::uint32_t>(value.value())};
}

std::string to_string(DataId id) { return "d." + std::to_string(id.value); }

std::string to_string(DataFileId id) { return "f." + std::to_string(id.value); }

DataService::DataService(std::shared_ptr<data::DataCatalog> catalog) noexcept
: catalog_(std::move(catalog)) {}

Result<std::unique_ptr<DataService>> DataService::create(
    std::shared_ptr<data::DataCatalog> catalog) {
    if (!catalog) {
        return Status(StatusCode::InvalidArgument, {});
    }
    try {
        return std::unique_ptr<DataService>(new DataService(std::move(catalog)));
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::ResourceExhausted, {});
    }
}

Result<DataPage> DataService::query_data(const DataQuery& query) const {
    return catalog_->query(query);
}

Result<DataInfo> DataService::get_data(DataId id) const { return catalog_->get(id); }

Result<DataReadHandle> DataService::acquire_read(DataId id, DataFileId file) {
    return catalog_->acquire(id, file);
}

Result<DataTreeReadHandle> DataService::acquire_tree_read(DataId id) {
    return catalog_->acquire_tree(id);
}

}  // namespace rodaq
