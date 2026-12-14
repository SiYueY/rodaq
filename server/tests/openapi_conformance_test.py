#!/usr/bin/env python3
"""OpenAPI 3.1.0 wire conformance & minor compatibility gate."""

import json
import pathlib
import re
import sys
import yaml


REQUIRED_PATHS = {
    "/api/system": {"get"},
    "/api/capabilities": {"get"},
    "/api/tasks": {"get", "post"},
    "/api/tasks/{task_id}": {"get"},
    "/api/tasks/{task_id}/config": {"get", "put"},
    "/api/tasks/{task_id}/operations": {"get", "post"},
    "/api/tasks/{task_id}/operations/{operation_id}": {"get"},
    "/api/tasks/{task_id}/runtime": {"get"},
    "/api/data": {"get"},
    "/api/data/{data_id}": {"get"},
    "/api/data/{data_id}/files/{file_id}": {"head", "get"},
}

CLOSED_ENUMS = {
    "Retryability": [
        "never",
        "after_condition_change",
        "after_backoff",
        "after_process_restart",
        "manual_recovery_required",
    ],
    "FailureDomain": [
        "request",
        "task_control",
        "pipeline",
        "collector",
        "storage",
        "volume",
        "persistence_state",
        "process",
    ],
    "DataImpact": [
        "none",
        "pre_admission_only",
        "accepted_known_unconsumed",
        "output_failure",
        "persistence_unknown",
        "data_unavailable_or_corrupt",
    ],
    "DesiredState": ["stopped", "running", "paused"],
    "ExecutionCondition": [
        "idle",
        "preparing",
        "active",
        "degraded",
        "draining",
        "protected",
        "failed",
    ],
    "OperationKind": ["configure", "start", "pause", "resume", "stop", "reset", "retire", "trigger_boundary", "delete_data"],
    "OperationState": [
        "accepted",
        "in_progress",
        "succeeded",
        "partially_succeeded",
        "failed",
        "superseded",
    ],
}


def check_minor_compatibility(baseline_schema: dict, candidate_schema: dict) -> list[str]:
    violations: list[str] = []
    base_req = set(baseline_schema.get("required", []))
    cand_req = set(candidate_schema.get("required", []))
    for field in sorted(base_req - cand_req):
        violations.append(f"required field removed or weakened to optional: {field}")
    base_props = baseline_schema.get("properties", {})
    cand_props = candidate_schema.get("properties", {})
    for field, base_def in base_props.items():
        if field not in cand_props:
            violations.append(f"published field removed: {field}")
            continue
        cand_def = cand_props[field]
        if base_def.get("type") != cand_def.get("type"):
            violations.append(f"field type changed: {field}")
        if "enum" in base_def:
            if set(cand_def.get("enum", [])) != set(base_def["enum"]):
                violations.append(f"closed enum modified without major bump: {field}")
    return violations


