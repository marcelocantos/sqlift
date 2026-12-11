#!/usr/bin/env bash
# Copyright 2026 The sqlift Authors
# SPDX-License-Identifier: Apache-2.0
#
# Owner gate. PG* must already point at a live server (make gate wraps
# this in scripts/with-postgres.sh). /release B.7 runs `make gate`.
#
# On success it records the tree it measured in .git/gate-attestation, and
# scripts/hooks/pre-push refuses a push whose tree that record does not
# name. The hook checks that this ran; it does not run it again.
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"

gate_tree=$(git rev-parse 'HEAD^{tree}')
gate_dirty=$(git status --porcelain)

if [ "$(uname -s)" = Darwin ]; then
    /bin/bash -c 'test "${BASH_VERSINFO[0]}" = 3'
    for script in scripts/*.sh scripts/hooks/pre-push; do
        /bin/bash -n "$script"
    done
fi

echo "→ cv test (SQLite + live Postgres)"
cv test
echo "✓ cv test"

echo "→ cv sanitize (the same suite under ASan and UBSan)"
cv sanitize
echo "✓ cv sanitize"

echo "→ bundle sync"
cv bundle
if ! git diff --quiet -- go/sqlift; then
    echo "go/sqlift bundled sources drifted from dist/: run cv bundle and commit." >&2
    git --no-pager diff --stat -- go/sqlift
    exit 1
fi
echo "✓ bundle sync"

echo "→ go test + vet"
(
    cd go/sqlift
    CGO_LDFLAGS=-lsqlite3 GOWORK=off go test -count=1 ./...
    CGO_LDFLAGS=-lsqlite3 GOWORK=off go vet ./...
)
echo "✓ go test + vet"

# Linux runs unless the machine cannot and says so by name:
#   SQLIFT_GATE_SKIP=linux make gate
suites_ran="cpp,cpp-sanitize,go"
suites_skipped=""
if command -v docker >/dev/null 2>&1 && command -v gh >/dev/null 2>&1; then
    echo "→ Linux (Ubuntu in Docker): cv test + go test"
    /bin/bash scripts/gate-linux.sh
    suites_ran="$suites_ran,linux"
else
    case " ${SQLIFT_GATE_SKIP:-} " in
        *" linux "*)
            echo "· linux skipped by SQLIFT_GATE_SKIP (docker or gh missing)"
            suites_skipped="linux" ;;
        *)
            echo "✗ linux cannot run: docker or gh is missing." >&2
            echo "  Install them, or run with SQLIFT_GATE_SKIP=linux to gate without it." >&2
            exit 1 ;;
    esac
fi

[ "$(git rev-parse 'HEAD^{tree}')" = "$gate_tree" ]
[ "$(git status --porcelain)" = "$gate_dirty" ]
attestation=$(git rev-parse --git-path gate-attestation)
record=$(mktemp "${attestation}.XXXXXX")
trap 'rm -f "$record"' EXIT
dirty_count=0
if [ -n "$gate_dirty" ]; then
    dirty_count=$(printf '%s\n' "$gate_dirty" | wc -l | tr -d ' ')
fi
# Fields: tree, dirty count, time, suites that ran, suites skipped by name.
printf '%s %s %s ran=%s skipped=%s\n' "$gate_tree" "$dirty_count" \
    "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$suites_ran" "${suites_skipped:-none}" > "$record"
echo "gate: ran $suites_ran; skipped ${suites_skipped:-none}"
mv "$record" "$attestation"
