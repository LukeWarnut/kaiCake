// Writes game sections to the SD card. Replaces the FTP server of the PC
// version (engine/ftp.cjs, oz-code/native.c); the RomFS reader is a port of
// readRomfs in engine/mounts.cjs.
#include "dump.h"

#define BUF_SIZE (4 * 1024 * 1024)
#define RC_PATH_ALREADY_EXISTS 0x402
#define NONE 0xffffffffu
#define MAX_METADATA (64 * 1024 * 1024)

Result dumper_init(Dumper* d) {
    memset(d, 0, sizeof(*d));
    d->sd = fsdevGetDeviceFileSystem("sdmc");
    if (!d->sd) return OC_ERR(OcErr_NotFound);
    d->buf = aligned_alloc(0x1000, BUF_SIZE);
    if (!d->buf) return OC_ERR(OcErr_NoMemory);
    d->buf_size = BUF_SIZE;
    d->start_tick = armGetSystemTick();
    return 0;
}

void dumper_exit(Dumper* d) {
    free(d->buf);
    d->buf = NULL;
}

static void show_progress(Dumper* d, const char* name, u64 done, u64 total, bool force) {
    const u64 now = armGetSystemTick();
    if (!force && armTicksToNs(now - d->status_tick) < 250000000ULL) return;
    d->status_tick = now;
    const double secs = armTicksToNs(now - d->start_tick) / 1e9;
    const double mib = d->bytes / (1024.0 * 1024.0);
    const char* base = strrchr(name, '/');
    base = base ? base + 1 : name;
    char shortname[33];
    snprintf(shortname, sizeof(shortname), "%s", base);
    status_line("[%s] %s %3u%% | %.1f MiB, %.1f MiB/s",
                d->label ? d->label : "", shortname,
                total ? (unsigned)(done * 100 / total) : 100u, mib, secs > 0 ? mib / secs : 0.0);
}

Result dump_mkdirs(Dumper* d, const char* path) {
    char part[FS_MAX_PATH];
    size_t n = strlen(path);
    if (n >= sizeof(part)) return OC_ERR(OcErr_PathTooLong);
    for (size_t i = 1; i <= n; i++) {
        if (path[i] != '/' && path[i] != 0) continue;
        memcpy(part, path, i);
        part[i] = 0;
        Result rc = fsFsCreateDirectory(d->sd, part);
        if (R_FAILED(rc) && !rc_is(rc, RC_PATH_ALREADY_EXISTS)) return rc;
    }
    return 0;
}

static Result out_open(Dumper* d, const char* path, s64 size, FsFile* f) {
    Result rc = fsFsCreateFile(d->sd, path, size, 0);
    if (rc_is(rc, RC_PATH_ALREADY_EXISTS)) {
        if (R_FAILED(fsFsDeleteFile(d->sd, path))) fsFsDeleteDirectoryRecursively(d->sd, path);
        rc = fsFsCreateFile(d->sd, path, size, 0);
    }
    // FAT32 cannot hold 4 GiB in one file; Horizon splits it for us.
    if (R_FAILED(rc) && size > 0xffffffffLL) rc = fsFsCreateFile(d->sd, path, size, FsCreateOption_BigFile);
    if (R_FAILED(rc)) return rc;
    return fsFsOpenFile(d->sd, path, FsOpenMode_Write, f);
}

static void file_error(Dumper* d, const char* what, const char* path, Result rc) {
    d->errors++;
    oc_log("%s %s: result 0x%x (%s)", what, path, rc, rc_name(rc));
}

Result dump_text(Dumper* d, const char* path, const char* text) {
    FsFile f;
    const size_t n = strlen(text);
    Result rc = out_open(d, path, n, &f);
    if (R_FAILED(rc)) return rc;
    rc = fsFileWrite(&f, 0, text, n, FsWriteOption_Flush);
    fsFileClose(&f);
    return rc;
}

static bool join(char* out, const char* a, const char* b) {
    const int n = snprintf(out, FS_MAX_PATH, "%s%s", a, b);
    return n > 0 && n < FS_MAX_PATH - 1;
}

// ---------------------------------------------------------------- RomFS

typedef struct {
    FsStorage* st;
    s64 size;
    u8* buf;
    size_t cap;
    s64 base;
    size_t len;
} BlockCache;

