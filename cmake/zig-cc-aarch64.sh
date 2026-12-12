#!/usr/bin/env sh
exec zig cc -target aarch64-linux-musl "$@"
