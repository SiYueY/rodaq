class EmptyInput(ValueError):
    pass


def convert(value):
    return value


def translate_error(error):
    return 1 if isinstance(error, EmptyInput) else 13