// Returns a pointer into the cache for [off, off + *got).
static Result cache_read(BlockCache* c, s64 off, size_t want, const u8** out, size_t* got) {
    if (!(c->len && off >= c->base && off < c->base + (s64)c->len)) {
        c->base = off - off % (s64)c->cap;
        s64 len = c->size - c->base;
        if (len > (s64)c->cap) len = c->cap;
        c->len = 0;
        Result rc = fsStorageRead(c->st, c->base, c->buf, len);
        if (R_FAILED(rc)) return rc;
        c->len = len;
    }
    const size_t inside = off - c->base;
    *out = c->buf + inside;
    *got = c->len - inside < want ? c->len - inside : want;
    return 0;
}

static Result storage_exact(FsStorage* st, s64 size, s64 off, u64 len, u8* out) {
    if (off < 0 || (u64)off > (u64)size || len > (u64)size - off) return OC_ERR(OcErr_Invalid);
    for (u64 at = 0; at < len;) {
        u64 n = len - at > 0x400000 ? 0x400000 : len - at;
        Result rc = fsStorageRead(st, off + at, out + at, n);
        if (R_FAILED(rc)) return rc;
        at += n;
    }
    return 0;
}

typedef struct {
    char* v;
    size_t n, cap;
} Pool;

// Appends parent + "/" + name. parent is a pool offset, or -1 for the root.
static s64 pool_add(Pool* p, s64 parent, size_t alen, const char* b, size_t blen) {
    const size_t need = alen + 1 + blen + 1;
    if (p->n + need > p->cap) {
        size_t cap = p->cap ? p->cap * 2 : 0x10000;
        while (cap < p->n + need) cap *= 2;
        char* v = realloc(p->v, cap);
        if (!v) return -1;
        p->v = v;
        p->cap = cap;
    }
    const size_t at = p->n;
    if (parent >= 0) memcpy(p->v + at, p->v + parent, alen);
    p->v[at + alen] = '/';
    memcpy(p->v + at + alen + 1, b, blen);
    p->v[at + alen + 1 + blen] = 0;
    p->n += need;
    return (s64)at;
}

static bool name_ok(const char* s, u32 n, bool root) {
    if (!n) return root;
    if ((n == 1 && s[0] == '.') || (n == 2 && s[0] == '.' && s[1] == '.')) return false;
    for (u32 i = 0; i < n; i++)
        if (s[i] == '/' || s[i] == '\\' || s[i] == 0) return false;
    return true;
}

static int romfile_cmp(const void* a, const void* b) {
    const RomfsFile* x = a;
    const RomfsFile* y = b;
    return x->offset < y->offset ? -1 : x->offset > y->offset;
}

void romfs_index_free(RomfsIndex* x) {
    free(x->names);
    free(x->dirs);
    free(x->files);
    memset(x, 0, sizeof(*x));
}

#define CHECK(ok, why) do { if (!(ok)) { oc_log("Invalid RomFS: %s", why); rc = OC_ERR(OcErr_Invalid); goto out; } } while (0)

