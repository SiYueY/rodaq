"""Generate a bounded adapter from clang's C11 AST. Unknown types fail closed."""
import argparse
from contract import prototypes, verify_history
from pathlib import Path
import re


def snake(name):
    return re.sub(r"(?<!^)(?=[A-Z])", "_", name).lower()


def render(name, values):
    source = (Path(__file__).parent / "templates" / name).read_text()
    for key, value in values.items():
        source = source.replace(f"@{key}@", str(value))
    return source


def write_if_changed(path, text):
    # Preserve compiler dependencies when only package support files change.
    contents = text.encode("utf-8")
    if not path.exists() or path.read_bytes() != contents:
        path.write_bytes(contents)


def write_header(path, body):
    guard = "_".join(path.parts[-2:]).replace(".", "_").upper() + "_"
    write_if_changed(path, f"#ifndef {guard}\n#define {guard}\n{body}\n#endif\n")


def methods(args, table):
    fields = list(prototypes(args, table))
    versions = list(map(int, args.since.split(","))) if args.since else [0] * len(fields)
    if len(versions) != len(fields):
        raise ValueError("Every method needs an ordered, published introduction version")
    objects = {snake(t) + "_t *": t + " *" for t in args.objects}
    for (name, params), since in zip(fields, versions):
        params = [objects.get(t, t) for t in params]
        outputs = 0
        while params and params[-1] == "int64_t *":
            params.pop()
            outputs += 1
        if outputs > 1 and (outputs != 2 or not args.pair):
            raise ValueError("Supply a pair result mapping or a custom adapter")
        for param in params:
            if param not in ("int32_t", "uint32_t", "uint64_t", "int64_t", "double", "float"):
                if not args.object_header or param not in [t + " *" for t in args.objects]:
                    raise ValueError(f"Explicit adapter required for {param}")
        yield name, since, params, outputs


def generate(args):
    package = args.package.lower()
    role = snake(args.role)
    prefix = f"{package}_{role}"
    typename = args.package + args.role
    table = prefix + "_ops_t"
    upper = prefix.upper()
    root = Path(args.output)
    headers = root / "include" / package
    headers.mkdir(parents=True, exist_ok=True)
    if Path(args.api).stem != role:
        raise ValueError(f"The public declaration must be named {role}.h")
    if args.versions[-1] != args.minor:
        raise ValueError("List supported minors in ascending order, from zero through current")
    fields = list(methods(args, table[:-2]))
    verify_history(args, fields)
    invalid, unsupported, abi, out_of_range, exception, last = args.errors
    values = dict(package=package, role=role, Package=args.package, Role=args.role, prefix=prefix,
                  Type=typename, UPPER=upper, PACKAGE_UPPER=package.upper(), ROLE_UPPER=role.upper(),
                  id=args.id, major=args.major, minor=args.minor, index=args.index,
                  shared=int(args.shared), INVALID=invalid, ABI=abi, RANGE=out_of_range,
                  EXCEPTION=exception, FIRST=min(args.errors[:-1]), LAST=last,
                  PREPARE_HEADER=f'#include "{args.prepare_header}"' if args.prepare_header else "",
                  OBJECT_HEADER=f'#include "{args.object_header}"' if args.object_header else "",
                  VIEWS=f"#include <{package}/views.hpp>" if args.objects or args.pair else "",
                  PY_SUPPORT=args.python_support or
                  f"def convert(value):\n    return value\n\ndef translate_error(error):\n    return {exception}")
    write_contract(root, headers, package, role, prefix, table, fields)
    adapters, handles, sizes = render_methods(args, fields, values, typename, table)
    write_adapters(args, root, role, prefix, fields, adapters, values)
    write_handle(args, headers, package, role, prefix, table, handles, sizes, values)


