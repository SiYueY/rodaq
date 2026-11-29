#include "http_response.hpp"

#include "../service_call_executor.hpp"

#include <atomic>
#include <memory>
#include <utility>

namespace rodaq::server {
void apply_common_headers(
    const drogon::HttpResponsePtr& resp, const std::string& request_id, ApiVersion ver) {
    resp->addHeader(
        "RoDAQ-API-Version", std::to_string(ver.major) + "." + std::to_string(ver.minor));
    resp->addHeader("RoDAQ-Request-ID", request_id);
    resp->addHeader("Content-Security-Policy", kCspHeaderValue);
    resp->addHeader("Referrer-Policy", "no-referrer");
    resp->addHeader("X-Content-Type-Options", "nosniff");
    resp->addHeader("X-Frame-Options", "DENY");
}

drogon::HttpResponsePtr make_json_response(
    int http_status, const nlohmann::json& body, const std::string& request_id,
    std::size_t max_response_bytes, ApiVersion ver, std::optional<std::uint32_t> retry_after) {
    std::string dumped = body.dump();
    if (dumped.size() > max_response_bytes) {
        ApiError overflow;
        overflow.http_status = 500;
        overflow.code = "response_too_large";
        overflow.message = "serialized response exceeded max_json_response_bytes";
        overflow.failure_domain = FailureDomain::Process;
        overflow.retryability = Retryability::AfterConditionChange;
        http_status = 500;
        dumped = make_error_envelope(request_id, std::move(overflow), ver).dump();
    }
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setStatusCode(static_cast<drogon::HttpStatusCode>(http_status));
    resp->setContentTypeCodeAndCustomString(drogon::CT_CUSTOM, "application/json; charset=utf-8");
    resp->setBody(std::move(dumped));
    resp->addHeader("Cache-Control", "no-store");
    if (retry_after) {
        resp->addHeader("Retry-After", std::to_string(*retry_after));
    }
    apply_common_headers(resp, request_id, ver);
    return resp;
}

drogon::HttpResponsePtr make_error_http(
    ApiError err, const std::string& request_id, std::size_t max_response_bytes, ApiVersion ver) {
    const int status = err.http_status;
    const auto retry_after = err.retry_after_seconds;
    return make_json_response(
        status, make_error_envelope(request_id, std::move(err), ver), request_id,
        max_response_bytes, ver, retry_after);
}

void dispatch_control_response(
    ControlExecutor& executor, std::chrono::nanoseconds timeout, const std::string& req_id,
    ApiVersion ver, std::size_t max_resp,
    std::function<void(const drogon::HttpResponsePtr&)> http_cb,
    std::function<drogon::HttpResponsePtr()> work_fn) {
    struct ResponseGate {
        std::atomic<bool> sent{false};
        std::function<void(const drogon::HttpResponsePtr&)> cb;

        void send_once(const drogon::HttpResponsePtr& resp) {
            if (sent.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            auto callback = std::move(cb);
            if (callback) {
                callback(resp);
            }
        }
    };
    auto gate = std::make_shared<ResponseGate>();
    gate->cb = std::move(http_cb);

    // Prepare the fallback before admission. The worker may fail while
    // constructing its normal response, including during allocation.
    auto failure_response = make_error_http(
        make_request_error(500, "internal_error", "control execution failed"), req_id, max_resp,
        ver);
    auto timeout_response = make_error_http(
        make_request_error(
            504, "observer_timeout",
            "observer deadline exceeded; refresh authoritative Task state"),
        req_id, max_resp, ver);
    auto submitted = executor.submit(
        timeout,
        [gate, work_fn = std::move(work_fn), failure_response = std::move(failure_response)](
            const std::function<bool()>& try_claim_response) {
            drogon::HttpResponsePtr response;
            try {
                response = work_fn();
            } catch (...) {
                response = failure_response;
            }
            if (try_claim_response()) {
                gate->send_once(response ? response : failure_response);
            }
        },
        [gate, timeout_response = std::move(timeout_response)]() {
            gate->send_once(timeout_response);
        });

    if (!submitted.admitted) {
        gate->send_once(make_error_http(
            make_request_error(
                503, "server_busy", "control execution capacity temporarily saturated"),
            req_id, max_resp, ver));
    }
}

}  // namespace rodaq::server
