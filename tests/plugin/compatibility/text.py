"""Synthetic Text 1.0 and malformed authors. These are not historical binaries."""
from pathlib import Path
import shutil


def verify_text(run, build, examples, work, platform, text, apps, libdir):
    root = work / "text-checks"
    legacy = root / "legacy"
    legacy.mkdir(parents=True)
    # Limit the library's public prefix and remove the second callable slot.
    # Keep the GInterface capacity reserved for the extension.
    source = examples / "text/interface"
    body = (source / "formatter.c").read_text()
    body = body.replace("minor > 1", "minor > 0").replace("1, 1, 0,", "1, 0, 0,")
    body = body.replace("{upper, lower}", "{upper, NULL}")
    body = body.replace("g_free(result);", 'if (result) g_print("released\\n"); g_free(result);')
    (legacy / "formatter.c").write_text(body)
    flags = run("pkg-config", "--cflags", "--libs", "gobject-2.0").split()
    library = legacy / libdir / "libtext.so.1"
    library.parent.mkdir()
    includes = ["-I" + str(p / "include") for p in (platform, text)]
    run("cc", "-std=c11", "-shared", "-fPIC", "-Wl,-soname,libtext.so.1", *includes,
        "-I" + str(source), legacy / "formatter.c", *flags, "-o", library)
    probe = root / "probe"
    run("c++", "-std=c++17", *includes, Path(__file__).with_suffix(".cpp"),
        "-L" + str(text / libdir), "-L" + str(platform / libdir), "-ltext", "-lplugin",
        "-o", probe)
    prefix = root / "prefix"
    run("cc", "-std=c11", *includes, Path(__file__).with_name("text_prefix.c"),
        "-L" + str(text / libdir), "-L" + str(platform / libdir), "-ltext", "-lplugin",
        "-o", prefix)
    launch = [platform / "bin/plugin-run", "--prefix", text]
    for lang in ("c", "cpp", "python"):
        for minor in (0, 1):
            module = f"format_{lang}_{minor}"
            run(*launch, prefix, apps / "plugins", module, expected=[])
            if minor == 0:
                run(*launch, "--prefix", legacy, prefix, apps / "plugins", module,
                    expected=["released"])
            run(*launch, "--prefix", legacy, probe, apps / "plugins", module,
                expected=["rejected"] if minor else ["released", "ABC", "unsupported"])

    authors = root / "bad"
    shutil.copytree(examples / "text/plugins", authors)
    cpp = authors / "cpp/formatter.hpp"
    cpp.write_text(cpp.read_text().replace("return text;", r'return std::string("A\0B", 3);'))
    python = authors / "python/formatter.py"
    python.write_text('class Formatter:\n    def upper(self, text):\n        return "A\\0B"\n'
                      '    def lower(self, text):\n        raise ValueError()\n')
    c = authors / "c/formatter.c"
    c.write_text(c.read_text().replace("text_copy(text)", r'text_copy("\xff")')
                 .replace("char * data =", "(void)text;\n  char * data ="))
    for lang in ("c", "cpp", "python"):
        build(authors / lang, root / lang, root / "apps")
        run(*launch, "--prefix", legacy, prefix, root / "apps/plugins", f"format_{lang}_0",
            "invalid", expected=["released"] if lang == "c" else [])
        run(*launch, probe, root / "apps/plugins", f"format_{lang}_1", expected=["failed"])
