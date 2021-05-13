#!/bin/sh
#
# Replay tests/NAME.log once for every prefix of the log (0..N operations),
# and compare each resulting directory tree with expected/NAME.i.  The
# concatenated stdout of all runs is compared with expected/NAME.stdout.
#
# Replay options are read from tests/NAME.args if it exists.
#
# Set REGEN=1 to (re)generate the expected output instead of comparing.
# Check the result carefully before committing it!

set -e

test_name="$1"
log="tests/$test_name.log"
args_file="tests/$test_name.args"
operations="` wc -l < $log `"

if [ -f "$args_file" ] ; then
	args="` cat $args_file `"
else
	args="--sector-size 3 --writeback even"
fi

mkdir -p output
stdout=output/$test_name.stdout
: > $stdout

echo $test_name
for i in ` seq 0 $operations ` ; do
	target_dir=output/$test_name.$i
	rm -fr $target_dir && mkdir -p $target_dir
	echo "--- take $i" >> $stdout
	./dsfs_replay $target_dir $args --take $i < $log >> $stdout 2>&1 || \
		echo "exit status $?" >> $stdout
done

if [ -n "$REGEN" ] ; then
	for i in ` seq 0 $operations ` ; do
		target_dir=output/$test_name.$i
		expected_dir=expected/$test_name.$i
		rm -fr $expected_dir
		cp -R $target_dir $expected_dir
		# git can't store empty directories
		find $expected_dir -type d -empty -exec touch {}/.empty \;
	done
	cp $stdout expected/$test_name.stdout
	exit 0
fi

for i in ` seq 0 $operations ` ; do
	target_dir=output/$test_name.$i
	expected_dir=expected/$test_name.$i
	if [ ! -d $expected_dir ] ; then
		echo "missing expected output $expected_dir" >&2
		exit 1
	fi
	diff -a -u -r -x .empty $expected_dir $target_dir
done
diff -a -u expected/$test_name.stdout $stdout
