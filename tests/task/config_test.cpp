#include "task/config.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <future>
#include <vector>
#include <string>
#include <utility>

#include <rodaq/plugin/version.hpp>

namespace {

using rodaq::persistence::Json;
using namespace std::chrono_literals;

Json portable() {
    std::ifstream source(RODAQ_TASK_CONFIG_FIXTURE);
    return Json::parse(source);
}

rodaq::TaskConfig minimal_config() {
    auto parse = rodaq::parse_task_config(portable().dump());
    EXPECT_TRUE(parse.ok());
    return parse.ok() ? std::move(parse.value()) : rodaq::TaskConfig{};
}

}  // namespace

TEST(TaskConfig, PortableRoundTripPreservesPoliciesAndEquality) {
    auto parsed = rodaq::parse_task_config(portable().dump());
    ASSERT_TRUE(parsed.ok()) << parsed.status().message();
    ASSERT_EQ(parsed.value().pipelines.size(), 1U);
    const auto& policy = parsed.value().pipelines[0].segment_policy;
    EXPECT_EQ(policy.mode, rodaq::SegmentMode::AutoRotation);
    EXPECT_EQ(policy.targets.kind(), rodaq::LimitKind::Duration);
    EXPECT_EQ(policy.targets.duration_value(), 60s);
    EXPECT_EQ(parsed.value().pipelines[0].pipeline_id, 10ULL);
    EXPECT_EQ(parsed.value().pipelines[0].streams[0].stream_id, 20ULL);

    auto exported = rodaq::export_task_config(parsed.value());
    ASSERT_TRUE(exported.ok()) << exported.status().message();
    // Portable export must strip every Core-assigned ID and use format 2.0.
    EXPECT_EQ(exported.value().find("pipeline_id"), std::string::npos);
    EXPECT_EQ(exported.value().find("\"stream_id\""), std::string::npos);
    EXPECT_NE(exported.value().find("\"format_version\":\"2.0\""), std::string::npos);
    auto imported = rodaq::parse_task_config(exported.value());
    ASSERT_TRUE(imported.ok()) << imported.status().message();
    // Portable export strips Core IDs, so portable forms must be identical.
    auto reexported = rodaq::export_task_config(imported.value());
    ASSERT_TRUE(reexported.ok());
    EXPECT_EQ(exported.value(), reexported.value());
}

TEST(TaskConfig, RejectsLegacyFormatAndMissingRequiredKeys) {
    auto legacy = portable();
    legacy["format_version"] = "1.0";
    EXPECT_FALSE(rodaq::parse_task_config(legacy.dump()).ok());

    for (const auto* key : {"segment_policy", "retention_policy"}) {
        auto missing = portable();
        missing["pipelines"][0].erase(key);
        EXPECT_FALSE(rodaq::parse_task_config(missing.dump()).ok()) << key;
    }
    for (const auto* key : {"mode", "max_duration_ms", "max_physical_bytes"}) {
        auto missing = portable();
        missing["pipelines"][0]["segment_policy"].erase(key);
        EXPECT_FALSE(rodaq::parse_task_config(missing.dump()).ok()) << key;
    }
    // The obsolete Task-level policy fields are rejected, not auto-migrated.
    auto legacy_root = portable();
    legacy_root["segment_policy"] = Json::object();
    EXPECT_FALSE(rodaq::parse_task_config(legacy_root.dump()).ok());
}

TEST(TaskConfig, LimitTargetsFactoriesEnforceBoundsAndKinds) {
    using rodaq::LimitTargets;
    ASSERT_TRUE(LimitTargets::duration(std::chrono::milliseconds{9223372036854}).ok());
    EXPECT_FALSE(LimitTargets::duration(std::chrono::milliseconds{9223372036855}).ok());
    EXPECT_FALSE(LimitTargets::duration(std::chrono::milliseconds{0}).ok());
    EXPECT_FALSE(LimitTargets::duration(std::chrono::milliseconds{-1}).ok());
    ASSERT_TRUE(LimitTargets::physical_bytes(9007199254740991ULL).ok());
    EXPECT_FALSE(LimitTargets::physical_bytes(9007199254740992ULL).ok());
    EXPECT_FALSE(LimitTargets::physical_bytes(0).ok());
    EXPECT_FALSE(LimitTargets::both(std::chrono::milliseconds{0}, 1).ok());
    EXPECT_FALSE(LimitTargets::both(std::chrono::milliseconds{1}, 0).ok());
    auto both = LimitTargets::both(std::chrono::milliseconds{5}, 7);
    ASSERT_TRUE(both.ok());
    EXPECT_EQ(both.value().kind(), rodaq::LimitKind::Both);
    EXPECT_EQ(both.value().duration_value(), 5ms);
    EXPECT_EQ(both.value().physical_bytes_value(), 7ULL);
    EXPECT_EQ(LimitTargets{}.kind(), rodaq::LimitKind::None);
}

