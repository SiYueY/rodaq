"""Errors shared by Demo providers and clients."""
INVALID = 1
RANGE = 2
UNSUPPORTED = 9
EXCEPTION = 13


class ServiceError(Exception):
    def __init__(self, status):
        super().__init__(status)
        self.status = status


def translate_error(error):
    if isinstance(error, ServiceError) and error.status in (INVALID, RANGE, UNSUPPORTED):
        return error.status
    return EXCEPTION


def convert(value):
    return value
