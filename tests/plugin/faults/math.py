from demo_errors import RANGE, UNSUPPORTED, ServiceError


class Math:
    def __init__(self):
        self.count = 0

    def evaluate(self, left, right):
        self.count = (self.count + 1) % 5
        if self.count == 1:
            raise ServiceError(RANGE)
        if self.count == 2:
            raise ServiceError(UNSUPPORTED)
        if self.count == 3:
            raise ValueError("Foreign exception")
        return -100 if self.count else 2**63 - 1