TEST(TaskConfig, TypedInvalidPolicyEnumsAreRejectedAtTheCodecBoundary) {
    auto config = rodaq::parse_task_config(portable().dump());
    ASSERT_TRUE(config.ok());
    for (auto value : {-1, 2, 255}) {
        auto invalid = config.value();
        invalid.pipelines.front().segment_policy.mode = static_cast<rodaq::SegmentMode>(value);
        EXPECT_EQ(
            rodaq::export_task_config(invalid).status().code(), rodaq::StatusCode::InvalidArgument);
        invalid = config.value();
        invalid.pipelines.front().retention_policy.mode = static_cast<rodaq::RetentionMode>(value);
        EXPECT_EQ(
            rodaq::export_task_config(invalid).status().code(), rodaq::StatusCode::InvalidArgument);
    }
}

TEST(TaskConfig, RejectsInvalidPolicyCombinations) {
    auto boundary_with_target = portable();
    boundary_with_target["pipelines"][0]["segment_policy"] = {
        {"mode", "boundary_only"}, {"max_duration_ms", 1000}, {"max_physical_bytes", nullptr}};
    EXPECT_FALSE(rodaq::parse_task_config(boundary_with_target.dump()).ok());

    auto auto_without_target = portable();
    auto_without_target["pipelines"][0]["segment_policy"] = {
        {"mode", "auto_rotation"}, {"max_duration_ms", nullptr}, {"max_physical_bytes", nullptr}};
    EXPECT_FALSE(rodaq::parse_task_config(auto_without_target.dump()).ok());

    auto keep_all_with_target = portable();
    keep_all_with_target["pipelines"][0]["retention_policy"] = {
        {"mode", "keep_all"}, {"max_duration_ms", 1000}, {"max_physical_bytes", nullptr}};
    EXPECT_FALSE(rodaq::parse_task_config(keep_all_with_target.dump()).ok());

    auto rolling_without_target = portable();
    rolling_without_target["pipelines"][0]["retention_policy"] = {
        {"mode", "rolling"}, {"max_duration_ms", nullptr}, {"max_physical_bytes", nullptr}};
    EXPECT_FALSE(rodaq::parse_task_config(rolling_without_target.dump()).ok());

    auto bad_mode = portable();
    bad_mode["pipelines"][0]["segment_policy"]["mode"] = "AUTO_ROTATION";
    EXPECT_FALSE(rodaq::parse_task_config(bad_mode.dump()).ok());
}

TEST(TaskConfig, RejectsNonCanonicalNumbersAndIdentities) {
    auto float_duration = portable();
    float_duration["pipelines"][0]["segment_policy"]["max_duration_ms"] = 1.0;
    EXPECT_FALSE(rodaq::parse_task_config(float_duration.dump()).ok());

    auto negative = portable();
    negative["pipelines"][0]["segment_policy"]["max_duration_ms"] = -1;
    EXPECT_FALSE(rodaq::parse_task_config(negative.dump()).ok());

    auto too_large = portable();
    too_large["pipelines"][0]["segment_policy"]["max_physical_bytes"] = 9007199254740992ULL;
    EXPECT_FALSE(rodaq::parse_task_config(too_large.dump()).ok());

    for (const auto* identity : {"0", "01", "", "x"}) {
        auto bad_id = portable();
        bad_id["pipelines"][0]["pipeline_id"] = identity;
        EXPECT_FALSE(rodaq::parse_task_config(bad_id.dump()).ok()) << identity;
    }
    auto numeric_id = portable();
    numeric_id["pipelines"][0]["pipeline_id"] = 10;
    EXPECT_FALSE(rodaq::parse_task_config(numeric_id.dump()).ok());
}

