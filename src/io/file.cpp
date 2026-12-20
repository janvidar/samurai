/*
 * Copyright (C) 2001-2026 Jan Vidar Krey, janvidar@extatic.org
 * See the file "COPYING" for licensing details.
 */

#if defined(SAMURAI_UNIX) && !defined(SAMURAI_OS_MACOSX)
#ifndef _LARGEFILE64_SOURCE
#define _LARGEFILE64_SOURCE
#endif
#endif

#include <samurai/samurai.h>

#include <stdio.h>
#include <samurai/io/file.h>
#include <vector>
#include <samurai/error.h>
#include <filesystem>
#include <samurai/io/buffer.h>

#include <samurai/posix.h>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <stdlib.h>

#ifdef SAMURAI_WINDOWS
#include <io.h>
#include <algorithm>
#include <cctype>
#endif


#if defined(SAMURAI_BSD) || defined(SAMURAI_OS_SOLARIS)
#define SAMURAI_SEEK lseek
#endif

#if defined(SAMURAI_POSIX) && !defined(SAMURAI_BSD) && !defined(SAMURAI_OS_SOLARIS)
#define SAMURAI_SEEK lseek64
#endif

#if defined(SAMURAI_WINDOWS)
#define SAMURAI_SEEK _lseeki64
#endif

#if defined(SAMURAI_WINDOWS)
#define SAMURAI_UNLINK _unlink
#define SAMURAI_FSYNC  _commit
#else
#define SAMURAI_UNLINK unlink
#define SAMURAI_FSYNC  fsync
#endif

#if 0
namespace Samurai {
namespace IO {
	
class FileBase
{
	public:
		FileBase();
		~FileBase();
		
};

}
}
#endif

#define RETURN_IF_NOT_OPEN(X, VAL) if (X == -1) return VAL;

Samurai::IO::File::File() : temp(""), fd(-1)
{
}


Samurai::IO::File::File(const char* path) : temp(""), fd(-1)
{
	filename = resolvePath(std::string(path));
}


Samurai::IO::File::File(const std::string& path) : temp(""), fd(-1)
{
	filename = resolvePath(path);
}


Samurai::IO::File::File(const Samurai::IO::File& copy) : temp(""), fd(-1)
{
	filename = std::string(copy.filename);
	info = copy.info;
}


Samurai::IO::File::File(const Samurai::IO::File* copy) : temp(""), fd(-1)
{
	filename = std::string(copy->filename);
	info = copy->info;
}


Samurai::IO::File::File(Samurai::IO::File&& other) noexcept
	: info(std::move(other.info)),
	  filename(std::move(other.filename)), baseName(std::move(other.baseName)),
	  temp(std::move(other.temp)), fd(other.fd)
{
	other.fd = -1;
	other.info.reset();
}


Samurai::IO::File& Samurai::IO::File::operator=(Samurai::IO::File&& other) noexcept
{
	if (this == &other) return *this;

	close();

	info = std::move(other.info);
	filename = std::move(other.filename);
	baseName = std::move(other.baseName);
	temp = std::move(other.temp);
	fd = other.fd;

	other.fd = -1;
	other.info.reset();
	return *this;
}


Samurai::IO::File::~File()
{
	close();
}


/* An open File describes the object behind its descriptor, not whatever the
   path resolves to now. */
void Samurai::IO::File::getInfo() const {
	struct stat st;

	if (fd != -1)
	{
		if (fstat(fd, &st) == 0)
			info = st;
		else
			info.reset();
		return;
	}

	if (stat(filename.c_str(), &st) == 0)
		info = st;
	else
		info.reset();
}


bool Samurai::IO::File::open(Mode mode)
{
	std::error_code ec;
	return open(mode, ec);
}


