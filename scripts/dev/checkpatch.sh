#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Run the kernel's checkpatch.pl --strict over the driver sources. checkpatch.pl and
# the two files it reads are downloaded once into ~/.cache/fl2000-checkpatch, out of
# the repository. Extra arguments go to checkpatch.pl.
#
#   scripts/dev/checkpatch.sh

REPO=$(dirname "$(dirname "$(dirname "$(readlink -f "$0")")")")
CACHE=${XDG_CACHE_HOME:-$HOME/.cache}/fl2000-checkpatch
URL=https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/plain/scripts

mkdir -p "$CACHE" || exit 1
for f in checkpatch.pl spelling.txt const_structs.checkpatch; do
	if [ ! -f "$CACHE/$f" ]; then
		curl -fsSL -o "$CACHE/$f" "$URL/$f" || { echo "cannot download $f"; exit 1; }
	fi
done

# From the cache directory, which is no git tree: checkpatch.pl leaves no camelcase
# cache file behind there
cd "$CACHE" || exit 1
declare -i status=0
for file in "$REPO"/drivers/gpu/drm/fl2000/*.[ch]; do
	perl checkpatch.pl --strict --no-summary --no-tree "$@" -f "$file"
	status=$status+$?
done

exit $status
