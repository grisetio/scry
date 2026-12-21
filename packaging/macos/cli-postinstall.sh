#!/bin/sh
set -eu
target_volume=${3:-/}
target_volume=${target_volume%/}
bin_dir="$target_volume/usr/local/bin"
link="$bin_dir/scry"
dest=/Applications/Scry.app/Contents/MacOS/scry
if [ ! -d "$bin_dir" ]; then
    /bin/mkdir -p -m 0755 "$bin_dir"
fi
if [ -L "$link" ]; then
    current=$(/usr/bin/readlink "$link" || true)
    if [ "$current" = "$dest" ]; then
        exit 0
    fi
    printf 'scry postinstall: preserving existing symlink %s -> %s\n' "$link" "$current" >&2
    exit 0
fi
if [ -e "$link" ]; then
    printf 'scry postinstall: preserving existing %s (not replacing unrelated entry)\n' "$link" >&2
    exit 0
fi
/bin/ln -s "$dest" "$link"
