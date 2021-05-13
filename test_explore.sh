#!/bin/sh
# Test dsfs_explore itself: one run where every crash should pass, and one
# with a check that must fail for some crash points.
set -e
echo explore
out=output/explore
./dsfs_explore --points 100 --seeds 3 --workdir $out tests/dir_durable_rename.log \
	tests/check_final.sh -- --writeback random --directory-writeback random > $out.log 2>&1 ||
	{ cat $out.log; exit 1; }
# 39 crashes, but only 8 distinct crash states
grep -q '^ok: 8, failed: 0, duplicates skipped: 31' $out.log || { cat $out.log; exit 1; }
# "final" isn't durable until operation 5, so this must fail for 1-4
if ./dsfs_explore --no-dedupe --points 100 --workdir $out tests/dir_durable_rename.log \
	sh -c 'test -e "$0/final"' > $out.log 2>&1 ; then
	echo "expected failures" ; cat $out.log ; exit 1
fi
grep -q '^ok: 9, failed: 4' $out.log || { cat $out.log; exit 1; }
# failures are kept for inspection
[ -d $out/crash.1.0 ] && [ -f $out/crash.1.0.check.out ] || { echo "failure not kept"; exit 1; }
# --lose-one: after the rename, losing only the rename breaks this check.  So
# does losing the creation of tmp, but only because that takes the rename
# with it, so only the rename is blamed.
./dsfs_explore --lose-one --points 100 --from 10 --to 13 --workdir $out \
	tests/dir_durable_rename.log \
	sh -c '[ "`cat $0/final 2> /dev/null`" = new ] || { echo "ERROR: lost the new version"; exit 1; }' \
	> $out.log 2>&1 && { echo "expected failures"; cat $out.log; exit 1; }
grep -q 'unsynced directory change: rename /tmp /final (e.g. 10.2)' $out.log ||
	{ cat $out.log; exit 1; }
if grep -q 'unsynced directory change: create /tmp' $out.log ; then
	cat $out.log; exit 1
fi