bool Samurai::IO::File::open(Mode mode, std::error_code& ec)
{
	ec.clear();

	int flags = 0;
	mode_t fmode = 0666;
	
	const bool wants_write  = any(mode & Mode::Write);
	const bool wants_read   = any(mode & Mode::Read);
	const bool wants_append = any(mode & Mode::Append);

	if ((wants_write || wants_append) && wants_read)
		flags |= O_RDWR;
	else if (wants_write || wants_append)
		flags |= O_WRONLY;
	else
		flags |= O_RDONLY;

	const bool wants_private = any(mode & Mode::Private) && (wants_write || wants_append);
	if (wants_private) fmode = 0600;

	if (wants_write || wants_append)
	{
		flags |= O_CREAT;

		if (wants_append)
			flags |= O_APPEND;

		if (any(mode & Mode::Truncate))
			flags |= O_TRUNC;

		if (any(mode & Mode::Exclusive))
			flags |= O_EXCL;
	}

#ifdef O_NOFOLLOW
	if (any(mode & Mode::Paranoid))
		flags |= O_NOFOLLOW;
#endif
	
#ifdef O_NOATIME
	if (any(mode & Mode::NoAccess))
		flags |= O_NOATIME;
#endif

#ifdef _LARGEFILE64_SOURCE
	flags |= O_LARGEFILE;
#endif

#ifdef SAMURAI_WINDOWS
	/* Bytes as they are, not text with its line endings translated. The CRT
	   refuses mode bits beyond its own read and write, and has no notion of
	   others to keep out: a private file is private by the profile it is in. */
	flags |= O_BINARY;
	fmode = _S_IREAD | _S_IWRITE;
#endif

	fd = ::open(filename.c_str(), flags, fmode);
	if (fd == -1)
	{
		ec = Samurai::system_error(errno);
		return false;
	}

#ifndef SAMURAI_WINDOWS
	if (wants_private && ::fchmod(fd, 0600) != 0)
	{
		ec = Samurai::system_error(errno);
		::close(fd);
		fd = -1;
		return false;
	}
#endif

	/* A previous stat() no longer describes what is now open. */
	info.reset();
	return true;
}


bool Samurai::IO::File::close()
{
	std::error_code ec;
	return close(ec);
}


bool Samurai::IO::File::close(std::error_code& ec)
{
	ec.clear();
	if (fd == -1) { ec = Samurai::system_error(EBADF); return false; }

	if (::close(fd) == -1)
	{
		ec = Samurai::system_error(errno);
		/* The descriptor is gone either way; holding on to it would mean
		   closing someone else's file on a later attempt. */
		fd = -1;
		info.reset();
		return false;
	}

	fd = -1;
	info.reset();
	return true;
}


bool Samurai::IO::File::rename(const std::string& new_name)
{
	std::error_code ec;
	return rename(new_name, ec);
}


bool Samurai::IO::File::rename(const std::string& new_name, std::error_code& ec)
{
	ec.clear();
	std::string new_filename = resolvePath(new_name);

	/* Through std::filesystem: Windows' rename() refuses an existing target, which
	   is every write-beside-and-rename in the tree; this replaces it there too. */
	std::filesystem::rename(filename, new_filename, ec);
	if (ec) return false;

	filename = new_filename;
	baseName = "";
	info.reset();
	return true;
}



bool Samurai::IO::File::seek(off_t offset)
{
	std::error_code ec;
	return seek(offset, ec);
}


bool Samurai::IO::File::seek(off_t offset, std::error_code& ec)
{
	ec.clear();
	if (fd == -1) { ec = Samurai::system_error(EBADF); return false; }

	if (SAMURAI_SEEK(fd, offset, SEEK_SET) == (off_t) -1)
	{
		ec = Samurai::system_error(errno);
		return false;
	}

	info.reset();
	return true;
}


off_t Samurai::IO::File::getCurrentPosition()
{
	RETURN_IF_NOT_OPEN(fd, 0);
	return SAMURAI_SEEK(fd, 0, SEEK_CUR);
}


bool Samurai::IO::File::flush()
{
	std::error_code ec;
	return flush(ec);
}


bool Samurai::IO::File::flush(std::error_code& ec)
{
	ec.clear();
	if (fd == -1) { ec = Samurai::system_error(EBADF); return false; }

	if (SAMURAI_FSYNC(fd) == -1)
	{
		ec = Samurai::system_error(errno);
		return false;
	}

	info.reset();
	return true;
}


ssize_t Samurai::IO::File::read(char* data, size_t length)
{
	std::error_code ec;
	return read(data, length, ec);
}


