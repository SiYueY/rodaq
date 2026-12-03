"""Compare ROS 2 private Schema 2.0 with the actual C++ parser."""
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
    baseline = json.loads((args.fixtures / "minimal.json").read_text())
    cases = [("defaults", baseline, True)]

    def vector(name, path, value, valid):
        config = copy.deepcopy(baseline)
        target = config
        for key in path[:-1]:
            target = target[key]
        target[path[-1]] = value
        cases.append((name, config, valid))

    for value in (0, 1, 8, 9, "2", 1.5, True):
        vector(f"threads {value!r}", ["executor_threads"], value,
               type(value) is int and 1 <= value <= 8)
    vector("legacy config", ["format_version"], "1.0", False)
    vector("removed debounce", ["qos_change_debounce"], {"value": "0", "unit": "ms"}, False)
    for value in ("1", "10", "1000000", "0", "01", "+1", "-1", "1.0", " 1", "1\n", "1000001", 10, True):
        vector(f"depth {value!r}", ["streams", 0, "qos", "depth"], value,
               type(value) is str and value in ("1", "10", "1000000"))
    for unit, maximum in (("ns", 60000000000), ("us", 60000000), ("ms", 60000), ("s", 60)):
        for value, valid in (("1", True), (str(maximum), True), (str(maximum + 1), False),
                             ("0", False), ("01", False), (1, False)):
            vector(f"duration {value!r} {unit}", ["graph_poll_interval"],
                   {"value": value, "unit": unit}, valid)
    vector("unknown unit", ["graph_poll_interval"], {"value": "1", "unit": "minutes"}, False)
    vector("explicit", ["streams", 0, "qos"],
           {"mode": "explicit", "depth": "10", "reliability": "reliable", "durability": "volatile"}, True)
    for name, config, expected in cases:
        schema_valid = validator.is_valid(config)
        result = subprocess.run([args.probe], input=json.dumps(config), text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
        if result.returncode not in (0, 1) or schema_valid != expected or (result.returncode == 0) != expected:
            raise RuntimeError(f"{name}: schema={schema_valid}, parser={result.returncode}, expected={expected}: {result.stdout}")
        if not expected and not result.stdout.strip():
            raise RuntimeError(f"{name}: missing plugin diagnostic")
    print(f"ROS 2 Schema 2.0 and actual C++ parser: {len(cases)} vectors passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--schema", type=pathlib.Path, required=True)
    parser.add_argument("--fixtures", type=pathlib.Path, required=True)
    parser.add_argument("--probe", required=True)
    main(parser.parse_args())
