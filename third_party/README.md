# Source dependencies

The gitlink at `third_party/libpeas` pins GNOME libpeas 2.0.7
(LGPL-2.1-or-later, see [COPYING](libpeas/COPYING)). It supplies discovery,
loaders, fixed dependencies and GObject extension construction.

Run `git submodule update --init -- third_party/libpeas` during preparation.
Check `git submodule status` and a clean submodule before packaging.
The ordinary CMake build never fetches sources. Use the [build guide](../examples/plugin/README.md)
to build Meson into a separate prefix. GLib >= 2.74 is required.
Validate the installed pkg-config version, loader and independent consumers.

A source distribution must include the contents of the pinned checkout and
its license, excluding Git metadata. A parent git archive alone omits this
tree. Include the corresponding sources and notices with bundled binaries.
