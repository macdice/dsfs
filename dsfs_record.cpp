/*
 * Deathstation 9000 file system recorder.
 *
 * This is a trivial passthrough filesystem using the high level FUSE API, that
 * just logs all changes for analysis and replay.  This program is standalone
 * (doesn't share code with the replayer), because it's so simple.  The output
 * that it generates needs to be kept in sync with the stream reading code in
 * operation.cpp.
 */

#define _FILE_OFFSET_BITS 64
#define FUSE_USE_VERSION 26

#include <fuse.h>

#include <climits>
#include <cstdint>

#include <cassert>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/types.h>

static std::fstream log_file;
static const char *workdir_path;

/*
 * Fault injection: fsync calls (on paths containing fail_fsync_path, or
 * ending with it if it ended with "$") are counted from 1, and those whose
 * numbers are in fail_fsync_numbers fail with EIO.
 */
static std::set<unsigned long> fail_fsync_numbers;
static std::string fail_fsync_path;
static bool fail_fsync_path_anchored;
static unsigned long fsync_count;

static int
dsfs_remap(char *output, const char *path)
{
	assert(path[0] == '/');
	if (snprintf(output, PATH_MAX, "%s%s", workdir_path, path) >= PATH_MAX)
		return 0;
	return 1;
}

static void
dsfs_log_begin(const char *type)
{
	log_file << '(' << type;
}

static void
dsfs_log_buffer(const char *buffer, std::size_t size)
{
	const char *hex = "0123456789abcdef";

	log_file << " \"";
	for (std::size_t i = 0; i < size; ++i) {
		char c = buffer[i];
		if (c == '\\')
			log_file << "\\\\";
		else if (c == '"')
			log_file << "\\\"";
		else if (c == '\n')
			log_file << "\\n";
		else if (c >= 32 && c <= 126)
			log_file << c;
		else
			log_file << "\\x" << hex[((unsigned char) c) >> 4] << hex[c & 0xf];
	}
	log_file << '\"';
}

/*
 * With -o hard_remove and nullpath_ok, operations on an open file that has
 * been unlinked receive a NULL path.  It's logged as "".
 */
static void
dsfs_log_string(const char *value)
{
	if (value == NULL)
		value = "";
	dsfs_log_buffer(value, std::strlen(value));
}

/*
 * Log a file handle number, or -1 if there is no fuse_file_info.  (fh is
 * uint64_t, so a plain "fi ? fi->fh : -1" would log 18446744073709551615.)
 */
static void
dsfs_log_handle(struct fuse_file_info *fi)
{
	log_file << " " << (fi ? static_cast<std::int64_t>(fi->fh) : INT64_C(-1));
}

template <typename T>
void
dsfs_log_number(T value)
{
	log_file << " " << value;
}

static void
dsfs_log_end()
{
	log_file << ")" << std::endl;
}

extern "C" {

/*
 * Looking up /.dsfs-mark/NAME logs (mark "NAME") and fails with ENOENT.
 * A workload can do that after something becomes durable (for example,
 * after a database acknowledges a commit), so that checks can tell which
 * things must survive a crash at any point in the log.
 */
static const char mark_prefix[] = "/.dsfs-mark/";

static int
dsfs_getattr(const char *path, struct stat *stbuf)
{
	char remapped[PATH_MAX];
	int res;

	if (std::strncmp(path, mark_prefix, sizeof(mark_prefix) - 1) == 0) {
		dsfs_log_begin("mark");
		dsfs_log_string(path + sizeof(mark_prefix) - 1);
		dsfs_log_end();
		return -ENOENT;
	}
	if (std::strcmp(path, "/.dsfs-mark") == 0) {
		// Pretend it's a directory so that the lookup can get as far
		// as the mark name.
		std::memset(stbuf, 0, sizeof(*stbuf));
		stbuf->st_mode = S_IFDIR | 0555;
		stbuf->st_nlink = 2;
		return 0;
	}

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = lstat(remapped, stbuf);
	if (res == -1)
		return -errno;

	return 0;
}

static int
dsfs_fgetattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi)
{
	if (fstat(fi->fh, stbuf) < 0)
		return -errno;

	return 0;
}

static int
dsfs_access(const char *path, int mask)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = access(remapped, mask);
	if (res == -1)
		return -errno;

	return 0;
}

static int
dsfs_readlink(const char *path, char *buf, std::size_t size)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = readlink(remapped, buf, size - 1);
	if (res == -1)
		return -errno;

	buf[res] = '\0';
	return 0;
}