ssize_t Samurai::IO::File::read(char* data, size_t length, std::error_code& ec)
{
	ec.clear();
	if (fd == -1) { ec = Samurai::system_error(EBADF); return -1; }

	/* A short read is the normal contract - it means end of file, or that this
	   is all there is for now - so only the signal is retried. */
	ssize_t status;
	do {
		status = ::read(fd, data, length);
	} while (status == -1 && errno == EINTR);

	if (status == -1) { ec = Samurai::system_error(errno); return -1; }

	info.reset();
	return status;
}


ssize_t Samurai::IO::File::write(const char* data, size_t length)
{
	std::error_code ec;
	return write(data, length, ec);
}


ssize_t Samurai::IO::File::write(const char* data, size_t length, std::error_code& ec)
{
	ec.clear();
	if (fd == -1) { ec = Samurai::system_error(EBADF); return -1; }

	/* A short write is not the contract here: the loop runs until the whole
	   extent is placed. It gives up early only when the descriptor would block,
	   or on an error after some of it has already gone out - in which case the
	   progress is what gets reported, and the next call reports the error. */
	size_t done = 0;
	while (done < length)
	{
		const ssize_t status = ::write(fd, data + done, length - done);
		if (status == -1)
		{
			if (errno == EINTR) continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK) break;
			if (done == 0) { ec = Samurai::system_error(errno); return -1; }
			break;
		}
		done += (size_t) status;
	}

	if (done) info.reset();
	return (ssize_t) done;
}


ssize_t Samurai::IO::File::read(Samurai::IO::Buffer* data, size_t length) {
	std::vector<char> buf(length);

	std::error_code ec;
	const ssize_t status = read(buf.data(), length, ec);
	if (status <= 0)
		return status;

	data->append(buf.data(), (size_t) status);
	return status;
}

ssize_t Samurai::IO::File::write(Samurai::IO::Buffer* data, size_t length, bool remove) {
	size_t len = length;
	if (len > data->size()) len = data->size();

	std::vector<char> buf(len);
	data->pop(buf.data(), len);

	std::error_code ec;
	const ssize_t status = write(buf.data(), len, ec);
	if (status <= 0)
		return status;

	if (remove) data->remove((size_t) status);

	return status;
}


off_t Samurai::IO::File::size() const
{
	if (!info) getInfo();
	if (!info) return 0;
	return info->st_size;
}

mode_t Samurai::IO::File::getPermissions() const
{
	if (!info) getInfo();
	if (!info) return 0;
	return info->st_mode;
}

// This is Unix-specific
uid_t Samurai::IO::File::getOwner() const
{
	if (!info) getInfo();
	if (!info) return 0;
	return info->st_uid;
}

gid_t Samurai::IO::File::getGroup() const
{
	if (!info) getInfo();
	if (!info) return 0;
	return info->st_gid;
}

bool Samurai::IO::File::isReadable() const
{
	return (access(getName().c_str(), R_OK) == 0);
}

bool Samurai::IO::File::isWritable() const
{
	return (access(getName().c_str(), W_OK) == 0);
}

bool Samurai::IO::File::isDeleteable() const
{
#ifdef SAMURAI_UNIX
	/* Removing a file writes to the directory holding it, not to the file, so
	   the file's own permissions have nothing to say about it. */
	std::filesystem::path parent = std::filesystem::path(filename).parent_path();
	if (parent.empty()) parent = ".";

	const std::string dir = parent.string();
	if (access(dir.c_str(), W_OK | X_OK) != 0) return false;

	struct stat dir_info;
	if (stat(dir.c_str(), &dir_info) != 0) return false;

	/* On a sticky directory - /tmp and friends - write permission is not
	   enough: only the owner of the file or of the directory may remove it. */
	if (dir_info.st_mode & S_ISVTX)
	{
		struct stat info;
		if (stat(filename.c_str(), &info) != 0) return false;

		const uid_t me = geteuid();
		if (me != 0 && me != info.st_uid && me != dir_info.st_uid) return false;
	}

	return true;
#else
	std::error_code ec;
	const std::filesystem::path parent = std::filesystem::path(filename).parent_path();
	const std::filesystem::perms p =
		std::filesystem::status(parent.empty() ? "." : parent, ec).permissions();
	if (ec) return false;
	return (p & std::filesystem::perms::owner_write) != std::filesystem::perms::none;
#endif
}

