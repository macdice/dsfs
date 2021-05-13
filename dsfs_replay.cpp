#include "operation.hpp"
#include "replayer.hpp"
#include "report.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <algorithm>
#include <fstream>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

/*
 * Count the crash.* directories in dir, so that we can wait for a checker to
 * catch up.
 */
static int
pending_crashes(const std::string& dir)
{
	int count = 0;
	DIR *d = ::opendir(dir.c_str());
	if (d == NULL)
		return 0;
	while (struct dirent *entry = ::readdir(d)) {
		std::string name = entry->d_name;
		struct stat st;
		if (name.compare(0, 6, "crash.") == 0 &&
			::stat((dir + "/" + name).c_str(), &st) == 0 &&
			S_ISDIR(st.st_mode))
			++count;
	}
	::closedir(d);
	return count;
}

static int
usage(const char *program_name)
{
	std::cerr << "usage: " << program_name << " target_path [options] < log\n"
			  << "\n"
			  << "What to replay:\n"
			  << "  --skip N                 skip the first N operations\n"
			  << "  --take N                 replay N operations, then lose power\n"
			  << "  --start-touch PATH       start after PATH is created\n"
			  << "  --stop-touch PATH        stop before PATH is created\n"
			  << "\n"
			  << "What a power loss loses:\n"
			  << "  --writeback MODE         which sectors reach the disk before fsync:\n"
			  << "                           all (default), none, odd, even, random\n"
			  << "  --sector-size BYTES      simulated sector size (default 512)\n"
			  << "  --directory-writeback DMODE\n"
			  << "                           which unsynced directory changes survive:\n"
			  << "                           all (default), none, random\n"
			  << "  --directory-sync parent|any\n"
			  << "                           what makes directory changes durable: an\n"
			  << "                           fsync of the directory (default), or any fsync\n"
			  << "  --seed N                 random number seed (default 0)\n"
			  << "\n"
			  << "Crash snapshots (simulating power loss in copies, during one replay):\n"
			  << "  --crash-at N             after N operations (repeatable)\n"
			  << "  --crash-points FILE      after each number of operations listed in FILE\n"
			  << "  --crash-dir DIR          where to put them (default: .)\n"
			  << "  --max-pending N          wait while DIR has N or more crash.* directories\n"
			  << "\n"
			  << "Losing one thing at a time (these imply --writeback none):\n"
			  << "  --lose-one               with crash snapshots, make crash.N.K for each\n"
			  << "                           pending thing K, losing only that (0: nothing)\n"
			  << "  --max-losses M           skip crash points where more than M are pending\n"
			  << "  --lose-only K            at the end, lose only pending thing K\n"
			  << "  --list-losses            at the end, list the pending things instead\n"
			  << "\n"
			  << "Other:\n"
			  << "  --marks-file FILE        write the marks replayed to FILE\n";
	return EXIT_FAILURE;
}

