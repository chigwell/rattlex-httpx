"""Run the HTTPX baseline and an optional Rattlex consumer on the same fixtures."""

import argparse
import asyncio
import gzip
from contextlib import contextmanager
import os
import socket
import ssl
import subprocess
import sys
from urllib.parse import urlsplit

import httpx
from h2.connection import H2Connection
from h2.events import DataReceived, ResponseReceived, StreamEnded

from fixtures import servers


@contextmanager
def raises(kind):
    try:
        yield
    except kind:
        return
    raise AssertionError(f"expected {kind.__name__}")


def check(name, expected, actual):
    if actual != expected:
        raise AssertionError(f"{name}: expected {expected!r}, got {actual!r}")


def cancel_one(context, base):
    """Exercise the RST_STREAM fixture independently of client cancellation policy."""
    url = urlsplit(base)
    context.set_alpn_protocols(["h2"])
    connection = H2Connection()
    with socket.create_connection((url.hostname, url.port), timeout=5) as sock, \
            context.wrap_socket(sock, server_hostname=url.hostname) as tls:
        connection.initiate_connection()
        for stream, path in [(1, "/hold"), (3, "/peer")]:
            connection.send_headers(stream, [
                (":method", "GET"), (":scheme", "https"),
                (":authority", url.netloc), (":path", path),
            ], end_stream=True)
        tls.sendall(connection.data_to_send())
        received = bytearray()
        opened = set()
        while data := tls.recv(65536):
            for event in connection.receive_data(data):
                if isinstance(event, ResponseReceived):
                    opened.add(event.stream_id)
                    if opened == {1, 3}:
                        connection.reset_stream(1, error_code=8)
                elif isinstance(event, DataReceived) and event.stream_id == 3:
                    received += event.data
                elif isinstance(event, StreamEnded) and event.stream_id == 3:
                    check("peer after reset", b"survived", received)
                    return
            tls.sendall(connection.data_to_send())
        raise AssertionError("peer closed before response")


async def check_async(http, h2, context):
    async with httpx.AsyncClient(http2=True, verify=context, trust_env=False) as client:
        check("async h1", "HTTP/1.1", (await client.get(http + "/version")).text)
        check("async h2", "HTTP/2", (await client.get(h2 + "/version")).text)
        pair = await asyncio.gather(client.get(h2 + "/pair/a"), client.get(h2 + "/pair/b"))
        check("concurrent streams", ["paired", "paired"], [r.text for r in pair])
        check("flow control", b"x" * 262144, (await client.get(h2 + "/large")).content)
        check("GOAWAY", "bye", (await client.get(h2 + "/goaway")).text)
        check("new connection", "ok", (await client.get(h2 + "/ok")).text)


def reference(args, trace):
    http, h2, h1, ca, proxy, untrusted, expired, wrong, _ = args
    context = ssl.create_default_context(cafile=ca)
    results = {}

    def record(name, expected, actual):
        check(name, expected, actual)
        results[name] = actual

    with httpx.Client(verify=context, http2=True, trust_env=False) as client:
        record("ok", "ok", client.get(http + "/ok").text)
        record("version", "HTTP/2", client.get(h2 + "/version").text)
        record("fallback", "HTTP/1.1", client.get(h1 + "/version").text)
        record("chunked", "hello world", client.get(http + "/chunked").text)
        record("gzip", "compressed", client.get(http + "/gzip").text)
        record("auth", "ok", client.get(http + "/basic", auth=("alice", "secret")).text)
        record("echo", "hello", client.post(http + "/echo", content=b"hello").text)
        record("status", "404", str(client.get(http + "/status/404").status_code))
        record("redirect", "ok", client.get(http + "/redirect", follow_redirects=True).text)
        record("cookie", "sid=abc", client.get(http + "/cookie").text)
        record("cross", "", client.get(http + "/cross", auth=("alice", "secret"),
                                       follow_redirects=True).text)
        record("multipart", "ok", client.post(http + "/multipart", data={"name": "alice"},
                                              files={"file": ("hello.txt", b"hello")}).text)
        with httpx.Client(proxy=proxy, trust_env=False) as proxied:
            record("proxy", "proxied", proxied.get(http + "/proxy").text)
        for code, result in [(303, "GET:"), (307, "POST:hello")]:
            response = client.post(f"{http}/{code}", content=b"hello", follow_redirects=True)
            check("redirect method/body", result, response.text)
        check("patch", "PATCH:hi", client.patch(http + "/method", content=b"hi").text)
        check("delete", "DELETE:", client.delete(http + "/method").text)
        check("options", "OPTIONS:", client.options(http + "/method").text)
        form = client.post(http + "/echo", data={"text": "x + y"})
        check("form", "text=x+%2B+y", form.text)
        check("digest", "ok", client.get(http + "/digest", auth=httpx.DigestAuth("alice", "secret")).text)
        check("reused socket", ["1", "2"], [client.get(http + "/connection").text for _ in range(2)])
        with client.stream("GET", http + "/gzip") as raw:
            check("raw", b"compressed", gzip.decompress(b"".join(raw.iter_raw())))
        # Only the shared scenarios are mandatory. The rest exercise the fixtures.
        mandatory = set(trace)
        check("query", "x=a+b", client.get(http + "/query", params={"x": "a b"}).text)
        check("repeated header", ["one", "two"],
              client.get(http + "/duplicates").headers.get_list("x-demo"))
        for base in (http, h2):
            check("HEAD", b"", client.head(base + "/ok").content)
            check("json upload", {"n": 1}, client.post(base + "/echo", json={"n": 1}).json())
            check("streamed upload", b"abcd",
                  client.put(base + "/echo", content=iter((b"ab", b"cd"))).content)
        for path in ("/bad-length", "/conflict", "/bad-chunk"):
            with raises(httpx.RemoteProtocolError):
                client.get(http + path)
        with raises(httpx.ReadTimeout):
            client.get(http + "/slow", timeout=httpx.Timeout(5, read=.1))
        for base in (untrusted, expired, wrong):
            with raises(httpx.ConnectError):
                client.get(base + "/ok")
    asyncio.run(check_async(http, h2, context))
    cancel_one(context, h2)
    return results, mandatory


def consumer(binary, args, trace, reference_trace, expected):
    # Keep user-specific trust, proxies and credentials out of these local tests.
    env = {name: os.environ[name] for name in ("PATH", "LD_LIBRARY_PATH") if name in os.environ}
    result = subprocess.run([binary, *args], env=env, timeout=90, stdout=subprocess.PIPE)
    sys.stdout.buffer.write(result.stdout)
    result.check_returncode()
    observed = set()
    for line in result.stdout.decode().splitlines():
        if line.startswith("check "):
            name, value = line[6:].split("=", 1)
            if name in observed:
                raise AssertionError(f"duplicate result: {name}")
            check(name, expected[name], value)
            observed.add(name)
    if missing := expected.keys() - observed:
        raise AssertionError(f"missing results: {sorted(missing)}")
    if missing := reference_trace - set(trace):
        raise AssertionError(f"missing server observations: {sorted(missing)}")
    print(f"Matched {len(reference_trace)} distinct method/path/protocol/status tuples and "
          f"{len(observed)} result values against HTTPX.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", nargs="?", help="Rattlex integration executable")
    options = parser.parse_args()
    with servers() as (args, trace):
        expected, reference_trace = reference(args, trace)
        print(f"HTTPX {httpx.__version__} sync/async fixture checks passed.", flush=True)
        if options.binary:
            trace.clear()
            consumer(options.binary, args, trace, reference_trace, expected)


if __name__ == "__main__":
    main()