bool Samurai::IO::File::isExecutable() const
{
#ifdef SAMURAI_WINDOWS
	/* Windows has no execute bit; the extension is what decides. Compared
	   case-insensitively, since "PROGRAM.EXE" is just as executable. A directory
	   is, as on POSIX, because it can be searched. */
	if (isDirectory()) return true;
	std::string ext = getExtension();
	for (std::string::size_type n = 0; n < ext.size(); n++)
		ext[n] = (char) tolower((unsigned char) ext[n]);

	return (ext == "exe" || ext == "bat" || ext == "cmd" || ext == "com");
#elif defined(SAMURAI_UNIX)
	return (access(getName().c_str(), X_OK) == 0);
#else
	std::error_code ec;
	const std::filesystem::perms p = std::filesystem::status(filename, ec).permissions();
	if (ec) return false;
	return (p & (std::filesystem::perms::owner_exec |
	             std::filesystem::perms::group_exec |
	             std::filesystem::perms::others_exec)) != std::filesystem::perms::none;
#endif
}

const std::string& Samurai::IO::File::getExtension() const
{
	const std::string name = std::filesystem::path(filename).filename().string();

	size_t pos = name.rfind('.');
	if (pos != std::string::npos && pos != 0)
		temp = name.substr(pos+1);
	else
		temp = "";
	return temp;
}

bool Samurai::IO::File::matchExtension(const std::string& other) const
{
	const std::string& ext = getExtension();
	if (!ext.size() || !other.size())
		return false;
	return ext == other;
}

/* NOTE: S_ISREG and friends are only guaranteed non-zero, not 1, so they cannot
   be compared against a value. std::filesystem answers the question directly. */
bool Samurai::IO::File::isRegular() const
{
	std::error_code ec;
	return std::filesystem::is_regular_file(filename, ec) && !ec;
}

/* NOTE: the cached stat() follows symlinks, so it cannot answer this;
   symlink_status() has lstat() semantics. */
bool Samurai::IO::File::isSymlink() const
{
	std::error_code ec;
	return std::filesystem::is_symlink(std::filesystem::symlink_status(filename, ec)) && !ec;
}

bool Samurai::IO::File::isDirectory() const
{
	std::error_code ec;
	return std::filesystem::is_directory(filename, ec) && !ec;
}

/* Resolved as a File would resolve it, '~' included: a caller asking this about
   a name it will then open as a File has to get the answer for the same file. */
bool Samurai::IO::File::exists(const char* path)
{
	if (!path) return false;
	return Samurai::IO::File(path).exists();
}

/* A question about the name, not about the descriptor, so it does not go
   through the cache the other accessors share. */
bool Samurai::IO::File::exists() const
{
	struct stat st;
	return stat(filename.c_str(), &st) == 0;
}

bool Samurai::IO::File::remove() {
	std::error_code ec;
	return remove(ec);
}


bool Samurai::IO::File::remove(std::error_code& ec) {
	ec.clear();
	if (SAMURAI_UNLINK(filename.c_str()) == -1)
	{
		ec = Samurai::system_error(errno);
		return false;
	}
	info.reset();
	return true;
}


bool Samurai::IO::File::remove(const char* path)
{
	/* NOTE: SAMURAI_UNLINK, not unlink(): the name is _unlink on Windows. */
	if (!path) return false;
	return (SAMURAI_UNLINK(path) != -1);
}


Samurai::TimeStamp Samurai::IO::File::getTimeCreated() const
{
	if (!info) getInfo();
	if (!info) return 0;
	return Samurai::TimeStamp(info->st_ctime);
}


Samurai::TimeStamp Samurai::IO::File::getTimeModified() const
{
	if (!info) getInfo();
	if (!info) return 0;
	return Samurai::TimeStamp(info->st_mtime);
}


Samurai::TimeStamp Samurai::IO::File::getTimeAccessed() const
{
	if (!info) getInfo();
	if (!info) return 0;
	return Samurai::TimeStamp(info->st_atime);
}


/*
 * NOTE: std::filesystem covers both platforms. Return values keep the ::mkdir
 * convention: 0 on success, -1 on failure.
 */
