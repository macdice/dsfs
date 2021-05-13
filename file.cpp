#include "file.hpp"
#include "report.hpp"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Like pwrite(), but with retry and exceptions.
 */
static void
write_all(int fd, const char *data, std::size_t size, off_t offset)
{
	std::size_t written_so_far = 0;

	do {
		ssize_t written = ::pwrite(fd,
								   data + written_so_far,
								   size - written_so_far,
								   offset + written_so_far);
		if (written < 0) {
			std::string error = std::strerror(errno);
			throw std::runtime_error("could not write: " + error);
		}
		written_so_far += written;
	} while (written_so_far < size);
}

/*
 * Like pread(), but with retry and exceptions.
 */
static std::size_t
read_all(int fd, char *data, std::size_t size, off_t offset)
{
	std::size_t read_so_far = 0;

	do {
		ssize_t read = ::pread(fd,
							   data + read_so_far,
							   size - read_so_far,
							   offset + read_so_far);
		if (read < 0) {
			std::string error = std::strerror(errno);
			throw std::runtime_error("could not read: " + error);
		} else if (read == 0) {
			break;
		}
		read_so_far += read;
	} while (read_so_far < size);

	return read_so_far;
}

file::file(std::size_t sector_size, file_writeback_mode writeback_mode,
		   std::mt19937& rng) :
	sector_size(sector_size),
	writeback_mode(writeback_mode),
	rng(rng)
{
}

bool
file::writeback_p(int sector_number)
{
	switch (writeback_mode) {
	case FILE_WRITEBACK_ALL:
		return true;
	case FILE_WRITEBACK_NONE:
		return false;
	case FILE_WRITEBACK_ODD:
		return sector_number % 2 == 1;
	case FILE_WRITEBACK_EVEN:
		return sector_number % 2 == 0;
	case FILE_WRITEBACK_RANDOM:
		// std::mt19937's output sequence is specified by the
		// standard, so results are the same on every platform.
		return (rng() & 1) == 0;
	default:
		throw std::runtime_error("unexpected file writeback mode");
	}
}

void
file::write(int fd, const char *data, std::size_t size, off_t offset)
{
	while (size > 0) {
		int sector_number = offset / sector_size;
		std::size_t offset_in_sector = offset % sector_size;
		std::size_t bytes_in_sector = std::min(size, sector_size - offset_in_sector);
		std::size_t end_in_sector = offset_in_sector + bytes_in_sector;
		off_t sector_begin = offset - offset_in_sector;

		if (writeback_p(sector_number)) {
			auto it = unwritten_sectors.find(sector_begin);

			if (it == unwritten_sectors.end()) {
				// Dump this one straight into the underlying file
				// system.
				write_all(fd, data, bytes_in_sector, offset);
				mark_written(offset, bytes_in_sector);
			} else {
				// We have older buffered changes to this sector, which
				// would be lost if we just wrote the new bytes and
				// forgot the buffer.  The whole sector reaches the
				// disk, including the older changes, so merge and
				// write it all.
				std::vector<char>& sector = it->second;

				if (sector.size() < end_in_sector)
					sector.resize(end_in_sector);
				std::memcpy(sector.data() + offset_in_sector,
							data,
							bytes_in_sector);
				write_all(fd, sector.data(), sector.size(), sector_begin);
				mark_written(sector_begin, sector.size());
				unwritten_sectors.erase(it);
			}
		} else {
			// Buffer this one until fsync(), so we can risk losing
			// it.
			auto [it, inserted] = unwritten_sectors.try_emplace(sector_begin);
			std::vector<char>& sector = it->second;

			if (inserted &&
				(offset_in_sector != 0 || bytes_in_sector != sector_size)) {
				// This is a sector we didn't previously have cached,
				// and we're not entirely filling it with new data.
				// So we'll need to read it from the underlying file
				// system before partially updating it.  It might be
				// short (or empty) if it's at the end of the file.
				sector.resize(sector_size);
				sector.resize(read_all(fd,
									   sector.data(),
									   sector_size,
									   sector_begin));
			}

			// Grow the sector if this write extends it, but never
			// beyond the bytes actually written, or we'd extend the
			// file with zeroes when the sector is eventually written.
			if (sector.size() < end_in_sector)
				sector.resize(end_in_sector);
			std::memcpy(sector.data() + offset_in_sector,
						data,
						bytes_in_sector);
		}
		data += bytes_in_sector;
		size -= bytes_in_sector;
		offset += bytes_in_sector;
	}
}

file::pending_truncation::~pending_truncation()
{
	if (fd >= 0)
		::close(fd);
}

file::~file()
{
}

/*
 * Bytes that have reached the disk after a pending truncation shouldn't be
 * replaced by the old contents if the truncation is lost.
 */
