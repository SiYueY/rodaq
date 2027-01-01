from analysis_errors import EmptyInput


class Statistics:
    def identity(self, value):
        return value

    def negative(self, value):
        return -value

    def increment(self, value):
        return value + 1

    def decrement(self, value):
        return value - 1

    def square(self, value):
        return value * value

    def bounds(self, samples):
        values = [samples.at(i) for i in range(samples.count())]
        if not values:
            raise EmptyInput()
        return min(values), max(values)
