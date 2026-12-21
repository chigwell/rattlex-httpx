#!/usr/bin/env bash
# Run the two independent builds and use fresh loopback servers on every run.
set -euo pipefail
cd "$(dirname "$0")/.."
export PATH="$PWD/target/tools/bin:$PATH"
for project in . examples/consumer; do
    (cd "$project" && rpack check && rpack install --locked && rpack tree)
done
cache="$PWD/target/bazel-cache"
run_bazel() {
    local action=$1
    shift
    bazel --batch --host_jvm_args=-Xmx1536m "$action" --jobs="${RATTLEX_JOBS:-2}" \
        --disk_cache="$cache" --lockfile_mode=error "$@"
}

# Building the unproved network client alone would skip the wire proofs.
run_bazel build //wire:http_wire //:rattlex_httpx
run_bazel test --test_output=errors //wire:http_wire_test
python3 native/tests/run.py
(cd examples/consumer && run_bazel build //:consumer)
binary="$PWD/examples/consumer/bazel-bin/consumer"
"$binary"
python3 integration/run.py "$binary"
