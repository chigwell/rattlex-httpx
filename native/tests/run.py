"""Compile and exercise the C ABI against the local Python fixtures."""

import os
from pathlib import Path
import shlex
import socket
import subprocess
import sys
import tempfile

NATIVE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(NATIVE.parent / "integration"))
from fixtures import servers


def main():
    with tempfile.TemporaryDirectory(prefix="httpx-native-") as tmp:
        binary = Path(tmp) / "transport_test"
        subprocess.run([
            *shlex.split(os.environ.get("CC", "cc")),
            "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread",
            *shlex.split(os.environ.get("CFLAGS", "")),
            NATIVE / "transport.c", NATIVE / "tests" / "transport_test.c",
            *shlex.split(os.environ.get("LDFLAGS", "")),
            "-l:libcurl.so.4", "-o", binary,
        ], check=True)
        with servers() as (args, _), socket.socket() as stalled:
            # Complete the TCP handshake but never read or answer: the TLS
            # handshake and an oversized HTTP upload must time out separately.
            stalled.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
            stalled.bind(("127.0.0.1", 0))
            stalled.listen()
            address = f"127.0.0.1:{stalled.getsockname()[1]}"
            payload = Path(tmp) / "upload.bin"
            payload.write_bytes(b"file-backed upload")
            subprocess.run([binary, *args, f"https://{address}", f"http://{address}",
                            payload], check=True, timeout=30)


if __name__ == "__main__":
    main()
