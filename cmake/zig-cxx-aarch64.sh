#!/usr/bin/env sh
exec zig c++ -target aarch64-linux-musl "$@"
