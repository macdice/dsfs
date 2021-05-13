#ifndef DIRECTORY_HPP
#define DIRECTORY_HPP

#include "inode.hpp"

#include <cstddef>
#include <vector>

#include <sys/types.h>

/*
 * Which directory changes survive a power loss, if the directory hasn't
 * been fsynced since they were made.  Each directory keeps a prefix of its
 * unsynchronized changes and loses the rest.
 */
enum directory_writeback_mode {
	DIRECTORY_WRITEBACK_ALL,	// keep them all
	DIRECTORY_WRITEBACK_NONE,	// lose them all
	DIRECTORY_WRITEBACK_RANDOM	// lose a random suffix
};

/*
 * A directory that we have seen changes in.  It holds a file descriptor,
 * so that we can undo changes even after the directory has been renamed or
 * removed, and so that the inode number can't be reused while we're
 * tracking it.  The changes themselves are owned by the replayer, because
 * a rename can involve two directories.
 */
struct directory : inode {
	directory(int fd, ino_t inode_number) : fd(fd), inode_number(inode_number) {}
	~directory() override;

	void write(int fd, const char *data, std::size_t size, off_t offset) override;
	void truncate(int fd, std::size_t size) override;
	void synchronize(int fd) override {}	// see replayer::commit_directory()
	void lose_power() override {}			// see replayer::lose_power()
	void fail_synchronize() override {}

	int fd;
	ino_t inode_number;

	// Indexes into replayer::directory_changes, oldest first, of changes
	// that haven't been made durable by fsyncing this directory.
	std::vector<std::size_t> pending;
};

#endif
