from media_support import BUSY, Error


def defer(request, compute):
    def run():
        try:
            request.finish(compute())
        except Exception:
            request.fail()

    if not request.defer(run):
        raise Error(BUSY)


class AsyncService:
    def submit(self, request, packet):
        defer(request, packet.gain)

    def square(self, request, number):
        defer(request, lambda: number * number)