static int
dsfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
			 off_t offset, struct fuse_file_info *fi)
{
	char remapped[PATH_MAX];
	DIR *dp;
	struct dirent *de;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	dp = opendir(remapped);
	if (dp == NULL)
		return -errno;

	while ((de = readdir(dp)) != NULL) {
		struct stat st;
		memset(&st, 0, sizeof(st));
		st.st_ino = de->d_ino;
		st.st_mode = de->d_type << 12;
		if (filler(buf, de->d_name, &st, 0))
			break;
	}

	closedir(dp);

	return 0;
}

static int
dsfs_mkdir(const char *path, mode_t mode)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = mkdir(remapped, mode);
	if (res == 0)
		(void) lchown(remapped, fuse_get_context()->uid, fuse_get_context()->gid);
	if (res == -1)
		return -errno;

	dsfs_log_begin("mkdir");
	dsfs_log_string(path);
	dsfs_log_number(mode);
	dsfs_log_end();

	return 0;
}

static int
dsfs_unlink(const char *path)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = unlink(remapped);
	if (res == -1)
		return -errno;

	dsfs_log_begin("unlink");
	dsfs_log_string(path);
	dsfs_log_end();

	return 0;
}

static int
dsfs_rmdir(const char *path)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = rmdir(remapped);
	if (res == -1)
		return -errno;

	dsfs_log_begin("rmdir");
	dsfs_log_string(path);
	dsfs_log_end();

	return 0;
}

static int
dsfs_symlink(const char *from, const char *to)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, to))
		return -ENAMETOOLONG;

	res = symlink(from, remapped);
	if (res == -1)
		return -errno;

	dsfs_log_begin("symlink");
	dsfs_log_string(from);
	dsfs_log_string(to);
	dsfs_log_end();

	return 0;
}

static int
dsfs_rename(const char *from, const char *to)
{
	char remapped_from[PATH_MAX];
	char remapped_to[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped_from, from))
		return -ENAMETOOLONG;
	if (!dsfs_remap(remapped_to, to))
		return -ENAMETOOLONG;

	res = rename(remapped_from, remapped_to);
	if (res == -1)
		return -errno;

	dsfs_log_begin("rename");
	dsfs_log_string(from);
	dsfs_log_string(to);
	dsfs_log_end();

	return 0;
}

static int
dsfs_link(const char *from, const char *to)
{
	char remapped_from[PATH_MAX];
	char remapped_to[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped_from, from))
		return -ENAMETOOLONG;
	if (!dsfs_remap(remapped_to, to))
		return -ENAMETOOLONG;

	res = link(remapped_from, remapped_to);
	if (res == -1)
		return -errno;

	dsfs_log_begin("link");
	dsfs_log_string(from);
	dsfs_log_string(to);
	dsfs_log_end();

	return 0;
}

static int
dsfs_chmod(const char *path, mode_t mode)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = chmod(remapped, mode);
	if (res == -1)
		return -errno;

	dsfs_log_begin("chmod");
	dsfs_log_string(path);
	dsfs_log_number(mode);
	dsfs_log_end();

	return 0;
}

static int
dsfs_chown(const char *path, uid_t uid, gid_t gid)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = lchown(remapped, uid, gid);
	if (res == -1)
		return -errno;

	dsfs_log_begin("chown");
	dsfs_log_string(path);
	dsfs_log_number((int) uid);	/* -1 means unchanged */
	dsfs_log_number((int) gid);
	dsfs_log_end();

	return 0;
}

static int
dsfs_truncate(const char *path, off_t size)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = truncate(remapped, size);
	if (res == -1)
		return -errno;

	dsfs_log_begin("truncate");
	dsfs_log_string(path);
	dsfs_log_number(size);
	dsfs_log_end();

	return 0;
}

static int
dsfs_ftruncate(const char *path, off_t size, struct fuse_file_info *fi)
{
	char remapped[PATH_MAX];
	int res;

	if (fi != NULL) {
		res = ftruncate(fi->fh, size);
	} else {
		if (!dsfs_remap(remapped, path))
			return -ENAMETOOLONG;
		res = truncate(remapped, size);
	}
	if (res == -1)
		return -errno;

	dsfs_log_begin("ftruncate");
	dsfs_log_string(path);
	dsfs_log_number(size);
	dsfs_log_handle(fi);
	dsfs_log_end();

	return 0;
}


static int
dsfs_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = open(remapped, fi->flags, mode);
	if (res >= 0)
		(void) fchown(res, fuse_get_context()->uid, fuse_get_context()->gid);
	if (res == -1)
		return -errno;

	dsfs_log_begin("create");
	dsfs_log_string(path);
	dsfs_log_number(fi->flags);
	dsfs_log_number(mode);
	dsfs_log_number(res);
	dsfs_log_end();

	fi->fh = res;

	return 0;
}

