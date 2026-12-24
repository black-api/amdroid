#!/bin/sh
# Increments out/.buildnum and writes include/amdroid/buildver.h.
# usage: bump-build.sh OUT_HEADER NUMFILE
out="$1"
numfile="$2"
mkdir -p "$(dirname "$numfile")" "$(dirname "$out")"
n=0
if [ -f "$numfile" ]; then n=$(cat "$numfile" 2>/dev/null); fi
case "$n" in *[!0-9]*|'') n=0 ;; esac
n=$((n + 1))
echo "$n" > "$numfile"
{
  echo '/* generated: build number, auto-incremented by tools/bump-build.sh: do not hand-edit */'
  printf '#define AMDROID_BUILDVER "%s"\n' "$n"
} > "$out.tmp"
if cmp -s "$out.tmp" "$out"; then rm -f "$out.tmp"; else mv "$out.tmp" "$out"; fi