TEST(TaskConfig, IdCompleteEncodingKeepsIdsWhilePortableStripsThem) {
    auto config = minimal_config();
    ASSERT_FALSE(config.pipelines.empty());
    auto id_complete = rodaq::task::encode_id_complete_config(config);
    ASSERT_TRUE(id_complete.ok()) << id_complete.status().message();
    EXPECT_NE(id_complete.value().find("\"pipeline_id\":\"10\""), std::string::npos);
    EXPECT_NE(id_complete.value().find("\"stream_id\":\"20\""), std::string::npos);
    auto parsed = rodaq::parse_task_config(id_complete.value());
    ASSERT_TRUE(parsed.ok());

    auto portable_doc = rodaq::export_task_config(config);
    ASSERT_TRUE(portable_doc.ok());
    EXPECT_EQ(portable_doc.value().find("pipeline_id"), std::string::npos);
    EXPECT_EQ(portable_doc.value().find("\"stream_id\""), std::string::npos);
}

TEST(TaskConfig, RequireIdsRejectsMissingIdentities) {
    auto config = minimal_config();
    ASSERT_FALSE(config.pipelines.empty());
    config.pipelines[0].pipeline_id = 0;
    config.pipelines[0].streams[0].stream_id = 0;
    EXPECT_TRUE(rodaq::task::validate_task_config(config, {}, false).ok());
    EXPECT_FALSE(rodaq::task::validate_task_config(config, {}, true).ok());
    EXPECT_FALSE(rodaq::task::encode_id_complete_config(config).ok());
}

TEST(TaskConfig, CreateMayOmitIdentitiesButValidateWithRequireIdsEnforcesThem) {
    auto value = portable();
    value["pipelines"][0].erase("pipeline_id");
    value["pipelines"][0]["streams"][0].erase("stream_id");
    auto parsed = rodaq::parse_task_config(value.dump());
    ASSERT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value().pipelines[0].pipeline_id, 0ULL);
    EXPECT_EQ(parsed.value().pipelines[0].streams[0].stream_id, 0ULL);
    EXPECT_FALSE(rodaq::task::validate_task_config(parsed.value(), {}, true).ok());
    EXPECT_TRUE(rodaq::export_task_config(parsed.value()).ok());
    value["pipelines"][0]["pipeline_id"] = "0";
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
}

TEST(TaskConfig, StreamIdentityIsUniqueAcrossTaskWhileBindingKeysArePipelineScoped) {
    auto value = portable();
    auto second = value["pipelines"][0];
    second["pipeline_id"] = "11";
    value["pipelines"].push_back(second);
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
    value["pipelines"][1]["streams"][0]["stream_id"] = "21";
    EXPECT_TRUE(rodaq::parse_task_config(value.dump()).ok());
    value["pipelines"][0]["streams"].push_back(value["pipelines"][0]["streams"][0]);
    value["pipelines"][0]["streams"][1]["stream_id"] = "22";
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
}

TEST(TaskConfig, RequiredFieldsObsoleteFieldsAndNullableBoundsAreStrict) {
    for (const auto* field : {"format_version", "pipelines"}) {
        auto missing = portable();
        missing.erase(field);
        EXPECT_FALSE(rodaq::parse_task_config(missing.dump()).ok()) << field;
    }
    for (const auto* obsolete : {"recording_mode", "start_policy", "recovery_policy"}) {
        auto legacy = portable();
        legacy[obsolete] = "legacy";
        EXPECT_FALSE(rodaq::parse_task_config(legacy.dump()).ok()) << obsolete;
    }
    auto value = portable();
    value["pipelines"][0]["retention_policy"]["include_previous_continuous"] = false;
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());

    value = portable();
    value["pipelines"][0]["segment_policy"]["max_duration_ms"] = nullptr;
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
    value["pipelines"][0]["segment_policy"]["max_physical_bytes"] = 1024;
    EXPECT_TRUE(rodaq::parse_task_config(value.dump()).ok());
}

TEST(TaskConfig, RollingRetentionRequiresAtLeastOneBoundWhileKeepAllForbidsBoth) {
    auto value = portable();
    value["pipelines"][0]["retention_policy"]["mode"] = "rolling";
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
    value["pipelines"][0]["retention_policy"]["max_physical_bytes"] = 9007199254740991ULL;
    auto parsed = rodaq::parse_task_config(value.dump());
    ASSERT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value().pipelines[0].retention_policy.mode, rodaq::RetentionMode::Rolling);
    EXPECT_EQ(
        parsed.value().pipelines[0].retention_policy.targets.physical_bytes_value(),
        9007199254740991ULL);

    value["pipelines"][0]["retention_policy"]["max_physical_bytes"] = 9007199254740992ULL;
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());

    value = portable();
    value["pipelines"][0]["retention_policy"]["max_duration_ms"] = 1000;
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
}