def layout_checks(table, fields):
    """Check the approved declaration in the actual producer and consumer translation units."""
    width = "sizeof(void (*)(void))"
    offsets = [(f"offsetof({table}, {name}) == {i} * {width}", name)
               for i, (name, *_) in enumerate(fields)]
    offsets.append((f"sizeof({table}) == {len(fields)} * {width}", "size"))
    cpp = ["#include <type_traits>"]
    c = []
    for expr, key in offsets:
        cpp.append(f'static_assert({expr}, "ABI mismatch: {table}.{key}");')
        c.append(f'_Static_assert({expr}, "ABI mismatch: {table}.{key}");')
    for name, _, params, outputs in fields:
        inputs = [snake(t[:-2]) + "_t *" if t.endswith("*") else t for t in params]
        types = ["void *", *inputs, *(["int64_t *"] * outputs)]
        expected = f"int32_t (*)({', '.join(types)})"
        error = f'"ABI mismatch: {table}.{name}"'
        cpp.append(f"static_assert(std::is_same_v<decltype({table}::{name}),\n"
                   f"                             {expected}>, {error});")
        c.append(f"_Static_assert(_Generic((({table} *)0)->{name},\n"
                 f"                        {expected}: 1, default: 0), {error});")
    for lines, align, check in [(cpp, "alignof", "static_assert"), (c, "_Alignof", "_Static_assert")]:
        lines.append(f'{check}({align}({table}) == {align}(void (*)(void)), '
                     f'"ABI mismatch: {table} alignment");')
    return "\n".join(["#ifdef __cplusplus", *cpp, "#else", *c, "#endif"])


def write_contract(root, headers, package, role, prefix, table, fields):
    write_header(headers / f"{role}_layout.h", f"""#include <{package}/{role}.h>
#include <stddef.h>

{layout_checks(table, fields)}""")
    common = f"""#include <{package}/visibility.h>
#include <{package}/{role}_layout.h>
#include <plugin/plugin_interface.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {{
#endif"""
    end = "#ifdef __cplusplus\n}\n#endif"
    write_header(headers / f"{role}_contract.h", f"""{common}
{package.upper()}_PUBLIC const plugin_interface_t *{prefix}_descriptor(void);
{package.upper()}_PUBLIC int32_t {prefix}_query(uint32_t major, uint32_t minor, uint32_t index,
                        uint32_t bytes, const void **out);
{end}""")
    write_header(headers / f"{role}_plugin.h", f"""{common}
extern const {table} {prefix}_operations;
void *{prefix}_create(void);
void {prefix}_destroy(void *data);
{end}""")
    write_if_changed(root / "stateless.c", f"""#include <{package}/{role}_plugin.h>
void *{prefix}_create(void) {{ static char token; return &token; }}
void {prefix}_destroy(void *data) {{ (void)data; }}
""")


def cpp_adapter(args, first, name, params, ids, outputs, args_c, result_type):
    package = args.package.lower()
    exception, last = args.errors[-2:]
    conversions = []
    signature = []
    for t, x in zip(params, ids):
        if t.endswith("*"):
            view = t[:-2].removeprefix(args.package)
            signature.append(f"{package}::{view}")
            conversions.append(f"{package}::{view}({x})")
        else:
            signature.append(t)
            conversions.append(x)
    invoke = f"static_cast<Implementation *>(data)->{name}({', '.join(conversions)})"
    assignment = ["", "*out0 = ", "const auto [first, second] = "][outputs]
    if outputs == 2:
        assignment += invoke + ";\n    *out0 = first;\n    *out1 = second;"
    else:
        assignment += invoke + ";"
    catch = ""
    if args.error_type:
        catch = f""" catch (const {args.error_type} &error) {{
    try {{
      const auto code = error.code();
      return code >= {first} && code <= {last} ? static_cast<int32_t>(code) : {exception};
    }} catch (...) {{
      return {exception};
    }}
  }}"""
    return f"""static int32_t call_{name}(void *data{args_c}) noexcept {{
  using Method = {result_type} (Implementation::*)({', '.join(signature)});
  using ConstMethod = {result_type} (Implementation::*)({', '.join(signature)}) const;
  static_assert(std::is_convertible_v<decltype(&Implementation::{name}), Method> ||
                std::is_convertible_v<decltype(&Implementation::{name}), ConstMethod>,
                "Unexpected plugin method signature");
  try {{
    {assignment}
    return 0;
  }}{catch} catch (...) {{
    return {exception};
  }}
}}"""


def consumer_method(args, name, since, inputs, passed, outputs, result_type):
    unsupported = args.errors[1]
    result_args = ["", ", &result", ", &first, &second"][outputs]
    local = f"    {result_type} result{{}};\n" if outputs else ""
    ret = "\n    return result;" if outputs else ""
    if outputs == 2:
        local = "    int64_t first = 0;\n    int64_t second = 0;\n"
        ret = "\n    return {first, second};"
    check = "    context_.check();\n" if args.context else ""
    if since:
        check += (f'    if (minor_ < {since}) {{ throw {args.consumer_error}'
                  f'({unsupported}, "Method unavailable"); }}\n')
    return f"""  {result_type} {name}({inputs[2:]}) const {{
{check}{local}    const auto status = methods_->{name}(instance_.get(){passed}{result_args});
    if (status) {{ throw {args.consumer_error}(status, "{name} failed"); }}{ret}
  }}"""


