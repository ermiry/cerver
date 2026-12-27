#!/bin/bash

SUPPRESSIONS=test/suppressions.txt
JOBS=$(nproc)

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# a file that gcc could not analyze is a finding too: with -k the others are still analyzed
gcc_failed () {
	sed -n 's|^\(src/[^:]*\):.*internal compiler error: .*|\1|p' "$WORK/gcc.log" | sort -u > "$WORK/crashed.txt"
	sed -n 's|^make.*: \*\*\* \[.*objs/\(.*\)\.o\] Error .*|src/\1.c|p' "$WORK/gcc.log" | sort -u > "$WORK/failed.txt"

	sed 's|.*|gcc & internal-compiler-error|' "$WORK/crashed.txt"
	comm -13 "$WORK/crashed.txt" "$WORK/failed.txt" | sed 's|.*|gcc & not-analyzed|'

	[ -s "$WORK/failed.txt" ] || echo "gcc library not-built"
}

gcc_analyzer () {
	make clean > /dev/null
	make -k TYPE=test ANALYZER=1 WERROR=0 -j"$JOBS" > "$WORK/gcc.log" 2>&1 || gcc_failed
	sed -n 's|^\(src/[^:]*\):[0-9]*:[0-9]*: warning: .*\[-W\(analyzer-[a-z-]*\)\]$|gcc \1 \2|p' "$WORK/gcc.log"
}

scan_build () {
	make clean > /dev/null
	scan-build --use-cc=clang -o "$WORK/scan" bash -c "make TYPE=test WERROR=0 CC=\"\$CC\" -j$JOBS" 2>&1 \
		| sed -n 's|^\(src/[^:]*\):[0-9]*:[0-9]*: warning: .*\[\([a-z]*\.[a-zA-Z.]*\)\]$|scan-build \1 \2|p'
}

clang_tidy () {
	find src -name '*.c' | sort \
		| xargs -P "$JOBS" -n 4 bash -c 'clang-tidy --quiet "$@" -- -std=c11 -D_GNU_SOURCE -Iinclude -Isrc 2> /dev/null' tidy \
		| sed -n 's|^/*\(.*/\)\{0,1\}\(src/[^:]*\):[0-9]*:[0-9]*: warning: .*\[\([a-z0-9.,-]*\)\]$|clang-tidy \2 \3|p'
}

cppcheck_run () {
	cppcheck -q --enable=warning,portability --inline-suppr --suppress=normalCheckLevelMaxBranches \
		-D_GNU_SOURCE -D__GNUC__ -I include -I src --template='cppcheck {file} {id}' src 2>&1
}

{
	gcc_analyzer
	scan_build
	clang_tidy
	cppcheck_run
} | sort -u > "$WORK/findings.txt"

make clean > /dev/null

grep -v '^$\|^#' "$SUPPRESSIONS" | sort -u > "$WORK/suppressions.txt"

comm -23 "$WORK/findings.txt" "$WORK/suppressions.txt" > "$WORK/new.txt"
comm -13 "$WORK/findings.txt" "$WORK/suppressions.txt" > "$WORK/stale.txt"

echo "Findings: $(wc -l < "$WORK/findings.txt"), suppressed: $(wc -l < "$WORK/suppressions.txt")"

if grep -q 'internal-compiler-error$' "$WORK/findings.txt"; then
	echo "Files that gcc could not analyze:"
	grep 'internal-compiler-error$' "$WORK/findings.txt"
fi

if [ -s "$WORK/stale.txt" ]; then
	echo "Suppressions without a finding:"
	cat "$WORK/stale.txt"
fi

if [ -s "$WORK/new.txt" ]; then
	echo "New findings:"
	cat "$WORK/new.txt"
	exit 1
fi
