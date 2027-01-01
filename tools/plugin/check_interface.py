"""Compare installed GObject slots, GIR and PyGObject against a reviewed ABI manifest."""
import argparse
import importlib
import json
from pathlib import Path
import struct
from xml.etree import ElementTree

import gi


def check(actual, expected, field):
    if actual != expected:
        raise ValueError(f"{field}: expected {expected}, got {actual}")


def argument_type(argument):
    tag = argument.get_type_info() if hasattr(argument, "get_type_info") else argument.get_type()
    if tag.get_tag_as_string() == "interface":
        return tag.get_interface().get_name()
    return tag.get_tag_as_string()


def verify_method(method, node, signature):
    name = method.get_name()
    args = method.get_arguments()
    parameters = signature["arguments"] if isinstance(signature, dict) else signature
    xml = node.findall("./{*}parameters/{*}parameter")
    check(len(args), len(parameters), name)
    check(len(xml), len(parameters), name)
    result = node.find("{*}return-value")
    text = isinstance(signature, dict)
    expected = "utf8" if text else "gint32"
    check(method.get_return_type().get_tag_as_string(), expected, name)
    check(result.find("{*}type").get("name"), expected, name)
    if text:
        check(signature["return"], "utf8", name)
        check(method.get_caller_owns(), 2, name)
        check(result.get("transfer-ownership"), "full", name)
        check(method.may_return_null(), True, name)
        check(result.get("nullable"), "1", name)
    for arg, param, spec in zip(args, xml, parameters):
        out = spec.startswith(">")
        expected = spec.lstrip(">")
        check(argument_type(arg), expected, name)
        check(param.find("{*}type").get("name"), expected, name)
        check(arg.get_direction(), int(out), name)
        check(param.get("direction", "in"), "out" if out else "in", name)
        check(arg.get_ownership_transfer(), 2 if out else 0, name)
        check(param.get("transfer-ownership"), "full" if out else "none", name)


def indexed(nodes):
    return {node.get("name"): node for node in nodes}


def verify(gir, baseline):
    namespace = ElementTree.parse(gir).find("{*}namespace")
    name = namespace.get("name")
    version = namespace.get("version")
    check(f"{name}-{version}", baseline["namespace"], gir)
    check(namespace.get("shared-library"), baseline["soname"], gir)
    gi.require_version(name, version)
    binding = importlib.import_module("gi.repository." + name)
    roles = indexed(namespace.findall("{*}interface"))
    check(set(roles), set(baseline["roles"]), name)
    width = struct.calcsize("P")
    for role, declaration in baseline["roles"].items():
        methods = declaration["methods"]
        info = getattr(binding, role).__info__
        table = info.get_iface_struct()
        fields = table.get_fields()
        check(table.get_size(), (declaration["slots"] + 2) * width, role)
        for index, key in enumerate(methods, 1):
            check(fields[index].get_name(), key, role)
            check(fields[index].get_offset(), (index + 1) * width, key)
        xml = indexed(roles[role].findall("{*}virtual-method"))
        check(set(xml), set(methods), role)
        check({m.get_name() for m in info.get_vfuncs()}, set(methods), role)
        for method in info.get_vfuncs():
            key = method.get_name()
            spec = methods[key]
            verify_method(method, xml[key], spec.split() if isinstance(spec, str) else spec)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path)
    parser.add_argument("gir", type=Path)
    options = parser.parse_args()
    verify(options.gir, json.loads(options.manifest.read_text()))
