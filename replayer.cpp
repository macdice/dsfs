#include "replayer.hpp"
#include "report.hpp"

#include <algorithm>
#include <cstdint>
#include <cassert>
#include <cstring>
#include <iostream>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>
#include <stdexcept>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

/*
 * The graveyard lives inside the target directory, because it must be on
 * the same file system so that we can rename things into and out of it.
 * It's removed by lose_power().
 */
static const char *graveyard_name = ".dsfs-graveyard";

static std::runtime_error
system_error(const std::string& what)
{
	return std::runtime_error(what + ": " + std::strerror(errno));
}

/*
 * Split a logged path into its parent directory and final component.
 */
static void
split_path(const std::string& path, std::string& parent, std::string& name)
{
	if (path.empty() || path[0] != '/')
		throw std::runtime_error("unexpected relative path \"" + path + "\"");
	std::size_t slash = path.rfind('/');
	parent = path.substr(0, slash + 1);
	name = path.substr(slash + 1);
	if (name.empty() || name == "." || name == "..")
		throw std::runtime_error("unexpected path " + path);
}

replayer::replayer(const std::string& target_path,
				   off_t sector_size,
				   file_writeback_mode file_mode,
				   unsigned int seed,
				   directory_writeback_mode directory_mode) :
	target_path(target_path),
	sector_size(sector_size),
	file_mode(file_mode),
	directory_mode(directory_mode),
	rng(seed)
{
	std::string graveyard = target_path + "/" + graveyard_name;

	if (::mkdir(graveyard.c_str(), 0700) < 0) {
		if (errno == EEXIST)
			throw std::runtime_error(graveyard + " already exists (left behind by a failed replay?)");
		throw system_error("could not create " + graveyard);
	}
	graveyard_fd = ::open(graveyard.c_str(), O_RDONLY | O_DIRECTORY);
	if (graveyard_fd < 0)
		throw system_error("could not open " + graveyard);
}

replayer::~replayer()
{
	// If lose_power() wasn't reached, clean up as best we can.
	if (graveyard_fd >= 0) {
		try {
			int root_fd = ::open(target_path.c_str(), O_RDONLY | O_DIRECTORY);
			// Nothing needs to be settled or forgotten any more.
			directory_changes.clear();
			unsettled_changes = 0;
			inode_table.clear();
			::close(graveyard_fd);
			graveyard_fd = -1;
			if (root_fd >= 0) {
				remove_tree(root_fd, graveyard_name);
				::close(root_fd);
			}
		} catch (...) {
		}
	}
}

void
replayer::remap(std::string& remapped, const std::string& path)
{
	remapped = target_path;
	assert(path[0] == '/');
	remapped.append(path);
}

void
replayer::open_file_handle(const std::string& path,
						   int file_handle_id,
						   int fd)
{
	struct stat stat_data;

	// Get the inode number and type in the target directory.
	int rc = fstat(fd, &stat_data);
	if (rc < 0)
		throw std::runtime_error("could not stat file " + path);

	// What kind of inode is this?
	if (S_ISDIR(stat_data.st_mode)) {
		throw std::runtime_error("unsupported: log opens directory " + path);
	} else if (S_ISLNK(stat_data.st_mode)) {
		throw std::runtime_error("unsupported: log opens symlink directly");
	} else if (!S_ISREG(stat_data.st_mode)) {
		throw std::runtime_error("unsupported: log opens unsupported file type");
	}

	file& inode = get_file(fd, path);

	// Record that we have this file_handle_id open
	if (file_handle_table.size() < std::size_t(file_handle_id) + 1)
		file_handle_table.resize(std::size_t(file_handle_id) + 1);
	if (file_handle_table[file_handle_id].inode)
		throw std::runtime_error("log opens the same file handle ID twice");
	file_handle_table[file_handle_id] = file_handlex(fd, &inode);
}

/*
 * Get the file object for an open file descriptor, creating it if needed.
 */
file&
replayer::get_file(int fd, const std::string& path)
{
	struct stat stat_data;

	if (::fstat(fd, &stat_data) < 0)
		throw system_error("could not stat file " + path);
	if (!S_ISREG(stat_data.st_mode))
		throw std::runtime_error("expected " + path + " to be a regular file");

	std::unique_ptr<inode>& inode = inode_table[stat_data.st_ino];
	if (!inode) {
		inode = std::make_unique<file>(sector_size, file_mode, rng);
		inode->serial = next_serial++;
	}

	// Sanity check that the inode hasn't changed type underneath us
	if (auto result = dynamic_cast<file *>(inode.get()))
		return *result;
	throw std::runtime_error("expected " + path + " to be a file");
}

bool
replayer::known_file_handle(int file_handle_id) const
{
	return file_handle_id >= 0 &&
		std::size_t(file_handle_id) < file_handle_table.size() &&
		file_handle_table[file_handle_id].fd != -1;
}

bool
replayer::inode_has_handles(const inode *inode) const
{
	for (const auto& fh : file_handle_table)
		if (fh.inode == inode)
			return true;
	return false;
}

