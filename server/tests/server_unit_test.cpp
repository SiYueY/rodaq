#include "api/dto.hpp"
#include "api/error_response.hpp"
#include "api/http_response.hpp"
#include "api/json_codec.hpp"
#include "config.hpp"
#include "download/download_registry.hpp"
#include "download/download_session.hpp"
#include "server_app.hpp"
#include "service_call_executor.hpp"
#include "static_assets.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <stdexcept>
#include <mutex>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace {

using namespace std::chrono_literals;
namespace fs = std::filesystem;
using namespace rodaq::server;

TEST(ServerDataImpact, DistinguishesUnconsumedInputFromOutputFailure) {
    EXPECT_EQ(
        to_wire_string(rodaq::DataImpact::AcceptedKnownUnconsumed), "accepted_known_unconsumed");
    EXPECT_EQ(to_wire_string(rodaq::DataImpact::OutputFailure), "output_failure");
}

void write_file(const fs::path& path, const std::string& content) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file << content;
    file.close();
    if (!file) {
        throw std::runtime_error("failed to write test fixture");
    }
}

struct TempDir {
    fs::path path;

    explicit TempDir(const std::string& tag) {
        path = fs::temp_directory_path() /
               ("rodaq-server-unit-" + tag + "-" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

TEST(ServerConfigTest, ParsesDefaultsAndRejectsNonLoopbackOrUnknownFields) {
    const std::string valid_json = R"({
        "format_version": "1.0",
        "http": { "listen_address": "127.0.0.1", "port": 18080, "recommended_polling_floor_ms": 500 },
        "execution": { "control_workers": 2, "control_queue": 32 },
        "timeouts": { "query_ms": 2000, "mutation_acceptance_ms": 4000, "shutdown_ms": 15000 }
    })";
    auto cfg = parse_server_config_json(valid_json);
    ASSERT_TRUE(cfg.ok()) << cfg.status().message();
    EXPECT_EQ(cfg.value().http.listen_address, "127.0.0.1");
    EXPECT_EQ(cfg.value().http.port, 18080);
    EXPECT_EQ(cfg.value().allowed_hosts.count("127.0.0.1:18080"), 1u);
    EXPECT_EQ(cfg.value().allowed_hosts.count("localhost:18080"), 1u);
    EXPECT_EQ(cfg.value().allowed_origins.count("http://127.0.0.1:18080"), 1u);
    EXPECT_EQ(cfg.value().allowed_origins.count("http://localhost:18080"), 1u);

    const auto non_loopback = parse_server_config_json(R"({
        "format_version": "1.0",
        "http": { "listen_address": "0.0.0.0", "port": 8080 }
    })");
    EXPECT_FALSE(non_loopback.ok());

    const auto unknown = parse_server_config_json(R"({
        "format_version": "1.0",
        "extra": true
    })");
    EXPECT_FALSE(unknown.ok());

    const auto bad_timeout = parse_server_config_json(R"({
        "format_version": "1.0",
        "timeouts": {
            "mutation_acceptance_ms": 10000,
            "shutdown_ms": 8000
        }
    })");
    EXPECT_FALSE(bad_timeout.ok());
}

TEST(ServerConfigTest, LocalDefaultsInitializeOrReuseWithoutResettingPartialData) {
    TempDir tmp("local");
    const auto prefix = tmp.path / "package";
    const auto data = tmp.path / "data";
    write_file(prefix / "share/rodaq/web/index.html", "<html></html>");
    write_file(
        prefix / "share/rodaq/web/web_manifest.json",
        R"({"web_build_id":"test","api_major":3,"api_minor_min":0})");
    fs::create_directories(prefix / "lib/rodaq/plugins");
    auto initial = make_local_deployment(prefix, data, 18080);
    ASSERT_TRUE(initial.ok()) << initial.status().message();
    EXPECT_EQ(initial.value().daq.mode, rodaq::DaqOpenMode::Initialize);
    EXPECT_EQ(initial.value().server.http.listen_address, "127.0.0.1");
    EXPECT_EQ(initial.value().server.http.port, 18080);
    EXPECT_EQ(initial.value().daq.allowed_backends.size(), 2U);
    write_file(data / "volume/preserved", "recording");
    EXPECT_FALSE(make_local_deployment(prefix, data).ok());
    EXPECT_TRUE(fs::exists(data / "volume/preserved"));
    write_file(data / "state/preserved", "state");
    auto existing = make_local_deployment(prefix, data);
    ASSERT_TRUE(existing.ok());
    EXPECT_EQ(existing.value().daq.mode, rodaq::DaqOpenMode::Existing);
    EXPECT_TRUE(fs::exists(data / "volume/preserved"));
    EXPECT_FALSE(make_local_deployment(prefix / "missing", data).ok());
}