Result romfs_index_load(FsStorage* st, s64 size, bool allow_incomplete, bool* requires_update, RomfsIndex* x) {
    *requires_update = false;
    memset(x, 0, sizeof(*x));
    u8 header[0x50];
    u8 *dirs = NULL, *files = NULL, *dir_seen = NULL, *file_seen = NULL;
    Pool pool = {0};
    RomfsFile* list = NULL;
    size_t nlist = 0, caplist = 0;
    RomfsDir* dir_list = NULL; // directories, in creation order
    size_t ndirs = 0;
    struct { u32 offset; s64 path; s32 index; } *stack = NULL;
    size_t nstack = 0;
    Result rc = 0;

    CHECK(size >= 0x50, "storage size");
    if (R_FAILED(rc = storage_exact(st, size, 0, 0x50, header))) goto out;
    u64 h[10];
    for (int i = 0; i < 10; i++) h[i] = rd64(header + i * 8);
    if (allow_incomplete) {
        bool empty = true;
        for (int i = 0; i < 10; i++) empty &= !h[i];
        if (empty) {
            *requires_update = true;
            goto out;
        }
    }
    CHECK(h[0] == 0x50, "header size");
    for (int i = 1; i < 9; i += 2)
        CHECK(h[i] >= 0x50 && h[i + 1] <= MAX_METADATA && h[i] + h[i + 1] <= (u64)size, "metadata extent");
    CHECK(h[4] >= 24 && h[4] + h[8] <= MAX_METADATA && h[9] >= 0x50 && h[9] <= (u64)size, "metadata budget");

    const u64 dir_size = h[4], file_size = h[8];
    dirs = malloc(dir_size);
    files = malloc(file_size ? file_size : 1);
    dir_seen = calloc(dir_size / 4 + 1, 1);
    file_seen = calloc(file_size / 4 + 1, 1);
    CHECK(dirs && files && dir_seen && file_seen, "out of memory");
    if (R_FAILED(rc = storage_exact(st, size, h[3], dir_size, dirs))) goto out;
    if (R_FAILED(rc = storage_exact(st, size, h[7], file_size, files))) goto out;

    stack = malloc(sizeof(*stack) * 16);
    size_t capstack = 16;
    CHECK(stack, "out of memory");
    stack[nstack].offset = 0;
    stack[nstack].index = -1;
    stack[nstack++].path = -1; // the root directory has an empty path
    dir_seen[0] = 1;

    while (nstack) {
        const u32 dir = stack[nstack - 1].offset;
        const s32 dir_index = stack[nstack - 1].index;
        const s64 dir_path = stack[--nstack].path;
        const size_t parent_len = dir_path < 0 ? 0 : strlen(pool.v + dir_path);

        CHECK(dir % 4 == 0 && (u64)dir + 24 <= dir_size, "directory offset");
        u32 child = rd32(dirs + dir + 8);
        u32 file = rd32(dirs + dir + 12);

        while (child != NONE) {
            CHECK(child % 4 == 0 && (u64)child + 24 <= dir_size, "directory offset");
            CHECK(!dir_seen[child / 4], "directory cycle or duplicate");
            dir_seen[child / 4] = 1;
            const u8* e = dirs + child;
            const u32 n = rd32(e + 20);
            CHECK(n <= 0x300 && (u64)child + 24 + n <= dir_size, "entry length");
            CHECK(rd32(e) == dir, "directory parent");
            CHECK(name_ok((const char*)e + 24, n, false), "entry name");
            const s64 at = pool_add(&pool, dir_path, parent_len, (const char*)e + 24, n);
            CHECK(at >= 0, "out of memory");
            if (nstack == capstack) {
                capstack *= 2;
                void* s = realloc(stack, sizeof(*stack) * capstack);
                CHECK(s, "out of memory");
                stack = s;
            }
            stack[nstack].offset = child;
            stack[nstack].index = (s32)ndirs;
            stack[nstack++].path = at;
            RomfsDir* dl = realloc(dir_list, (ndirs + 1) * sizeof(RomfsDir));
            CHECK(dl, "out of memory");
            dir_list = dl;
            dir_list[ndirs++] = (RomfsDir){ (u32)at, dir_index };
            child = rd32(e + 4);
        }

        while (file != NONE) {
            CHECK(file % 4 == 0 && (u64)file + 32 <= file_size, "file offset");
            CHECK(!file_seen[file / 4], "file cycle or duplicate");
            file_seen[file / 4] = 1;
            const u8* e = files + file;
            const u32 n = rd32(e + 28);
            CHECK(n <= 0x300 && (u64)file + 32 + n <= file_size, "entry length");
            CHECK(rd32(e) == dir, "file parent");
            CHECK(name_ok((const char*)e + 32, n, false), "entry name");
            const u64 rel = rd64(e + 8), fsize = rd64(e + 16);
            const u64 off = h[9] + rel;
            CHECK(off >= h[9] && off + fsize >= off && off + fsize <= (u64)size, "file extent");
            const s64 at = pool_add(&pool, dir_path, parent_len, (const char*)e + 32, n);
            CHECK(at >= 0, "out of memory");
            if (nlist == caplist) {
                caplist = caplist ? caplist * 2 : 256;
                RomfsFile* l = realloc(list, caplist * sizeof(RomfsFile));
                CHECK(l, "out of memory");
                list = l;
            }
            list[nlist++] = (RomfsFile){ (u32)at, dir_index, off, fsize };
            file = rd32(e + 4);
        }
    }

    x->names = pool.v;
    x->dirs = dir_list;
    x->ndirs = ndirs;
    x->files = list;
    x->nfiles = nlist;
    pool.v = NULL;
    dir_list = NULL;
    list = NULL;

out:
    free(stack);
    free(dir_list);
    free(list);
    free(pool.v);
    free(dirs);
    free(files);
    free(dir_seen);
    free(file_seen);
    return rc;
}
#undef CHECK

// Copies one RomFS file to path. Returns the copy's result; a cancel is
// OcErr_Cancelled.
static Result copy_romfs_file(Dumper* d, BlockCache* cache, const RomfsFile* f, const char* path) {
    FsFile out;
    Result r = out_open(d, path, f->size, &out);
    if (R_FAILED(r)) return r;
    u64 done = 0;
    while (done < f->size) {
        if (ui_poll_cancel()) {
            r = OC_ERR(OcErr_Cancelled);
            break;
        }
        const u8* data;
        size_t got;
        if (R_FAILED(r = cache_read(cache, f->offset + done, f->size - done, &data, &got))) break;
        if (R_FAILED(r = fsFileWrite(&out, done, data, got, FsWriteOption_None))) break;
        done += got;
        d->bytes += got;
        show_progress(d, path, done, f->size, false);
    }
    if (R_SUCCEEDED(r)) r = fsFileFlush(&out);
    fsFileClose(&out);
    return r;
}

