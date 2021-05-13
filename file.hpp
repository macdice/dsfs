#ifndef FILE_HPP
#define FILE_HPP

#include "inode.hpp"

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <random>
#include <vector>

#include <sys/types.h>

enum file_writeback_mode {
	FILE_WRITEBACK_ALL,
	FILE_WRITEBACK_NONE,
	FILE_WRITEBACK_ODD,
	FILE_WRITEBACK_EVEN,
	FILE_WRITEBACK_RANDOM
};

struct file : inode {
	file(std::size_t sector_size, file_writeback_mode writeback_mode,
		 std::mt19937& rng);
	~file() override;
	void write(int fd, const char *data, std::size_t size, off_t offset) override;
	void truncate(int fd, std::size_t size) override;
	void synchronize(int fd) override;
	void lose_power() override;
	void fail_synchronize() override;

	// For crash snapshots: switch to a copy of this file (or forget the
	// pending truncation if the file has no name in the copy).
	void relocate(const std::string& path);

	// For losing one thing at a time: what's pending, and a power loss
	// that loses only the unwritten data and/or the pending truncation, as
	// told.  Unwritten data that isn't lost is written through fd.
	std::size_t unwritten_count() const { return unwritten_sectors.size(); }
	bool has_pending_truncation() const { return bool(truncation); }
	void selective_power_loss(int fd, bool lose_data, bool lose_truncation);

private:
	bool writeback_p(int sector_number);
	void mark_written(off_t offset, std::size_t size);
	void restore_truncation();

	/*
	 * A truncation that shrank the file, and isn't durable until the
	 * file is fsynced.  We keep the bytes that were cut off so that we
	 * can put them back if it's lost, except for bytes that have since
	 * been written to the disk again.  We keep our own fd, because the
	 * file might not be open at the time of the power loss.
	 */
	struct pending_truncation {
		~pending_truncation();
		int fd = -1;
		off_t size = 0;
		std::vector<char> tail;
		std::vector<bool> overwritten;
	};
	std::unique_ptr<pending_truncation> truncation;

	std::size_t sector_size;
	int writeback_mode;
	std::mt19937& rng;
	std::map<off_t, std::vector<char>> unwritten_sectors;
};

#endif
