#!/usr/bin/env bash
# Set up the release compiler next to this project and local tools under target/.
set -euo pipefail
cd "$(dirname "$0")/.."
if [[ $(uname -sm) != "Linux x86_64" ]] || ! grep -qw avx2 /proc/cpuinfo; then
    echo "Rattlex v0.0.1 requires x86-64 Linux with AVX2." >&2
    exit 1
fi
for tool in python3 gcc git curl sha256sum tar; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
python3 -c 'import sys; sys.version_info >= (3, 11) or sys.exit("Use Python 3.11 or newer")'
mkdir -p target/tools/bin
if [[ ! -e ../rattlex ]]; then
    sha=8b549ae781ceede2249e729fcba9754df195aed8
    curl -fsSL --proto '=https' --retry 3 --retry-all-errors --connect-timeout 20 --max-time 300 \
        "https://raw.githubusercontent.com/chigwell/rattlex/$sha/install.sh" -o target/install.sh
    echo '6dbc0f9dccc44f07abab194affe930c13d9176877fd33539cc5dcbc1bc4f2bb0  target/install.sh' | sha256sum -c -
    bash target/install.sh v0.0.1 ../rattlex
fi
compiler=../rattlex/rattlex/build/rattlex
if [[ ! -x "$compiler" ]]; then
    echo "Expected Rattlex v0.0.1 at ../rattlex. Existing directories are preserved." >&2
    exit 1
fi
# Detect common mixed installations, including an old release beside a new binary.
(cd ../rattlex && sha256sum --check --strict - <<'SUMS'
eae7acffa5e68aac0e41e871648b6c9ddf28dd1fd63d9f9e5f865674a53782d0  rattlex/build/rattlex
9f6daf04828909cbfa92815ed3787944604382480e59d50e161c7e75eacabbf1  rattlex/MODULE.bazel
46b6a1fd660f87f6d0cf75a7fe591db6031d9388eca672f2af5dd2bb09159992  rattlex/bazel/rules.bzl
022758f8c0a7ec36921dd57757b372d50be686a8dd1b70c884f050088acd0aca  rattlex/library/core/src/lib.rt
c4fc873fc83301ae64bcc5d917126514054a39d79c53f7ca0ca54775bd8524de  rattlex/library/std/src/lib.rt
c8c347f6a3fadb2ff47ae90d5407c86db8d345a13157a2f02df9d7765ea49447  antt/Cargo.lock
c6813cefa42196b81ad368c6bb2260a0a884208ab501a30ea7f20d98606d24f5  x86-model/README.md
SUMS
)

version=$(cat .bazelversion)
curl -fsSL --proto '=https' --retry 3 --retry-all-errors --connect-timeout 20 --max-time 300 \
    "https://releases.bazel.build/$version/release/bazel-$version-linux-x86_64" -o target/bazel
echo '7f775b54bbec487efaf0f49ccda1d2ed02cd34f582edfdd6aeeec76e39ef585c  target/bazel' | sha256sum -c -
install -m 755 target/bazel target/tools/bin/bazel
curl -fsSL --proto '=https' --retry 3 --retry-all-errors --connect-timeout 20 --max-time 300 \
    'https://raw.githubusercontent.com/chigwell/rpack/9eb9ee07193a2e1e669cddfc9551e422117c75e9/src/rattle_pack/cli.py' -o target/rpack
echo '664ca61b8e18b760177c70690f7f3c301850eaecc6c7272e0d34bdd3654ef44b  target/rpack' | sha256sum -c -
install -m 755 target/rpack target/tools/bin/rpack
target/tools/bin/rpack --version