def main() -> int:
    if len(sys.argv) != 4:
        print(
            "usage: openapi_conformance_test.py <openapi.yaml> <task_config.schema.json> <server_src_dir>",
            file=sys.stderr,
        )
        return 2

    openapi_path = pathlib.Path(sys.argv[1])
    task_schema_path = pathlib.Path(sys.argv[2])
    server_src_dir = pathlib.Path(sys.argv[3])

    doc = yaml.safe_load(openapi_path.read_text(encoding="utf-8"))
    assert isinstance(doc, dict), "openapi.yaml root must be a mapping"
    assert doc.get("openapi") == "3.1.0", f"expected OpenAPI 3.1.0, got {doc.get('openapi')}"

    assert doc["info"]["version"] == "3.0.0"
    paths = doc.get("paths", {})
    assert "security" not in doc, "V1 local API must not define global authentication"
    assert "securitySchemes" not in doc.get("components", {}), (
        "V1 local API must not publish credential schemes"
    )
    for p, path_item in paths.items():
        assert not p.startswith("/api/v1/"), f"forbidden /api/v1/ route: {p}"
        for method, operation in path_item.items():
            if method.lower() in {"get", "post", "put", "delete", "head", "patch"}:
                assert "401" not in operation.get("responses", {}), (
                    f"V1 unauthenticated local API must not define 401: {method.upper()} {p}"
                )
    assert set(paths.keys()) == set(REQUIRED_PATHS.keys()), (
        f"path set mismatch: {set(paths.keys()) ^ set(REQUIRED_PATHS.keys())}"
    )
    for path, methods in REQUIRED_PATHS.items():
        present = {
            k.lower()
            for k in paths[path].keys()
            if k.lower() in {"get", "post", "put", "delete", "head", "patch"}
        }
        assert present == methods, f"method mismatch on {path}: {present} != {methods}"

    schemas = doc["components"]["schemas"]
    for name, expected_values in CLOSED_ENUMS.items():
        assert name in schemas, f"missing closed enum schema {name}"
        assert schemas[name].get("enum") == expected_values, (
            f"enum mismatch for {name}: {schemas[name].get('enum')} != {expected_values}"
        )
    # D4 Task operations project DeleteData without introducing the E11 HTTP mutation route.
    assert schemas["OperationRequest"]["properties"]["kind"]["enum"] == [
        "start", "pause", "resume", "stop", "reset", "retire"
    ]
    assert schemas["OperationData"]["properties"]["data_id"]["pattern"] == r"^d\.[1-9][0-9]*$"
    assert schemas["DecimalString"]["type"] == "string"
    assert schemas["FreshnessData"]["required"] == ["state", "age_ms"]
    assert "recovery" not in schemas["SystemData"]["properties"]
    assert "idempotency_retention" not in schemas["ApiLimits"]["properties"]

    task_schema = json.loads(task_schema_path.read_text(encoding="utf-8"))
    portable = schemas["PortableTaskConfig"]
    assert set(portable["required"]) == set(task_schema["required"]), (
        f"PortableTaskConfig required mismatch: {portable['required']} != {task_schema['required']}"
    )
    for obsolete in ("recording_mode", "start_policy", "recovery_policy"):
        assert obsolete not in portable["properties"], f"obsolete field {obsolete} in PortableTaskConfig"
    assert "segment_policy" not in portable["properties"]
    assert "retention_policy" not in portable["properties"]
    assert schemas["SegmentPolicy"]["required"] == [
        "mode",
        "max_duration_ms",
        "max_physical_bytes",
    ]
    assert schemas["RetentionPolicy"]["required"] == [
        "mode",
        "max_duration_ms",
        "max_physical_bytes",
    ]
    pipeline_items = portable["properties"]["pipelines"]["items"]
    assert set(pipeline_items["required"]) >= {"segment_policy", "retention_policy"}

    base_resp = {
        "required": ["task_id", "desired_state"],
        "properties": {
            "task_id": {"type": "string"},
            "desired_state": {"type": "string", "enum": ["stopped", "running", "paused"]},
        },
    }
    additive_minor = {
        "required": ["task_id", "desired_state"],
        "properties": {
            "task_id": {"type": "string"},
            "desired_state": {"type": "string", "enum": ["stopped", "running", "paused"]},
            "extra_optional": {"type": "string"},
        },
    }
    assert check_minor_compatibility(base_resp, additive_minor) == []
    assert check_minor_compatibility(
        base_resp, {"required": ["task_id"], "properties": base_resp["properties"]}
    )
    assert check_minor_compatibility(
        base_resp,
        {
            "required": ["task_id", "desired_state"],
            "properties": {
                "task_id": {"type": "string"},
                "desired_state": {"type": "string", "enum": ["stopped", "running", "paused", "new"]},
            },
        },
    )

    private_include_re = re.compile(
        r'#\s*include\s*[<"].*(?:^|/)src/(?:daq|task|pipeline|data|plugin|storage|system)/'
    )
    for src_file in list(server_src_dir.rglob("*.hpp")) + list(server_src_dir.rglob("*.cpp")):
        text = src_file.read_text(encoding="utf-8")
        assert not private_include_re.search(text), f"private Core include in {src_file}"
        assert "../src/" not in text and "../../src/" not in text, (
            f"relative private Core include in {src_file}"
        )

    print("OpenAPI 3.1.0 conformance and public-header boundary checks PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