static bool is_cancel(Result rc) { return R_MODULE(rc) == OC_MODULE && R_DESCRIPTION(rc) == OcErr_Cancelled; }

Result dump_romfs(Dumper* d, FsStorage* st, s64 size, const char* outdir, bool allow_incomplete, bool* requires_update) {
    RomfsIndex x;
    Result rc = romfs_index_load(st, size, allow_incomplete, requires_update, &x);
    if (R_FAILED(rc) || *requires_update) return rc;

    u64 total = 0;
    for (size_t i = 0; i < x.nfiles; i++) total += x.files[i].size;
    oc_log("  %zu files, %zu folders, %.1f MiB", x.nfiles, x.ndirs, total / (1024.0 * 1024.0));

    if (R_FAILED(rc = dump_mkdirs(d, outdir))) {
        file_error(d, "Create folder", outdir, rc);
        goto out;
    }
    char path[FS_MAX_PATH];
    for (size_t i = 0; i < x.ndirs; i++) {
        const char* rel = x.names + x.dirs[i].path;
        if (!join(path, outdir, rel)) {
            file_error(d, "Path too long", rel, OC_ERR(OcErr_PathTooLong));
            continue;
        }
        Result r = fsFsCreateDirectory(d->sd, path);
        if (R_FAILED(r) && !rc_is(r, RC_PATH_ALREADY_EXISTS)) file_error(d, "Create folder", path, r);
    }

    // Read in storage order, so neighbouring small files share one read.
    qsort(x.files, x.nfiles, sizeof(RomfsFile), romfile_cmp);
    BlockCache cache = { st, size, d->buf, d->buf_size, 0, 0 };
    for (size_t i = 0; i < x.nfiles; i++) {
        const RomfsFile* f = &x.files[i];
        const char* rel = x.names + f->path;
        if (!join(path, outdir, rel)) {
            file_error(d, "Path too long", rel, OC_ERR(OcErr_PathTooLong));
            continue;
        }
        Result r = copy_romfs_file(d, &cache, f, path);
        if (is_cancel(r)) {
            rc = r;
            goto out;
        }
        if (R_FAILED(r)) {
            file_error(d, "Copy", path, r);
            continue;
        }
        d->files++;
    }

out:
    romfs_index_free(&x);
    return rc;
}

// Creates the folders above an absolute SD file path.
static Result mkdirs_parent(Dumper* d, const char* path) {
    char dir[FS_MAX_PATH];
    snprintf(dir, sizeof(dir), "%s", path);
    char* slash = strrchr(dir, '/');
    if (!slash || slash == dir) return 0;
    *slash = 0;
    return dump_mkdirs(d, dir);
}

Result dump_romfs_file(Dumper* d, FsStorage* st, s64 size, const RomfsIndex* x, size_t file, const char* outdir,
                       char* out_path, size_t out_size) {
    const RomfsFile* f = &x->files[file];
    char path[FS_MAX_PATH];
    if (!join(path, outdir, x->names + f->path)) return OC_ERR(OcErr_PathTooLong);
    if (out_path) snprintf(out_path, out_size, "%s", path);
    Result rc = mkdirs_parent(d, path);
    if (R_FAILED(rc)) return rc;
    BlockCache cache = { st, size, d->buf, d->buf_size, 0, 0 };
    rc = copy_romfs_file(d, &cache, f, path);
    if (R_FAILED(rc)) fsFsDeleteFile(d->sd, path); // no partial files
    else d->files++;
    return rc;
}

// ---------------------------------------------------------------- filesystems

static Result copy_file(Dumper* d, FsFileSystem* fs, const char* src, const char* dst, s64 size) {
    FsFile in, out;
    Result rc = fsFsOpenFile(fs, src, FsOpenMode_Read, &in);
    if (R_FAILED(rc)) return rc;
    if (R_FAILED(rc = out_open(d, dst, size, &out))) {
        fsFileClose(&in);
        return rc;
    }
    s64 done = 0;
    while (done < size) {
        if (ui_poll_cancel()) {
            rc = OC_ERR(OcErr_Cancelled);
            break;
        }
        u64 want = size - done > (s64)d->buf_size ? d->buf_size : (u64)(size - done);
        u64 got = 0;
        if (R_FAILED(rc = fsFileRead(&in, done, d->buf, want, 0, &got))) break;
        if (!got) {
            rc = OC_ERR(OcErr_Invalid);
            break;
        }
        if (R_FAILED(rc = fsFileWrite(&out, done, d->buf, got, FsWriteOption_None))) break;
        done += got;
        d->bytes += got;
        show_progress(d, dst, done, size, false);
    }
    if (R_SUCCEEDED(rc)) rc = fsFileFlush(&out);
    fsFileClose(&out);
    fsFileClose(&in);
    return rc;
}

