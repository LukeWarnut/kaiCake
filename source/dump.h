#pragma once
#include "common.h"

typedef struct {
    FsFileSystem* sd;
    u8* buf;
    size_t buf_size;
    u64 bytes;
    u64 files;
    u64 errors;
    u64 start_tick;
    u64 status_tick;
    const char* label; // current section, for the status line
} Dumper;

Result dumper_init(Dumper* d);
void dumper_exit(Dumper* d);

// Creates every directory of an absolute SD path ("/a/b/c").
Result dump_mkdirs(Dumper* d, const char* path);
Result dump_text(Dumper* d, const char* path, const char* text);

// Extracts the files of a RomFS image to outdir. When allow_incomplete is
// set and the header is empty (a sparse base program), *requires_update is
// set and nothing is written.
Result dump_romfs(Dumper* d, FsStorage* st, s64 size, const char* outdir, bool allow_incomplete, bool* requires_update);

// Copies a whole filesystem to outdir.
Result dump_filesystem(Dumper* d, FsFileSystem* fs, const char* outdir);
