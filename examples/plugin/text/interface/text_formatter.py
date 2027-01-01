import gi

gi.require_version("Text", "1.0")
from gi.repository import Text


def _adapt(name):
    def dispatch(self, value):
        try:
            result = getattr(self._implementation, name)(value)
            if isinstance(result, str) and "\x00" not in result:
                result.encode()
                return result
        except Exception:
            pass
        return None

    return dispatch


def contract(minor):
    if minor not in (0, 1):
        raise ValueError("Unsupported text version")
    required = {"upper": 1}
    if minor:
        required["lower"] = 1
    return Text.Formatter, minor, required, {key: _adapt(key) for key in required}