Result dump_filesystem(Dumper* d, FsFileSystem* fs, const char* outdir) {
    Result rc = dump_mkdirs(d, outdir);
    if (R_FAILED(rc)) {
        file_error(d, "Create folder", outdir, rc);
        return rc;
    }
    // Explicit stack of relative paths ("" is the root).
    char** stack = malloc(sizeof(char*));
    size_t nstack = 0, capstack = 1;
    if (!stack || !(stack[nstack++] = strdup(""))) {
        free(stack);
        return OC_ERR(OcErr_NoMemory);
    }
    FsDirectoryEntry* entries = malloc(32 * sizeof(FsDirectoryEntry));
    if (!entries) rc = OC_ERR(OcErr_NoMemory);
    u64 files = 0, bytes = 0;

    while (nstack && R_SUCCEEDED(rc)) {
        char* rel = stack[--nstack];
        FsDir dir;
        Result r = fsFsOpenDirectory(fs, rel[0] ? rel : "/", FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir);
        if (R_FAILED(r)) {
            file_error(d, "Open folder", rel[0] ? rel : "/", r);
            free(rel);
            continue;
        }
        for (;;) {
            s64 n = 0;
            if (R_FAILED(r = fsDirRead(&dir, &n, 32, entries))) {
                file_error(d, "Read folder", rel[0] ? rel : "/", r);
                break;
            }
            if (n <= 0) break;
            for (s64 i = 0; i < n && R_SUCCEEDED(rc); i++) {
                char child[FS_MAX_PATH], dst[FS_MAX_PATH];
                entries[i].name[sizeof(entries[i].name) - 1] = 0;
                const int len = snprintf(child, sizeof(child), "%s/%s", rel, entries[i].name);
                if (len <= 0 || len >= FS_MAX_PATH - 1 || !join(dst, outdir, child)) {
                    file_error(d, "Path too long", entries[i].name, OC_ERR(OcErr_PathTooLong));
                    continue;
                }
                if (entries[i].type == FsDirEntryType_Dir) {
                    Result m = fsFsCreateDirectory(d->sd, dst);
                    if (R_FAILED(m) && !rc_is(m, RC_PATH_ALREADY_EXISTS)) file_error(d, "Create folder", dst, m);
                    if (nstack == capstack) {
                        capstack *= 2;
                        char** s = realloc(stack, capstack * sizeof(char*));
                        if (!s) {
                            rc = OC_ERR(OcErr_NoMemory);
                            break;
                        }
                        stack = s;
                    }
                    if (!(stack[nstack] = strdup(child))) {
                        rc = OC_ERR(OcErr_NoMemory);
                        break;
                    }
                    nstack++;
                    continue;
                }
                Result c = copy_file(d, fs, child, dst, entries[i].file_size);
                if (R_MODULE(c) == OC_MODULE && R_DESCRIPTION(c) == OcErr_Cancelled) rc = c;
                else if (R_FAILED(c)) file_error(d, "Copy", dst, c);
                else {
                    d->files++;
                    files++;
                    bytes += entries[i].file_size;
                }
            }
            if (R_FAILED(rc)) break;
        }
        fsDirClose(&dir);
        free(rel);
    }
    while (nstack) free(stack[--nstack]);
    free(stack);
    free(entries);
    if (R_SUCCEEDED(rc)) oc_log("  %lu files, %.1f MiB", files, bytes / (1024.0 * 1024.0));
    return rc;
}

Result dump_fs_file(Dumper* d, FsFileSystem* fs, const char* rel, s64 size, const char* outdir, char* out_path,
                    size_t out_size) {
    char path[FS_MAX_PATH];
    if (!join(path, outdir, rel)) return OC_ERR(OcErr_PathTooLong);
    if (out_path) snprintf(out_path, out_size, "%s", path);
    Result rc = mkdirs_parent(d, path);
    if (R_FAILED(rc)) return rc;
    rc = copy_file(d, fs, rel, path, size);
    if (R_FAILED(rc)) fsFsDeleteFile(d->sd, path); // no partial files
    else d->files++;
    return rc;
}
