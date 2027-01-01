"""Extract C prototypes with Clang and compare them with approved release records."""
import json
from pathlib import Path
import subprocess


def ast(args, *sources, source=None):
    command = [args.clang, "-std=c11", "-x", "c", "-I", args.include,
               *args.flag, "-Xclang", "-ast-dump=json", "-fsyntax-only", *sources]
    return json.loads(subprocess.check_output(command, input=source, text=True))["inner"]


def prototypes(args, tag):
    nodes = ast(args, args.api)
    table = tag + "_t"
    if not any(item["kind"] == "TypedefDecl" and item.get("name") == table
               and item["type"]["qualType"] == "struct " + tag for item in nodes):
        raise ValueError(f"Expected typedef struct {tag} ... {table}")
    records = [node for node in nodes
               if node["kind"] == "RecordDecl" and node.get("name") == tag
               and node.get("completeDefinition") and "includedFrom" not in node["loc"]]
    if len(records) != 1:
        raise ValueError(f"{args.api}: expected one local definition of {table}")
    if any(item["kind"] != "FieldDecl" or item.get("isBitfield") or "name" not in item
           for item in records[0]["inner"] if item["kind"] != "FullComment"):
        raise ValueError(f"{table} requires named slots with natural alignment")
    if any(child["kind"] in ("PackedAttr", "AlignedAttr")
           for field in records[0]["inner"] for child in field.get("inner", [])):
        raise ValueError(f"{table} requires slots with natural alignment")
    names = [field["name"] for field in records[0]["inner"] if field["kind"] == "FieldDecl"]
    if not names:
        raise ValueError(f"Empty interface {table}")
    # FieldDecl prints a flattened signature. Ask Clang for the actual type tree.
    source = "\n".join(f"typedef __typeof__((({table} *)0)->{key}) plugin_slot_{i};"
                       for i, key in enumerate(names))
    nodes = ast(args, "-include", args.api, "-", source=source)
    for i, (name, node) in enumerate(zip(names, nodes[-len(names):])):
        if node.get("name") != f"plugin_slot_{i}":
            raise ValueError(f"Cannot inspect {table}.{name}")
        pointer = node["inner"][0]["inner"][-1]
        if pointer["kind"] != "PointerType":
            raise ValueError(f"{name} must be a function pointer")
        function = pointer["inner"][0]
        while function["kind"] == "ParenType":
            function = function["inner"][0]
        if (function["kind"] != "FunctionProtoType" or function.get("variadic")
                or function.get("cc") != "cdecl"):
            raise ValueError(f"Unsupported prototype for {name}")
        types = [param["type"]["qualType"] for param in function["inner"]]
        if types[:2] != ["int32_t", "void *"]:
            raise ValueError(f"{name} must return int32_t and take an opaque receiver")
        yield name, types[2:]


def read_record(contents, source):
    """Read a complete record before comparing any prefix, including Git baselines."""
    def unique_fields(pairs):
        record = {}
        for key, value in pairs:
            if key in record:
                raise ValueError(f"{source}: duplicate field {key}")
            record[key] = value
        return record

    try:
        record = json.loads(contents, object_pairs_hook=unique_fields)
    except json.JSONDecodeError as error:
        raise ValueError(f"{source}: {error}") from error
    validate_record(record, source)
    return record


def validate_record(record, source):
    def require(valid, field, expected, actual):
        if not valid:
            raise ValueError(f"{source}: {field}: expected {expected}, got {actual!r}")

    keys = {"id", "type", "major", "index", "shared", "slots", "errors", "versions", "methods"}
    require(isinstance(record, dict), "record", "object", record)
    require(record.keys() == keys, "fields", sorted(keys), sorted(record))
    for field in ("id", "type"):
        value = record[field]
        require(isinstance(value, str) and value.strip(), field, "nonempty string", value)
    require(type(record["shared"]) is bool, "shared", "boolean", record["shared"])
    for field in ("major", "index", "slots"):
        value = record[field]
        require(type(value) is int and 0 < value <= 0xffffffff, field, "positive uint32", value)
    errors = record["errors"]
    require(isinstance(errors, list) and len(errors) == 6
            and all(type(n) is int and 0 < n <= 0x7fffffff for n in errors)
            and max(errors) == errors[-1], "errors", "six positive int32 codes, maximum last", errors)
    versions = record["versions"]
    require(isinstance(versions, list) and versions
            and all(type(n) is int and 0 <= n <= 0x7fffffff for n in versions)
            and versions[0] == 0 and versions == sorted(set(versions)),
            "versions", "increasing minors starting at zero", versions)
    methods = record["methods"]
    require(isinstance(methods, list) and 0 < len(methods) <= record["slots"],
            "methods", "nonempty list within slot capacity", methods)
    names = set()
    previous = 0
    for i, row in enumerate(methods):
        path = f"methods[{i}]"
        require(isinstance(row, list) and len(row) == 4, path, "four fields", row)
        name, since, params, outputs = row
        require(isinstance(name, str) and name.strip() and name not in names,
                path + ".name", "unique method name", name)
        require(type(since) is int and since in versions and previous <= since
                and (i or since == 0), path + ".since", "ordered published minor", since)
        require(isinstance(params, list) and all(isinstance(p, str) and p.strip() for p in params),
                path + ".params", "parameter type strings", params)
        require(type(outputs) is int and 0 <= outputs <= 2, path + ".outputs", "0, 1 or 2", outputs)
        names.add(name)
        previous = since


def verify_history(args, fields):
    """Freeze all approved prefixes. Never write to the source directory."""
    candidate = {
        "id": args.id, "type": args.package + args.role, "major": args.major,
        "index": args.index, "shared": args.shared, "slots": args.slots,
        "errors": args.errors, "versions": args.versions,
        "methods": [[name, minor, params, outputs] for name, minor, params, outputs in fields],
    }
    output = Path(args.output) / "abi.json"
    baseline = Path(args.history)
    validate_record(candidate, args.id)
    if not baseline.is_file():
        if not args.review or baseline.exists():
            raise ValueError(f"{args.id}: missing ABI record {baseline}. Use review mode")
    else:
        old = read_record(baseline.read_text(), baseline)
        compare_records(old, candidate, args.review)
    output.write_text(json.dumps(candidate, indent=2) + "\n")


def compare_records(old, candidate, allow_append):
    """Only a new minor may extend a published method prefix."""
    for key, expected in old.items():
        value = candidate[key]
        if key in ("versions", "methods") and allow_append:
            if key == "methods" and any(row[1] <= old["versions"][-1]
                                        for row in value[len(expected):]):
                raise ValueError(f"{old['id']}: cannot add slots to an approved version")
            value = value[:len(expected)]
        if value != expected:
            raise ValueError(f"ABI mismatch: {old['id']} {key}: "
                             f"approved {expected}, candidate {value}")
