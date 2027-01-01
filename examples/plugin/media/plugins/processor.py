from media_support import INVALID, Error


class DataProcessor:
    def process(self, packet, output):
        if output.write_bytes(packet.bytes()):
            raise Error(INVALID)

    def checksum(self, packet):
        return packet.gain() + sum(packet.bytes().get_data() or b"")