int
main(int argc, const char *argv[])
{
	std::string target_path;
	int line_number;
	bool skip_until_start_trigger = false;

	std::string start_touch;
	std::string stop_touch;
	off_t sector_size = 512;
	int take = std::numeric_limits<int>::max();
	int skip = 0;
	unsigned int seed = 0;
	std::vector<long> crash_points;
	std::string crash_dir = ".";
	int max_pending = 0;
	std::string marks_path;
	bool any_sync = false;
	bool lose_one = false;
	long lose_only = -1;
	bool list_losses = false;
	long max_losses = -1;
	int operations = 0;
	file_writeback_mode writeback_mode = FILE_WRITEBACK_ALL;
	directory_writeback_mode directory_writeback_mode = DIRECTORY_WRITEBACK_ALL;

	if (argc < 2)
		return usage(argv[0]);

	// The log can be huge, and C stdio synchronization makes every
	// character read through std::cin slow.
	std::ios::sync_with_stdio(false);

	target_path = argv[1];
	for (int i = 2; i < argc; ++i) {
		std::string opt = argv[i];
		bool more = i + 1 < argc;
		if (opt == "--sector-size" && more) {
			sector_size = atoi(argv[++i]);
		} else if (opt == "--take" && more) {
			take = atoi(argv[++i]);
		} else if (opt == "--skip" && more) {
			skip = atoi(argv[++i]);
		} else if (opt == "--crash-at" && more) {
			crash_points.push_back(std::atol(argv[++i]));
		} else if (opt == "--crash-points" && more) {
			std::ifstream points_file(argv[++i]);
			long n;
			if (!points_file) {
				std::cerr << "could not open " << argv[i] << "\n";
				return EXIT_FAILURE;
			}
			while (points_file >> n)
				crash_points.push_back(n);
		} else if (opt == "--crash-dir" && more) {
			crash_dir = argv[++i];
		} else if (opt == "--max-losses" && more) {
			max_losses = std::atol(argv[++i]);
		} else if (opt == "--list-losses") {
			list_losses = true;
		} else if (opt == "--lose-one") {
			lose_one = true;
		} else if (opt == "--lose-only" && more) {
			lose_only = std::atol(argv[++i]);
		} else if (opt == "--directory-sync" && more) {
			std::string mode = argv[++i];
			if (mode == "any")
				any_sync = true;
			else if (mode != "parent")
				return usage(argv[0]);
		} else if (opt == "--marks-file" && more) {
			marks_path = argv[++i];
		} else if (opt == "--max-pending" && more) {
			max_pending = atoi(argv[++i]);
		} else if (opt == "--seed" && more) {
			seed = std::strtoul(argv[++i], NULL, 10);
		} else if (opt == "--writeback" && more) {
			std::string mode = argv[++i];
			if (mode == "all")
				writeback_mode = FILE_WRITEBACK_ALL;
			else if (mode == "none")
				writeback_mode = FILE_WRITEBACK_NONE;
			else if (mode == "odd")
				writeback_mode = FILE_WRITEBACK_ODD;
			else if (mode == "even")
				writeback_mode = FILE_WRITEBACK_EVEN;
			else if (mode == "random")
				writeback_mode = FILE_WRITEBACK_RANDOM;
			else
				return usage(argv[0]);
		} else if (opt == "--directory-writeback" && more) {
			std::string mode = argv[++i];
			if (mode == "all")
				directory_writeback_mode = DIRECTORY_WRITEBACK_ALL;
			else if (mode == "none")
				directory_writeback_mode = DIRECTORY_WRITEBACK_NONE;
			else if (mode == "random")
				directory_writeback_mode = DIRECTORY_WRITEBACK_RANDOM;
			else
				return usage(argv[0]);
		} else if (opt == "--stop-touch" && more) {
			stop_touch = argv[++i];
		} else if (opt == "--start-touch" && more) {
			start_touch = argv[++i];
			skip_until_start_trigger = true;
		} else {
			return usage(argv[0]);
		}
	}

	// To lose one thing at a time, everything unsynchronized must be
	// pending.
	if (lose_one || lose_only >= 0 || list_losses)
		writeback_mode = FILE_WRITEBACK_NONE;

	line_number = 0;
	try {
		replayer fs(target_path, sector_size, writeback_mode, seed,
					directory_writeback_mode);

		// When starting part way through a log, file handles opened
		// before the start point will be unknown to us.
		if (skip_until_start_trigger || skip > 0)
			fs.tolerate_unknown_handles();
		if (any_sync)
			fs.any_sync_commits_directories();

		std::sort(crash_points.begin(), crash_points.end());
		crash_points.erase(std::unique(crash_points.begin(), crash_points.end()),
						   crash_points.end());
		std::size_t next_crash = 0;
		auto take_crash_snapshots = [&]() {
			while (next_crash < crash_points.size() &&
				   crash_points[next_crash] <= operations) {
				if (crash_points[next_crash] == operations) {
					std::vector<loss_item> items;
					if (lose_one) {
						items = fs.loss_items();
						if (max_losses >= 0 && long(items.size()) - 1 > max_losses) {
							std::cerr << "skipping crash point " << operations << ": "
									  << items.size() - 1 << " pending things\n";
							items.clear();
						}
					} else {
						items.resize(1);
					}
					for (std::size_t k = 0; k < items.size(); ++k) {
						while (max_pending > 0 && pending_crashes(crash_dir) >= max_pending)
							::usleep(100000);
						std::string id = std::to_string(operations);
						if (lose_one)
							id += "." + std::to_string(k);
						std::string path = crash_dir + "/crash." + id;
						fs.crash_snapshot(path, lose_one ? &items[k] : NULL);
						std::cout << "crash " << id << " " << path << std::endl;
					}
				}
				++next_crash;
			}
		};
		if (!crash_points.empty()) {
			take = std::min<long>(take, crash_points.back());
			// stdout is for "crash N DIR" lines; reports go to the
			// snapshots' own output files.
			report_to_stdout(false);
		}

		take_crash_snapshots();
		while (operations < take) {
			operation op;

			if (!(std::cin >> op))
				break;
			++line_number;

			if (skip > 0) {
				skip--;
				continue;
			}

			if (op.op == operation::OP_CREATE) {
				if (!stop_touch.empty() && op.path == stop_touch)
					break;
				if (skip_until_start_trigger && op.path == start_touch) {
					// Start after this operation.
					skip_until_start_trigger = false;
					continue;
				}
			}

			if (skip_until_start_trigger)
				continue;

			fs.replay(op);
			++operations;
			take_crash_snapshots();
		}

		// Don't treat a malformed or truncated log as success.
		if (std::cin.bad()) {
			std::cerr << "could not parse line " << line_number + 1
					  << " of log\n";
			return EXIT_FAILURE;
		}

		if (skip_until_start_trigger) {
			std::cerr << "start trigger " << start_touch
					  << " not found in log\n";
			return EXIT_FAILURE;
		}

		if (!marks_path.empty()) {
			std::ofstream marks_file(marks_path);
			for (const auto& mark : fs.marks())
				marks_file << mark << "\n";
			if (!marks_file) {
				std::cerr << "could not write " << marks_path << "\n";
				return EXIT_FAILURE;
			}
		}
		if (crash_points.empty()) {
			if (list_losses) {
				auto items = fs.loss_items();
				for (std::size_t k = 0; k < items.size(); ++k)
					std::cout << k << ": " << items[k].description << "\n";
			} else if (lose_only >= 0) {
				auto items = fs.loss_items();
				if (std::size_t(lose_only) >= items.size()) {
					std::cerr << "there are only " << items.size()
							  << " things that could be lost here\n";
					return EXIT_FAILURE;
				}
				report("losing only: " + items[lose_only].description);
				fs.lose_power(items[lose_only]);
			} else {
				fs.lose_power();
			}
		}
		else if (next_crash < crash_points.size())
			std::cerr << "warning: log ended before crash point "
					  << crash_points[next_crash] << "\n";
	} catch (const std::exception& e) {
		std::cerr << "while processing line " << line_number << ": "
				  << e.what() << std::endl;
		return EXIT_FAILURE;
	}

	return EXIT_SUCCESS;
}