/*
 * Called when an inode is about to be really removed from the target file
 * system.  If that's the last link, forget our inode object, so that its
 * state can't leak into an unrelated file or directory that is later given
 * the same inode number.
 */
void
replayer::forget_inode(const struct stat& stat_data)
{
	auto it = inode_table.find(stat_data.st_ino);
	if (it == inode_table.end())
		return;

	if (auto dir = dynamic_cast<directory *>(it->second.get())) {
		// Anything still pending in a directory that is gone for good is
		// no longer relevant.
		for (std::size_t i : dir->pending)
			settle(directory_changes[i]);
		inode_table.erase(it);
	} else if (stat_data.st_nlink <= 1 && !inode_has_handles(it->second.get())) {
		inode_table.erase(it);
	}
}

void
replayer::close_file_handle(int file_handle_id)
{
	// Validate the file handle
	if (!known_file_handle(file_handle_id)) {
		if (tolerant)
			return;
		throw std::runtime_error("log closes unknown file handle ID");
	}

	file_handlex& fh = file_handle_table[file_handle_id];
	struct inode *inode = fh.inode;
	struct stat stat_data;
	bool unlinked = ::fstat(fh.fd, &stat_data) == 0 && stat_data.st_nlink == 0;

	// Note that close() doesn't make buffered data durable, so the
	// inode object (and its unwritten sectors) lives on after this.
	::close(fh.fd);

	// This file handle table slot is now empty
	fh.inode = NULL;
	fh.fd = -1;

	// If that was the last handle for a file that has been removed for
	// good, it's gone.
	if (unlinked && !inode_has_handles(inode))
		inode_table.erase(stat_data.st_ino);
}

const file_handlex&
replayer::get_file_handle(const operation& op)
{
	if (known_file_handle(op.file_handle_id))
		return file_handle_table[op.file_handle_id];

	if (tolerant && op.file_handle_id >= 0 && !op.path.empty()) {
		// Presumably opened before the start of the replayed range.
		std::string remapped;
		remap(remapped, op.path);
		int fd = ::open(remapped.c_str(), O_RDWR);
		if (fd < 0)
			throw system_error("could not open file " + remapped);
		open_file_handle(op.path, op.file_handle_id, fd);
		return file_handle_table[op.file_handle_id];
	}

	if (op.file_handle_id >= 0)
		throw std::runtime_error("log references unknown file handle ID");

	// We have to open a temporary fd, and then somehow close it
	// later...
	throw std::runtime_error("XXX -- unimplemented -- open temporary");
}

/*
 * Find our inode object for a (remapped) path, if we have one.  We
 * won't have one if the file has never been opened.
 */
inode *
replayer::find_inode(const std::string& remapped_path)
{
	struct stat stat_data;

	if (::lstat(remapped_path.c_str(), &stat_data) < 0)
		return NULL;

	auto it = inode_table.find(stat_data.st_ino);
	if (it == inode_table.end())
		return NULL;
	return it->second.get();
}

/*
 * Get the directory object for a logged path, creating it if necessary.
 */
directory&
replayer::get_directory(const std::string& path)
{
	std::string remapped;
	struct stat stat_data;

	remap(remapped, path);
	if (::lstat(remapped.c_str(), &stat_data) < 0)
		throw system_error("could not stat directory " + remapped);
	if (!S_ISDIR(stat_data.st_mode))
		throw std::runtime_error("expected " + path + " to be a directory");

	auto& inode = inode_table[stat_data.st_ino];

	// Make a new one if we haven't heard of it before.
	if (!inode) {
		int fd = ::open(remapped.c_str(), O_RDONLY | O_DIRECTORY);
		if (fd < 0)
			throw system_error("could not open directory " + remapped);
		inode = std::make_unique<directory>(fd, stat_data.st_ino);
		inode->serial = next_serial++;
	}

	if (auto result = dynamic_cast<directory *>(inode.get()))
		return *result;

	throw std::runtime_error("expected " + path + " to be a directory, but it's a file");
}

directory&
replayer::get_parent_directory(const std::string& path, std::string& name)
{
	std::string parent;

	split_path(path, parent, name);
	return get_directory(parent);
}

directory *
replayer::find_directory(ino_t inode_number)
{
	auto it = inode_table.find(inode_number);
	if (it == inode_table.end())
		return NULL;
	return dynamic_cast<directory *>(it->second.get());
}

/*
 * Move dir_fd/name into the graveyard, and return its name there.
 */
std::string
replayer::bury(int dir_fd, const std::string& name)
{
	std::string grave = std::to_string(next_grave++);

	if (::renameat(dir_fd, name.c_str(), graveyard_fd, grave.c_str()) < 0)
		throw system_error("could not move " + name + " to graveyard");

	return grave;
}

/*
 * Move graveyard/grave back to dir_fd/name, which must not exist.
 */
