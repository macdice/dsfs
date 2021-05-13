#include "directory.hpp"
#include "file.hpp"
#include "inode.hpp"
#include "operation.hpp"

#include <memory>
#include <random>
#include <unordered_map>
#include <vector>

/*
 * We maintain a table of file handles, indexed by file handle ID, so
 * that we have a place to keep track of our file descriptor and our
 * inode object.
 */
struct file_handlex {
	file_handlex(int fd, inode *inode) : fd(fd), inode(inode) {}
	file_handlex() : fd(-1), inode(NULL) {}
	int fd;
	struct inode *inode;
};

/*
 * A change to one or two directories that might not survive a power loss.
 * Entries that are removed (by unlink, rmdir, or being renamed over) are
 * moved into the graveyard so that the change can be undone, and only
 * really removed when the change becomes durable.
 */
struct directory_change {
	enum kind_t {
		ADD,		// dir1/name1 was created
		REMOVE,		// dir1/name1 was removed, and is now graveyard/grave
		RENAME		// dir1/name1 became dir2/name2, replacing graveyard/grave
	} kind;
	ino_t dir1;
	std::string name1;
	ino_t dir2 = 0;
	std::string name2;
	std::string grave;			// empty if RENAME didn't replace anything
	std::string description;	// for humans, using the logged paths
	bool settled = false;		// durable (or no longer relevant)
};

/*
 * Something that is pending at a crash point, which can be lost on its own
 * to find out whether recovery depends on it.
 */
struct loss_item {
	enum kind_t {
		NOTHING,		// lose nothing at all (a baseline)
		FILE_DATA,		// all of one file's unwritten data
		TRUNCATION,		// one file's pending truncation
		DIRECTORY		// one directory change, and those after it in
						// the same directory (which may depend on it)
	} kind = NOTHING;
	ino_t inode = 0;
	std::size_t position = 0;	// for DIRECTORY
	std::string description;
	std::string directory_path;	// for DIRECTORY
};

struct replayer {
	/*
	 * Construct a replayer that will replay operations into a given
	 * directory.  The path doesn't have to be the same as was used
	 * when recording.
	 */
	replayer(const std::string& target_path,
			 off_t sector_size,
			 file_writeback_mode file_writeback_mode,
			 unsigned int seed = 0,
			 directory_writeback_mode directory_writeback_mode =
				DIRECTORY_WRITEBACK_ALL);
	~replayer();

	/*
	 * Replay one operation into the target directory.  Throws on error.
	 */
	void replay(const operation& op);

	/*
	 * Simulate a power loss: forget unsynchronized file data and
	 * directory changes (according to the writeback modes), then clean up
	 * the graveyard.  Call once, at the end.
	 */
	void lose_power();

	/*
	 * Everything that could be lost if the power failed now, starting with
	 * NOTHING.  The order is deterministic.
	 */
	std::vector<loss_item> loss_items();

	/*
	 * Simulate a power loss that loses only the given item, and makes
	 * everything else durable.  Call once, at the end.
	 */
	void lose_power(const loss_item& only);

	/*
	 * Allow operations on file handles that were opened before the
	 * part of the log being replayed: they are opened on demand by
	 * path, and releasing an unknown handle is ignored.
	 */
	void tolerate_unknown_handles() { tolerant = true; }

	/*
	 * By default, directory changes only become durable when their
	 * directory is fsynced (strict POSIX).  With this, any fsync or
	 * fsyncdir makes all directory changes so far durable, like a
	 * journaling file system that commits all earlier metadata changes
	 * (ext4, xfs).
	 */
	void any_sync_commits_directories() { any_sync = true; }

	/*
	 * Copy the target directory to crash_path (which must not exist),
	 * and simulate a power loss in the copy, leaving our own state
	 * unchanged, as if we had stopped here and called lose_power().
	 * Output goes to crash_path + ".replay.out", and a hash of the
	 * resulting files to crash_path + ".hash".
	 */
	void crash_snapshot(const std::string& crash_path,
						const loss_item *only = NULL);

	// Marks seen so far (see dsfs_record), oldest first.
	const std::vector<std::string>& marks() const { return marks_seen; }

private:
	std::string target_path;
	off_t sector_size;
	file_writeback_mode file_mode;
	directory_writeback_mode directory_mode;
	std::mt19937 rng;
	unsigned long next_serial = 1;
	bool tolerant = false;
	bool any_sync = false;

	// After relocate(): original inode number -> path relative to the copy.
	bool relocated = false;
	std::unordered_map<ino_t, std::string> relocated_paths;
	std::vector<std::string> marks_seen;
	std::vector<file_handlex> file_handle_table;
	std::unordered_map<ino_t, std::unique_ptr<inode>> inode_table;

	std::vector<directory_change> directory_changes;
	std::size_t unsettled_changes = 0;
	int graveyard_fd = -1;
	unsigned long next_grave = 0;

	void remap(std::string& remapped, const std::string& path);
	directory& get_directory(const std::string& path);
	inode *find_inode(const std::string& remapped_path);
	file& get_file(int fd, const std::string& path);
	const file_handlex& get_file_handle(const operation& op);
	bool known_file_handle(int file_handle_id) const;
	void open_file_handle(const std::string& path,
						  int file_handle_id,
						  int fd);
	void close_file_handle(int file_handle_id);
	bool inode_has_handles(const inode *inode) const;
	void forget_inode(const struct stat& stat_data);

	directory& get_parent_directory(const std::string& path, std::string& name);
	directory *find_directory(ino_t inode_number);
	std::string bury(int dir_fd, const std::string& name);
	void exhume(const std::string& grave, int dir_fd, const std::string& name);
	void remove_tree(int dir_fd, const std::string& name);
	void record(directory_change&& change);
	void settle(directory_change& change);
	void commit_directory(directory& dir);
	void commit_all_directories();
	void undo(const directory_change& change);
	void drop_settled(directory& dir);
	std::vector<std::pair<ino_t, inode *>> inodes_in_order();
	void apply_power_loss(std::unordered_map<ino_t, std::size_t>& cut);
	void relocate(const std::string& new_target,
				  const std::unordered_map<ino_t, std::string>& paths);

	/*
	 * Scratch space preserved across replay() calls, for computing
	 * paths without repeated allocation.
	 */
	std::string remapped;
	std::string remapped2;
	std::string name;
	std::string name2;
};