TEST(ServerConfigTest, DerivesReservationFromFullManifestBudgetWithoutOverflow) {
    TempDir dir("deployment-capacity");
    const auto path = dir.path / "deployment.json";
    auto doc = nlohmann::json::parse(R"({
        "format_version": "2.0",
        "server": {
            "format_version": "1.0"
        },
        "daq": {
            "state_root": "/tmp/rodaq-state",
            "volume_root": "/tmp/rodaq-volume",
            "allowed_backends": []
        }
    })");
    const auto load = [&] {
        std::ofstream(path, std::ios::binary) << doc.dump();
        return load_deployment_config(path);
    };
    auto defaults = load();
    ASSERT_TRUE(defaults.ok()) << defaults.status().message();
    ASSERT_EQ(defaults.value().daq.profiles.size(), 1U);
    EXPECT_EQ(defaults.value().daq.volume.max_commit_bytes, 2ULL * 1024 * 1024 * 1024);
    EXPECT_EQ(defaults.value().daq.profiles[0].segment_reservation_bytes, 513ULL * 1024 * 1024);

    auto& profiles = doc["daq"]["profiles"];
    profiles = nlohmann::json::array(
        {{{"name", "custom"},
          {"max_segment_physical_bytes", 1048576},
          {"max_manifest_bytes", 524288}}});
    auto custom = load();
    ASSERT_TRUE(custom.ok()) << custom.status().message();
    EXPECT_EQ(custom.value().daq.profiles[0].max_manifest_bytes, 524288U);
    EXPECT_EQ(custom.value().daq.profiles[0].segment_reservation_bytes, 1572864U);

    profiles[0]["segment_reservation_bytes"] = 2097152;
    auto explicit_reservation = load();
    ASSERT_TRUE(explicit_reservation.ok());
    EXPECT_EQ(explicit_reservation.value().daq.profiles[0].segment_reservation_bytes, 2097152U);

    profiles[0].erase("segment_reservation_bytes");
    profiles[0]["max_segment_physical_bytes"] = std::numeric_limits<std::uint64_t>::max();
    auto overflow = load();
    EXPECT_EQ(overflow.status().code(), rodaq::StatusCode::InvalidArgument);
}

TEST(BoundedJsonCodecTest, EnforcesSizeDepthUint64AndRfc3339) {
    const auto deep = parse_bounded_json("[[[[[1]]]]]", {1024, 3});
    EXPECT_FALSE(deep.ok);
    EXPECT_EQ(deep.error.code, "too_large");

    const auto dup = parse_bounded_json(R"({"a":1,"a":2})", {1024, 16});
    EXPECT_FALSE(dup.ok);
    const auto escaped_dup = parse_bounded_json(R"({"nested":{"a":1,"\u0061":2}})", {1024, 16});
    EXPECT_FALSE(escaped_dup.ok);

    const auto big = parse_u64_decimal("18446744073709551615");
    ASSERT_TRUE(big.has_value());
    EXPECT_EQ(*big, 18446744073709551615ULL);
    EXPECT_FALSE(parse_u64_decimal("01").has_value());
    EXPECT_FALSE(parse_u64_decimal("-1").has_value());
    EXPECT_FALSE(parse_u64_decimal("18446744073709551616").has_value());

    const auto parsed_ts = parse_rfc3339_utc("2026-11-27T12:34:56.123456789Z");
    ASSERT_TRUE(parsed_ts.has_value());
    EXPECT_EQ(format_rfc3339_utc(*parsed_ts), "2026-11-27T12:34:56.123456789Z");
    EXPECT_EQ(format_rfc3339_utc(rodaq::WallTime::max()), "2262-04-11T23:47:16.854775807Z");
    EXPECT_EQ(format_rfc3339_utc(rodaq::WallTime::min()), "1677-09-21T00:12:43.145224192Z");
    EXPECT_EQ(format_rfc3339_utc(rodaq::WallTime{}), "1970-01-01T00:00:00Z");
    EXPECT_FALSE(parse_rfc3339_utc("2026-11-27 12:34:56Z").has_value());
    for (const auto invalid :
         {"2026-02-29T00:00:00Z", "2026-02-31T00:00:00Z", "2026-04-31T00:00:00Z",
          "2100-02-29T00:00:00Z", "1969-12-31T23:59:59Z", "2262-04-11T23:47:16.854775808Z"}) {
        EXPECT_FALSE(parse_rfc3339_utc(invalid).has_value()) << invalid;
    }
    for (const auto valid :
         {"1970-01-01T00:00:00Z", "2000-02-29T00:00:00Z", "2024-02-29T00:00:00Z",
          "2262-04-11T23:47:16.854775807Z"}) {
        const auto ts = parse_rfc3339_utc(valid);
        ASSERT_TRUE(ts.has_value()) << valid;
        EXPECT_EQ(format_rfc3339_utc(*ts), valid);
    }
}