void
replayer::exhume(const std::string& grave, int dir_fd, const std::string& name)
{
	struct stat stat_data;

	if (::fstatat(dir_fd, name.c_str(), &stat_data, AT_SYMLINK_NOFOLLOW) == 0)
		throw std::runtime_error("cannot restore " + name + ": it already exists");
	if (::renameat(graveyard_fd, grave.c_str(), dir_fd, name.c_str()) < 0)
		throw system_error("could not restore " + name + " from graveyard");
}

/*
 * Really remove dir_fd/name, recursively, forgetting inode objects as we
 * go.
 */
void
replayer::remove_tree(int dir_fd, const std::string& name)
{
	struct stat stat_data;

	if (::fstatat(dir_fd, name.c_str(), &stat_data, AT_SYMLINK_NOFOLLOW) < 0)
		throw system_error("could not stat " + name);

	if (S_ISDIR(stat_data.st_mode)) {
		int fd = ::openat(dir_fd, name.c_str(), O_RDONLY | O_DIRECTORY);
		if (fd < 0)
			throw system_error("could not open directory " + name);
		DIR *dir = ::fdopendir(fd);
		if (dir == NULL) {
			::close(fd);
			throw system_error("could not read directory " + name);
		}
		// Read all the names before removing anything.
		std::vector<std::string> names;
		while (struct dirent *entry = ::readdir(dir)) {
			if (std::strcmp(entry->d_name, ".") != 0 &&
				std::strcmp(entry->d_name, "..") != 0)
				names.push_back(entry->d_name);
		}
		try {
			for (const auto& child : names)
				remove_tree(::dirfd(dir), child);
		} catch (...) {
			::closedir(dir);
			throw;
		}
		::closedir(dir);
		forget_inode(stat_data);
		if (::unlinkat(dir_fd, name.c_str(), AT_REMOVEDIR) < 0)
			throw system_error("could not remove directory " + name);
	} else {
		forget_inode(stat_data);
		if (::unlinkat(dir_fd, name.c_str(), 0) < 0)
			throw system_error("could not remove " + name);
	}
}

void
replayer::record(directory_change&& change)
{
	std::size_t index = directory_changes.size();
	directory *dir1 = find_directory(change.dir1);
	directory *dir2 = change.kind == directory_change::RENAME &&
		change.dir2 != change.dir1 ? find_directory(change.dir2) : NULL;

	assert(dir1);
	directory_changes.push_back(std::move(change));
	++unsettled_changes;
	dir1->pending.push_back(index);
	if (dir2)
		dir2->pending.push_back(index);
}

/*
 * Mark a change as durable.  If it removed something, it's now really
 * gone.
 */
void
replayer::settle(directory_change& change)
{
	if (change.settled)
		return;
	change.settled = true;
	--unsettled_changes;
	if (!change.grave.empty())
		remove_tree(graveyard_fd, change.grave);
}

/*
 * The directory has been fsynced, so all changes to it are durable.  (A
 * rename between two directories is treated as atomic, and becomes durable
 * when either directory is fsynced.)
 */
void
replayer::commit_directory(directory& dir)
{
	std::vector<std::size_t> pending;

	// settle() can recurse into forget_inode(), so detach the list first.
	pending.swap(dir.pending);
	for (std::size_t i : pending)
		settle(directory_changes[i]);

	// If nothing is pending anywhere, we can forget the history.
	if (unsettled_changes == 0) {
		directory_changes.clear();
		for (auto& [inode_number, inode] : inode_table)
			if (auto d = dynamic_cast<directory *>(inode.get()))
				d->pending.clear();
	}
}

void
replayer::commit_all_directories()
{
	std::vector<directory *> dirs;
	for (auto& [inode_number, inode] : inode_table)
		if (auto dir = dynamic_cast<directory *>(inode.get()))
			dirs.push_back(dir);
	for (directory *dir : dirs) {
		// commit_directory() can forget directories that are now gone.
		if (find_directory(dir->inode_number) == dir)
			commit_directory(*dir);
	}
}

void
replayer::undo(const directory_change& change)
{
	directory *dir1 = find_directory(change.dir1);
	directory *dir2 = find_directory(change.dir2);

	// A directory without a name in a crash snapshot is unreachable, and
	// so is everything in it.
	if (dir1 && dir1->fd < 0)
		dir1 = NULL;
	if (dir2 && dir2->fd < 0)
		dir2 = NULL;

	switch (change.kind) {
	case directory_change::ADD:
		if (dir1)
			bury(dir1->fd, change.name1);
		break;
	case directory_change::REMOVE:
		if (dir1)
			exhume(change.grave, dir1->fd, change.name1);
		break;
	case directory_change::RENAME:
		if (dir1 && dir2) {
			struct stat stat_data;

			if (::fstatat(dir1->fd, change.name1.c_str(), &stat_data, AT_SYMLINK_NOFOLLOW) == 0)
				throw std::runtime_error("cannot undo " + change.description + ": source exists");
			if (::renameat(dir2->fd, change.name2.c_str(), dir1->fd, change.name1.c_str()) < 0)
				throw system_error("could not undo " + change.description);
			if (!change.grave.empty())
				exhume(change.grave, dir2->fd, change.name2);
		}
		break;
	}
}

