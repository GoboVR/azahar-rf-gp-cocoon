#!/usr/bin/env bash
set -eu

# Ignored files include signing material, local workspaces and project history.
# Scope Git to one generated directory. Preview by default, even in scripts.
if [[ -n ${GIT_WORK_TREE+x} || -n ${GIT_DIR+x} || -n ${GIT_INDEX_FILE+x} ]]; then
    echo "Refusing cleanup with a redirected Git working tree, directory or index." >&2
    exit 1
fi
unset CDPATH
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
prefix=$(git rev-parse --show-prefix)
if [[ -n "$prefix" || $(git rev-parse --is-inside-work-tree) != true ]]; then
    echo "Run the copy under the repository's tools directory." >&2
    exit 1
fi

mode=-ndX
if [[ ${1-} == --apply ]]; then
    mode=-fdX
    shift
fi

case "${1-}" in
    build|doc-build|src/android/build|src/android/app/build) ;;
    *) echo "Usage: $0 [--apply] {build|doc-build|src/android/build|src/android/app/build}" >&2
       exit 2 ;;
esac
[[ $# == 1 ]] || exit 2
if [[ $mode == -ndX ]]; then
    echo "Preview only. A listed directory includes all its contents. Inspect $1/ before using --apply." >&2
fi
git clean "$mode" -- "$1/"