TEST(RangeAndDispositionTest, ParsesRfc9110SingleRangeIfRangeAndSanitizesFilename) {
    const auto full = parse_single_byte_range("", 1000);
    EXPECT_EQ(full.status, RangeParseStatus::NoRange);
    EXPECT_EQ(full.range.length, 1000u);
    EXPECT_FALSE(full.range.partial);

    const auto closed = parse_single_byte_range("bytes=10-29", 1000);
    EXPECT_EQ(closed.status, RangeParseStatus::Ok);
    EXPECT_EQ(closed.range.start, 10u);
    EXPECT_EQ(closed.range.end, 29u);
    EXPECT_EQ(closed.range.length, 20u);
    EXPECT_TRUE(closed.range.partial);

    const auto open = parse_single_byte_range("bytes=990-", 1000);
    EXPECT_EQ(open.status, RangeParseStatus::Ok);
    EXPECT_EQ(open.range.start, 990u);
    EXPECT_EQ(open.range.end, 999u);
    EXPECT_EQ(open.range.length, 10u);

    const auto suffix = parse_single_byte_range("bytes=-50", 1000);
    EXPECT_EQ(suffix.status, RangeParseStatus::Ok);
    EXPECT_EQ(suffix.range.start, 950u);
    EXPECT_EQ(suffix.range.end, 999u);
    EXPECT_EQ(suffix.range.length, 50u);

    EXPECT_EQ(
        parse_single_byte_range("bytes=0-10, 20-30", 1000).status,
        RangeParseStatus::MultipleRanges);
    EXPECT_EQ(
        parse_single_byte_range("bytes=1000-1005", 1000).status, RangeParseStatus::Unsatisfiable);
    EXPECT_EQ(parse_single_byte_range("bytes=20-10", 1000).status, RangeParseStatus::Malformed);

    EXPECT_TRUE(if_range_matches_etag("\"abc123\"", "abc123"));
    EXPECT_FALSE(if_range_matches_etag("W/\"abc123\"", "abc123"));
    EXPECT_FALSE(if_range_matches_etag("\"other\"", "abc123"));

    const auto disp = build_content_disposition("../../evil\r\nname/file.mcap");
    EXPECT_EQ(disp.find(".."), std::string::npos);
    EXPECT_EQ(disp.find('\r'), std::string::npos);
    EXPECT_EQ(disp.find('\n'), std::string::npos);
    EXPECT_NE(disp.find("attachment; filename=\""), std::string::npos);
}

