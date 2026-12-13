#!/bin/sh
set -eu

script_dir=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
cd "$script_dir"
config=$(docker compose config)
project=$(printf '%s\n' "$config" |
	sed -n 's/^name: ["]*\([a-z0-9_-]*\)["]*$/\1/p')
if [ -z "$project" ]; then
	echo "could not determine the Compose project name" >&2
	exit 1
fi
printf '%s\n' "$project"
