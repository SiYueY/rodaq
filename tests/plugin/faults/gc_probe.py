"""Check release across cyclic garbage collection without relying on __del__."""
import gc
import weakref
from pathlib import Path


def record_release(path):
    with path.open("a", encoding="ascii") as stream:
        stream.write("1")


class Probe:
    previous = None

    def __init__(self):
        gc.collect()
        if Probe.previous is not None and Probe.previous() is not None:
            raise RuntimeError("Previous author instance retained")
        weakref.finalize(self, record_release, Path(__file__).with_suffix(".released"))
        self.cycle = self
        Probe.previous = weakref.ref(self)

    def apply(self, value):
        return value * 2