def gi_slot(objects, typename, name, args_c, out):
    gi = args_c
    for obj in objects:
        gi = gi.replace(snake(obj) + "_t *", obj + " *")
    gi = gi.replace("int64_t", "gint64").replace("int32_t", "gint32")
    gi = gi.replace("ugint", "guint").replace("double ", "gdouble ").replace("float ", "gfloat ")
    docs = "".join(f"   * @{x}: (out): result\n" for x in out)
    return f"""  /**
   * {typename}Interface::{name}:
{docs}   */
  gint32 (*{name})({typename} *self{gi});"""


def render_methods(args, fields, values, typename, table):
    package, role = values["package"], values["role"]
    prefix, upper = values["prefix"], values["UPPER"]
    invalid, unsupported, _, _, exception, last = args.errors
    sizes = []
    for version in args.versions:
        tail = [name for name, since, *_ in fields if since <= version][-1]
        sizes.append(f"offsetof({table}, {tail}) + sizeof((({table} *)0)->{tail})")

    slots, forwards, reverse, installs, missing, adapters, handles = [], [], [], [], [], [], []
    py_methods = {}
    for name, since, params, outputs in fields:
        py_methods[name] = (since, len(params), outputs)
        ids = [f"x{i}" for i in range(len(params))]
        out = [f"out{i}" for i in range(outputs)]
        public = [snake(t[:-2]) + "_t *" if t.endswith("*") else t for t in params]
        inputs = "".join(f", {t} {x}" for t, x in zip(public, ids))
        args_c = inputs + "".join(f", int64_t *{x}" for x in out)
        slots.append(gi_slot(args.objects, typename, name, args_c, out))
        temp = "".join(f"  int64_t value{i} = 0;\n" for i in range(outputs))
        copy = "".join(f"  *{x} = value{i};\n" for i, x in enumerate(out))
        passed = "".join(", " + x for x in ids)
        targets = "".join(f", &value{i}" for i in range(outputs))
        checks = "".join(f" || !{x}" for x in out)
        checks += "".join(f" || !{x}" for t, x in zip(params, ids) if t.endswith("*"))
        level = ""
        if since:
            level = f'  if (GPOINTER_TO_UINT(g_object_get_data(self, "plugin-level")) <= {since}) {{ return {unsupported}; }}\n'
        prepare = ""
        if args.prepare_header:
            prepare = (f"  int32_t status = {prefix}_prepare_{name}(self{passed});\n"
                       "  if (status) { return status; }\n")
        forwards.append(f"""static int32_t forward_{name}(void *self{args_c}) {{
  if (!self || !{package.upper()}_IS_{role.upper()}(self){checks}) {{ return {invalid}; }}
{level}  {typename}Interface *table = {upper}_GET_IFACE(self);
  if (!table->{name}) {{ return {unsupported}; }}
{prepare}{temp}  int32_t rc = table->{name}(self{passed}{targets});
  if (rc) {{ return (rc >= {values["FIRST"]} && rc <= {last}) ? rc : {exception}; }}
{copy}  return 0;
}}""")
        call = passed + "".join(", " + x for x in out)
        guard = f"#if PLUGIN_TARGET_MINOR >= {since}"
        reverse.append(f"""{guard}
static int32_t invoke_{name}({typename} *self{args_c}) {{
  return {prefix}_operations.{name}(plugin_get_instance_data(self){call});
}}
#endif""")
        installs.append(f"{guard}\n  table->{name} = invoke_{name};\n#endif")
        missing.append(f"(PLUGIN_TARGET_MINOR >= {since} && !{prefix}_operations.{name})")
        result_type = ["void", "int64_t", args.pair][outputs]
        adapters.append(cpp_adapter(args, values["FIRST"], name, params, ids, outputs, args_c, result_type))
        handles.append(consumer_method(args, name, since, inputs, passed, outputs, result_type))

    reserved = args.slots - len(fields)
    validate = " && ".join(f"(minor < {s} || table->{n})" if s else f"table->{n} != NULL"
                           for n, s, *_ in fields)
    values.update(SLOTS="\n".join(slots), RESERVED=f"  gpointer reserved[{reserved}];" if reserved else "",
                  VALIDATE=validate, FORWARDS="\n".join(forwards), SIZES=", ".join(sizes), VERSIONS=", ".join(map(str, args.versions)),
                  FUNCTIONS=",\n    ".join(f".{f[0]} = forward_{f[0]}" for f in fields),
                  REVERSE="\n".join(reverse), INSTALL="\n".join(installs),
                  MISSING=" || ".join(missing), PY_METHODS=repr(py_methods))
    return adapters, handles, sizes


