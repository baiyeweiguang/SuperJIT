"""Send a single SuperJIT request. Takes a socket path and a JSON object."""
import argparse
import json
import socket
import struct

MAX_SIZE = 1 << 20


def read_exact(stream, size):
    data = bytearray()
    while len(data) < size:
        chunk = stream.recv(size - len(data))
        if not chunk:
            raise EOFError("Truncated IPC frame")
        data.extend(chunk)
    return data


def request(path, message, timeout=75):
    body = json.dumps(message, ensure_ascii=False, allow_nan=False).encode("utf-8")
    if not 1 <= len(body) <= MAX_SIZE:
        raise ValueError("Request must fit in one 1 MiB frame")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stream:
        stream.settimeout(timeout)
        stream.connect(str(path))
        stream.sendall(struct.pack(">I", len(body)) + body)
        size, = struct.unpack(">I", read_exact(stream, 4))
        if not 1 <= size <= MAX_SIZE:
            raise ValueError("Invalid reply size")
        return json.loads(read_exact(stream, size))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("socket")
    parser.add_argument("message", type=json.loads)
    options = parser.parse_args()
    answer = request(options.socket, options.message)
    print(json.dumps(answer, ensure_ascii=False))
    raise SystemExit(0 if answer.get("ok") else 1)