/*
 * Forget pending changes in a directory that were settled through another
 * directory (a rename between them).
 */
void
replayer::drop_settled(directory& dir)
{
	auto& pending = dir.pending;
	pending.erase(std::remove_if(pending.begin(), pending.end(),
								 [this](std::size_t i) {
									 return directory_changes[i].settled;
								 }),
				  pending.end());
}

/*
 * Our inode objects in creation order, so that output and random choices
 * don't depend on the underlying file system's inode numbers.
 */
std::vector<std::pair<ino_t, inode *>>
replayer::inodes_in_order()
{
	std::vector<std::pair<ino_t, inode *>> inodes;
	for (auto& [inode_number, inode] : inode_table)
		inodes.emplace_back(inode_number, inode.get());
	std::sort(inodes.begin(), inodes.end(),
			  [](const auto& a, const auto& b) { return a.second->serial < b.second->serial; });
	return inodes;
}

void
replayer::lose_power()
{
	auto inodes = inodes_in_order();

	// Unsynchronized file data is lost.
	for (auto& [inode_number, inode] : inodes)
		inode->lose_power();

	// Each directory keeps a prefix of its unsynchronized changes and
	// loses the rest.  Choose where to cut each list.
	std::unordered_map<ino_t, std::size_t> cut;
	for (auto& [inode_number, inode] : inodes) {
		auto dir = dynamic_cast<directory *>(inode);
		if (!dir)
			continue;
		drop_settled(*dir);

		std::size_t keep;
		switch (directory_mode) {
		case DIRECTORY_WRITEBACK_ALL:
			keep = dir->pending.size();
			break;
		case DIRECTORY_WRITEBACK_NONE:
			keep = 0;
			break;
		case DIRECTORY_WRITEBACK_RANDOM:
		default:
			keep = rng() % (dir->pending.size() + 1);
			break;
		}
		cut[dir->inode_number] = keep;
	}

	apply_power_loss(cut);
}

/*
 * Map inode numbers to paths relative to root ("/a/b"), by walking it.
 */
static void
walk_paths(const std::string& root, const std::string& rel,
		   std::unordered_map<ino_t, std::string>& paths)
{
	struct stat st;
	std::string path = root + rel;

	if (::lstat(path.c_str(), &st) < 0)
		return;
	paths.emplace(st.st_ino, rel.empty() ? "/" : rel);
	if (!S_ISDIR(st.st_mode))
		return;
	DIR *dir = ::opendir(path.c_str());
	if (dir == NULL)
		return;
	std::vector<std::string> names;
	while (struct dirent *entry = ::readdir(dir))
		if (std::strcmp(entry->d_name, ".") != 0 &&
			std::strcmp(entry->d_name, "..") != 0)
			names.push_back(entry->d_name);
	::closedir(dir);
	std::sort(names.begin(), names.end());
	for (const auto& name : names)
		walk_paths(root, rel + "/" + name, paths);
}

static std::string
describe_path(const std::unordered_map<ino_t, std::string>& paths, ino_t inode_number)
{
	auto it = paths.find(inode_number);
	if (it == paths.end())
		return "an unlinked file";
	if (it->second.compare(0, std::strlen(graveyard_name) + 1,
						   std::string("/") + graveyard_name) == 0)
		return "a removed file";
	return it->second;
}

std::vector<loss_item>
replayer::loss_items()
{
	std::vector<loss_item> items;
	std::unordered_map<ino_t, std::string> paths;

	walk_paths(target_path, "", paths);

	loss_item nothing;
	nothing.description = "nothing (all pending changes kept)";
	items.push_back(nothing);

	auto inodes = inodes_in_order();
	for (auto& [inode_number, inode] : inodes) {
		auto f = dynamic_cast<file *>(inode);
		if (!f)
			continue;
		std::string path = describe_path(paths, inode_number);
		if (f->unwritten_count() > 0) {
			loss_item item;
			item.kind = loss_item::FILE_DATA;
			item.inode = inode_number;
			item.description = "unsynced data in " + path + " (" +
				std::to_string(f->unwritten_count()) + " sectors)";
			items.push_back(item);
		}
		if (f->has_pending_truncation()) {
			loss_item item;
			item.kind = loss_item::TRUNCATION;
			item.inode = inode_number;
			item.description = "unsynced truncation of " + path;
			items.push_back(item);
		}
	}
	for (auto& [inode_number, inode] : inodes) {
		auto dir = dynamic_cast<directory *>(inode);
		if (!dir)
			continue;
		drop_settled(*dir);
		for (std::size_t p = 0; p < dir->pending.size(); ++p) {
			loss_item item;
			item.kind = loss_item::DIRECTORY;
			item.inode = inode_number;
			item.position = p;
			item.directory_path = describe_path(paths, inode_number);
			item.description = "unsynced directory change: " +
				directory_changes[dir->pending[p]].description;
			if (p + 1 < dir->pending.size())
				item.description += " (and " +
					std::to_string(dir->pending.size() - p - 1) +
					" later changes in " + describe_path(paths, inode_number) + ")";
			items.push_back(item);
		}
	}
	return items;
}

