#include "fast_io.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool fast_file_open(FastFile *f, const char *path)
{
	if (!f || !path)
		return false;
	memset(f, 0, sizeof(*f));
	f->fd = -1;

	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return false;

	uint64_t size = 0;
	struct stat st;
	if (fstat(fd, &st) == 0 && st.st_size >= 0) {
		size = (uint64_t)st.st_size;
	} else {
		off_t end = lseek(fd, 0, SEEK_END);
		if (end > 0)
			size = (uint64_t)end;
		lseek(fd, 0, SEEK_SET);
	}

	uint8_t *buf = (uint8_t *)malloc(FAST_IO_BUF_SIZE);
	if (!buf) {
		close(fd);
		return false;
	}

	f->fd = fd;
	f->buf = buf;
	f->file_size = size;
	f->buf_file_offset = 0;
	f->buf_valid = 0;
	f->pos = 0;
	f->eof = false;
	return true;
}

void fast_file_close(FastFile *f)
{
	if (!f)
		return;
	if (f->fd >= 0) {
		close(f->fd);
		f->fd = -1;
	}
	if (f->buf) {
		free(f->buf);
		f->buf = NULL;
	}
	f->buf_valid = 0;
	f->file_size = 0;
	f->pos = 0;
	f->eof = true;
}

static bool refill_at(FastFile *f, uint64_t file_offset)
{
	if (f->fd < 0)
		return false;
	if (lseek(f->fd, (off_t)file_offset, SEEK_SET) < 0)
		return false;

	size_t total = 0;
	while (total < FAST_IO_BUF_SIZE) {
		ssize_t n = read(f->fd, f->buf + total, FAST_IO_BUF_SIZE - total);
		if (n <= 0)
			break;
		total += (size_t)n;
	}

	f->buf_file_offset = file_offset;
	f->buf_valid = total;
	if (total == 0)
		f->eof = true;
	return total > 0;
}

size_t fast_file_read(FastFile *f, void *dst, size_t bytes)
{
	if (!f || f->fd < 0 || !dst || bytes == 0)
		return 0;

	uint8_t *out = (uint8_t *)dst;
	size_t remaining = bytes;
	size_t copied_total = 0;

	while (remaining > 0) {
		// Check if current logical position is inside our RAM read-ahead window
		if (f->pos >= f->buf_file_offset && f->pos < f->buf_file_offset + f->buf_valid) {
			size_t in_buf = (size_t)(f->pos - f->buf_file_offset);
			size_t avail = f->buf_valid - in_buf;
			size_t take = remaining < avail ? remaining : avail;
			memcpy(out, f->buf + in_buf, take);
			out += take;
			f->pos += take;
			remaining -= take;
			copied_total += take;
			continue;
		}

		// Direct bypass for huge single reads (>= buffer size)
		if (remaining >= FAST_IO_BUF_SIZE) {
			if (lseek(f->fd, (off_t)f->pos, SEEK_SET) < 0) {
				f->eof = true;
				break;
			}
			ssize_t n = read(f->fd, out, remaining);
			if (n <= 0) {
				f->eof = true;
				break;
			}
			out += (size_t)n;
			f->pos += (uint64_t)n;
			remaining -= (size_t)n;
			copied_total += (size_t)n;
			continue;
		}

		// Refill the 256 KB read-ahead window starting at f->pos
		if (!refill_at(f, f->pos))
			break;
	}

	return copied_total;
}

bool fast_file_seek(FastFile *f, int64_t offset, int whence)
{
	if (!f || f->fd < 0)
		return false;

	int64_t target = 0;
	if (whence == SEEK_SET)
		target = offset;
	else if (whence == SEEK_CUR)
		target = (int64_t)f->pos + offset;
	else if (whence == SEEK_END)
		target = (int64_t)f->file_size + offset;
	else
		return false;

	if (target < 0)
		return false;
	if ((uint64_t)target > f->file_size)
		target = (int64_t)f->file_size;

	f->pos = (uint64_t)target;
	f->eof = (f->pos >= f->file_size);
	// Notice: no syscall needed if target lands inside [buf_file_offset, buf_file_offset + buf_valid)!
	return true;
}

uint64_t fast_file_tell(const FastFile *f)
{
	return f ? f->pos : 0;
}

uint64_t fast_file_size(const FastFile *f)
{
	return f ? f->file_size : 0;
}
