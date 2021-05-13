#!/bin/sh
#
# Check that crash snapshots taken in a single pass are identical to separate
# replays with --take N, using the expected output of the replay tests.

set -e
echo crash_snapshots
for log in tests/*.log ; do
	name=`basename $log .log`
	case $name in
		# these test error handling and --start-touch, not crash states
		parse_error|start_touch) continue ;;
	esac
	if [ -f tests/$name.args ] ; then
		args="` cat tests/$name.args `"
	else
		args="--sector-size 3 --writeback even"
	fi
	operations="` wc -l < $log `"
	out=output/snapshots.$name
	rm -fr $out && mkdir -p $out/target $out/crashes
	seq 0 $operations > $out/points
	./dsfs_replay $out/target $args --crash-points $out/points \
		--crash-dir $out/crashes < $log > $out/stdout
	for i in ` seq 0 $operations ` ; do
		diff -a -u -r -x .empty expected/$name.$i $out/crashes/crash.$i
		# the output of each --take N run, from the combined expected output
		awk -v i=$i '/^--- take / { on = ($3 == i); next } on' \
			expected/$name.stdout > $out/expected.$i
		diff -a -u $out/expected.$i $out/crashes/crash.$i.replay.out
	done
done