void
replayer::lose_power(const loss_item& only)
{
	// In a crash snapshot, inode numbers in the copy aren't the ones we
	// know files by, so use the map made while copying.
	std::unordered_map<ino_t, std::string> paths;
	if (relocated) {
		for (const auto& [inode_number, rel] : relocated_paths)
			paths.emplace(inode_number, "/" + rel);
	} else {
		walk_paths(target_path, "", paths);
	}

	auto inodes = inodes_in_order();
	std::unordered_map<ino_t, std::size_t> cut;
	for (auto& [inode_number, inode] : inodes) {
		if (auto f = dynamic_cast<file *>(inode)) {
			bool lose_data = only.kind == loss_item::FILE_DATA && only.inode == inode_number;
			bool lose_truncation = only.kind == loss_item::TRUNCATION && only.inode == inode_number;
			int fd = -1;
			auto path = paths.find(inode_number);
			if (!lose_data && f->unwritten_count() > 0 && path != paths.end()) {
				std::string full = target_path + path->second;
				fd = ::open(full.c_str(), O_RDWR);
				if (fd < 0)
					throw system_error("could not open " + full);
			}
			try {
				f->selective_power_loss(fd, lose_data, lose_truncation);
			} catch (...) {
				if (fd >= 0)
					::close(fd);
				throw;
			}
			if (fd >= 0)
				::close(fd);
		} else if (auto dir = dynamic_cast<directory *>(inode)) {
			drop_settled(*dir);
			cut[inode_number] = dir->pending.size();
			if (only.kind == loss_item::DIRECTORY && only.inode == inode_number)
				cut[inode_number] = std::min(only.position, dir->pending.size());
		}
	}

	apply_power_loss(cut);
}

/*
 * Lose the directory changes after the cut in each directory (and, to keep
 * renames between directories atomic, whatever else that implies), then
 * clean up the graveyard.
 */
void
replayer::apply_power_loss(std::unordered_map<ino_t, std::size_t>& cut)
{
	// A rename between two directories is atomic: if it's lost from
	// one, it must be lost from the other, which means losing everything
	// after it there too.  Repeat until nothing changes.
	auto position = [](const directory& dir, std::size_t index) {
		return std::size_t(std::find(dir.pending.begin(), dir.pending.end(), index) -
						   dir.pending.begin());
	};
	for (bool changed = true; changed; ) {
		changed = false;
		for (auto& [inode_number, keep] : cut) {
			directory *dir = find_directory(inode_number);
			for (std::size_t p = keep; p < dir->pending.size(); ++p) {
				const directory_change& change = directory_changes[dir->pending[p]];
				if (change.kind != directory_change::RENAME || change.dir1 == change.dir2)
					continue;
				ino_t other = change.dir1 == inode_number ? change.dir2 : change.dir1;
				auto other_cut = cut.find(other);
				if (other_cut == cut.end())
					continue;
				std::size_t other_position = position(*find_directory(other), dir->pending[p]);
				if (other_position < other_cut->second) {
					other_cut->second = other_position;
					changed = true;
				}
			}
		}
	}

	// Undo the lost changes, newest first, across all directories.
	std::set<std::size_t> lost;
	for (const auto& [inode_number, keep] : cut) {
		directory *dir = find_directory(inode_number);
		for (std::size_t p = keep; p < dir->pending.size(); ++p)
			lost.insert(dir->pending[p]);
	}
	for (auto it = lost.rbegin(); it != lost.rend(); ++it)
		undo(directory_changes[*it]);
	for (std::size_t i : lost)
		report("lost directory change due to power loss: " +
			   directory_changes[i].description);

	// Everything left in the graveyard is gone for good.
	directory_changes.clear();
	unsettled_changes = 0;
	inode_table.clear();
	std::string graveyard = target_path + "/" + graveyard_name;
	int root_fd = ::open(target_path.c_str(), O_RDONLY | O_DIRECTORY);
	if (root_fd < 0)
		throw system_error("could not open " + target_path);
	::close(graveyard_fd);
	graveyard_fd = -1;
	remove_tree(root_fd, graveyard_name);
	::close(root_fd);
}

