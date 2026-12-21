# HTTP wire contracts

The `http_wire` library has no dependency on networking, JSON or native code.
Its functions are total on the package target (Linux x86-64). Bazel checks
the [contracts](src/lib.rt) against the [AnTT specification](specs/Lib.antt).
The [loop invariants](proofs/Invariants.antt) relate each remaining input
suffix to the original bytes.

| Operation | Checked property |
| --- | --- |
| `valid_name` | Accepts exactly nonempty sequences of HTTP token bytes. |
| `valid_value` | Allows horizontal tab, space, visible ASCII and bytes 128–255. Rejects CR, LF, DEL and every other control byte. |
| `append_field` | Preserves the entire existing buffer and appends exactly the supplied name, colon, space, value and CRLF, in that order. Callers must validate the inputs first. |
| `decimal_step`, `parse_length` | For one nonempty sequence of ASCII digits, computes the decimal length if it fits in 64 bits. Rejects invalid bytes and overflow. The caller handles surrounding whitespace and repeated fields. |
| `body_allowed` | Excludes responses to HEAD and statuses 1xx, 204 and 304, per the first rule of [RFC 9112 §6.3](https://www.rfc-editor.org/rfc/rfc9112.html#section-6.3). Successful CONNECT tunnels require separate handling. |
| `read_size` | Returns the minimum of remaining bytes and capacity, so neither limit is exceeded. |

These are properties of the byte operations. The integration tests cover the
callers, the transport and the native libraries separately.

Run from the package root after bootstrap.

```sh
target/tools/bin/bazel build //wire:http_wire
target/tools/bin/bazel test --test_output=errors //wire:http_wire_test
```
