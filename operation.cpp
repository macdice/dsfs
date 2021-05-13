#include "operation.hpp"

#include <istream>

/*
 * Logs can be very large, so we read characters directly from the stream
 * buffer rather than through std::istream::get(), which is much slower.
 * Hitting the end sets eofbit.
 */
static int
next_char(std::istream& stream)
{
	int c = stream.rdbuf()->sbumpc();

	if (c == EOF)
		stream.setstate(std::ios_base::eofbit);
	return c;
}

static bool
read_symbol(std::istream& stream, std::string& out)
{
	int c;

	while ((c = next_char(stream)) == ' ')
		;

	for (;;) {
		if (c == EOF || c == ' ' || c == '\t' || c == ')')
			break;
		out.push_back(c);
		c = next_char(stream);
	}

	return out.length() > 0;
}

static int
decode_hex_digit(int x)
{
	if (x >= '0' && x <= '9')
		return x - '0';
	if (x >= 'a' && x <= 'f')
		return (x - 'a') + 10;
	return -1;
}

/*
 * Read a quoted, escaped string literal from a stream.  Used for both
 * text and binary data, so needs to tolerate NUL characters.
 * Non-printable characters are expected to be escaped as \xHH where
 * HH is a pair of lower-case hexidecimal digits.
 */
static bool
read_string(std::istream& stream, std::string& out)
{
	std::streambuf *buf = stream.rdbuf();
	int c;

	out.clear();
	while ((c = next_char(stream)) == ' ')
		;
	if (c != '"')
		return false;

	for (;;) {
		// Copy runs of ordinary characters straight out of the buffer.
		std::streamsize available = buf->in_avail();
		if (available > 0) {
			// sgetn() would copy too far, so scan with sgetc/sbumpc,
			// which is cheap: they're inline on the buffer pointers.
			while (available-- > 0) {
				c = buf->sgetc();
				if (c == '"' || c == '\\')
					break;
				out.push_back(c);
				buf->sbumpc();
			}
		}

		c = next_char(stream);
		if (c == EOF)
			return false;
		else if (c == '"')
			return true;
		else if (c == '\\') {
			c = next_char(stream);
			if (c == EOF)
				return false;
			else if (c == '"')
				out.push_back('"');
			else if (c == 'n')
				out.push_back('\n');
			else if (c == '\\')
				out.push_back('\\');
			else if (c == 'x') {
				int h = next_char(stream);
				int l = next_char(stream);
				if (h == EOF || l == EOF)
					return false;
				h = decode_hex_digit(h);
				l = decode_hex_digit(l);
				if (h == -1 || l == -1)
					return false;
				out.push_back(h * 16 + l);
			}
			else
				return false;
		}
		else
			out.push_back(c);
	}
}