void
replayer::replay(const operation& op)
{
	int rc = 0;
	int fd;

	switch (op.op) {
	case operation::OP_MKDIR:
		{
			directory& dir = get_parent_directory(op.path, name);

			remap(remapped, op.path);
			rc = ::mkdir(remapped.c_str(), op.mode);
			if (rc == 0)
				record({directory_change::ADD, dir.inode_number, name, 0, "", "",
						"mkdir " + op.path});
		}
		break;
	case operation::OP_UNLINK:
	case operation::OP_RMDIR:
		{
			directory& dir = get_parent_directory(op.path, name);
			struct stat stat_data;

			// Make sure that the operation would have succeeded.
			remap(remapped, op.path);
			if (::lstat(remapped.c_str(), &stat_data) < 0)
				throw system_error(stringify(op.op) + " failed");
			if (op.op == operation::OP_UNLINK && S_ISDIR(stat_data.st_mode)) {
				errno = EISDIR;
				throw system_error("unlink failed");
			}
			if (op.op == operation::OP_RMDIR && !S_ISDIR(stat_data.st_mode)) {
				errno = ENOTDIR;
				throw system_error("rmdir failed");
			}

			// Instead of removing it, move it to the graveyard so that
			// we can bring it back if the change is lost.
			std::string grave = bury(dir.fd, name);
			record({directory_change::REMOVE, dir.inode_number, name, 0, "", grave,
					stringify(op.op) + " " + op.path});
		}
		break;
	case operation::OP_SYMLINK:
		{
			directory& dir = get_parent_directory(op.path2, name);

			remap(remapped, op.path2);
			rc = ::symlink(op.path.c_str(), remapped.c_str());
			if (rc == 0)
				record({directory_change::ADD, dir.inode_number, name, 0, "", "",
						"symlink " + op.path2});
		}
		break;
	case operation::OP_RENAME:
		{
			directory& dir1 = get_parent_directory(op.path, name);
			directory& dir2 = get_parent_directory(op.path2, name2);
			struct stat from_data, to_data;
			std::string grave;

			remap(remapped, op.path);
			remap(remapped2, op.path2);
			if (::lstat(remapped.c_str(), &from_data) < 0)
				throw system_error("rename failed");
			if (::lstat(remapped2.c_str(), &to_data) == 0) {
				// Renaming one link of a file onto another link of the
				// same file does nothing.
				if (from_data.st_ino == to_data.st_ino)
					break;
				// Move the target out of the way, so that we can put it
				// back if the rename is lost.
				grave = bury(dir2.fd, name2);
			}
			rc = ::rename(remapped.c_str(), remapped2.c_str());
			if (rc < 0) {
				int save_errno = errno;
				if (!grave.empty())
					exhume(grave, dir2.fd, name2);
				errno = save_errno;
				break;
			}
			record({directory_change::RENAME, dir1.inode_number, name,
					dir2.inode_number, name2, grave,
					"rename " + op.path + " " + op.path2});
		}
		break;
	case operation::OP_LINK:
		{
			directory& dir = get_parent_directory(op.path2, name);

			remap(remapped, op.path);
			remap(remapped2, op.path2);
			rc = ::link(remapped.c_str(), remapped2.c_str());
			if (rc == 0)
				record({directory_change::ADD, dir.inode_number, name, 0, "", "",
						"link " + op.path2});
		}
		break;
	case operation::OP_CHMOD:
		remap(remapped, op.path);
		rc = ::chmod(remapped.c_str(), op.mode);
		break;
	case operation::OP_CHOWN:
		remap(remapped, op.path);
		rc = ::lchown(remapped.c_str(), op.uid, op.gid);  // dsfs_record uses lchown
		break;
	case operation::OP_TRUNCATE:
		remap(remapped, op.path);
		fd = ::open(remapped.c_str(), O_RDWR);
		if (fd < 0)
			throw system_error("could not open file " + remapped + " to truncate it");
		try {
			get_file(fd, op.path).truncate(fd, op.size);
		} catch (...) {
			::close(fd);
			throw;
		}
		::close(fd);
		break;
	case operation::OP_FTRUNCATE:
		{
			auto& fh = get_file_handle(op);
			fh.inode->truncate(fh.fd, op.size);
		}
		break;
	case operation::OP_CREATE:
		{
			directory& dir = get_parent_directory(op.path, name);
			struct stat stat_data;

			remap(remapped, op.path);
			bool existed = ::lstat(remapped.c_str(), &stat_data) == 0;
			fd = ::open(remapped.c_str(), O_RDWR | O_CREAT, op.mode);
			if (fd < 0)
				throw system_error("could not create file " + remapped);
			if (!existed)
				record({directory_change::ADD, dir.inode_number, name, 0, "", "",
						"create " + op.path});
			open_file_handle(op.path, op.file_handle_id, fd);
		}
		break;
	case operation::OP_OPEN:
		remap(remapped, op.path);
		fd = ::open(remapped.c_str(), O_RDWR);
		if (fd < 0)
			throw system_error("could not open file " + remapped);
		open_file_handle(op.path, op.file_handle_id, fd);
		// Linux sends a separate truncate for O_TRUNC, but another
		// kernel might not.  (This assumes the log was recorded on a
		// system with the same O_TRUNC value.)
		if (op.flags & O_TRUNC)
			file_handle_table[op.file_handle_id].inode->truncate(fd, 0);
		break;
	case operation::OP_WRITE:
		{
			auto& fh = get_file_handle(op);

			fh.inode->write(fh.fd,
							op.data.data(),
							op.data.size(),
							op.offset);
		}
		break;
	case operation::OP_RELEASE:
		close_file_handle(op.file_handle_id);
		break;
	case operation::OP_UTIMENS:
		remap(remapped, op.path);
		rc = ::utimensat(AT_FDCWD, remapped.c_str(), op.utime, 0);
		break;
	case operation::OP_FSYNC:
		{
			auto& fh = get_file_handle(op);
			fh.inode->synchronize(fh.fd);
			if (any_sync)
				commit_all_directories();
		}
		break;
	case operation::OP_MARK:
		marks_seen.push_back(op.path);
		break;
	case operation::OP_FSYNCFAIL:
		{
			auto& fh = get_file_handle(op);
			fh.inode->fail_synchronize();
		}
		break;
	case operation::OP_FSYNCDIR:
		if (any_sync)
			commit_all_directories();
		else
			commit_directory(get_directory(op.path));
		break;
	case operation::OP_FALLOCATE:
		{
			// Mode 0 only: allocates and extends, but doesn't change
			// existing contents, so buffered sectors are unaffected.
			bool temporary = op.file_handle_id < 0;

			if (temporary) {
				remap(remapped, op.path);
				fd = ::open(remapped.c_str(), O_RDWR);
				if (fd < 0)
					throw system_error("could not open file " + remapped);
			} else {
				fd = get_file_handle(op).fd;
			}
			int error = ::posix_fallocate(fd, op.offset, op.size);
			if (temporary)
				::close(fd);
			if (error != 0)
				throw std::runtime_error("fallocate failed: " + std::string(std::strerror(error)));
		}
		break;
	default:
		throw std::runtime_error("unknown operation");
	}
	if (rc < 0)
		throw system_error(stringify(op.op) + " failed");
}

