#pragma once

#include "error_response.hpp"

#include <chrono>
#include <functional>

#include <drogon/HttpResponse.h>

namespace rodaq::server {

class ControlExecutor;

inline constexpr char kCspHeaderValue[] =
    "default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' data:; "
    "font-src 'self'; connect-src 'self'; object-src 'none'; frame-ancestors 'none'; base-uri "
    "'none'";

void apply_common_headers(
    const drogon::HttpResponsePtr& response, const std::string& request_id,
    ApiVersion version = {});

drogon::HttpResponsePtr make_json_response(
    int status, const nlohmann::json& body, const std::string& request_id,
    std::size_t max_response_bytes, ApiVersion version = {},
    std::optional<std::uint32_t> retry_after = {});

drogon::HttpResponsePtr make_error_http(
    ApiError error, const std::string& request_id, std::size_t max_response_bytes,
    ApiVersion version = {});

void dispatch_control_response(
    ControlExecutor& executor, std::chrono::nanoseconds timeout, const std::string& request_id,
    ApiVersion version, std::size_t max_response_bytes,
    std::function<void(const drogon::HttpResponsePtr&)> callback,
    std::function<drogon::HttpResponsePtr()> work);

}  // namespace rodaq::server