def write_adapters(args, root, role, prefix, fields, adapters, values):
    for template, filename in (("interface.h", f"{role}_interface.h"),
                               ("interface.c", f"{role}_interface.c"),
                               ("registration.c", "registration.c"), ("binding.py", f"{prefix}.py")):
        write_if_changed(root / filename, render(template + ".in", values))
    for version in args.versions:
        folder = root / str(version)
        folder.mkdir(exist_ok=True)
        values.update(ADAPTERS="\n".join(a for a, f in zip(adapters, fields) if f[1] <= version),
                      METHODS=", ".join("call_" + f[0] if f[1] <= version else "nullptr" for f in fields))
        write_if_changed(folder / "adapter.cpp.in", render("adapter.cpp.in", values))
        write_if_changed(folder / "stateless.c", (root / "stateless.c").read_text())



def write_handle(args, headers, package, role, prefix, table, handles, sizes, values):
    check_context = "  void check_context() const { context_.check(); }" if args.context else ""
    context = f"  {args.context} context_;" if args.context else ""
    write_header(headers / f"{role}.hpp", f"""#include <{package}/{role}_contract.h>
#include <plugin/plugin_error.hpp>
{values['VIEWS']}
#include <memory>
#include <utility>
namespace plugin {{ class PluginManager; }}
namespace {package} {{
class {args.role} {{
public:
{check_context}
{chr(10).join(handles)}
  bool same_instance(const {args.role} &other) const noexcept {{ return instance_ == other.instance_; }}
private:
  friend class plugin::PluginManager;
  static constexpr const char *interface_id = "{args.id}";
  static constexpr uint32_t major_version = {args.major};
  static constexpr uint32_t minor_version = {args.minor};
  static constexpr bool is_shared = {str(args.shared).lower()};
  static const plugin_interface_t *get_descriptor() {{ return {prefix}_descriptor(); }}
  explicit {args.role}(std::shared_ptr<void> instance) : instance_(std::move(instance)) {{
    const uint32_t sizes[] = {{ {', '.join(sizes)} }};
    constexpr uint32_t versions[] = {{ {values["VERSIONS"]} }};
    const void *table = nullptr;
    auto index = sizeof(versions) / sizeof(versions[0]) - 1;
    while (versions[index] > get_descriptor()->minor_version) {{ --index; }}
    minor_ = versions[index];
    if ({prefix}_query(major_version, minor_, {args.index}, sizes[index], &table) || !table) {{
      throw plugin::PluginError(PLUGIN_ABI, "Invalid method table");
    }}
    methods_ = static_cast<const {table} *>(table);
  }}
  std::shared_ptr<void> instance_;
  const {table} *methods_;
  uint32_t minor_;
{context}
}};
}}  // namespace {package}""")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("api", "include", "package", "role", "id", "output", "clang"):
        parser.add_argument("--" + key, required=True)
    for key in ("major", "minor", "index", "slots"):
        parser.add_argument("--" + key, required=True, type=int)
    parser.add_argument("--since")
    parser.add_argument("--shared", action="store_true")
    parser.add_argument("--objects", nargs="*", default=[])
    parser.add_argument("--object-header")
    parser.add_argument("--prepare-header")
    parser.add_argument("--pair")
    parser.add_argument("--context")
    parser.add_argument("--python-support")
    parser.add_argument("--error-type")
    parser.add_argument("--consumer-error", default="plugin::PluginError")
    parser.add_argument("--errors", type=int, nargs=6, default=[1, 9, 6, 2, 13, 15])
    parser.add_argument("--flag", action="append", default=[])
    parser.add_argument("--history", required=True)
    parser.add_argument("--review", action="store_true")
    parser.add_argument("--versions", nargs="+", type=int, required=True)
    generate(parser.parse_args())