TEST(ControlExecutorTest, ThrowingControlWorkCompletesWithOneStructuredError) {
    ExecutionConfig options;
    auto executor = ControlExecutor::create(options);
    ASSERT_TRUE(executor.ok());
    std::promise<drogon::HttpResponsePtr> reply;
    auto result = reply.get_future();
    std::atomic<unsigned> calls{0};
    dispatch_control_response(
        *executor.value(), 1s, "req-exception", {}, 4096,
        [&](const auto& response) {
            if (calls.fetch_add(1) == 0) {
                reply.set_value(response);
            }
        },
        []() -> drogon::HttpResponsePtr { throw std::runtime_error("private diagnostic"); });
    ASSERT_EQ(result.wait_for(2s), std::future_status::ready);
    const auto response = result.get();
    EXPECT_EQ(response->statusCode(), drogon::k500InternalServerError);
    EXPECT_EQ(response->getHeader("RoDAQ-Request-ID"), "req-exception");
    EXPECT_EQ(nlohmann::json::parse(response->body())["error"]["code"], "internal_error");
    EXPECT_EQ(response->body().find("private diagnostic"), std::string_view::npos);
    EXPECT_TRUE(executor.value()->shutdown(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_EQ(calls.load(), 1u);
}

TEST(ControlExecutorTest, ObserverTimeoutRetainsWorkerSlotUntilLateReturnAndEnforcesQueueBound) {
    ExecutionConfig cfg;
    cfg.control_workers = 1;
    cfg.control_queue = 2;
    auto exec = ControlExecutor::create(cfg);
    ASSERT_TRUE(exec.ok());

    std::mutex mu;
    std::condition_variable cv;
    bool release_hung = false;
    bool hung_entered = false;
    std::atomic<int> hung_response_count{0};
    std::atomic<int> hung_timeout_count{0};

    const auto sub1 = exec.value()->submit(
        40ms,
        [&](const std::function<bool()>& try_claim) {
            {
                std::lock_guard<std::mutex> lk(mu);
                hung_entered = true;
            }
            cv.notify_all();
            std::unique_lock<std::mutex> lk(mu);
            cv.wait(lk, [&] { return release_hung; });
            if (try_claim()) {
                hung_response_count.fetch_add(1);
            }
        },
        [&]() { hung_timeout_count.fetch_add(1); });
    ASSERT_TRUE(sub1.admitted);

    {
        std::unique_lock<std::mutex> lk(mu);
        ASSERT_TRUE(cv.wait_for(lk, 2s, [&] { return hung_entered; }));
    }

    // Fill queue (2 slots), 3rd queued call must reject with GlobalSaturation (503).
    ASSERT_TRUE(exec.value()
                    ->submit(
                        2s, [](const std::function<bool()>&) {}, [] {})
                    .admitted);
    ASSERT_TRUE(exec.value()
                    ->submit(
                        2s, [](const std::function<bool()>&) {}, [] {})
                    .admitted);
    const auto sat = exec.value()->submit(
        2s, [](const std::function<bool()>&) {}, [] {});
    EXPECT_FALSE(sat.admitted);
    EXPECT_EQ(sat.failure, CallAdmissionFailure::GlobalSaturation);

    // Wait for observer timeout while hung Core call still owns worker slot.
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (hung_timeout_count.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(hung_timeout_count.load(), 1);
    EXPECT_EQ(exec.value()->metrics().active, 1u);

    {
        std::lock_guard<std::mutex> lk(mu);
        release_hung = true;
    }
    cv.notify_all();
    ASSERT_TRUE(exec.value()->shutdown(std::chrono::steady_clock::now() + 3s).ok());
    EXPECT_EQ(hung_response_count.load(), 0);
    EXPECT_EQ(hung_timeout_count.load(), 1);
    const auto m = exec.value()->metrics();
    EXPECT_EQ(m.rejected, 1u);
    EXPECT_EQ(m.late_completed, 1u);
}

TEST(
    ControlExecutorTest, ShutdownTimeoutDetachesWorkerWithoutUafWhenOwnerDestroysBeforeLateReturn) {
    struct SharedBacking {
        std::mutex mu;
        std::condition_variable cv;
        bool entered{false};
        bool release{false};
        bool done{false};
        std::atomic<unsigned> observer_completions{0};
        std::uint64_t magic{0x524f444151ULL};
    };
    auto backing = std::make_shared<SharedBacking>();

    ExecutionConfig cfg;
    cfg.control_workers = 1;
    cfg.control_queue = 2;
    auto exec = ControlExecutor::create(cfg);
    ASSERT_TRUE(exec.ok());

    const auto sub = exec.value()->submit(
        5s,
        [backing](const std::function<bool()>& try_claim) {
            {
                std::lock_guard<std::mutex> lk(backing->mu);
                backing->entered = true;
            }
            backing->cv.notify_all();
            std::unique_lock<std::mutex> lk(backing->mu);
            backing->cv.wait(lk, [&] { return backing->release; });
            // Access shared backing after ControlExecutor owner has been destroyed.
            EXPECT_EQ(backing->magic, 0x524f444151ULL);
            EXPECT_FALSE(try_claim());
            backing->done = true;
            backing->cv.notify_all();
        },
        [backing] { backing->observer_completions.fetch_add(1); });
    ASSERT_TRUE(sub.admitted);

    {
        std::unique_lock<std::mutex> lk(backing->mu);
        ASSERT_TRUE(backing->cv.wait_for(lk, 2s, [&] { return backing->entered; }));
    }

    const auto sd = exec.value()->shutdown(std::chrono::steady_clock::now() + 20ms);
    EXPECT_EQ(sd.status().code(), rodaq::StatusCode::DeadlineExceeded);
    EXPECT_EQ(backing->observer_completions.load(), 1u);

    // Destroy owner completely while detached worker is still blocked.
    exec.value().reset();

    {
        std::lock_guard<std::mutex> lk(backing->mu);
        backing->release = true;
    }
    backing->cv.notify_all();

    {
        std::unique_lock<std::mutex> lk(backing->mu);
        ASSERT_TRUE(backing->cv.wait_for(lk, 2s, [&] { return backing->done; }));
    }
}

TEST(
    DownloadRegistryTest,
    ShutdownTimeoutDetachesOpenWorkerWithoutUafWhenOwnerDestroysBeforeLateReturn) {
    struct SharedBacking {
        std::mutex mu;
        std::condition_variable cv;
        bool entered{false};
        bool release{false};
        bool done{false};
        std::uint64_t magic{0x444f574e4cULL};
    };
    auto backing = std::make_shared<SharedBacking>();

    DownloadConfig cfg;
    cfg.workers = 1;
    cfg.max_concurrent = 2;
    cfg.chunk_bytes = 65536;
    cfg.max_bytes_in_flight = 131072;
    auto reg = DownloadRegistry::create(cfg);
    ASSERT_TRUE(reg.ok());

    ASSERT_TRUE(reg.value()->submit_open([backing]() {
        {
            std::lock_guard<std::mutex> lk(backing->mu);
            backing->entered = true;
        }
        backing->cv.notify_all();
        std::unique_lock<std::mutex> lk(backing->mu);
        backing->cv.wait(lk, [&] { return backing->release; });
        EXPECT_EQ(backing->magic, 0x444f574e4cULL);
        backing->done = true;
        backing->cv.notify_all();
    }));

    {
        std::unique_lock<std::mutex> lk(backing->mu);
        ASSERT_TRUE(backing->cv.wait_for(lk, 2s, [&] { return backing->entered; }));
    }

    const auto sd = reg.value()->shutdown(std::chrono::steady_clock::now() + 20ms);
    EXPECT_EQ(sd.status().code(), rodaq::StatusCode::DeadlineExceeded);

    // Destroy owner completely while detached open worker is still blocked.
    reg.value().reset();

    {
        std::lock_guard<std::mutex> lk(backing->mu);
        backing->release = true;
    }
    backing->cv.notify_all();

    {
        std::unique_lock<std::mutex> lk(backing->mu);
        ASSERT_TRUE(backing->cv.wait_for(lk, 2s, [&] { return backing->done; }));
    }
}

TEST(DownloadRegistryTest, EnforcesGlobalLimitNoexceptCancelAndShutdownCleanup) {
    DownloadConfig cfg;
    cfg.workers = 2;
    cfg.max_concurrent = 3;
    cfg.chunk_bytes = 65536;
    cfg.max_bytes_in_flight = 131072;
    auto reg = DownloadRegistry::create(cfg);
    ASSERT_TRUE(reg.ok());

    ByteRange r{0, 99, 100, false};
    ASSERT_TRUE(reg.value()->create_session(r, nullptr, {}).admitted);
    ASSERT_TRUE(reg.value()->create_session(r, nullptr, {}).admitted);
    ASSERT_TRUE(reg.value()->create_session(r, nullptr, {}).admitted);
    const auto sat = reg.value()->create_session(r, nullptr, {});
    EXPECT_FALSE(sat.admitted);
    EXPECT_EQ(sat.failure, DownloadAdmissionFailure::GlobalSaturation);

    EXPECT_EQ(reg.value()->active_count(), 3u);
    ASSERT_TRUE(reg.value()->shutdown(std::chrono::steady_clock::now() + 2s).ok());
    EXPECT_EQ(reg.value()->active_count(), 0u);
    const auto dm = reg.value()->metrics();
    EXPECT_EQ(dm.rejected_global, 1u);
    EXPECT_EQ(dm.total_cancelled, 3u);
}

TEST(DownloadRegistryTest, NoexceptIfRangeAndDiskReadAdmissionFailureSettleOnce) {
    static_assert(noexcept(if_range_matches_etag("", "")));
    EXPECT_TRUE(if_range_matches_etag("", "abc"));
    EXPECT_TRUE(if_range_matches_etag("\"abc\"", "abc"));
    EXPECT_TRUE(if_range_matches_etag("  \"abc\"  ", "\"abc\""));
    EXPECT_FALSE(if_range_matches_etag("W/\"abc\"", "abc"));
    EXPECT_FALSE(if_range_matches_etag("\"xyz\"", "abc"));

    for (const bool throw_alloc : {false, true}) {
        std::atomic<int> terminal_calls{0};
        DownloadSession::Options opts;
        opts.session_id = throw_alloc ? 2u : 1u;
        opts.chunk_bytes = 4096;
        opts.max_bytes_in_flight = 8192;
        opts.range = {0, 99, 100, false};
        opts.submit_disk_read =
            [throw_alloc](std::shared_ptr<DownloadSession>, std::uint64_t, std::size_t) -> bool {
            if (throw_alloc) {
                throw std::bad_alloc();
            }
            return false;
        };
        opts.on_terminal = [&](std::uint64_t, std::uint64_t, bool) { terminal_calls.fetch_add(1); };
        auto session = DownloadSession::create(std::move(opts));
        ASSERT_NE(session, nullptr);
        session->attach_and_start(nullptr, "");
        EXPECT_TRUE(session->is_settled());
        EXPECT_EQ(terminal_calls.load(), 1);
        session->on_transport_writable();
        session->request_cancel();
        EXPECT_EQ(terminal_calls.load(), 1);
    }

    DownloadConfig cfg;
    cfg.workers = 1;
    cfg.max_concurrent = 4;
    cfg.chunk_bytes = 4096;
    cfg.max_bytes_in_flight = 8192;
    auto reg = DownloadRegistry::create(cfg);
    ASSERT_TRUE(reg.ok());
    static_assert(noexcept(reg.value()->cancel_all()));
    static_assert(noexcept(reg.value()->notify_connection_closed(nullptr)));
    ByteRange r{0, 63, 64, false};
    ASSERT_TRUE(reg.value()->create_session(r, nullptr, {}).admitted);
    ASSERT_TRUE(reg.value()->create_session(r, nullptr, {}).admitted);
    reg.value()->cancel_all();
    EXPECT_EQ(reg.value()->active_count(), 0u);
    ASSERT_TRUE(reg.value()->shutdown(std::chrono::steady_clock::now() + 2s).ok());
}

TEST(StaticAssetServiceTest, EnforcesManifestMajorCachePolicyAndNeverFallbacksApi) {
    TempDir dir("web");
    write_file(dir.path / "index.html", "<html><body>RoDAQ</body></html>");
    write_file(dir.path / "assets/app.abc123.js", "console.log('ok');");
    write_file(
        dir.path / "web_manifest.json",
        R"({"web_build_id":"build-1","api_major":3,"api_minor_min":0})");

    const auto svc = StaticAssetService::create(dir.path, kApiMajor);
    EXPECT_TRUE(svc.usable());
    EXPECT_FALSE(svc.deployment_error().has_value());

    const auto root = svc.resolve("/");
    ASSERT_TRUE(root.found);
    EXPECT_EQ(root.cache_control, "no-cache");

    const auto asset = svc.resolve("/assets/app.abc123.js");
    ASSERT_TRUE(asset.found);
    EXPECT_EQ(asset.cache_control, "public, max-age=31536000, immutable");

    const auto spa = svc.resolve("/tasks/123");
    ASSERT_TRUE(spa.found);
    EXPECT_TRUE(spa.is_spa_fallback);

    EXPECT_FALSE(svc.resolve("/api/unknown").found);
    EXPECT_FALSE(svc.resolve("/../etc/passwd").found);

    write_file(
        dir.path / "web_manifest.json",
        R"({"web_build_id":"old-build","api_major":1,"api_minor_min":0})");
    const auto bad = StaticAssetService::create(dir.path, kApiMajor);
    EXPECT_FALSE(bad.usable());
    ASSERT_TRUE(bad.deployment_error().has_value());
    EXPECT_EQ(*bad.deployment_error(), "web_bundle_api_major_mismatch");
}

TEST(ControlExecutorTest, PreAdmissionFaultNeverRunsMutationOrDoubleCallsCallback) {
    ExecutionConfig cfg;
    cfg.control_workers = 1;
    cfg.control_queue = 2;
    auto exec = ControlExecutor::create(cfg);
    ASSERT_TRUE(exec.ok());

    for (const auto fault_point :
         {ControlExecutor::SubmitFaultPoint::TimerRegister,
          ControlExecutor::SubmitFaultPoint::QueuePush}) {
        std::atomic<int> mutation_calls{0};
        std::atomic<int> response_calls{0};
        exec.value()->set_submit_fault_for_test(fault_point);
        const auto sub = exec.value()->submit(
            10ms,
            [&](const std::function<bool()>& try_claim) {
                mutation_calls.fetch_add(1, std::memory_order_acq_rel);
                if (try_claim()) {
                    response_calls.fetch_add(1, std::memory_order_acq_rel);
                }
            },
            [&]() { response_calls.fetch_add(1, std::memory_order_acq_rel); });
        EXPECT_FALSE(sub.admitted);
        EXPECT_EQ(sub.failure, CallAdmissionFailure::GlobalSaturation);
        // Simulate caller sending 503 synchronously on rejection.
        response_calls.fetch_add(1, std::memory_order_acq_rel);

        // Wait past the observer timeout so any leaked timer would have fired.
        std::this_thread::sleep_for(40ms);
        EXPECT_EQ(mutation_calls.load(std::memory_order_acquire), 0);
        EXPECT_EQ(response_calls.load(std::memory_order_acquire), 1);
    }

    // Subsequent ordinary submission must still succeed cleanly after rollback.
    std::atomic<int> ok_calls{0};
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    const auto sub = exec.value()->submit(
        2s,
        [&](const std::function<bool()>& try_claim) {
            if (try_claim()) {
                ok_calls.fetch_add(1, std::memory_order_acq_rel);
            }
            std::lock_guard<std::mutex> lk(mu);
            done = true;
            cv.notify_all();
        },
        [&]() { ok_calls.fetch_add(10, std::memory_order_acq_rel); });
    ASSERT_TRUE(sub.admitted);
    {
        std::unique_lock<std::mutex> lk(mu);
        ASSERT_TRUE(cv.wait_for(lk, 2s, [&] { return done; }));
    }
    EXPECT_EQ(ok_calls.load(std::memory_order_acquire), 1);
    ASSERT_TRUE(exec.value()->shutdown(std::chrono::steady_clock::now() + 2s).ok());
}

TEST(ServerAppTest, SharedStartupLatchSurvivesLateAdviceAfterWaiterExitAndQuiescenceStartsTrue) {
    // Verify a late BeginningAdvice callback after wait_running_for timeout never
    // touches a destroyed stack frame (verified under ASan).
    std::function<void()> late_advice;
    {
        auto latch = std::make_shared<ServerStartupLatch>();
        late_advice = [latch]() {
            latch->mark_running();
            latch->mark_exited();
        };
        EXPECT_FALSE(latch->wait_running_for(5ms));
    }
    // Original waiter scope has exited; invoking the late advice must be safe.
    ASSERT_TRUE(static_cast<bool>(late_advice));
    late_advice();

    // Unstarted / failed-validation ServerApp remains quiescent so caller may
    // safely tear down Core without tripping fail-closed _Exit.
    ServerApp app;
    EXPECT_TRUE(app.quiescent());
    ServerConfig cfg;
    ServerServices empty_services;
    const auto res = app.start(cfg, empty_services);
    EXPECT_FALSE(res.ok());
    EXPECT_TRUE(app.quiescent());
    EXPECT_TRUE(app.shutdown(std::chrono::steady_clock::now() + 1s).ok());
    EXPECT_TRUE(app.quiescent());
}

TEST(RuntimeDtoTest, ProjectsActualStageFactsAndPreservesUnknown) {
    rodaq::TaskRuntimeSnapshot runtime;
    rodaq::PipelineRuntimeSnapshot row;
    row.pipeline_id = 1;
    row.facts.emplace();
    auto& facts = *row.facts;
    facts.queued_records = 0;
    facts.queue_high_water_records = 12;
    facts.queue_high_water_bytes = 8192;
    facts.consumed_logical_bytes_per_second = rodaq::RateFacts::from_sample(3.0);
    facts.storage_physical_bytes_per_second = rodaq::RateFacts::from_sample(5.0);
    facts.durable_bytes_per_second = rodaq::RateFacts::from_sample(7.0);
    facts.pending_commit_bytes = 99;
    facts.accepted_records = 10;
    facts.consumed_records = 7;
    facts.known_unconsumed_records = 1;
    facts.unknown_records = 1;
    facts.pending_records = 1;
    facts.committed_data_count = 2;
    runtime.pipelines.push_back(row);
    const auto dto = serialize_task_runtime(runtime)["pipelines"][0];
    EXPECT_EQ(dto["queue"]["records"], 0);
    EXPECT_EQ(dto["queue"]["high_watermark_records"], 12);
    EXPECT_EQ(dto["writer"]["logical_bytes_per_second"], 3.0);
    EXPECT_EQ(dto["settlement"]["consumed_records"], 7);
    EXPECT_EQ(dto["settlement"]["known_unconsumed_records"], 1);
    EXPECT_EQ(dto["settlement"]["unknown_records"], 1);
    EXPECT_EQ(dto["settlement"]["pending_records"], 1);
    EXPECT_EQ(dto["settlement"]["committed_data_count"], 2);
    EXPECT_EQ(dto["storage"]["physical_bytes_per_second"], 5.0);
    EXPECT_TRUE(dto["storage"]["pending_bytes"].is_null());
    EXPECT_EQ(dto["commit"]["durable_bytes_per_second"], 7.0);
    EXPECT_EQ(dto["commit"]["pending_bytes"], 99);
    EXPECT_TRUE(dto["received"]["records_per_second"].is_null());
    runtime.pipelines[0].facts.reset();
    const auto missing = serialize_task_runtime(runtime)["pipelines"][0];
    EXPECT_TRUE(missing["writer"]["logical_bytes_per_second"].is_null());
    EXPECT_TRUE(missing["queue"]["high_watermark_records"].is_null());
    EXPECT_TRUE(missing["queue"]["records"].is_null());
    EXPECT_TRUE(missing["writer"]["pending_records"].is_null());
    EXPECT_TRUE(missing["settlement"]["consumed_records"].is_null());
    EXPECT_TRUE(missing["output"]["current"].is_null());
    EXPECT_TRUE(missing["output"]["ended"].is_null());
    EXPECT_TRUE(missing["commit"]["pending_bytes"].is_null());
    runtime.pipelines[0].facts.emplace();
    runtime.pipelines[0].facts->consumed_logical_bytes_per_second =
        rodaq::RateFacts::from_sample(0.0);
    EXPECT_EQ(
        serialize_task_runtime(runtime)["pipelines"][0]["writer"]["logical_bytes_per_second"], 0.0);
}

TEST(RuntimeDtoTest, DomainStatesKeepNullableWireAndKnownZeroObjects) {
    rodaq::TaskRuntimeSnapshot runtime;
    rodaq::PipelineRuntimeSnapshot pipeline;
    pipeline.facts.emplace();
    rodaq::StreamRuntimeSnapshot stream;
    stream.facts.emplace();
    pipeline.streams.push_back(stream);
    runtime.pipelines.push_back(pipeline);
    auto& facts = *runtime.pipelines[0].facts;
    auto& receive = runtime.pipelines[0].streams[0].facts->receive_window;
    for (const auto& state :
         {rodaq::CurrentSegmentOutput{}, rodaq::CurrentSegmentOutput::not_observed(),
          rodaq::CurrentSegmentOutput::unknown()}) {
        facts.current_output = state;
        EXPECT_TRUE(serialize_task_runtime(runtime)["pipelines"][0]["output"]["current"].is_null());
    }
    facts.ended_output = rodaq::EndedSegmentOutput::unknown();
    facts.storage_physical_bytes_per_second = rodaq::RateFacts::unknown();
    auto dto = serialize_task_runtime(runtime)["pipelines"][0];
    EXPECT_TRUE(dto["output"]["ended"].is_null());
    EXPECT_TRUE(dto["storage"]["physical_bytes_per_second"].is_null());
    EXPECT_FALSE(dto["streams"][0]["receiving"].get<bool>());
    EXPECT_TRUE(dto["streams"][0]["received"]["records_per_second"].is_null());
    rodaq::SegmentOutputSnapshot current;
    current.segment_id = 9;
    current.output.unit_name = "record";
    facts.current_output = rodaq::CurrentSegmentOutput::observed(current);
    facts.ended_output = rodaq::EndedSegmentOutput::observed(current.output);
    facts.storage_physical_bytes_per_second = rodaq::RateFacts::from_sample(0.0);
    receive = rodaq::StreamReceiveWindow::from_delta(0, 0, std::chrono::seconds{1});
    dto = serialize_task_runtime(runtime)["pipelines"][0];
    EXPECT_EQ(dto["output"]["current"]["segment_id"], "9");
    EXPECT_EQ(dto["output"]["current"]["output_units"], 0);
    EXPECT_EQ(dto["output"]["ended"]["output_units"], 0);
    EXPECT_EQ(dto["storage"]["physical_bytes_per_second"], 0.0);
    EXPECT_EQ(dto["streams"][0]["received"]["records_per_second"], 0.0);
    EXPECT_EQ(dto["streams"][0]["received"]["logical_bytes_per_second"], 0.0);
    receive = rodaq::StreamReceiveWindow::from_delta(1, 0, std::chrono::seconds{1});
    dto = serialize_task_runtime(runtime)["pipelines"][0];
    EXPECT_TRUE(dto["streams"][0]["receiving"].get<bool>());
    EXPECT_EQ(dto["streams"][0]["received"]["records_per_second"], 1.0);
    EXPECT_EQ(dto["streams"][0]["received"]["logical_bytes_per_second"], 0.0);
}

}  // namespace

TEST(ServerOperationData, DeleteTargetHasTypedProjectionWithoutChangingRequestAdmission) {
    const auto task = rodaq::parse_task_id("01234567-89ab-4cde-8fab-0123456789ab").value();
    rodaq::OperationSnapshot operation;
    operation.kind = rodaq::OperationKind::DeleteData;
    operation.delete_target = {17};
    const auto projected = rodaq::server::serialize_operation(task, operation);
    EXPECT_EQ(projected.at("kind"), "delete_data");
    EXPECT_EQ(projected.at("data_id"), "d.17");
    operation.kind = rodaq::OperationKind::Stop;
    EXPECT_FALSE(rodaq::server::serialize_operation(task, operation).contains("data_id"));
}