static int
dsfs_open(const char *path, struct fuse_file_info *fi)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = open(remapped, fi->flags);
	if (res == -1)
		return -errno;

	dsfs_log_begin("open");
	dsfs_log_string(path);
	dsfs_log_number(fi->flags);
	dsfs_log_number(res);
	dsfs_log_end();

	fi->fh = res;

	return 0;
}

static int
dsfs_read(const char *path, char *buf, std::size_t size, off_t offset,
		  struct fuse_file_info *fi)
{
	char remapped[PATH_MAX];
	int fd;
	int res;


	if (fi == NULL) {
		if (!dsfs_remap(remapped, path))
			return -ENAMETOOLONG;
		fd = open(remapped, O_RDONLY);
	} else {
		fd = fi->fh;
	}
	
	if (fd == -1)
		return -errno;

	res = pread(fd, buf, size, offset);
	if (res == -1)
		res = -errno;

	if (fi == NULL)
		close(fd);

#if 0
	if (res >= 1) {
		dsfs_log_begin("read");
		dsfs_log_string(path);
		dsfs_log_buffer(buf, res);
		dsfs_log_number(offset);
		dsfs_log_handle(fi);
		dsfs_log_end();
	}
#endif

	return res;
}

static int
dsfs_write(const char *path, const char *buf, std::size_t size,
		   off_t offset, struct fuse_file_info *fi)
{
	char remapped[PATH_MAX];
	int fd;
	int res;

	if (fi == NULL) {
		if (!dsfs_remap(remapped, path))
			return -ENAMETOOLONG;
		fd = open(remapped, O_WRONLY);
	} else {
		fd = fi->fh;
	}
	
	if (fd == -1)
		return -errno;

	res = pwrite(fd, buf, size, offset);
	if (res == -1)
		res = -errno;

	if (fi == NULL)
		close(fd);

	if (res >= 1) {
		dsfs_log_begin("write");
		dsfs_log_string(path);
		dsfs_log_buffer(buf, res);
		dsfs_log_number(offset);
		dsfs_log_handle(fi);
		dsfs_log_end();
	}

	return res;
}

static int
dsfs_statfs(const char *path, struct statvfs *stbuf)
{
	char remapped[PATH_MAX];
	int res;

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	res = statvfs(remapped, stbuf);
	if (res == -1)
		return -errno;

	return 0;
}

static int
dsfs_release(const char *path, struct fuse_file_info *fi)
{
	close(fi->fh);

	dsfs_log_begin("release");
	dsfs_log_number(fi->fh);
	dsfs_log_end();

	return 0;
}

static bool
fsync_path_matches(const char *path)
{
	if (fail_fsync_path.empty())
		return true;
	if (path == NULL)
		return false;

	std::string p = path;
	if (fail_fsync_path_anchored)
		return p.size() >= fail_fsync_path.size() &&
			p.compare(p.size() - fail_fsync_path.size(),
					  fail_fsync_path.size(), fail_fsync_path) == 0;
	return p.find(fail_fsync_path) != std::string::npos;
}

static int
dsfs_fsync(const char *path, int isdatasync, struct fuse_file_info *fi)
{
	if (!fail_fsync_numbers.empty() &&
		fsync_path_matches(path) &&
		fail_fsync_numbers.count(++fsync_count)) {
		// Like Linux after a writeback error, report failure, and the
		// replayer will forget any unwritten data for this file, so a
		// later fsync can succeed without it ever reaching the disk.
		dsfs_log_begin("fsyncfail");
		dsfs_log_string(path);
		dsfs_log_number(isdatasync);
		dsfs_log_handle(fi);
		dsfs_log_end();
		return -EIO;
	}

	dsfs_log_begin("fsync");
	dsfs_log_string(path);
	dsfs_log_number(isdatasync);
	dsfs_log_handle(fi);
	dsfs_log_end();

	return 0;
}

/*
 * Directory fsync is what makes creates, renames and unlinks durable, so
 * the replayer needs to know about it to simulate lost directory entries.
 */
static int
dsfs_fsyncdir(const char *path, int isdatasync, struct fuse_file_info *fi)
{
	dsfs_log_begin("fsyncdir");
	dsfs_log_string(path);
	dsfs_log_number(isdatasync);
	dsfs_log_end();

	return 0;
}

#if FUSE_VERSION >= 29
static int
dsfs_fallocate(const char *path, int mode,
			   off_t offset, off_t length, struct fuse_file_info *fi)
{
	char remapped[PATH_MAX];
	int fd;
	int res;

	if (mode)
		return -EOPNOTSUPP;

	if (fi == NULL) {
		if (!dsfs_remap(remapped, path))
			return -ENAMETOOLONG;
		fd = open(remapped, O_WRONLY);
	} else {
		fd = fi->fh;
	}
	
	if (fd == -1)
		return -errno;

	res = -posix_fallocate(fd, offset, length);

	if (fi == NULL)
		close(fd);

	if (res == 0) {
		dsfs_log_begin("fallocate");
		dsfs_log_string(path);
		dsfs_log_number(offset);
		dsfs_log_number(length);
		dsfs_log_handle(fi);
		dsfs_log_end();
	}

	return res;
}
#endif

