#ifndef WAVE360_FAST_IO_H
#define WAVE360_FAST_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// 256 KiB read-ahead buffer: collapses thousands of small FAT32 USB reads into
// large sequential bulk transfers, eliminating the stock player's USB stutter.
enum {
	FAST_IO_BUF_SIZE = 256 * 1024,
};

typedef struct {
	int fd;
	uint8_t *buf;
	uint64_t file_size;
	uint64_t buf_file_offset; // file offset of buf[0]
	size_t buf_valid;         // valid bytes currently in buf
	uint64_t pos;             // logical read cursor in file
	bool eof;
} FastFile;

bool fast_file_open(FastFile *f, const char *path);
void fast_file_close(FastFile *f);
size_t fast_file_read(FastFile *f, void *dst, size_t bytes);
bool fast_file_seek(FastFile *f, int64_t offset, int whence);
uint64_t fast_file_tell(const FastFile *f);
uint64_t fast_file_size(const FastFile *f);

#ifdef __cplusplus
}
#endif

#endif
