from media_support import BUSY, KEY, Error


class EventSource:
    def __init__(self):
        self.key = None

    def subscribe(self, stream, count):
        if self.key is not None:
            raise Error(BUSY)
        if not stream.sequence(count):
            raise Error(BUSY)
        self.key = stream.key()

    def stop(self, key):
        if self.key != key:
            raise Error(KEY)
        self.key = None

    def limit(self, count):
        return count * 16
