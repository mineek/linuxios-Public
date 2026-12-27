// The root file system as shipped in the app: independently compressed blocks
// of whole or partial files, so that all cores can unpack them at once.
#ifndef ARCHIVE_H
#define ARCHIVE_H
#include <stdbool.h>
#include <stdint.h>

#define ARCHIVE_MAGIC 0x3143524158554c4cull   // "LLUXARC1"
struct archive_header { uint64_t magic; uint32_t nblock, ndir, nlink, dir_block_unused; uint64_t blocks_off, tables_off, tables_size, tables_raw, total_raw; };
struct archive_block { uint64_t off; uint32_t size, raw; };
// Tables (compressed): ndir directories, then nlink hard links, as
// NUL-terminated paths (a link is the existing path followed by the new one).
// A block holds records: struct archive_record, path bytes, data bytes.
struct archive_record { uint64_t file_off, file_size; uint32_t size; uint16_t path_len, exec; };

// Unpacks into dir, which must not exist yet. progress gets 0...1.
bool archive_unpack(const char *archive, const char *dir, void (*progress)(double done), char *error, unsigned error_size);
#endif
