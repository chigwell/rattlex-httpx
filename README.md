# rattlex-httpx

An HTTP client for [Rattlex](https://github.com/chigwell/rattlex). Make a single
request, reuse a connection pool, or multiplex concurrent requests over HTTP/2.
The public API uses Rattlex's Rust dialect and returns typed errors.

```rattlex
#![dialect(Rust)]
use rattlex_httpx::{Client, Request, Result, loads};

fn run() -> Result<()> {
    let client = Client::new()?;
    let payload = loads(r#"{"name":"Ada"}"#).unwrap();
    let request = Request::new("POST", "https://httpbin.org/anything")
        .param("lang", "en")
        .json(&payload);
    let response = client.send(request)?;
    response.raise_for_status()?;
    println!("{}", response.text()?);
    Ok(())
}

fn main() {
    run().unwrap();
}
```

## Install

Use Linux x86-64 with AVX2, [Rattlex v0.0.1](https://github.com/chigwell/rattlex/releases/tag/v0.0.1),
Bazel 9.3.1, [rpack 0.2.0](https://github.com/chigwell/rpack/tree/v0.2.0)
and a C compiler. On Ubuntu 24.04 install the development headers and CA bundle.

```sh
sudo apt-get install gcc libcurl4-openssl-dev ca-certificates
```

The transport needs libcurl 7.85 or newer built with OpenSSL, nghttp2 and
asynchronous DNS. Check `curl -V` for these features. Use a matching runtime
on the machine where the executable runs. Python HTTPX is only a test dependency.

From an existing rpack project with a matching toolchain:

```sh
rpack add rattlex_httpx --git https://github.com/chigwell/rattlex-httpx.git --tag v0.1.0
rpack check
rpack tree
```

Add the library to your `BUILD.bazel`. The binary opts into foreign linking and
runtime checks. All C dependencies come from the package.

```python
load("@rattlex//bazel:rules.bzl", "rattlex_binary")

rattlex_binary(
    name = "app",
    proved = False,
    cc_deps = [],
    foreign_stack = 1048576,
    deps = ["@rattlex//library/std", "@rattlex_httpx//:rattlex_httpx"],
)
```

Save a program in `src/main.rt` and run `bazel run //:app`. The
[independent example](examples/consumer/src/main.rt) uses a mock when run without
arguments and needs no network. JSON helpers and `Value` are re-exported from
[rattle-json](https://github.com/chigwell/rattle-json).

## Async and HTTP/2

```rattlex
#![dialect(Rust)]
use rattlex_httpx::{AsyncClient, Config, Result, block_on};

async fn run() -> Result<()> {
    let mut config = Config::new();
    config.http2 = true;
    let client = AsyncClient::with_config(config)?;
    let response = client.get("https://example.org/").await?;
    println!("{} {}", response.http_version, response.status_code);
    Ok(())
}

fn main() {
    block_on(run()).unwrap();
}
```

Both clients default to HTTP/1.1 and verify HTTPS certificates and hostnames.
Enabling HTTP/2 offers it via ALPN and allows HTTP/1.1 fallback. Use one client
per set of trust, proxy and cookie settings. The same client can serve multiple
in-flight requests. See [API and compatibility](docs/API.md) for streaming,
redirects, errors, authentication and differences from Python HTTPX.

## Develop and verify

Use a fresh parent directory. Bootstrap installs the pinned Rattlex tree
as a sibling called `rattlex` and puts Bazel and rpack under `target/tools`.
Besides the dependencies above, install Bash, Git, curl, OpenSSL CLI, tar,
GNU coreutils and Python 3.11+ with venv. Allow at least 16 GiB RAM and
10 GiB free disk space for the first proof build.

```sh
python3 -m venv .venv
source .venv/bin/activate
python3 -m pip install -r integration/requirements.txt
bash scripts/bootstrap.sh
bash scripts/check.sh
```

The [wire library](wire/README.md) has independent AnTT contracts and proofs.
Its verdict covers specific byte operations, not the entire client. The
Rattlex runtime layer and [native transport](native/transport.c) are tested
using temporary loopback servers, including invalid TLS certificates,
HTTP/2 cancellation and [comparisons with HTTPX](integration/README.md).
No public test endpoint is needed. The release workflow also installs the
tag in a fresh project before publishing the source release.

Based on [cookiecutter-rattlex-package](https://github.com/chigwell/cookiecutter-rattlex-package).
Distributed under the [MIT license](LICENSE).
