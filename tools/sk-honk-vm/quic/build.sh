#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Only for the disposable x86_64 VM fixture, not for the RAM or flash images.
set -eu
[ "$#" = 1 ] && [ -d "$1" ] || { echo 'Usage: build.sh GUEST_CASE_DIRECTORY' >&2; exit 2; }
dest=$(realpath "$1")
cd "$(dirname "$(realpath "$0")")"
export GOTOOLCHAIN=local CGO_ENABLED=0 GOOS=linux GOARCH=amd64
go build -mod=readonly -trimpath -buildvcs=false -ldflags='-s -w' -o "$dest/quic-sk" .
