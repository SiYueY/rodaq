"""Conversions shared by the four Media interfaces."""


INVALID = 11
BUSY = 12
KEY = 16

class Error(Exception):
    def __init__(self, code):
        super().__init__(code)
        self.code = code


def translate_error(error):
    if isinstance(error, Error) and type(error.code) is int and 10 <= error.code <= 16:
        return error.code
    return 13


def convert(value):
    return value
