"""Build one discoverable GObject implementation per Python plugin."""
import inspect
import traceback

from gi.repository import GObject


def _validate(author, methods):
    if not inspect.isclass(author):
        raise TypeError("Expected a plugin class")
    inspect.signature(author).bind()
    functions = {}
    for name, arity in methods.items():
        method = inspect.getattr_static(author, name, None)
        if (not inspect.isfunction(method) or inspect.iscoroutinefunction(method)
                or inspect.isgeneratorfunction(method) or inspect.isasyncgenfunction(method)):
            raise TypeError(f"{author.__name__}.{name} must be a synchronous instance method")
        inspect.signature(method).bind(None, *([None] * arity))
        functions[name] = method
    return functions


def publish(module, author, contract):
    """Validate at import. Failed constructions remain unpublishable at level -1."""
    interface, minor, required, adapters = contract
    methods = _validate(author, required)

    def initialize(self):
        GObject.Object.__init__(self)
        self._level = -1
        try:
            instance = author()
            for name, method in methods.items():
                bound = getattr(instance, name)
                if (not inspect.ismethod(bound) or bound.__self__ is not instance
                        or bound.__func__ is not method):
                    raise TypeError(f"Constructor replaced {name}")
            self._implementation = instance
            self._level = minor
        except BaseException:
            traceback.print_exc()

    attributes = {
        "__module__": module,
        "__gtype_name__": f"PluginPython_{module}",
        "__init__": initialize,
        "plugin_level": GObject.Property(
            type=int, getter=lambda self: getattr(self, "_level", -1),
            flags=GObject.ParamFlags.READABLE),
    }
    for name in required:
        attributes["do_" + name] = adapters[name]
    return type("Extension", (GObject.Object, interface), attributes)
