#include "directory.hpp"

#include <stdexcept>

#include <unistd.h>

directory::~directory()
{
	::close(fd);
}

void
directory::write(int fd, const char *data, std::size_t size, off_t offset)
{
	throw std::runtime_error("cannot write to directory");
}

void
directory::truncate(int fd, std::size_t size)
{
	throw std::runtime_error("cannot truncate a directory");
}
