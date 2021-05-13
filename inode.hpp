#ifndef INODE_HPP
#define INODE_HPP

#include <cstddef>

#include <sys/types.h>

struct inode {
	virtual ~inode() {}
	virtual void write(int fd, const char *data, std::size_t size, off_t offset) = 0;
	// Truncate (or extend) the file through fd.
	virtual void truncate(int fd, std::size_t size) = 0;
	virtual void synchronize(int fd) = 0;
	virtual void lose_power() = 0;
	// An fsync failed: unwritten data is lost, but the error has been
	// reported, so the next fsync won't fail.
	virtual void fail_synchronize() = 0;

	// Order of creation, so that we can visit inodes in a deterministic
	// order (inode numbers depend on the underlying file system).
	unsigned long serial = 0;
};

#endif
