import string


class Formatter:
    def upper(self, text):
        return text.translate(str.maketrans(string.ascii_lowercase, string.ascii_uppercase))

    def lower(self, text):
        return text.translate(str.maketrans(string.ascii_uppercase, string.ascii_lowercase))
