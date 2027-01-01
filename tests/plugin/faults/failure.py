from media_support import Error


class Failure:
    def add(self, code, unused):
        raise Error(code)

    def sub(self, a, b):
        raise ValueError("foreign domain")

    def mul(self, a, b):
        return 0


class Broken(Failure):
    def __init__(self):
        raise ValueError("construction failed")
