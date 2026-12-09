#!/usr/bin/env bash
# Fetch the submodules for CI at depth 1, several at a time.
#
# `git submodule update --depth 1 --jobs N` clones in parallel but then fetches
# each pinned commit that is not a branch tip one after the other (~1 s each).
# Here every top-level submodule is updated by its own process; the few nested
# ones follow. A failure falls back to a full fetch.
# Usage: fetch_submodules.sh [jobs]
set -u
jobs="${1:-8}"

git submodule sync --quiet --recursive
git submodule init --quiet
if git config --file .gitmodules --get-regexp '^submodule\..*\.path$' | awk '{ print $2 }' |
    xargs -P "$jobs" -I{} git submodule update --quiet --depth 1 -- {} &&
    git submodule update --init --recursive --depth 1 --jobs "$jobs"; then
    git submodule status --recursive | wc -l | xargs printf 'Fetched %s submodules at depth 1\n'
    exit 0
fi
echo "::warning::Shallow submodule fetch failed, fetching full history"
git submodule update --init --recursive --jobs "$jobs"