/*
 * Recursively copy src to dst (which must not exist), preserving hard links,
 * symlinks and permissions.  Records the copy's relative path for each
 * source inode in paths.
 */
static void
copy_tree(const std::string& src, const std::string& dst, const std::string& rel,
		  std::unordered_map<ino_t, std::string>& paths)
{
	struct stat st;

	if (::lstat(src.c_str(), &st) < 0)
		throw system_error("could not stat " + src);

	auto known = paths.find(st.st_ino);
	if (known != paths.end() && !S_ISDIR(st.st_mode)) {
		// Another link to a file we've already copied.
		std::string existing = dst.substr(0, dst.size() - rel.size()) + known->second;
		if (::link(existing.c_str(), dst.c_str()) < 0)
			throw system_error("could not link " + dst);
		return;
	}
	paths[st.st_ino] = rel;

	if (S_ISDIR(st.st_mode)) {
		if (::mkdir(dst.c_str(), 0700) < 0)
			throw system_error("could not create " + dst);
		DIR *dir = ::opendir(src.c_str());
		if (dir == NULL)
			throw system_error("could not read " + src);
		std::vector<std::string> names;
		while (struct dirent *entry = ::readdir(dir))
			if (std::strcmp(entry->d_name, ".") != 0 &&
				std::strcmp(entry->d_name, "..") != 0)
				names.push_back(entry->d_name);
		::closedir(dir);
		for (const auto& name : names)
			copy_tree(src + "/" + name, dst + "/" + name,
					  rel.empty() ? name : rel + "/" + name, paths);
		::chmod(dst.c_str(), st.st_mode & 07777);
	} else if (S_ISLNK(st.st_mode)) {
		std::vector<char> target(st.st_size + 1);
		ssize_t n = ::readlink(src.c_str(), target.data(), target.size());
		if (n < 0)
			throw system_error("could not read link " + src);
		target.resize(n);
		target.push_back(0);
		if (::symlink(target.data(), dst.c_str()) < 0)
			throw system_error("could not create symlink " + dst);
	} else if (S_ISREG(st.st_mode)) {
		int in = ::open(src.c_str(), O_RDONLY);
		if (in < 0)
			throw system_error("could not open " + src);
		int out = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL, st.st_mode & 07777);
		if (out < 0) {
			::close(in);
			throw system_error("could not create " + dst);
		}
		char buffer[65536];
		ssize_t n;
		while ((n = ::read(in, buffer, sizeof(buffer))) > 0) {
			if (::write(out, buffer, n) != n) {
				::close(in);
				::close(out);
				throw system_error("could not write " + dst);
			}
		}
		::close(in);
		if (::close(out) < 0 || n < 0)
			throw system_error("could not copy " + src);
	} else {
		throw std::runtime_error("unsupported file type: " + src);
	}
}

/*
 * A hash of the names, types, permissions and contents of a directory tree,
 * so that identical crash states can be recognized.  (64 bit FNV-1a.)
 */
static void
hash_bytes(std::uint64_t& h, const void *data, std::size_t size)
{
	const unsigned char *p = static_cast<const unsigned char *>(data);
	for (std::size_t i = 0; i < size; ++i) {
		h ^= p[i];
		h *= 1099511628211ULL;
	}
}

