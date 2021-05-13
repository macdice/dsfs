#!/bin/sh
#
# Check that --lose-one snapshots taken in a single pass are identical to
# separate replays with --take N --lose-only K, for every crash point of every
# replay test log, and spot check what gets lost.

set -e
echo lose_one
for log in tests/*.log ; do
	name=`basename $log .log`
	case $name in
		parse_error|start_touch) continue ;;
	esac
	# keep the test's sector size and seed, but not its writeback modes
	args=`cat tests/$name.args 2> /dev/null | sed -E 's/--(directory-)?writeback [a-z]+//g'`
	operations=`wc -l < $log`
	out=output/lose_one.$name
	rm -fr $out && mkdir -p $out/target $out/crashes $out/single
	seq 0 $operations > $out/points
	./dsfs_replay $out/target $args --lose-one --crash-points $out/points \
		--crash-dir $out/crashes < $log > $out/stdout
	while read word id path ; do
		take=${id%.*}
		k=${id#*.}
		single=$out/single/$id
		mkdir $single
		./dsfs_replay $single $args --take $take --lose-only $k < $log > $single.out
		diff -a -u -r $single $path
		diff -a -u $single.out $path.replay.out
	done < $out/stdout
done

# Spot checks, from the durable rename pattern: after the rename (10
# operations), losing only the rename brings back the old file and leaves
# the temporary file in place; losing the temporary file's creation also
# loses the rename that depends on it.
c=output/lose_one.dir_durable_rename/crashes
grep -q '^unsynced directory change: rename /tmp /final$' $c/crash.10.2.blame
[ "`cat $c/crash.10.2/final`" = old ] && [ "`cat $c/crash.10.2/tmp`" = new ]
grep -q '^unsynced directory change: create /tmp (and 1 later changes in /)$' $c/crash.10.1.blame
[ "`cat $c/crash.10.1/final`" = old ] && [ ! -e $c/crash.10.1/tmp ]
[ "`cat $c/crash.10.0/final`" = new ]
# and file data: in the truncate test, after the second write but before
# the fsync, losing just that file's data
c=output/lose_one.truncate/crashes
grep -q '^unsynced data in /f' $c/crash.5.1.blame