void
file::mark_written(off_t offset, std::size_t size)
{
	if (!truncation)
		return;

	off_t begin = std::max(offset, truncation->size);
	off_t end = std::min(off_t(offset + size),
						 off_t(truncation->size + truncation->tail.size()));
	for (off_t i = begin; i < end; ++i)
		truncation->overwritten[i - truncation->size] = true;
}

void
file::truncate(int fd, std::size_t size)
{
	struct stat stat_data;

	if (::fstat(fd, &stat_data) < 0) {
		std::string error = std::strerror(errno);
		throw std::runtime_error("could not stat file: " + error);
	}

	// In the none and random modes, shrinking a file isn't durable until
	// fsync, so remember what we cut off.
	if (off_t(size) < stat_data.st_size &&
		(writeback_mode == FILE_WRITEBACK_NONE ||
		 writeback_mode == FILE_WRITEBACK_RANDOM)) {
		off_t keep_from = truncation ? truncation->size : stat_data.st_size;

		if (!truncation) {
			truncation = std::make_unique<pending_truncation>();
			truncation->fd = ::dup(fd);
			if (truncation->fd < 0) {
				truncation.reset();
				std::string error = std::strerror(errno);
				throw std::runtime_error("could not dup: " + error);
			}
			truncation->size = stat_data.st_size;
		}
		if (off_t(size) < keep_from) {
			// Save [size, keep_from) in front of what we already have.
			std::vector<char> more(keep_from - size);
			more.resize(read_all(fd, more.data(), more.size(), size));
			more.resize(keep_from - size);	// zeroes past EOF
			truncation->tail.insert(truncation->tail.begin(),
									more.begin(), more.end());
			truncation->overwritten.insert(truncation->overwritten.begin(),
										   more.size(), false);
			truncation->size = size;
		}
	}

	if (::ftruncate(fd, size) < 0) {
		std::string error = std::strerror(errno);
		throw std::runtime_error("could not truncate: " + error);
	}

	// Buffered sectors beyond the new end of the file must not come back
	// to life when they are eventually written out by synchronize().
	auto it = unwritten_sectors.lower_bound(off_t(size));
	if (it != unwritten_sectors.begin()) {
		// Trim the sector that straddles the new end, if there is one.
		auto prev = std::prev(it);
		std::size_t sector_end = prev->first + prev->second.size();
		if (sector_end > size)
			prev->second.resize(size - prev->first);
	}
	unwritten_sectors.erase(it, unwritten_sectors.end());
}

void
file::synchronize(int fd)
{
	for (const auto& [offset, sector] : unwritten_sectors)
		write_all(fd, sector.data(), sector.size(), offset);

	unwritten_sectors.clear();
	truncation.reset();
}

void
file::relocate(const std::string& path)
{
	if (!truncation)
		return;
	::close(truncation->fd);
	truncation->fd = -1;
	if (path.empty()) {
		truncation.reset();
		return;
	}
	truncation->fd = ::open(path.c_str(), O_RDWR);
	if (truncation->fd < 0) {
		std::string error = std::strerror(errno);
		throw std::runtime_error("could not open " + path + ": " + error);
	}
}

void
file::fail_synchronize()
{
	if (!unwritten_sectors.empty()) {
		report("inode X forgot " + std::to_string(unwritten_sectors.size()) +
			   " sectors due to fsync failure");
	}

	unwritten_sectors.clear();
}

/*
 * Put back the bytes that a pending truncation cut off, except those that
 * have been written to disk since.
 */
void
file::restore_truncation()
{
	std::size_t n = truncation->tail.size();
	for (std::size_t i = 0; i < n; ) {
		if (truncation->overwritten[i]) {
			++i;
			continue;
		}
		std::size_t j = i;
		while (j < n && !truncation->overwritten[j])
			++j;
		write_all(truncation->fd, truncation->tail.data() + i, j - i,
				  truncation->size + i);
		i = j;
	}
	report("inode X forgot a truncation due to power loss");
}

void
file::lose_power()
{
	if (!unwritten_sectors.empty()) {
		report("inode X forgot " + std::to_string(unwritten_sectors.size()) +
			   " sectors due to power loss");
	}
	unwritten_sectors.clear();

	if (truncation) {
		if (writeback_mode == FILE_WRITEBACK_NONE || (rng() & 1) == 0)
			restore_truncation();
		truncation.reset();
	}
}

void
file::selective_power_loss(int fd, bool lose_data, bool lose_truncation)
{
	// Restore first: unwritten data that we keep is newer.
	if (truncation && lose_truncation)
		restore_truncation();
	truncation.reset();

	if (lose_data) {
		if (!unwritten_sectors.empty())
			report("inode X forgot " + std::to_string(unwritten_sectors.size()) +
				   " sectors due to power loss");
	} else if (fd >= 0) {
		for (const auto& [offset, sector] : unwritten_sectors)
			write_all(fd, sector.data(), sector.size(), offset);
	}
	unwritten_sectors.clear();
}
