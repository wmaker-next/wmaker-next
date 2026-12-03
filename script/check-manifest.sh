#!/bin/sh
#
# check-manifest.sh - verify every file referenced from automake
# *_SOURCES and EXTRA_DIST lists actually exists in the source tree, so
# typo drift like wmiv.hi vs wmiv.h is caught before make distcheck.
#
# Copyright (c) 2026 Window Maker Team
#
# Redistribution and use is allowed according to the terms of the
# 2-clause BSD license. See COPYING.WTFPL for the project licence.

set -u

srcdir=${1:-.}
builddir=${2:-.}
fail=0

# scratch copies of the tree (e.g. distcheck probes) are not scanned
for mf in $(find "$srcdir" \( -path "$srcdir/tmp" -o -path "$srcdir/.git" \) -prune -o -name Makefile.am -print); do
	dir=$(dirname "$mf")
	# same subdirectory under the build tree, for BUILT_SOURCES that
	# only exist there in a VPATH build (distcheck)
	bdir="$builddir${dir#"$srcdir"}"
	# pull the RHS of *_SOURCES / EXTRA_DIST assignments, joining
	# backslash continuations, dropping comment-only lines
	for f in $(awk '
	    /^[ \t]*#/ { next }
	    /(_SOURCES|^EXTRA_DIST)[ \t]*[+]?=/ {
		grab = 1
		sub(/^[^=]*=/, "")
	    }
	    grab {
		sub(/#.*$/, "")
		cont = sub(/\\$/, "")
		print
		if (!cont) grab = 0
	    }
	' "$mf"); do
		# skip make variables, autoconf substitutions, function-call
		# fragments and absolute paths
		case "$f" in
		    *'$'*|*'@'*|*'('*|*')'*|*,*|/*)
			continue ;;
		esac
		if [ ! -e "$dir/$f" ] && [ ! -e "$bdir/$f" ] && [ ! -e "$srcdir/$f" ]; then
			echo "missing: $mf references '$f'" >&2
			fail=1
		fi
	done
done

exit $fail