int Samurai::IO::File::mkdir(const char* dirname, int mode)
{
	const std::string dir = resolvePath(dirname ? dirname : "");

	std::error_code ec;
	if (!std::filesystem::create_directory(dir, ec) || ec)
		return -1;

	/* Permission bits are a POSIX notion; on Windows this reduces to the
	   read-only flag, which is the closest thing available. */
	std::filesystem::permissions(dir, static_cast<std::filesystem::perms>(mode), ec);

	return 0;
}

int Samurai::IO::File::rmdir(const char* dirname)
{
	const std::string dir = resolvePath(dirname ? dirname : "");

	std::error_code ec;

	/* remove() takes anything the name resolves to, so the type has to be
	   checked here for this to mean ::rmdir. A symlink to a directory is not
	   one either, which is why this is is_directory() and not a status check
	   that follows the link. */
	if (!std::filesystem::is_directory(std::filesystem::symlink_status(dir, ec)) || ec)
		return -1;

	if (!std::filesystem::remove(dir, ec) || ec)
		return -1;

	return 0;
}

/**
 * This will convert any path given to the absolute path.
 *
 * It does NOT follow symlinks: the work is lexical, so a path naming a link
 * followed by '..' resolves to the link's parent rather than the target's. A
 * caller checking that a path stays inside a directory therefore has to keep
 * O_NOFOLLOW in mind as well - normalising a name says nothing about what the
 * name will refer to when it is opened.
 *
 * This handles a prepending '~' as the environment variable
 * 'HOME' (or / if not set).
 *
 * The path is always simplified so redundant path separators
 * are removed (example: /dir//file => /dir/file).
 *
 * Also any /../ are followed, /./ are removed etc.
 *
 * std::filesystem does the normalisation; '~' expansion is the one thing it
 * does not do, so that is handled here.
 */
std::string Samurai::IO::File::resolvePath(const std::string& input) {
	std::string work = input;

	// Expand a leading '~' to the home directory.
	if (!work.empty() && work[0] == '~' && (work.size() == 1 || work[1] == '/'))
	{
		/* HOME wins where it is set, Windows included (MSYS sets it, and so do
		   tests that want a home of their own); USERPROFILE is Windows' own. */
		const char* home = getenv("HOME");
#ifdef SAMURAI_WINDOWS
		if (!home || !*home) home = getenv("USERPROFILE");
#endif
		if (home)
			work = std::string(home) + work.substr(1);
		else
			work = work.substr(1);
	}

	/* An empty name is the working directory, said here rather than left to
	   absolute(): libstdc++ refuses an empty path and reports an error where
	   libc++ resolves it, so the two disagree about "" and about a '~' that was
	   dropped for want of a home directory. */
	if (work.empty()) work = ".";

	std::error_code ec;
	std::filesystem::path p(work);

	/* absolute() needs the current directory, which can fail (a deleted cwd,
	   or one we cannot read). Fall back to lexical normalisation rather than
	   returning something half-resolved. */
	if (p.is_relative())
	{
		std::filesystem::path abs = std::filesystem::absolute(p, ec);
		if (!ec) p = abs;
	}

	/* Forward slashes on Windows too: callers build paths with '/' and compare and
	   split them as strings, and Windows takes either. The same as string() elsewhere. */
	std::string out = p.lexically_normal().generic_string();

	/* lexically_normal() leaves a trailing separator on directory-like paths;
	   the previous implementation stripped it and callers compare these. Not
	   from a drive root, though: "D:" is the current directory on D, not its root. */
	while (out.size() > 1 && out[out.size()-1] == '/'
	       && !(out.size() == 3 && out[1] == ':'))
		out.erase(out.size()-1);

	if (out.empty()) out = "/";
	return out;
}


const std::string& Samurai::IO::File::getBaseName() const
{
	if (baseName != "")
		return baseName;
	
	size_t pos = filename.rfind('/');
	if (pos == std::string::npos) return filename;
	baseName = filename.substr(pos+1);
	return baseName;
}


bool Samurai::IO::File::operator==(const File& file)
{
	if (&file == this) return true;
	return file.filename == filename;
}


