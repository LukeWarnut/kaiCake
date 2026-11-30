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

// The directory and file tables of a RomFS image. Paths are offsets into
// names and start with "/". parent is an index into dirs, or -1 for the root.
typedef struct {
    u32 path;
    s32 parent;
} RomfsDir;

typedef struct {
    u32 path;
    s32 parent;
    u64 offset, size;
} RomfsFile;

typedef struct {
    char* names;
    RomfsDir* dirs;
    size_t ndirs;
    RomfsFile* files;
    size_t nfiles;
} RomfsIndex;

// Reads the tables of a RomFS image. allow_incomplete and *requires_update
// work as in dump_romfs; when *requires_update is set the index is empty.
Result romfs_index_load(FsStorage* st, s64 size, bool allow_incomplete, bool* requires_update, RomfsIndex* out);
void romfs_index_free(RomfsIndex* x);

// Single files, written to outdir + their path inside the image or
// filesystem (rel starts with "/"). out_path, when not NULL, gets the SD
// path. A failed or cancelled copy leaves no file behind.
Result dump_romfs_file(Dumper* d, FsStorage* st, s64 size, const RomfsIndex* x, size_t file, const char* outdir,
                       char* out_path, size_t out_size);
Result dump_fs_file(Dumper* d, FsFileSystem* fs, const char* rel, s64 size, const char* outdir, char* out_path,
                    size_t out_size);
