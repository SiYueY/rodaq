"""Validate the executable Task 2.0 projection and compare it with the C++ codec."""

import argparse
import copy
import json
import pathlib
import subprocess

import jsonschema


def main(args):
    schema = json.loads(args.schema.read_text())
    jsonschema.Draft202012Validator.check_schema(schema)
    validator = jsonschema.Draft202012Validator(schema)
    continuous = json.loads((args.fixtures / "continuous.json").read_text())
    rolling = json.loads((args.fixtures / "rolling.json").read_text())
    cases = [("continuous", continuous, True), ("rolling", rolling, True)]

    # Cartesian product independent of parser implementation and serialization.
    targets = [(None, None), (100, None), (None, 100), (100, 100)]
    for segment_mode in ("auto_rotation", "boundary_only"):
        for retention_mode in ("keep_all", "rolling"):
            for sd, sb in targets:
                for rd, rb in targets:
                    value = copy.deepcopy(continuous)
                    value["pipelines"][0]["segment_policy"] = {
                        "mode": segment_mode, "max_duration_ms": sd, "max_physical_bytes": sb}
                    value["pipelines"][0]["retention_policy"] = {
                        "mode": retention_mode, "max_duration_ms": rd, "max_physical_bytes": rb}
                    segment_enabled = sd is not None or sb is not None
                    retention_enabled = rd is not None or rb is not None
                    expected = (segment_enabled == (segment_mode == "auto_rotation") and
                                retention_enabled == (retention_mode == "rolling"))
                    cases.append((f"policy product {segment_mode}/{retention_mode}/{sd}/{sb}/{rd}/{rb}",
                                  value, expected))

    def pipe(value):
        return value["pipelines"][0]

    for field in ("format_version", "pipelines"):
        missing = copy.deepcopy(continuous)
        del missing[field]
        cases.append(("missing " + field, missing, False))

    for field in ("segment_policy", "retention_policy"):
        missing = copy.deepcopy(continuous)
        del pipe(missing)[field]
        cases.append(("missing pipeline " + field, missing, False))
    for policy in ("segment_policy", "retention_policy"):
        for field in ("mode", "max_duration_ms", "max_physical_bytes"):
            missing = copy.deepcopy(continuous)
            del pipe(missing)[policy][field]
            cases.append(("missing " + policy + " " + field, missing, False))

    for obsolete in ("recording_mode", "start_policy", "recovery_policy"):
        legacy = copy.deepcopy(continuous)
        legacy[obsolete] = "legacy"
        cases.append(("obsolete field " + obsolete, legacy, False))
    legacy_root = copy.deepcopy(continuous)
    legacy_root["segment_policy"] = {"max_duration_ms": 1000, "max_physical_bytes": None}
    cases.append(("obsolete root segment_policy", legacy_root, False))

    for decimal in ("0", "00", "+1", "-1", "1\n", "123456789012345678901"):
        invalid = copy.deepcopy(continuous)
        pipe(invalid)["streams"][0]["stream_id"] = decimal
        cases.append(("invalid ID " + decimal, invalid, False))

    for version in ("01.0.0", "1.2", "1.0.0-01", "1.0.0+", "1.0.0+a+b", "1.0.0\n"):
        invalid = copy.deepcopy(continuous)
        pipe(invalid)["acquisition"]["plugin_version"] = version
        cases.append(("invalid SemVer " + version, invalid, False))

    valid_duration = copy.deepcopy(continuous)
    pipe(valid_duration)["segment_policy"]["max_duration_ms"] = 9223372036854
    cases.append(("max duration", valid_duration, True))
    invalid_duration = copy.deepcopy(continuous)
    pipe(invalid_duration)["segment_policy"]["max_duration_ms"] = 9223372036855
    cases.append(("duration over max", invalid_duration, False))

    valid_bytes = copy.deepcopy(continuous)
    pipe(valid_bytes)["segment_policy"]["max_physical_bytes"] = 9007199254740991
    cases.append(("max safe bytes", valid_bytes, True))
    invalid_bytes = copy.deepcopy(continuous)
    pipe(invalid_bytes)["segment_policy"]["max_physical_bytes"] = 9007199254740992
    cases.append(("bytes over safe integer", invalid_bytes, False))

    invalid = copy.deepcopy(continuous)
    pipe(invalid)["segment_policy"]["max_duration_ms"] = 0
    cases.append(("zero duration", invalid, False))

    invalid = copy.deepcopy(continuous)
    pipe(invalid)["segment_policy"]["max_duration_ms"] = None
    pipe(invalid)["segment_policy"]["max_physical_bytes"] = None
    cases.append(("auto_rotation needs a target", invalid, False))

    invalid = copy.deepcopy(continuous)
    pipe(invalid)["retention_policy"]["max_physical_bytes"] = 1
    cases.append(("keep_all cannot set rolling byte bound", invalid, False))

    invalid = copy.deepcopy(rolling)
    pipe(invalid)["retention_policy"]["max_duration_ms"] = None
    pipe(invalid)["retention_policy"]["max_physical_bytes"] = None
    cases.append(("rolling requires a target", invalid, False))

    invalid = copy.deepcopy(continuous)
    invalid["extra"] = True
    cases.append(("unknown business field", invalid, False))

    for field in ("resource_profile", "output_root"):
        invalid = copy.deepcopy(continuous)
        pipe(invalid)[field] += "\n"
        cases.append(("invalid visible reference " + field, invalid, False))

    maximum = copy.deepcopy(continuous)
    pipe(maximum)["streams"][0]["stream_id"] = "18446744073709551615"
    cases.append(("maximum ID", maximum, True))

    for name, value, expected in cases:
        if validator.is_valid(value) != expected:
            raise RuntimeError(f"Schema result differs from contract for {name}: expected {expected}")
        result = subprocess.run([args.probe], input=json.dumps(value), text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
        if (expected and result.returncode != 0) or (
            not expected and (result.returncode != 1 or result.stdout.strip() != "1")
        ):
            raise RuntimeError(f"C++ codec differs for {name}: {result.returncode}, {result.stdout}")
        if expected:
            validator.validate(json.loads(result.stdout))

    owner_cases = [
        ("UTF-8 byte limit", lambda v: v.__setitem__("name", "😀" * 33)),
        ("uint64 overflow ID", lambda v: pipe(v)["streams"][0].__setitem__("stream_id", "18446744073709551616")),
    ]
    for name, mutate in owner_cases:
        value = copy.deepcopy(continuous)
        mutate(value)
        if not validator.is_valid(value):
            raise RuntimeError("Owner-only rule unexpectedly hidden in Schema: " + name)
        result = subprocess.run([args.probe], input=json.dumps(value), text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
        if result.returncode != 1 or result.stdout.strip() != "1":
            raise RuntimeError("Missing Task-owned constraint: " + name)

    dup_stream = copy.deepcopy(continuous)
    second = copy.deepcopy(pipe(dup_stream))
    second["pipeline_id"] = "11"
    dup_stream["pipelines"].append(second)
    if not validator.is_valid(dup_stream):
        raise RuntimeError("Owner-only rule unexpectedly hidden in Schema: Task-scoped Stream identity")
    result = subprocess.run([args.probe], input=json.dumps(dup_stream), text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
    if result.returncode != 1 or result.stdout.strip() != "1":
        raise RuntimeError("Missing Task-owned constraint: Task-scoped Stream identity")

    print(f"Draft 2020-12 metaschema, {len(cases)} schema/codec vectors and 3 owner-only constraints passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--schema", type=pathlib.Path, required=True)
    parser.add_argument("--fixtures", type=pathlib.Path, required=True)
    parser.add_argument("--probe", required=True)
    main(parser.parse_args())
