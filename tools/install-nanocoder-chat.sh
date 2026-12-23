#!/bin/bash
# Optional user-local adapter for the official npm CLI. No edits to npm,
# startup files, project configuration, provider settings, or Node options.
set -euo pipefail
umask 077
if (( $# < 1 || $# > 2 )); then
    echo "usage: $0 /path/to/npm/bin/nanocoder [/path/to/node]" >&2
    exit 2
fi
prefix=${SIDE2_NANOCODER_PREFIX:-$HOME/.local}
src=$(cd -- "$(dirname -- "$0")" && pwd -P)
dest="$prefix/lib/side2/nanocoder"
link="$prefix/bin/nanocoder"
node=${2:-$(command -v node)}
cli=$1
if [[ $prefix != /* || $node != /* || $cli != /* || ! -x $node || ! -x $cli ||
      $(realpath -- "$cli") != */@nanocollective/nanocoder/dist/cli.js ]]; then
    echo "Expected absolute paths to Node and the @nanocollective/nanocoder npm CLI" >&2
    exit 1
fi
if ! "$node" --input-type=module -e 'process.exit(Number(process.versions.node.split(".")[0]) >= 22 ? 0 : 1)'; then
    echo "Nanocoder chat requires Node.js 22 or newer" >&2
    exit 1
fi
if [[ ( -e $link || -L $link ) && $(readlink -- "$link" || :) != "$dest/launch" ]]; then
    echo "Refusing to replace $link. Choose another SIDE2_NANOCODER_PREFIX." >&2
    exit 1
fi
mkdir -p -- "$dest" "$prefix/bin"
staging=$(mktemp -d "$dest/.install.XXXXXXXX")
trap 'rm -rf -- "$staging"' EXIT
install -m 600 "$src/nanocoder-chat.mjs" "$staging/nanocoder-chat.mjs"
{
    echo '#!/bin/bash'
    printf 'node=%q\ncli=%q\nobserver=%q\n' "$node" "$cli" "$dest/nanocoder-chat.mjs"
    cat <<'LAUNCH'
if [[ -n ${SIDE2_SESSION_ID:-} && -n ${SIDE2_SOCKET:-} && -t 0 &&
      ${SIDE2_NANOCODER_CHAT:-1} != 0 && -r $observer ]]; then
    exec "$node" --import="$observer" "$cli" "$@"
fi
exec "$node" "$cli" "$@"
LAUNCH
} >"$staging/launch"
chmod 700 "$staging/launch"
mv -fT -- "$staging/nanocoder-chat.mjs" "$dest/nanocoder-chat.mjs"
mv -fT -- "$staging/launch" "$dest/launch"
if [[ ! -L $link ]]; then ln -sT -- "$dest/launch" "$link"; fi
echo "Installed $link. Put $prefix/bin first on the SIDE2 PATH."