static void
hash_tree(std::uint64_t& h, const std::string& path, const std::string& rel)
{
	struct stat st;

	if (::lstat(path.c_str(), &st) < 0)
		throw system_error("could not stat " + path);
	hash_bytes(h, rel.data(), rel.size() + 1);
	std::uint32_t mode = st.st_mode;
	hash_bytes(h, &mode, sizeof(mode));

	if (S_ISDIR(st.st_mode)) {
		DIR *dir = ::opendir(path.c_str());
		if (dir == NULL)
			throw system_error("could not read " + path);
		std::vector<std::string> names;
		while (struct dirent *entry = ::readdir(dir))
			if (std::strcmp(entry->d_name, ".") != 0 &&
				std::strcmp(entry->d_name, "..") != 0)
				names.push_back(entry->d_name);
		::closedir(dir);
		std::sort(names.begin(), names.end());
		for (const auto& name : names)
			hash_tree(h, path + "/" + name, rel + "/" + name);
	} else if (S_ISLNK(st.st_mode)) {
		std::vector<char> target(st.st_size + 1);
		ssize_t n = ::readlink(path.c_str(), target.data(), target.size());
		if (n > 0)
			hash_bytes(h, target.data(), n);
	} else {
		int fd = ::open(path.c_str(), O_RDONLY);
		if (fd < 0)
			throw system_error("could not open " + path);
		char buffer[65536];
		ssize_t n;
		std::uint64_t size = st.st_size;
		hash_bytes(h, &size, sizeof(size));
		while ((n = ::read(fd, buffer, sizeof(buffer))) > 0)
			hash_bytes(h, buffer, n);
		::close(fd);
	}
}

/*
 * Switch all of our file descriptors to the equivalent files in a copy of
 * the target directory.  Inode objects stay keyed by their original inode
 * numbers.
 */
void
replayer::relocate(const std::string& new_target,
				   const std::unordered_map<ino_t, std::string>& paths)
{
	auto path_of = [&](ino_t inode_number) -> std::string {
		auto it = paths.find(inode_number);
		if (it == paths.end())
			return "";
		return it->second.empty() ? new_target : new_target + "/" + it->second;
	};

	for (auto& [inode_number, inode] : inode_table) {
		std::string path = path_of(inode_number);
		if (auto dir = dynamic_cast<directory *>(inode.get())) {
			::close(dir->fd);
			dir->fd = path.empty() ? -1 : ::open(path.c_str(), O_RDONLY | O_DIRECTORY);
			if (!path.empty() && dir->fd < 0)
				throw system_error("could not open " + path);
		} else if (auto f = dynamic_cast<file *>(inode.get())) {
			f->relocate(path);
		}
	}

	::close(graveyard_fd);
	std::string graveyard = new_target + "/" + graveyard_name;
	graveyard_fd = ::open(graveyard.c_str(), O_RDONLY | O_DIRECTORY);
	if (graveyard_fd < 0)
		throw system_error("could not open " + graveyard);
	target_path = new_target;
	relocated = true;
	relocated_paths = paths;
}

void
replayer::crash_snapshot(const std::string& crash_path, const loss_item *only)
{
	std::unordered_map<ino_t, std::string> paths;

	copy_tree(target_path, crash_path, "", paths);

	std::cout.flush();
	std::cerr.flush();
	pid_t pid = ::fork();
	if (pid < 0)
		throw system_error("could not fork");
	if (pid == 0) {
		int status = 0;
		try {
			std::string output = crash_path + ".replay.out";
			int fd = ::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (fd < 0)
				throw system_error("could not create " + output);
			::dup2(fd, STDOUT_FILENO);
			::close(fd);

			// Start with everything reported so far, as a replay that
			// stopped here would have printed it.
			std::cout << report_history();
			report_to_stdout(true);

			relocate(crash_path, paths);
			if (only) {
				report("losing only: " + only->description);
				lose_power(*only);
				std::ofstream blame(crash_path + ".blame");
				// The description, and for directory changes, which
				// directory and position, so that a checker can find the
				// latest change whose loss breaks recovery.
				blame << only->description << "\n";
				if (only->kind == loss_item::DIRECTORY)
					blame << only->directory_path << "\n" << only->position << "\n";
				if (!blame)
					throw std::runtime_error("could not write blame");
			} else {
				lose_power();
			}
			std::cout.flush();

			std::ofstream marks_file(crash_path + ".marks");
			for (const auto& mark : marks_seen)
				marks_file << mark << "\n";
			if (!marks_file)
				throw std::runtime_error("could not write marks");

			std::uint64_t h = 14695981039346656037ULL;
			hash_tree(h, crash_path, "");
			std::ofstream hash_file(crash_path + ".hash");
			hash_file << std::hex << std::setw(16) << std::setfill('0') << h << "\n";
			if (!hash_file)
				throw std::runtime_error("could not write hash");
		} catch (const std::exception& e) {
			std::cerr << "crash snapshot " << crash_path << ": " << e.what() << std::endl;
			status = 1;
		}
		std::cout.flush();
		std::cerr.flush();
		::_exit(status);
	}

	int status;
	if (::waitpid(pid, &status, 0) < 0)
		throw system_error("waitpid failed");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		throw std::runtime_error("crash snapshot failed for " + crash_path);
}
