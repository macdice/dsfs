CXXFLAGS=-Wall -g -O2 -std=c++17
FUSE_CFLAGS!=pkg-config --cflags fuse 2>/dev/null || echo -I/usr/local/include
FUSE_LIBS!=pkg-config --libs fuse 2>/dev/null || echo -L/usr/local/lib -lfuse

REPLAY_OBJS= \
	dsfs_replay.o \
	directory.o \
	file.o \
	operation.o \
	replayer.o \
	report.o

all: dsfs_record dsfs_replay test_program

# crude, but better than stale objects
$(REPLAY_OBJS): directory.hpp file.hpp inode.hpp operation.hpp replayer.hpp report.hpp

dsfs_record.o: dsfs_record.cpp
	$(CXX) -c -o $@ dsfs_record.cpp $(CXXFLAGS) $(FUSE_CFLAGS)

dsfs_record: dsfs_record.o
	$(CXX) -o $@ dsfs_record.o $(CXXFLAGS) $(FUSE_LIBS)

dsfs_replay: $(REPLAY_OBJS)
	$(CXX) -o $@ $(REPLAY_OBJS) $(CXXFLAGS)

test_program: test_program.o
	$(CXX) -o $@ test_program.o $(CXXFLAGS)

check: check-record check-replay

check-record: test_program
	@echo "=== record tests (requires fuse) ==="
	@for test in record1 record2 ; do ./test_record.sh $$test ; done

check-replay:
	@echo "=== replay tests ==="
	@for test in tests/*.log ; do ./test_replay.sh $$(basename $$test | cut -f1 -d'.') ; done
	@./test_directory_random.sh
	@./test_crash_snapshots.sh
	@./test_lose_one.sh
	@./test_explore.sh

clean:
	rm -fr output dsfs_record dsfs_replay dsfs_record.o test_program test_program.o $(REPLAY_OBJS)

check-syntax:
	$(CXX) -o /dev/null -S ${CHK_SOURCES} ${CXXFLAGS} || true