static int
dsfs_utimens(const char *path, const struct timespec tv[2])
{
	char remapped[PATH_MAX];

	if (!dsfs_remap(remapped, path))
		return -ENAMETOOLONG;

	if (utimensat(AT_FDCWD, remapped, tv, 0) < 0)
		return -errno;

	dsfs_log_begin("utimens");
	dsfs_log_string(path);
	dsfs_log_number(tv[0].tv_sec);
	dsfs_log_number(tv[0].tv_nsec);
	dsfs_log_number(tv[1].tv_sec);
	dsfs_log_number(tv[1].tv_nsec);
	dsfs_log_end();

	return 0;
}

} // extern "C"

static struct fuse_operations dsfs_operations = {
	.getattr		= dsfs_getattr,
	.readlink		= dsfs_readlink,
	.mkdir			= dsfs_mkdir,
	.unlink			= dsfs_unlink,
	.rmdir			= dsfs_rmdir,
	.symlink		= dsfs_symlink,
	.rename			= dsfs_rename,
	.link			= dsfs_link,
	.chmod			= dsfs_chmod,
	.chown			= dsfs_chown,
	.truncate		= dsfs_truncate,
	.open			= dsfs_open,
	.read			= dsfs_read,
	.write			= dsfs_write,
	.statfs			= dsfs_statfs,
	.release		= dsfs_release,
	.fsync			= dsfs_fsync,
	.readdir		= dsfs_readdir,
	.fsyncdir		= dsfs_fsyncdir,
	.access			= dsfs_access,
	.create			= dsfs_create,
	.ftruncate		= dsfs_ftruncate,
	.fgetattr		= dsfs_fgetattr,
	.utimens		= dsfs_utimens,
	// With -o hard_remove, operations on open files that have been
	// unlinked get a NULL path instead of failing with ENOENT.
	.flag_nullpath_ok = 1,
#if FUSE_VERSION >= 29
	.fallocate		= dsfs_fallocate,
#endif
};

static int
usage(const char *program_name)
{
	std::cerr << "usage: " << program_name << " [options] mount_point underlying_dir log_file [fuse options...]\n"
			  << "\n"
			  << "Options:\n"
			  << "  --fail-fsync N            make the Nth fsync fail with EIO (repeatable)\n"
			  << "  --fail-fsync-path STRING  only count fsyncs on paths containing STRING\n"
			  << "                            (or ending with it, if it ends with $)\n"
			  << "\n"
			  << "Consider -o hard_remove: by default libfuse renames files that are\n"
			  << "unlinked while open to .fuse_hiddenXXX, unlinking them only at\n"
			  << "release time.  That puts a rename in the log where the program did an\n"
			  << "unlink, and leaves entries that make rmdir() fail with ENOTEMPTY.\n"
			  << "With hard_remove, reads and writes still work on such files, but\n"
			  << "fstat() fails with ENOENT on Linux.\n";
	return EXIT_FAILURE;
}

int
main(int argc, char *argv[])
{
	std::vector<char *> fuse_argv;
	char serial_please[] = "-s";
	int i;

	for (i = 1; i < argc && std::strncmp(argv[i], "--", 2) == 0; ++i) {
		std::string opt = argv[i];
		if (opt == "--fail-fsync" && i + 1 < argc) {
			char *end;
			unsigned long n = std::strtoul(argv[++i], &end, 10);
			if (*end != '\0' || n == 0)
				return usage(argv[0]);
			fail_fsync_numbers.insert(n);
		} else if (opt == "--fail-fsync-path" && i + 1 < argc) {
			fail_fsync_path = argv[++i];
			if (!fail_fsync_path.empty() && fail_fsync_path.back() == '$') {
				fail_fsync_path.pop_back();
				fail_fsync_path_anchored = true;
			}
		} else {
			return usage(argv[0]);
		}
	}

	if (argc - i < 3)
		return usage(argv[0]);

	log_file.open(argv[i + 2], std::fstream::out);
	if (!log_file) {
		std::cerr << "can't open log file" << std::endl;
		return EXIT_FAILURE;
	}

	fuse_argv.push_back(argv[0]);
	fuse_argv.push_back(serial_please);
	for (int j = i + 3; j < argc; ++j)
		fuse_argv.push_back(argv[j]);
	fuse_argv.push_back(argv[i]);
	workdir_path = argv[i + 1];

	return fuse_main(fuse_argv.size(), fuse_argv.data(), &dsfs_operations, NULL);
}
