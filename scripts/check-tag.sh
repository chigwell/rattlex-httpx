#!/usr/bin/env bash
# Exercise an actual Git installation from the checked-out release commit.
set -euo pipefail
cd "$(dirname "$0")/.."
export PATH="$PWD/target/tools/bin:$PATH"
tag=${1:?Pass a tag like v0.1.0}
remote=${2:?Pass the HTTPS Git URL of this repository}
version=$(python3 -c 'import tomllib; print(tomllib.load(open("rattle.toml", "rb"))["package"]["version"])')
if [[ "$tag" != "v$version" ]]; then
    echo "Expected tag v$version based on rattle.toml." >&2
    exit 1
fi
expected=$(git rev-parse HEAD)
mkdir -p target
consumer=$(mktemp -d "$PWD/target/consumer.XXXXXXXX")
trap 'rm -rf -- "$consumer"' EXIT
cp -R examples/consumer/{.bazelversion,BUILD.bazel,src} "$consumer/"
cache="$PWD/target/bazel-cache"
cd "$consumer"
rpack init --name consumer --toolchain ../../../rattlex/rattlex
rpack add rattlex_httpx --git "$remote" --tag "$tag"
rpack check
actual=$(python3 -c 'import json; print(json.load(open("rattle.lock"))["packages"]["rattlex_httpx"]["commit"])')
if [[ "$actual" != "$expected" ]]; then
    echo "$tag resolves to $actual instead of $expected." >&2
    exit 1
fi
bazel --batch --host_jvm_args=-Xmx1536m run --jobs="${RATTLEX_JOBS:-2}" \
    --disk_cache="$cache" --symlink_prefix=/ //:consumer
