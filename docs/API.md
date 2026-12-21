# Client API

## Requests

Import from `rattlex_httpx`. Top-level functions create a fresh client. Use
`Client::new()?` or `AsyncClient::new()?` to keep cookies and connections.
Use `with_config(config)?` for client defaults. Async methods return futures.
Call `block_on(future)` outside an executor or use your own executor.

| Call | Purpose |
| --- | --- |
| `get(url)`, `head(url)`, `delete(url)`, `options(url)` | Request without a body |
| `post(url, bytes)`, `put(url, bytes)`, `patch(url, bytes)` | Request with a byte slice |
| `request(method, url)` | Custom method |
| `client.send(req)` | Buffer the response up to the configured limit |
| `client.stream(req)` | Return after headers, then consume the body incrementally |
| `client.upload(req)` | Start a streaming upload, returning a writer immediately for either client |

Create a `Request::new(method, url)`. Builder methods take the request by
value and return it, except `multipart` which returns a `Result<Request>`.
Relative references resolve against `Config.base_url` using URL resolution
rules. Include a trailing slash on a base directory. Use `resolve(base, url)`
to inspect the absolute URL. Only HTTP and HTTPS are accepted. Use the
authentication API instead of embedding credentials in the URL.

```rattlex
let req = Request::new("GET", "/search")
    .param("q", "two words")
    .param("tag", "red")
    .param("tag", "blue")
    .header("Accept", "application/json")
    .auth(Auth::basic("user", "password"))
    .timeout(Timeout::millis(3000))
    .follow_redirects(true);
```

- `param` and `form(&[("key", "value")])` encode spaces as + and preserve repeated keys.
- `content(bytes)` copies a binary body. `json(&value)` serializes a rattle-json value.
- `upload_file(path)` reads a regular file during the transfer. Keep it unchanged until completion.
- `Multipart::new().field("name", "alice").file("file", "hello.txt", "text/plain", b"hello")`
  builds a buffered multipart body. Pass it to `req.multipart(parts)?`.
- `header` appends an entry. Request entries override client defaults of the same
  name. The default User-Agent is `rattlex-httpx/0.1.0`. Use `headers.set` to replace, `remove` to delete, `get` for the first
  value and `get_all` for duplicates. Names are case-insensitive. Header injection
  and conflicting framing are errors. The transport chooses transfer encoding.
- Use `Auth::basic`, `Auth::digest`, an Authorization header or a request hook.
  Basic credentials require HTTPS for confidentiality. Client-level credentials
  and default headers apply to the initial URL. Only send them to trusted targets.

## Responses and errors

`Response` exposes `status_code`, `http_version`, `url`, `headers`, `content`
and `history` (status and URL for each followed redirect). A 404 still returns a
response. `is_success()` tests for 2xx, and `raise_for_status()?` returns
`Error::Status(code)` for other statuses. `text()?` decodes the declared charset via glibc iconv (UTF-8 by default),
`utf8()?` borrows UTF-8, `json()?`
parses JSON. Keep `content` for binary data. The original headers may contain
the compressed size even though the body has been decoded. Use `req.raw()`
to keep content coding intact.

`Result<T>` distinguishes invalid input, URL and header errors, TLS and
connection failures, proxy errors, four timeout phases, protocol violations,
I/O, cancellation, allocation, body limits, redirects, encoding, JSON and status.
See the [error enum and defaults](../src/lib.rt).

## Streaming and cancellation

```rattlex
let mut stream = client.stream(Request::new("GET", url))?;
stream.response.raise_for_status()?;
let mut buf = [0u8; 8192];
loop {
    let n = stream.read(&mut buf)?;
    if n == 0 { break; }
    println!("read {} bytes", n);
}
```

Use `stream.read_async(&mut buf).await?` for nonblocking reads. A nonempty
buffer returning zero means EOF. `collect()` or `collect_async().await`
returns the remaining network body with the response metadata. Drop a stream
to cancel it. On HTTP/2 other streams can finish on the same connection.

```rattlex
let mut upload = client.upload(Request::new("PUT", url))?;
upload.write(b"first")?;
upload.write(b"second")?;
let response = upload.finish()?;
```

Use `write_async` and `finish_async` with await for async uploads.
`finish_stream` and `finish_stream_async` return a streaming response.
Drop before finish to abort. A live writer has no replay buffer. Digest
authentication, explicit lengths and mock uploads are unsupported for this
path. If redirects are enabled and a redirect needs another request, finish
reports `Unrepeatable`. Use a buffered body or file when replay is needed.

## Configuration

| Field | Default and effect |
| --- | --- |
| `http2`, `follow_redirects` | Both off. Set either independently. |
| `verify`, `ca_file`, `cert_file`, `key_file` | Peer and host checks on. Empty paths use system defaults. Custom CA and client certificate/key paths are supported. |
| `trust_env`, `proxy` | Environment on. Set false to ignore proxy and CA variables. Explicit proxy URLs override environment selection. |
| `auth`, `netrc`, `cookies` | No default credentials. Optional netrc off. In-memory cookie engine on. An explicit Cookie header overrides it for that request. |
| `max_connections`, `max_keepalive`, `keepalive_secs` | 100 total, 20 cached, 5 seconds idle. |
| `timeout` | 5000 ms each for pool, connect, read and write. Set a field to 0 to turn off that client timer. These are phase limits, not a total deadline. |
| `max_redirects` | 20. A change of origin removes Authorization and configured auth from the next hop. Reapply custom secrets in hooks only after checking the target. |
| `max_body_bytes` | 64 MiB per buffered response after decompression. Stream larger responses. |
| `on_request`, `on_response` | Optional synchronous functions for each hop. The response hook sees headers before network body collection. Return an error to stop. |
| `mock` | Optional function from a request to a response result, without opening a socket. |

## Compatibility and trust boundary

[HTTPX 0.28.1](https://www.python-httpx.org/) is the behavioral reference.
The [consumer](../examples/consumer/src/main.rt) and [runner](../integration/run.py)
exercise both clients, URL parameters, forms, multipart, auth, cookies, proxy
routing, limits, compression, errors, streaming, ALPN, multiplexing and cancellation.
Differences include typed errors, strict character decoding and UTF-8 headers, function-pointer hooks,
a bounded buffered body and a client-scoped cookie jar without Python's mutable
cookie object. There is no Python runtime, CLI, ASGI or WSGI adapter. Proxy schemes
and decompression formats depend on the installed libcurl.

Rattlex implements the public API, redirect decisions, serialization and
response-head parsing, framing checks and stream ownership. A C adapter uses
one libcurl multi loop per client. libcurl handles socket I/O, DNS, HTTP/1.1 wire
transfer (including chunk framing), cookies, compression and proxy negotiation.
It uses OpenSSL for TLS and libnghttp2 for HTTP/2 and HPACK. Async calls use
a single reusable waiter per transfer that has suspended. It wakes the Rattlex executor.
Connection limits do not limit task counts. Bound application concurrency.
The [wire proofs](../wire/README.md) cover only the named Rattlex operations.