TEST(TaskConfig, PluginPrivateJsonAndSemVerValidationFailClosed) {
    auto value = portable();
    value["pipelines"][0]["acquisition"]["config"]["unknown_backend_field"] =
        Json::array({1, true, "opaque"});
    EXPECT_TRUE(rodaq::parse_task_config(value.dump()).ok());
    value["pipelines"][0]["acquisition"].erase("plugin_version");
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
    for (const std::string version : {"01.0.0", "1.2", "1.0.0-01", "1.0.0+", "1.0.0+a+b"}) {
        value = portable();
        value["pipelines"][0]["acquisition"]["plugin_version"] = version;
        EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
        EXPECT_FALSE(rodaq::plugin::validate_plugin_version(version).ok());
    }
    value = portable();
    value["pipelines"][0]["acquisition"]["plugin_version"] = "1.2.3-rc.1+build.7";
    EXPECT_TRUE(rodaq::parse_task_config(value.dump()).ok());
}

TEST(TaskConfig, DecimalIdsUtf8ByteLimitsAndCardinalityLimitsApply) {
    auto value = portable();
    value["pipelines"][0]["streams"][0]["stream_id"] = "18446744073709551615";
    EXPECT_TRUE(rodaq::parse_task_config(value.dump()).ok());
    for (const auto* decimal : {"0", "00", "+1", "-1", "18446744073709551616"}) {
        value["pipelines"][0]["streams"][0]["stream_id"] = decimal;
        EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
    }
    value = portable();
    value["name"] = std::string(128, 'a');
    EXPECT_TRUE(rodaq::parse_task_config(value.dump()).ok());
    value["name"] = std::string(129, 'a');
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());
    value["name"] = "";
    EXPECT_FALSE(rodaq::parse_task_config(value.dump()).ok());

    rodaq::TaskConfigLimits limits;
    limits.max_pipelines = 1;
    value = portable();
    value["pipelines"].push_back(value["pipelines"][0]);
    EXPECT_FALSE(rodaq::parse_task_config(value.dump(), limits).ok());
    limits = {};
    limits.max_plugin_config_bytes = 2;
    EXPECT_FALSE(rodaq::parse_task_config(portable().dump(), limits).ok());
    auto typed = rodaq::parse_task_config(portable().dump()).value();
    limits = {};
    limits.max_config_bytes = 32;
    EXPECT_FALSE(rodaq::export_task_config(typed, limits).ok());
}

TEST(TaskConfig, ConcurrentCallersExportAndParseIndependently) {
    auto parsed = rodaq::parse_task_config(portable().dump());
    ASSERT_TRUE(parsed.ok());
    auto config = std::move(parsed).value();
    for (auto& pipe : config.pipelines) {
        pipe.pipeline_id = 0;
        for (auto& stream : pipe.streams) {
            stream.stream_id = 0;
        }
    }
    std::vector<std::future<bool>> workers;
    for (unsigned int worker = 0; worker < 4; ++worker) {
        workers.push_back(std::async(std::launch::async, [&] {
            for (unsigned int attempt = 0; attempt < 50; ++attempt) {
                auto encoded = rodaq::export_task_config(config);
                if (!encoded.ok()) {
                    return false;
                }
                auto imported = rodaq::parse_task_config(encoded.value());
                if (!imported.ok() || !rodaq::task::equal_task_config(imported.value(), config)) {
                    return false;
                }
            }
            return true;
        }));
    }
    for (auto& worker : workers) {
        EXPECT_TRUE(worker.get());
    }
}

TEST(TaskConfig, RejectsDuplicateKeysAtTopLevelAndInsidePluginConfig) {
    const std::string raw = portable().dump();
    const auto top_dup = R"({"format_version":"2.0",)" + raw.substr(1);
    EXPECT_FALSE(rodaq::parse_task_config(top_dup).ok());

    const auto nested_pos = raw.find(R"("config":{})");
    if (nested_pos != std::string::npos) {
        std::string nested_dup = raw;
        nested_dup.replace(nested_pos, 11, R"("config":{"k":1,"k":2})");
        EXPECT_FALSE(rodaq::parse_task_config(nested_dup).ok());
    } else {
        auto value = portable();
        value["pipelines"][0]["acquisition"]["config"] = Json::object();
        std::string s = value.dump();
        const auto pos = s.find(R"("config":{})");
        ASSERT_NE(pos, std::string::npos);
        s.replace(pos, 11, R"("config":{"k":1,"k":2})");
        EXPECT_FALSE(rodaq::parse_task_config(s).ok());
    }
}
