# Local protocol tests

Use Python 3.11+, the OpenSSL CLI and a virtual environment.

```sh
python3 -m pip install -r integration/requirements.txt
python3 integration/run.py                    # HTTPX and fixture self-check
python3 integration/run.py /path/to/binary    # compare the Rattlex executable too
```

Servers bind only to ephemeral ports on 127.0.0.1. Each run creates a temporary CA and
server keys. The test proxy accepts one absolute URL on the local HTTP origin.
It returns a fixed response without forwarding traffic and rejects CONNECT.

The executable receives nine positional arguments, in order:

1. HTTP/1.1 origin
2. HTTPS origin offering HTTP/2 via ALPN
3. HTTPS origin offering only HTTP/1.1
4. Trusted CA file
5. HTTP proxy
6. HTTPS origin signed by another CA
7. HTTPS origin with an expired certificate
8. HTTPS origin with a mismatched subject alternative name
9. Second HTTP origin for cross-origin redirects

Origins have no trailing slash. The executable must succeed, emit each of the
13 `check NAME=VALUE` records in `run.py` once and match the HTTPX server
observations for these scenarios. Additional requests are allowed so that
the client can run its own negative and streaming tests.

For multiplexing, request `/pair/a` and `/pair/b` concurrently. Both respond
with `paired` only after both streams arrive on one HTTP/2 connection.
For cancellation, open `/hold`, then `/peer`, wait for the second response's
headers, and cancel the first. Only a reset on the same connection releases
the second response's body, `survived`. The HTTPX baseline uses a separate h2
protocol check to exercise this reset explicitly.