std::istream&
operator>>(std::istream& stream, operation& out)
{
	for (;;) {
		int c = next_char(stream);
		if (c == EOF) {
			// clean end of the log
			stream.setstate(std::ios_base::failbit);
			return stream;
		}
		if (c == ' ' || c == '\t' || c == '\n')
			continue;
		if (c == '(') {
			bool ok = true;
			std::string op;

			if (!read_symbol(stream, op)) {
				stream.setstate(std::ios_base::badbit);
				return stream;
			}

			if (op == "mkdir") {
				out.op = operation::OP_MKDIR;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.mode);
			} else if (op == "unlink") {
				out.op = operation::OP_UNLINK;
				ok = read_string(stream, out.path);
			} else if (op == "rmdir") {
				out.op = operation::OP_RMDIR;
				ok = read_string(stream, out.path);
			} else if (op == "symlink") {
				out.op = operation::OP_SYMLINK;
				ok = read_string(stream, out.path);
				if (ok)
					ok = read_string(stream, out.path2);
			} else if (op == "rename") {
				out.op = operation::OP_RENAME;
				ok = read_string(stream, out.path);
				if (ok)
					ok = read_string(stream, out.path2);
			} else if (op == "link") {
				out.op = operation::OP_LINK;
				ok = read_string(stream, out.path);
				if (ok)
					ok = read_string(stream, out.path2);
			} else if (op == "chmod") {
				out.op = operation::OP_CHMOD;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.mode);
			} else if (op == "chown") {
				out.op = operation::OP_CHOWN;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.uid);
				if (ok)
					ok = !!(stream >> out.gid);
			} else if (op == "truncate") {
				out.op = operation::OP_TRUNCATE;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.size);
			} else if (op == "ftruncate") {
				out.op = operation::OP_FTRUNCATE;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.size);
				if (ok)
					ok = !!(stream >> out.file_handle_id);
			} else if (op == "create") {
				out.op = operation::OP_CREATE;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.flags);
				if (ok)
					ok = !!(stream >> out.mode);
				if (ok)
					ok = !!(stream >> out.file_handle_id);
			} else if (op == "open") {
				out.op = operation::OP_OPEN;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.flags);
				if (ok)
					ok = !!(stream >> out.file_handle_id);
			} else if (op == "write") {
				out.op = operation::OP_WRITE;
				ok = read_string(stream, out.path);
				if (ok)
					ok = read_string(stream, out.data);
				if (ok)
					ok = !!(stream >> out.offset);
				if (ok)
					ok = !!(stream >> out.file_handle_id);
			} else if (op == "release") {
				out.op = operation::OP_RELEASE;
				ok = !!(stream >> out.file_handle_id);
			} else if (op == "fsync") {
				out.op = operation::OP_FSYNC;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.datasync);
				if (ok)
					ok = !!(stream >> out.file_handle_id);
			} else if (op == "mark") {
				out.op = operation::OP_MARK;
				ok = read_string(stream, out.path);
			} else if (op == "fsyncfail") {
				out.op = operation::OP_FSYNCFAIL;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.datasync);
				if (ok)
					ok = !!(stream >> out.file_handle_id);
			} else if (op == "fsyncdir") {
				out.op = operation::OP_FSYNCDIR;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.datasync);
			} else if (op == "fallocate") {
				out.op = operation::OP_FALLOCATE;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.offset);
				if (ok)
					ok = !!(stream >> out.size);
				if (ok)
					ok = !!(stream >> out.file_handle_id);
			} else if (op == "utimens") {
				out.op = operation::OP_UTIMENS;
				ok = read_string(stream, out.path);
				if (ok)
					ok = !!(stream >> out.utime[0].tv_sec);
				if (ok)
					ok = !!(stream >> out.utime[0].tv_nsec);
				if (ok)
					ok = !!(stream >> out.utime[1].tv_sec);
				if (ok)
					ok = !!(stream >> out.utime[1].tv_nsec);
			} else {
				stream.setstate(std::ios_base::badbit);
				ok = false;
			}
			// if anything went wrong, including hitting the end of the
			// stream part way through an operation, it's an error
			if (!ok) {
				stream.setstate(std::ios_base::badbit);
				return stream;
			}
			// expect the end of the list
			while ((c = next_char(stream)) == ' ')
				;
			if (c == ')')
				return stream;
			stream.setstate(std::ios_base::badbit);
			return stream;
		}
		stream.setstate(std::ios_base::badbit);
		return stream;
	}
}

std::string
stringify(operation::op_type op)
{
	switch (op) {
	case operation::OP_MKDIR:
		return "mkdir";
	case operation::OP_UNLINK:
		return "unlink";
	case operation::OP_RMDIR:
		return "rmdir";
	case operation::OP_SYMLINK:
		return "symlink";
	case operation::OP_RENAME:
		return "rename";
	case operation::OP_LINK:
		return "link";
	case operation::OP_CHMOD:
		return "chmod";
	case operation::OP_CHOWN:
		return "chown";
	case operation::OP_TRUNCATE:
		return "truncate";
	case operation::OP_FTRUNCATE:
		return "ftruncate";
	case operation::OP_CREATE:
		return "create";
	case operation::OP_OPEN:
		return "open";
	case operation::OP_WRITE:
		return "write";
	case operation::OP_RELEASE:
		return "release";
	case operation::OP_FSYNC:
		return "fsync";
	case operation::OP_UTIMENS:
		return "utimens";
	case operation::OP_FSYNCDIR:
		return "fsyncdir";
	case operation::OP_FALLOCATE:
		return "fallocate";
	case operation::OP_FSYNCFAIL:
		return "fsyncfail";
	case operation::OP_MARK:
		return "mark";
	default:
		return "<unknown>";
	}
}
